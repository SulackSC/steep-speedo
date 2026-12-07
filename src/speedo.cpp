// Steep speedometer - dinput8.dll proxy that draws the player's speed in-game.
//
// How it works:
//  * The game loads dinput8.dll from its own folder first, so this DLL is loaded.
//    DirectInput calls are forwarded untouched to the real C:\Windows\System32\dinput8.dll.
//  * A background thread finds IDXGISwapChain::Present in dxgi's vtable and swaps in our
//    function. Each frame we read the player's position through a pointer chain
//    (read-only, exception-guarded), work out the speed and draw a small box with the number.
//  * Settings come from steep_speed.ini next to the DLL. F8 toggles the counter.
//
// To uninstall: delete dinput8.dll (and steep_speed.ini / steep_speed.log) from the game folder.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")

// ------------------------------------------------------------------ log / config
static wchar_t g_dir[MAX_PATH];
static FILE* g_log = nullptr;

static void Log(const char* fmt, ...) {
    if (!g_log) return;
    SYSTEMTIME t; GetLocalTime(&t);
    fprintf(g_log, "%02d:%02d:%02d.%03d [%lu] ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds, GetCurrentProcessId());
    va_list a; va_start(a, fmt); vfprintf(g_log, fmt, a); va_end(a);
    fputc('\n', g_log); fflush(g_log);
}

struct Chain { wchar_t module[64]; uintptr_t base; std::vector<uintptr_t> offs; };

struct Config {
    bool mph = false;
    int x = 36, y = 36;          // top-left of the panel at 1080p (negative = from right/bottom)
    float size = 1.0f;           // panel scale multiplier
    float barMax = 160.0f;       // speed (in display units) that fills the bar
    bool sparkline = true;       // speed graph under the bar
    float sparkSeconds = 30.0f;  // how much history the graph shows
    float smoothing = 0.15f;     // seconds
    bool altimeter = true;       // altitude line down the left side
    float altOffset = 0.f;       // metres added to the raw height (to match the game's own altitude)
    int toggleKey = VK_F8;
    std::vector<Chain> chains;
} g_cfg;

static const wchar_t* kDefaultIni =
    L"; Steep speedometer settings. Delete dinput8.dll to remove the mod.\r\n"
    L"[display]\r\n"
    L"units=kmh            ; kmh or mph\r\n"
    L"x=36                 ; pixels from left at 1080p (negative = from right)\r\n"
    L"y=36                 ; pixels from top  at 1080p (negative = from bottom)\r\n"
    L"size=1.0             ; scale the whole panel\r\n"
    L"bar_max=160          ; speed that fills the bar (kmh: 160, mph: 100 is nice)\r\n"
    L"sparkline=1          ; 1 = speed graph under the bar, 0 = off\r\n"
    L"sparkline_seconds=30 ; how many seconds of history the graph shows\r\n"
    L"smoothing=0.15       ; seconds of averaging\r\n"
    L"altimeter=1          ; 1 = altitude line down the left side, 0 = off\r\n"
    L"alt_offset=0         ; metres added to the altitude reading\r\n"
    L"toggle_key=0x77      ; F8\r\n"
    L"\r\n"
    L"; Pointer chains to the player's X,Y,Z floats: module+static -> offsets (last one is added, not followed)\r\n"
    L"; The first chain that gives a sane position wins.\r\n"
    L"[chains]\r\n"
    L"; (the old Steep.exe+0x313ADF0,0xE0 chain was the CAMERA - don't use it)\r\n"
    L"chain1=Steep.exe+0x2CE0988,0x0,0x50\r\n"
    L"chain2=Steep.exe+0x3137740,0x180\r\n"
    L"\r\n"
    L"[debug]\r\n"
    L"mode=2               ; 2 = overlay, 1 = hook only (no drawing), 0 = do nothing\r\n"
    L"hook_delay_s=15      ; seconds to wait after Direct3D loads before hooking\r\n";

static bool ParseChain(const wchar_t* s, Chain& c) {
    // "Module.exe+0xSTATIC,0xOFF,0xOFF"
    const wchar_t* plus = wcschr(s, L'+');
    if (!plus || plus - s >= 63) return false;
    wcsncpy_s(c.module, s, plus - s);
    wchar_t* end = nullptr;
    c.base = (uintptr_t)wcstoull(plus + 1, &end, 16);
    c.offs.clear();
    while (end && *end == L',') {
        wchar_t* e2 = nullptr;
        uintptr_t v = (uintptr_t)wcstoull(end + 1, &e2, 16);
        if (e2 == end + 1) break;
        c.offs.push_back(v);
        end = e2;
    }
    return !c.offs.empty();
}

static void LoadConfig() {
    wchar_t ini[MAX_PATH];
    swprintf_s(ini, L"%s\\steep_speed.ini", g_dir);
    if (GetFileAttributesW(ini) == INVALID_FILE_ATTRIBUTES) {
        FILE* f = nullptr;
        if (_wfopen_s(&f, ini, L"wb") == 0 && f) {
            // write as UTF-16LE with BOM so the Private Profile API reads it
            unsigned short bom = 0xFEFF; fwrite(&bom, 2, 1, f);
            fwrite(kDefaultIni, sizeof(wchar_t), wcslen(kDefaultIni), f);
            fclose(f);
        }
    }
    wchar_t buf[512];
    GetPrivateProfileStringW(L"display", L"units", L"kmh", buf, 512, ini);
    g_cfg.mph = _wcsnicmp(buf, L"mph", 3) == 0;
    g_cfg.x = GetPrivateProfileIntW(L"display", L"x", 36, ini);
    g_cfg.y = GetPrivateProfileIntW(L"display", L"y", 36, ini);
    GetPrivateProfileStringW(L"display", L"size", L"1.0", buf, 512, ini);
    g_cfg.size = (float)_wtof(buf); if (g_cfg.size < 0.3f || g_cfg.size > 4.f) g_cfg.size = 1.f;
    GetPrivateProfileStringW(L"display", L"bar_max", L"160", buf, 512, ini);
    g_cfg.barMax = (float)_wtof(buf); if (g_cfg.barMax < 10.f) g_cfg.barMax = 160.f;
    g_cfg.sparkline = GetPrivateProfileIntW(L"display", L"sparkline", 1, ini) != 0;
    GetPrivateProfileStringW(L"display", L"sparkline_seconds", L"30", buf, 512, ini);
    g_cfg.sparkSeconds = (float)_wtof(buf); if (g_cfg.sparkSeconds < 3.f || g_cfg.sparkSeconds > 600.f) g_cfg.sparkSeconds = 30.f;
    GetPrivateProfileStringW(L"display", L"smoothing", L"0.15", buf, 512, ini);
    g_cfg.smoothing = (float)_wtof(buf);
    g_cfg.altimeter = GetPrivateProfileIntW(L"display", L"altimeter", 1, ini) != 0;
    GetPrivateProfileStringW(L"display", L"alt_offset", L"0", buf, 512, ini);
    g_cfg.altOffset = (float)_wtof(buf);
    GetPrivateProfileStringW(L"display", L"toggle_key", L"0x77", buf, 512, ini);
    g_cfg.toggleKey = (int)wcstol(buf, nullptr, 0);
    g_cfg.chains.clear();
    for (int i = 1; i <= 16; i++) {
        wchar_t key[16]; swprintf_s(key, L"chain%d", i);
        GetPrivateProfileStringW(L"chains", key, L"", buf, 512, ini);
        if (!buf[0]) continue;
        // strip comments / spaces
        for (wchar_t* p = buf; *p; p++) if (*p == L';' || *p == L' ' || *p == L'\t') { *p = 0; break; }
        Chain c;
        if (ParseChain(buf, c)) {
            c.base += 0; g_cfg.chains.push_back(c);
            Log("chain%d: %ls+0x%llX (%zu offsets)", i, c.module, (unsigned long long)c.base, c.offs.size());
        }
    }
    Log("config: units=%s x=%d y=%d size=%.2f bar_max=%.0f smoothing=%.2f", g_cfg.mph ? "mph" : "kmh", g_cfg.x, g_cfg.y, g_cfg.size, g_cfg.barMax, g_cfg.smoothing);
}

// ------------------------------------------------------------------ dinput8 forwarding
static HMODULE g_realDinput = nullptr;
static void LoadRealDinput() {
    if (g_realDinput) return;
    wchar_t p[MAX_PATH];
    GetSystemDirectoryW(p, MAX_PATH);
    wcscat_s(p, L"\\dinput8.dll");
    g_realDinput = LoadLibraryW(p);
}
template <class T> static T Real(const char* name) {
    LoadRealDinput();
    return g_realDinput ? (T)GetProcAddress(g_realDinput, name) : nullptr;
}

extern "C" {
HRESULT WINAPI Proxy_DirectInput8Create(HINSTANCE h, DWORD v, REFIID r, LPVOID* o, LPUNKNOWN u) {
    auto f = Real<HRESULT(WINAPI*)(HINSTANCE, DWORD, REFIID, LPVOID*, LPUNKNOWN)>("DirectInput8Create");
    return f ? f(h, v, r, o, u) : E_FAIL;
}
HRESULT WINAPI Proxy_DllCanUnloadNow() { auto f = Real<HRESULT(WINAPI*)()>("DllCanUnloadNow"); return f ? f() : S_FALSE; }
HRESULT WINAPI Proxy_DllGetClassObject(REFCLSID c, REFIID r, LPVOID* o) {
    auto f = Real<HRESULT(WINAPI*)(REFCLSID, REFIID, LPVOID*)>("DllGetClassObject"); return f ? f(c, r, o) : E_FAIL;
}
HRESULT WINAPI Proxy_DllRegisterServer() { auto f = Real<HRESULT(WINAPI*)()>("DllRegisterServer"); return f ? f() : E_FAIL; }
HRESULT WINAPI Proxy_DllUnregisterServer() { auto f = Real<HRESULT(WINAPI*)()>("DllUnregisterServer"); return f ? f() : E_FAIL; }
LPCVOID WINAPI Proxy_GetdfDIJoystick() { auto f = Real<LPCVOID(WINAPI*)()>("GetdfDIJoystick"); return f ? f() : nullptr; }
}

// ------------------------------------------------------------------ reading the position
static bool SafeRead(uintptr_t addr, void* out, size_t n) {
    if (addr < 0x10000) return false;
    __try { memcpy(out, (const void*)addr, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static bool ResolveChain(const Chain& c, uintptr_t& out) {
    HMODULE m = GetModuleHandleW(c.module);
    if (!m) return false;
    uintptr_t a = 0;
    if (!SafeRead((uintptr_t)m + c.base, &a, 8)) return false;
    for (size_t i = 0; i + 1 < c.offs.size(); i++)
        if (!SafeRead(a + c.offs[i], &a, 8)) return false;
    out = a + c.offs.back();
    return true;
}

static bool SanePos(const float* p) {
    for (int i = 0; i < 3; i++) if (!std::isfinite(p[i]) || std::fabs(p[i]) > 1e6f) return false;
    return !(p[0] == 0 && p[1] == 0 && p[2] == 0);
}

static int g_activeChain = -1;
static bool ReadPlayerPos(float pos[3]) {
    for (size_t i = 0; i < g_cfg.chains.size(); i++) {
        uintptr_t a;
        if (ResolveChain(g_cfg.chains[i], a) && SafeRead(a, pos, 12) && SanePos(pos)) {
            if (g_activeChain != (int)i) { Log("using chain%zu -> 0x%llX", i + 1, (unsigned long long)a); g_activeChain = (int)i; }
            return true;
        }
    }
    return false;
}

// ------------------------------------------------------------------ speed
struct Speedo {
    LARGE_INTEGER freq{}, last{};
    float prev[3]{};
    bool havePrev = false;
    double smoothed = 0;   // m/s
    double alt = 0;        // m (raw Z)
    double vz = 0;         // m/s, smoothed, + = climbing
    int resets = 0;        // bumps on every teleport / respawn
    bool valid = false;

    void Tick() {
        if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        float pos[3];
        if (!ReadPlayerPos(pos)) { havePrev = false; valid = false; return; }
        if (havePrev) {
            double dt = double(now.QuadPart - last.QuadPart) / double(freq.QuadPart);
            if (dt <= 0) return;
            double dx = pos[0] - prev[0], dy = pos[1] - prev[1], dz = pos[2] - prev[2];
            double v = std::sqrt(dx * dx + dy * dy + dz * dz) / dt;
            if (v * dt > 150.0) resets++;          // moved 150 m in one frame: fast travel / respawn
            if (dt > 0.5 || v > 150.0) {           // teleport / loading / pause: reset
                smoothed = 0; vz = 0;
            } else {
                double k = g_cfg.smoothing > 0 ? 1.0 - std::exp(-dt / g_cfg.smoothing) : 1.0;
                smoothed += (v - smoothed) * k;
                vz += (dz / dt - vz) * (1.0 - std::exp(-dt / 0.4));
            }
            valid = true;
        }
        alt = pos[2];
        memcpy(prev, pos, 12); last = now; havePrev = true;
    }
} g_speed;

// ------------------------------------------------------------------ text -> texture via GDI
// Panel layout in "design pixels" (1080p, size=1). Everything is scaled to the real resolution.
static const float PANEL_W = 300.f;
static float PanelH() { return g_cfg.sparkline ? 152.f : 118.f; }

// Text is rendered with GDI into a 32-bit bitmap, one colour channel per text layer:
//   GDI blue  -> texture .r : the big number      (white, warms up near top speed)
//   GDI green -> texture .g : "KM/H" label        (accent colour)
//   GDI red   -> texture .b : "TOP 112" label     (dim grey)
// The pixel shader turns each channel into coverage and colours it.
struct TextBitmap {
    int w = 0, h = 0; float s = 0;
    HDC dc = nullptr; HBITMAP bmp = nullptr; uint32_t* bits = nullptr;
    HFONT fNum = nullptr, fUnit = nullptr, fOther = nullptr, fTop = nullptr;

    static HFONT Font(float px, int weight, const wchar_t* face) {
        return CreateFontW(-(int)std::lround(px), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS,
                           CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, face);
    }
    void Free() {
        HGDIOBJ objs[] = { bmp, fNum, fUnit, fOther, fTop };
        for (auto o : objs) if (o) DeleteObject(o);
        if (dc) DeleteDC(dc);
        dc = nullptr; bmp = nullptr; bits = nullptr; fNum = fUnit = fOther = fTop = nullptr;
    }
    bool Init(float scale) {
        Free();
        s = scale; w = (int)std::ceil(PANEL_W * s); h = (int)std::ceil(PanelH() * s);
        dc = CreateCompatibleDC(nullptr);
        BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h; bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&bits, nullptr, 0);
        if (!bmp) return false;
        SelectObject(dc, bmp);
        // Bahnschrift ships with Windows 10/11; GDI falls back to Arial if it's missing.
        fNum = Font(82 * s, FW_SEMIBOLD, L"Bahnschrift SemiBold");
        fUnit = Font(21 * s, FW_BOLD, L"Bahnschrift SemiBold");
        fOther = Font(20 * s, FW_SEMIBOLD, L"Bahnschrift SemiBold");
        fTop = Font(14 * s, FW_NORMAL, L"Bahnschrift");
        SetBkMode(dc, TRANSPARENT);
        return true;
    }
    // num/unit: main speed (big) and its unit; other: the same speed in the other unit; top: session best
    void Draw(const wchar_t* num, const wchar_t* unit, const wchar_t* other, const wchar_t* top) {
        memset(bits, 0, size_t(w) * h * 4);
        auto R = [&](float l, float t, float r, float b) { return RECT{ (LONG)(l * s), (LONG)(t * s), (LONG)(r * s), (LONG)(b * s) }; };
        // big number, right-aligned so digits don't jump around
        SelectObject(dc, fNum); SetTextColor(dc, RGB(0, 0, 255)); SetTextCharacterExtra(dc, 0);
        RECT rn = R(8, -6, 192, 94);
        DrawTextW(dc, num, -1, &rn, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOCLIP);
        // unit, letter-spaced, accent colour
        SelectObject(dc, fUnit); SetTextColor(dc, RGB(0, 255, 0)); SetTextCharacterExtra(dc, (int)std::lround(2.5f * s));
        RECT ru = R(204, 14, 298, 38);
        DrawTextW(dc, unit, -1, &ru, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOCLIP);
        // other unit, e.g. "68 MPH"
        SelectObject(dc, fOther); SetTextColor(dc, RGB(255, 0, 0)); SetTextCharacterExtra(dc, (int)std::lround(1.0f * s));
        RECT ro = R(204, 40, 298, 64);
        DrawTextW(dc, other, -1, &ro, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOCLIP);
        // session top speed
        SelectObject(dc, fTop); SetTextColor(dc, RGB(255, 0, 0)); SetTextCharacterExtra(dc, (int)std::lround(1.5f * s));
        RECT rt = R(204, 66, 298, 84);
        DrawTextW(dc, top, -1, &rt, DT_LEFT | DT_TOP | DT_SINGLELINE | DT_NOCLIP);
        SetTextCharacterExtra(dc, 0);
        GdiFlush();
    }
} g_text;

// ------------------------------------------------------------------ altimeter (line down the left side)
// What the frame code hands the renderer each frame (all heights in display units: m or ft).
struct AltView {
    float alpha = 0;                 // fades in/out with a valid reading
    double lo = 0, hi = 1000;        // animated visible range
    double cur = 0, sessHi = 0;      // current height, highest point since the last teleport
    double minor = 100, label = 200; // tick spacing
    int vzDir = 0;                   // -1 down, 0 level, +1 up
    int nLab = 0; double labVal[16] = {};
    wchar_t pill[32] = L"", vz[32] = L"";
} g_alt;

static void FmtThousands(double v, wchar_t* out, size_t n) {
    long long x = std::llround(v); bool neg = x < 0; if (neg) x = -x;
    wchar_t tmp[32]; int len = 0, g = 0;
    do { if (g == 3) { tmp[len++] = L','; g = 0; } tmp[len++] = L'0' + (wchar_t)(x % 10); x /= 10; g++; } while (x && len < 28);
    if (neg) tmp[len++] = L'-';
    size_t i = 0; while (len && i + 1 < n) out[i++] = tmp[--len];
    out[i] = 0;
}

// Text atlas for the altimeter: one row ("slot") per string, white text, read from .g in the shader.
//   slots 0..15: tick labels, 16: current altitude (pill), 17: vertical speed
struct AltText {
    static const int SLOTS = 18;
    int w = 0, h = 0, slotH = 0; float s = 0;
    HDC dc = nullptr; HBITMAP bmp = nullptr; uint32_t* bits = nullptr;
    HFONT fLab = nullptr, fPill = nullptr, fVz = nullptr;
    void Free() {
        HGDIOBJ objs[] = { bmp, fLab, fPill, fVz };
        for (auto o : objs) if (o) DeleteObject(o);
        if (dc) DeleteDC(dc);
        dc = nullptr; bmp = nullptr; bits = nullptr; fLab = fPill = fVz = nullptr;
    }
    bool Init(float scale) {
        Free();
        s = scale; w = (int)std::ceil(150 * s); slotH = (int)std::ceil(30 * s); h = slotH * SLOTS;
        dc = CreateCompatibleDC(nullptr);
        BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
        bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h; bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&bits, nullptr, 0);
        if (!bmp) return false;
        SelectObject(dc, bmp);
        fLab = TextBitmap::Font(15 * s, FW_SEMIBOLD, L"Bahnschrift SemiBold");
        fPill = TextBitmap::Font(23 * s, FW_SEMIBOLD, L"Bahnschrift SemiBold");
        fVz = TextBitmap::Font(15 * s, FW_SEMIBOLD, L"Bahnschrift SemiBold");
        SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(255, 255, 255));
        return true;
    }
    void Slot(int k, HFONT f, const wchar_t* str, float spacing) {
        SelectObject(dc, f); SetTextCharacterExtra(dc, (int)std::lround(spacing * s));
        RECT r{ 0, k * slotH, w, (k + 1) * slotH };
        DrawTextW(dc, str, -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    }
    void Draw(const AltView& v) {
        memset(bits, 0, size_t(w) * h * 4);
        for (int k = 0; k < v.nLab && k < 16; k++) {
            wchar_t b[32]; FmtThousands(v.labVal[k], b, 32);
            Slot(k, fLab, b, 0.5f);
        }
        Slot(16, fPill, v.pill, 0.5f);
        Slot(17, fVz, v.vz, 1.0f);
        SetTextCharacterExtra(dc, 0);
        GdiFlush();
    }
} g_altText;

static const char* kAltShader = R"(
cbuffer CB : register(b0) {
    float4 rect;     // quad x0,y0,x1,y1 in NDC
    float4 dims;     // quad w px, h px, scale, master alpha
    float4 trk;      // track top y, track bottom y, current y, session-high y   (px in the quad)
    float4 scl;      // top-of-range value, px per unit, minor tick step, label tick step
    float4 misc;     // vz direction (-1/0/1), line x, label text x, atlas slot height
    float4 org;      // pill text top, vz text top, pill text x, vz text x
    float4 ex;       // pill left x, pill width, atlas slot width, 0
    float4 lab[4];   // 16 label text tops (px), < -1000 = unused
};
Texture2D atlas : register(t0);
struct VSO { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSO vs(uint id : SV_VertexID) {
    float2 c = float2(id & 1, id >> 1);
    VSO o; o.uv = c;
    o.pos = float4(lerp(rect.x, rect.z, c.x), lerp(rect.y, rect.w, c.y), 0, 1);
    return o;
}
float sdRoundBox(float2 p, float2 c, float2 halfSize, float r) {
    float2 q = abs(p - c) - (halfSize - r);
    return length(max(q, 0)) + min(max(q.x, q.y), 0) - r;
}
// straight-alpha "paint c with coverage ca over what we have so far"
void over(inout float3 col, inout float a, float3 c, float ca) {
    float na = ca + a * (1 - ca);
    col = na > 1e-4 ? (c * ca + col * a * (1 - ca)) / na : c;
    a = na;
}
float txt(float2 p, float2 o, float slot) {
    float2 q = floor(p - o);
    if (q.x < 0 || q.y < 0 || q.x >= ex.z || q.y >= misc.w) return 0;
    return atlas.Load(int3(int(q.x), int(slot * misc.w + q.y), 0)).g;
}
float4 ps(VSO i) : SV_Target {
    float s = dims.z;
    float2 p = i.uv * dims.xy;
    float L = misc.y;
    float y0 = trk.x, y1 = trk.y, yc = trk.z, yh = trk.w;
    float3 cyan = float3(0.10, 0.85, 1.00), amber = float3(1.00, 0.72, 0.18);
    float2 shOff = float2(1, 1) * max(1, round(s));
    float3 col = 0; float a = 0;

    // soft dark wash behind everything so it reads over bright snow
    float edge = saturate((p.y - (y0 - 20 * s)) / (50 * s)) * saturate(((y1 + 50 * s) - p.y) / (70 * s));
    over(col, a, float3(0.02, 0.03, 0.05), 0.24 * edge * saturate(p.x / (16 * s)) * pow(saturate(1 - p.x / dims.x), 1.5));

    // the line: icy white at the top -> deep blue at the bottom
    float inTrack = saturate(p.y - y0 + 0.5) * saturate(y1 - p.y + 0.5);
    float t = saturate((p.y - y0) / (y1 - y0));
    float dx = abs(p.x - L);
    over(col, a, 0, saturate(3.0 * s - dx) * 0.30 * inTrack);
    over(col, a, lerp(float3(0.93, 0.97, 1.0), float3(0.30, 0.50, 0.95), t), saturate(1.0 * s - dx + 0.5) * 0.70 * inTrack);

    // ticks: short every minor step, longer at labelled heights
    float v = scl.x - (p.y - y0) / scl.y;
    float dMin = abs(v - round(v / scl.z) * scl.z) * scl.y;
    float dLab = abs(v - round(v / scl.w) * scl.w) * scl.y;
    float xr = p.x - L;
    float minorA = saturate(0.6 * s + 0.5 - dMin) * saturate(xr - 4 * s + 0.5) * saturate(10 * s - xr + 0.5) * 0.45;
    float labA   = saturate(0.8 * s + 0.5 - dLab) * saturate(xr - 4 * s + 0.5) * saturate(16 * s - xr + 0.5) * 0.85;
    over(col, a, float3(0.86, 0.90, 0.97), max(minorA, labA) * inTrack);

    // lit trail from the session high down (or up) to where you are now
    float tr0 = min(yh, yc), tr1 = max(yh, yc);
    float inTrail = saturate(p.y - tr0 + 0.5) * saturate(tr1 - p.y + 0.5);
    float tt = saturate((p.y - tr0) / max(tr1 - tr0, 1));
    float3 trailCol = lerp(float3(0.20, 0.45, 1.0), cyan, yh <= yc ? tt : 1 - tt);
    over(col, a, trailCol, saturate(1 - max(dx - 1.5 * s, 0) / (6 * s)) * 0.22 * inTrail);
    over(col, a, trailCol, saturate(1.7 * s - dx + 0.5) * inTrail);
    // session-high notch on the left of the line
    float notch = saturate(1.0 * s + 0.5 - abs(p.y - yh)) * saturate(p.x - (L - 9 * s) + 0.5) * saturate(L - 2 * s - p.x + 0.5);
    over(col, a, cyan, notch);

    // tick labels (fade out near the marker so they don't fight the pill)
    [unroll] for (int k = 0; k < 16; k++) {
        float top = lab[k >> 2][k & 3];
        if (top > -1000) {
            float fade = saturate((abs(top + misc.w * 0.5 - yc) - 24 * s) / (10 * s));
            float2 o = float2(misc.z, top);
            over(col, a, 0, txt(p - shOff, o, k) * 0.75 * fade);
            over(col, a, float3(0.82, 0.86, 0.93), txt(p, o, k) * 0.92 * fade);
        }
    }

    // connector from the dot to the pill
    float px0 = ex.x, pw = ex.y;
    float conn = saturate(0.8 * s + 0.5 - abs(p.y - yc)) * saturate(p.x - (L + 6 * s)) * saturate(px0 + 2 * s - p.x + 0.5);
    over(col, a, cyan, conn * 0.9);

    // the pill with the current altitude
    float pd = sdRoundBox(p, float2(px0 + pw * 0.5, yc), float2(pw * 0.5, 17 * s), 9 * s);
    over(col, a, 0, saturate(1 - max(pd, 0) / (8 * s)) * 0.35);
    float3 pillCol = lerp(float3(0.10, 0.11, 0.15), float3(0.03, 0.035, 0.05), saturate((p.y - (yc - 17 * s)) / (34 * s)));
    over(col, a, pillCol, saturate(0.5 - pd) * 0.88);
    over(col, a, cyan, saturate(1 - abs(pd + 0.75 * s) / (0.9 * s)) * 0.85);
    over(col, a, 0, txt(p - shOff, org.zx, 16) * 0.6);
    over(col, a, float3(1, 1, 1), txt(p, org.zx, 16));

    // marker dot on the line
    float dd = length(p - float2(L, yc));
    over(col, a, cyan, saturate(1 - dd / (13 * s)) * 0.45);
    over(col, a, float3(0.02, 0.03, 0.05), saturate(6.5 * s - dd + 0.5));
    over(col, a, cyan, saturate(5.3 * s - dd + 0.5));
    over(col, a, float3(1, 1, 1), saturate(2.8 * s - dd + 0.5));

    // vertical speed: arrow + text under the pill
    float3 vzCol = misc.x < -0.5 ? cyan : misc.x > 0.5 ? amber : float3(0.70, 0.74, 0.80);
    float2 ac = float2(px0 + 11 * s, org.y + misc.w * 0.5);
    float2 q = p - ac; if (misc.x > 0.5) q.y = -q.y;
    float hw = (4.5 * s - q.y) * (5.0 / 9.0);
    float arrow = saturate(hw - abs(q.x) + 0.5) * saturate(q.y + 4.5 * s + 0.5) * saturate(4.5 * s - q.y + 0.5) * (abs(misc.x) > 0.5);
    over(col, a, 0, txt(p - shOff, org.wy, 17) * 0.7);
    over(col, a, vzCol, arrow);
    over(col, a, vzCol, txt(p, org.wy, 17));

    return float4(col, a * dims.w);
}
)";

// ------------------------------------------------------------------ D3D11 drawing
static const char* kShader = R"(
cbuffer CB : register(b0) {
    float4 rect;     // panel x0,y0,x1,y1 in NDC
    float4 dims;     // panel width px, height px, scale, 0
    float4 params;   // bar fraction 0..1, number heat 0..1, master alpha, sparkline on (0/1)
};
Texture2D tex : register(t0); SamplerState smp : register(s0);
Texture2D hist : register(t1);   // N x 1 speed history, oldest -> newest, 1.0 = bar_max
struct VSO { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSO vs(uint id : SV_VertexID) {
    float2 c = float2(id & 1, id >> 1);
    VSO o; o.uv = c;
    o.pos = float4(lerp(rect.x, rect.z, c.x), lerp(rect.y, rect.w, c.y), 0, 1);
    return o;
}
float sdRoundBox(float2 p, float2 c, float2 halfSize, float r) {
    float2 q = abs(p - c) - (halfSize - r);
    return length(max(q, 0)) + min(max(q.x, q.y), 0) - r;
}
float3 ramp(float t) {           // cyan -> amber -> hot pink-red
    float3 cool = float3(0.10, 0.85, 1.00);
    float3 mid  = float3(1.00, 0.72, 0.18);
    float3 hot  = float3(1.00, 0.22, 0.32);
    return t < 0.55 ? lerp(cool, mid, t / 0.55) : lerp(mid, hot, saturate((t - 0.55) / 0.45));
}
float4 ps(VSO i) : SV_Target {
    float s = dims.z;
    float2 size = dims.xy;
    float2 p = i.uv * size;
    float f = params.x;
    float3 acc = ramp(f);

    // glass panel
    float d = sdRoundBox(p, size * 0.5, size * 0.5, 16 * s);
    float panelA = saturate(0.5 - d);
    float3 col = lerp(float3(0.085, 0.095, 0.13), float3(0.025, 0.028, 0.04), i.uv.y);
    float a = 0.78;
    // thin bright rim, stronger on the top edge
    float rim = saturate(1.0 - abs(d + 0.75 * s) / (0.9 * s));
    col += rim * lerp(0.16, 0.04, i.uv.y);
    // accent stripe on the left edge
    float stripe = saturate((5 * s - p.x) + 0.5) * saturate((p.y - 18 * s)) * saturate((size.y - 18 * s) - p.y);
    col = lerp(col, acc, stripe);

    // speed bar
    float bx0 = 22 * s, bx1 = size.x - 22 * s, by0 = 94 * s, by1 = 101 * s;
    float bd = sdRoundBox(p, float2(bx0 + bx1, by0 + by1) * 0.5, float2(bx1 - bx0, by1 - by0) * 0.5, (by1 - by0) * 0.5);
    float barA = saturate(0.5 - bd);
    float t = saturate((p.x - bx0) / (bx1 - bx0));
    float fillA = saturate(bx0 + f * (bx1 - bx0) - p.x + 0.5);
    col = lerp(col, col + 0.10, barA);                          // track
    col = lerp(col, ramp(t) * 1.1, barA * fillA);               // fill
    // soft glow just above the filled part of the bar
    float glow = saturate(1.0 - max(bd, 0) / (7 * s)) * (1 - barA) * fillA;
    col += ramp(t) * glow * 0.25;

    // speed sparkline under the bar
    if (params.w > 0.5) {
        float sx0 = bx0, sx1 = bx1, sy0 = 112 * s, sy1 = size.y - 13 * s;
        float hgt = sy1 - sy0;
        float inX = saturate(p.x - sx0 + 0.5) * saturate(sx1 - p.x + 0.5);
        float u = saturate((p.x - sx0) / (sx1 - sx0));
        float du = 1.0 / (sx1 - sx0);
        float v  = saturate(hist.SampleLevel(smp, float2(u, 0.5), 0).r);
        float v2 = saturate(hist.SampleLevel(smp, float2(saturate(u + du), 0.5), 0).r);
        float cy = sy1 - v * hgt;
        float slope = (v - v2) * hgt;                          // px per px
        float dist = abs(p.y - cy) / sqrt(1 + slope * slope);
        // faint guides: baseline + halfway line
        float base = saturate(1 - abs(p.y - sy1) / (0.7 * s)) * 0.12;
        float midl = saturate(1 - abs(p.y - (sy0 + sy1) * 0.5) / (0.6 * s)) * 0.05 * (frac(p.x / (6 * s)) < 0.5);
        col += (base + midl) * inX;
        // gradient fill under the curve, strongest near the line
        float3 lc = ramp(v);
        float below = saturate(p.y - cy + 0.5) * saturate(sy1 - p.y + 0.5) * inX;
        float fillK = lerp(0.04, 0.38, saturate(1 - (p.y - cy) / max(hgt * 0.9, 1)));
        col = lerp(col, lc, below * fillK);
        // the line itself
        float lineA = saturate(1.35 * s - dist + 0.5) * inX;
        col = lerp(col, lc * 1.15, lineA);
        // "now" dot at the right end
        float vEnd = saturate(hist.SampleLevel(smp, float2(1, 0.5), 0).r);
        float dd = length(p - float2(sx1, sy1 - vEnd * hgt));
        col = lerp(col, ramp(vEnd), saturate(5.0 * s - dd) * 0.35);   // halo
        col = lerp(col, float3(1, 1, 1), saturate(2.4 * s - dd + 0.5));
    }

    // text layers
    float4 tx = tex.Sample(smp, i.uv);
    float2 o = float2(1.5, 2.0) * s / size;
    float sh = tex.Sample(smp, i.uv - o).r;
    col = lerp(col, col * 0.25, sh * 0.85);                     // number drop shadow
    col = lerp(col, lerp(float3(1, 1, 1), ramp(1.0), params.y), tx.r);
    col = lerp(col, acc, tx.g);
    col = lerp(col, float3(0.80, 0.84, 0.90), tx.b);
    a = max(a, max(tx.r, max(tx.g, tx.b)));

    return float4(col, a * panelA * params.z);
}
)";

struct Renderer {
    ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr;
    ID3D11VertexShader* vs = nullptr; ID3D11PixelShader* ps = nullptr;
    ID3D11Buffer* cb = nullptr; ID3D11Texture2D* tex = nullptr; ID3D11ShaderResourceView* srv = nullptr;
    ID3D11SamplerState* smp = nullptr; ID3D11BlendState* blend = nullptr;
    ID3D11RasterizerState* rs = nullptr; ID3D11DepthStencilState* dss = nullptr;
    bool ready = false, failed = false;
    wchar_t shown[128] = L"";
    float frac = 0, heat = 0;      // bar fill and number "heat", set each frame
    static const int HIST = 300;   // sparkline samples
    ID3D11Texture2D* histTex = nullptr; ID3D11ShaderResourceView* histSrv = nullptr;
    float hist[HIST] = {};          // ring buffer, values in bar units (1.0 = bar_max)
    int histHead = 0;               // next write slot
    bool histDirty = true;
    // altimeter
    ID3D11VertexShader* altVs = nullptr; ID3D11PixelShader* altPs = nullptr; ID3D11Buffer* altCb = nullptr;
    ID3D11Texture2D* altTex = nullptr; ID3D11ShaderResourceView* altSrv = nullptr;
    bool altOk = false; wchar_t altShown[512] = L"";

    void PushHistory(float v) {
        hist[histHead] = v; histHead = (histHead + 1) % HIST; histDirty = true;
    }
    void UploadHistory() {
        if (!histTex || !histDirty) return;
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(ctx->Map(histTex, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            float* out = (float*)m.pData;
            for (int i = 0; i < HIST; i++) out[i] = hist[(histHead + i) % HIST];   // oldest -> newest
            ctx->Unmap(histTex, 0);
        }
        histDirty = false;
    }

#define CHECK(expr, what) do { HRESULT _h = (expr); if (FAILED(_h)) { Log("init: %s failed 0x%08X", what, (unsigned)_h); return false; } Log("init: %s ok", what); } while (0)

    bool Init(IDXGISwapChain* sc) {
        DXGI_SWAP_CHAIN_DESC scd{};
        if (SUCCEEDED(sc->GetDesc(&scd)))
            Log("init: swapchain %ux%u fmt=%d buffers=%u effect=%d windowed=%d", scd.BufferDesc.Width, scd.BufferDesc.Height,
                scd.BufferDesc.Format, scd.BufferCount, scd.SwapEffect, scd.Windowed);
        CHECK(sc->GetDevice(__uuidof(ID3D11Device), (void**)&dev), "GetDevice(D3D11)");
        Log("init: feature level 0x%X, creation flags 0x%X", dev->GetFeatureLevel(), dev->GetCreationFlags());
        dev->GetImmediateContext(&ctx);
        if (!ctx) { Log("init: no immediate context"); return false; }
        ID3DBlob *vb = nullptr, *pb = nullptr, *err = nullptr;
        if (FAILED(D3DCompile(kShader, strlen(kShader), nullptr, nullptr, nullptr, "vs", "vs_4_0", 0, 0, &vb, &err)) ||
            FAILED(D3DCompile(kShader, strlen(kShader), nullptr, nullptr, nullptr, "ps", "ps_4_0", 0, 0, &pb, &err))) {
            Log("init: shader compile failed: %s", err ? (const char*)err->GetBufferPointer() : "?");
            return false;
        }
        Log("init: shaders compiled");
        CHECK(dev->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), nullptr, &vs), "CreateVertexShader");
        CHECK(dev->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr, &ps), "CreatePixelShader");
        vb->Release(); pb->Release();

        D3D11_BUFFER_DESC bd{ 48, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE };
        CHECK(dev->CreateBuffer(&bd, nullptr, &cb), "CreateBuffer");
        // the text texture is created on the first Draw, once we know the screen size

        D3D11_SAMPLER_DESC sd{}; sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sd.MaxLOD = D3D11_FLOAT32_MAX;
        CHECK(dev->CreateSamplerState(&sd, &smp), "CreateSamplerState");

        D3D11_BLEND_DESC bld{}; auto& rt = bld.RenderTarget[0];
        rt.BlendEnable = TRUE; rt.SrcBlend = D3D11_BLEND_SRC_ALPHA; rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        rt.BlendOp = D3D11_BLEND_OP_ADD; rt.SrcBlendAlpha = D3D11_BLEND_ONE; rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        rt.BlendOpAlpha = D3D11_BLEND_OP_ADD; rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        CHECK(dev->CreateBlendState(&bld, &blend), "CreateBlendState");

        D3D11_RASTERIZER_DESC rd{}; rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE;
        CHECK(dev->CreateRasterizerState(&rd, &rs), "CreateRasterizerState");
        D3D11_DEPTH_STENCIL_DESC dd{}; dd.DepthEnable = FALSE; dd.StencilEnable = FALSE;
        CHECK(dev->CreateDepthStencilState(&dd, &dss), "CreateDepthStencilState");
        D3D11_TEXTURE2D_DESC hd{}; hd.Width = HIST; hd.Height = 1; hd.MipLevels = 1; hd.ArraySize = 1;
        hd.Format = DXGI_FORMAT_R32_FLOAT; hd.SampleDesc.Count = 1; hd.Usage = D3D11_USAGE_DYNAMIC;
        hd.BindFlags = D3D11_BIND_SHADER_RESOURCE; hd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        CHECK(dev->CreateTexture2D(&hd, nullptr, &histTex), "CreateTexture2D(history)");
        CHECK(dev->CreateShaderResourceView(histTex, nullptr, &histSrv), "CreateShaderResourceView(history)");

        {
            ID3DBlob *avb = nullptr, *apb = nullptr, *aerr = nullptr;
            D3D11_BUFFER_DESC abd{ 176, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE };
            if (SUCCEEDED(D3DCompile(kAltShader, strlen(kAltShader), nullptr, nullptr, nullptr, "vs", "vs_4_0", 0, 0, &avb, &aerr)) &&
                SUCCEEDED(D3DCompile(kAltShader, strlen(kAltShader), nullptr, nullptr, nullptr, "ps", "ps_4_0", 0, 0, &apb, &aerr)) &&
                SUCCEEDED(dev->CreateVertexShader(avb->GetBufferPointer(), avb->GetBufferSize(), nullptr, &altVs)) &&
                SUCCEEDED(dev->CreatePixelShader(apb->GetBufferPointer(), apb->GetBufferSize(), nullptr, &altPs)) &&
                SUCCEEDED(dev->CreateBuffer(&abd, nullptr, &altCb))) {
                altOk = true; Log("init: altimeter ready");
            } else Log("init: altimeter disabled: %s", aerr ? (const char*)aerr->GetBufferPointer() : "create failed");
            if (avb) avb->Release(); if (apb) apb->Release(); if (aerr) aerr->Release();
        }
        Log("renderer ready");
        return true;
    }

    // (Re)build the text bitmap + texture for a given UI scale (screen height / 1080 * size).
    bool EnsureText(float scale) {
        if (tex && std::fabs(scale - g_text.s) < 0.001f) return true;
        if (srv) { srv->Release(); srv = nullptr; }
        if (tex) { tex->Release(); tex = nullptr; }
        if (!g_text.Init(scale)) { Log("GDI text bitmap failed"); return false; }
        D3D11_TEXTURE2D_DESC td{}; td.Width = g_text.w; td.Height = g_text.h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;   // channel order is handled in the shader
        td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DYNAMIC;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE; td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex)) || FAILED(dev->CreateShaderResourceView(tex, nullptr, &srv))) {
            Log("text texture creation failed"); return false;
        }
        Log("text texture %dx%d at scale %.2f", g_text.w, g_text.h, scale);
        shown[0] = 0;   // force the text to be re-rendered
        return true;
    }

    void SetText(const wchar_t* num, const wchar_t* unit, const wchar_t* other, const wchar_t* top) {
        wchar_t key[128]; swprintf_s(key, L"%s|%s|%s|%s", num, unit, other, top);
        if (!tex || wcscmp(key, shown) == 0) return;
        wcscpy_s(shown, key);
        g_text.Draw(num, unit, other, top);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(ctx->Map(tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            for (int y = 0; y < g_text.h; y++)
                memcpy((char*)m.pData + y * m.RowPitch, g_text.bits + y * g_text.w, g_text.w * 4);
            ctx->Unmap(tex, 0);
        }
    }

    bool EnsureAltText(float scale) {
        if (altTex && std::fabs(scale - g_altText.s) < 0.001f) return true;
        if (altSrv) { altSrv->Release(); altSrv = nullptr; }
        if (altTex) { altTex->Release(); altTex = nullptr; }
        if (!g_altText.Init(scale)) { Log("altimeter text bitmap failed"); altOk = false; return false; }
        D3D11_TEXTURE2D_DESC td{}; td.Width = g_altText.w; td.Height = g_altText.h; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DYNAMIC;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE; td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(dev->CreateTexture2D(&td, nullptr, &altTex)) || FAILED(dev->CreateShaderResourceView(altTex, nullptr, &altSrv))) {
            Log("altimeter texture creation failed"); altOk = false; return false;
        }
        altShown[0] = 0;
        return true;
    }
    void SetAltText() {
        wchar_t key[512]; int n = swprintf_s(key, L"%s|%s", g_alt.pill, g_alt.vz);
        for (int k = 0; k < g_alt.nLab && n > 0 && n < 480; k++) n += swprintf_s(key + n, 512 - n, L"|%.0f", g_alt.labVal[k]);
        if (!altTex || wcscmp(key, altShown) == 0) return;
        wcscpy_s(altShown, key);
        g_altText.Draw(g_alt);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(ctx->Map(altTex, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            for (int y = 0; y < g_altText.h; y++)
                memcpy((char*)m.pData + y * m.RowPitch, g_altText.bits + y * g_altText.w, g_altText.w * 4);
            ctx->Unmap(altTex, 0);
        }
    }

    // Second quad: the altitude line under the speed panel, down the left edge.
    void DrawAlt(float W, float H, float s, float posScale, float px, float py, float bh) {
        if (!g_cfg.altimeter || !altOk || g_alt.alpha < 0.01f || g_alt.hi - g_alt.lo < 1) return;
        if (!EnsureAltText(s)) return;
        SetAltText();
        float qx = std::round((g_cfg.x >= 0 ? px : 36 * posScale) + 3 * s - 22 * s);
        float qy = std::round(g_cfg.y >= 0 ? py + bh + 24 * s : 60 * posScale);
        float qw = std::ceil(200 * s), qh = std::floor(std::fmin(640 * s, H - qy - 60 * posScale));
        if (qh < 220 * s) return;
        float L = std::round(22 * s) + 0.5f;
        float y0 = std::round(26 * s), y1 = std::round(qh - 58 * s);
        double ppu = (y1 - y0) / (g_alt.hi - g_alt.lo);
        auto Y = [&](double v) { return (float)(y0 + (g_alt.hi - v) * ppu); };
        auto clampf = [](float v, float a, float b) { return v < a ? a : v > b ? b : v; };
        float yc = std::round(clampf(Y(g_alt.cur), y0, y1)), yh = clampf(Y(g_alt.sessHi), y0, y1);
        float sh = (float)g_altText.slotH;
        float pillX = std::round(L + 18 * s), pillW = std::round(128 * s);
        struct { float rect[4], dims[4], trk[4], scl[4], misc[4], org[4], ex[4], lab[16]; } c{};
        c.rect[0] = qx / W * 2 - 1; c.rect[1] = 1 - qy / H * 2; c.rect[2] = (qx + qw) / W * 2 - 1; c.rect[3] = 1 - (qy + qh) / H * 2;
        c.dims[0] = qw; c.dims[1] = qh; c.dims[2] = s; c.dims[3] = g_alt.alpha;
        c.trk[0] = y0; c.trk[1] = y1; c.trk[2] = yc; c.trk[3] = yh;
        c.scl[0] = (float)g_alt.hi; c.scl[1] = (float)ppu; c.scl[2] = (float)g_alt.minor; c.scl[3] = (float)g_alt.label;
        c.misc[0] = (float)g_alt.vzDir; c.misc[1] = L; c.misc[2] = std::round(L + 20 * s); c.misc[3] = sh;
        c.org[0] = std::round(yc - sh * 0.5f); c.org[1] = std::round(yc + 19 * s);
        c.org[2] = std::round(pillX + 12 * s); c.org[3] = std::round(pillX + (g_alt.vzDir ? 21 : 4) * s);
        c.ex[0] = pillX; c.ex[1] = pillW; c.ex[2] = (float)g_altText.w;
        for (int k = 0; k < 16; k++) {
            c.lab[k] = -1e5f;
            if (k < g_alt.nLab) { float ty = Y(g_alt.labVal[k]); if (ty >= y0 - 1 && ty <= y1 + 1) c.lab[k] = std::round(ty - sh * 0.5f); }
        }
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ctx->Map(altCb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
        memcpy(m.pData, &c, sizeof c); ctx->Unmap(altCb, 0);
        ctx->VSSetShader(altVs, nullptr, 0); ctx->PSSetShader(altPs, nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, &altCb); ctx->PSSetConstantBuffers(0, 1, &altCb);
        ctx->PSSetShaderResources(0, 1, &altSrv);
        ctx->Draw(4, 0);
    }

    void Draw(IDXGISwapChain* sc, const wchar_t* num, const wchar_t* unit, const wchar_t* other, const wchar_t* top) {
        ID3D11Texture2D* bb = nullptr;
        if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb))) return;
        D3D11_TEXTURE2D_DESC bd; bb->GetDesc(&bd);
        float uiScale = bd.Height / 1080.0f * g_cfg.size;
        if (!EnsureText(uiScale)) { bb->Release(); failed = true; return; }
        SetText(num, unit, other, top);
        ID3D11RenderTargetView* rtv = nullptr;
        D3D11_RENDER_TARGET_VIEW_DESC rvd{}; rvd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        // draw in the back buffer's own format; for typeless buffers pick the UNORM view
        rvd.Format = bd.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS ? DXGI_FORMAT_R8G8B8A8_UNORM :
                     bd.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS ? DXGI_FORMAT_B8G8R8A8_UNORM : bd.Format;
        HRESULT hr = dev->CreateRenderTargetView(bb, &rvd, &rtv);
        bb->Release();
        if (FAILED(hr)) { static bool once = false; if (!once) { Log("CreateRenderTargetView failed 0x%08X fmt=%d", hr, bd.Format); once = true; } return; }

        // ---- save state we touch
        ID3D11RenderTargetView* oRTV[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{}; ID3D11DepthStencilView* oDSV = nullptr;
        ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oRTV, &oDSV);
        ID3D11BlendState* oBlend = nullptr; float oBF[4]; UINT oMask;
        ctx->OMGetBlendState(&oBlend, oBF, &oMask);
        ID3D11DepthStencilState* oDSS = nullptr; UINT oRef; ctx->OMGetDepthStencilState(&oDSS, &oRef);
        ID3D11RasterizerState* oRS = nullptr; ctx->RSGetState(&oRS);
        UINT nVP = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE; D3D11_VIEWPORT oVP[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
        ctx->RSGetViewports(&nVP, oVP);
        ID3D11VertexShader* oVS = nullptr; ID3D11PixelShader* oPS = nullptr;
        ID3D11ClassInstance* ci[256]; UINT nci = 256;
        ctx->VSGetShader(&oVS, ci, &nci); for (UINT i = 0; i < nci; i++) if (ci[i]) ci[i]->Release();
        nci = 256; ctx->PSGetShader(&oPS, ci, &nci); for (UINT i = 0; i < nci; i++) if (ci[i]) ci[i]->Release();
        ID3D11GeometryShader* oGS = nullptr; ctx->GSGetShader(&oGS, nullptr, nullptr);
        ID3D11HullShader* oHS = nullptr; ctx->HSGetShader(&oHS, nullptr, nullptr);
        ID3D11DomainShader* oDS = nullptr; ctx->DSGetShader(&oDS, nullptr, nullptr);
        ID3D11Buffer* oVSCB = nullptr; ctx->VSGetConstantBuffers(0, 1, &oVSCB);
        ID3D11Buffer* oPSCB = nullptr; ctx->PSGetConstantBuffers(0, 1, &oPSCB);
        ID3D11ShaderResourceView* oSRV[2] = {}; ctx->PSGetShaderResources(0, 2, oSRV);
        ID3D11SamplerState* oSmp = nullptr; ctx->PSGetSamplers(0, 1, &oSmp);
        D3D11_PRIMITIVE_TOPOLOGY oTopo; ctx->IAGetPrimitiveTopology(&oTopo);
        ID3D11InputLayout* oIL = nullptr; ctx->IAGetInputLayout(&oIL);

        // ---- place the box
        float W = (float)bd.Width, H = (float)bd.Height;
        float posScale = H / 1080.0f;
        float bw = (float)g_text.w, bh = (float)g_text.h;   // texture is already at screen scale: 1 texel = 1 pixel
        float px = std::round(g_cfg.x >= 0 ? g_cfg.x * posScale : W + g_cfg.x * posScale - bw);
        float py = std::round(g_cfg.y >= 0 ? g_cfg.y * posScale : H + g_cfg.y * posScale - bh);
        struct { float rect[4]; float dims[4]; float params[4]; } c = {
            { px / W * 2 - 1, 1 - py / H * 2, (px + bw) / W * 2 - 1, 1 - (py + bh) / H * 2 },
            { bw, bh, uiScale, 0.f },
            { frac, heat, 1.f, g_cfg.sparkline ? 1.f : 0.f } };
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(ctx->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) { memcpy(m.pData, &c, sizeof c); ctx->Unmap(cb, 0); }

        D3D11_VIEWPORT vp{ 0, 0, W, H, 0, 1 };
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        ctx->OMSetBlendState(blend, nullptr, 0xFFFFFFFF);
        ctx->OMSetDepthStencilState(dss, 0);
        ctx->RSSetState(rs);
        ctx->RSSetViewports(1, &vp);
        ctx->IASetInputLayout(nullptr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        ctx->VSSetShader(vs, nullptr, 0); ctx->PSSetShader(ps, nullptr, 0);
        ctx->GSSetShader(nullptr, nullptr, 0); ctx->HSSetShader(nullptr, nullptr, 0); ctx->DSSetShader(nullptr, nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, &cb); ctx->PSSetConstantBuffers(0, 1, &cb);
        UploadHistory();
        ID3D11ShaderResourceView* srvs[2] = { srv, histSrv };
        ctx->PSSetShaderResources(0, 2, srvs); ctx->PSSetSamplers(0, 1, &smp);
        ctx->Draw(4, 0);
        DrawAlt(W, H, uiScale, posScale, px, py, bh);

        // ---- restore
        ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oRTV, oDSV);
        ctx->OMSetBlendState(oBlend, oBF, oMask);
        ctx->OMSetDepthStencilState(oDSS, oRef);
        ctx->RSSetState(oRS);
        ctx->RSSetViewports(nVP, oVP);
        ctx->VSSetShader(oVS, nullptr, 0); ctx->PSSetShader(oPS, nullptr, 0);
        ctx->GSSetShader(oGS, nullptr, 0); ctx->HSSetShader(oHS, nullptr, 0); ctx->DSSetShader(oDS, nullptr, 0);
        ctx->VSSetConstantBuffers(0, 1, &oVSCB); ctx->PSSetConstantBuffers(0, 1, &oPSCB);
        ctx->PSSetShaderResources(0, 2, oSRV); ctx->PSSetSamplers(0, 1, &oSmp);
        ctx->IASetPrimitiveTopology(oTopo); ctx->IASetInputLayout(oIL);
        for (auto* p : oRTV) if (p) p->Release();
        IUnknown* rel[] = { oDSV, oBlend, oDSS, oRS, oVS, oPS, oGS, oHS, oDS, oVSCB, oPSCB, oSRV[0], oSRV[1], oSmp, oIL };
        for (auto* p : rel) if (p) p->Release();
        rtv->Release();
    }
} g_r;

// ------------------------------------------------------------------ Present hook
typedef HRESULT(STDMETHODCALLTYPE* PresentFn)(IDXGISwapChain*, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* Present1Fn)(IDXGISwapChain*, UINT, UINT, const void*);
static PresentFn g_origPresent = nullptr;
static Present1Fn g_origPresent1 = nullptr;
static bool g_visible = true;
static double g_lastText = 0;
static volatile LONG g_inHook = 0;      // Present1 may call Present internally: draw once per frame

static void OverlayFrame(IDXGISwapChain* sc) {
    static bool keyWas = false;
    bool key = (GetAsyncKeyState(g_cfg.toggleKey) & 0x8000) != 0;
    if (key && !keyWas) g_visible = !g_visible;
    keyWas = key;

    if (!g_r.ready) {
        Log("first frame from swapchain %p - initialising renderer", sc);
        g_r.ready = g_r.Init(sc);
        if (!g_r.ready) { g_r.failed = true; Log("renderer init failed - overlay disabled, game unaffected"); return; }
    }
    g_speed.Tick();
    static LARGE_INTEGER f{}; if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER n; QueryPerformanceCounter(&n);
    double now = double(n.QuadPart) / double(f.QuadPart);

    const double mainK = g_cfg.mph ? 2.23694 : 3.6;     // m/s -> main unit
    const double otherK = g_cfg.mph ? 3.6 : 2.23694;    // m/s -> the other unit
    static double topMs = 0;
    if (g_speed.valid && g_speed.smoothed > topMs) topMs = g_speed.smoothed;

    // bar + colour follow the smoothed speed every frame; text refreshes 10x a second
    double mainNow = g_speed.valid ? g_speed.smoothed * mainK : 0;
    float target = (float)std::fmin(mainNow / g_cfg.barMax, 1.0);
    g_r.frac += (target - g_r.frac) * 0.25f;
    g_r.heat = (float)std::fmax(0.0, (g_r.frac - 0.8) / 0.2);

    // sparkline: one sample every sparkline_seconds / HIST, catching up if frames were slow
    static double nextSample = 0;
    const double step = g_cfg.sparkSeconds / Renderer::HIST;
    if (nextSample == 0 || now - nextSample > 2.0) nextSample = now;
    while (now >= nextSample) {
        g_r.PushHistory((float)std::fmin(mainNow / g_cfg.barMax, 1.0));
        nextSample += step;
    }

    // altimeter: session range (resets on teleport), animated view range, ticks, labels
    {
        static double aHi = 0, aLo = 0, last = 0; static int seenResets = -1; static bool have = false;
        double dt = last ? std::fmin(now - last, 0.25) : 0; last = now;
        const double altK = g_cfg.mph ? 3.28084 : 1.0;
        float targetA = g_speed.valid ? 1.f : 0.f;
        g_alt.alpha += (targetA - g_alt.alpha) * (float)(1.0 - std::exp(-dt / 0.25));
        if (g_speed.valid) {
            double a = (g_speed.alt + g_cfg.altOffset) * altK;
            bool snap = !have || seenResets != g_speed.resets;
            if (snap) { aHi = aLo = a; have = true; seenResets = g_speed.resets; }
            if (a > aHi) aHi = a; if (a < aLo) aLo = a;
            double lo = aLo, hi = aHi, minSpan = 1000 * altK;
            if (hi - lo < minSpan) { double extra = minSpan - (hi - lo); hi += extra * 0.3; lo -= extra * 0.7; }
            double pad = (hi - lo) * 0.05; lo -= pad; hi += pad;
            if (snap) { g_alt.lo = lo; g_alt.hi = hi; }
            else { double k = 1.0 - std::exp(-dt / 0.6); g_alt.lo += (lo - g_alt.lo) * k; g_alt.hi += (hi - g_alt.hi) * k; }
            g_alt.cur = a; g_alt.sessHi = aHi;
            double span = g_alt.hi - g_alt.lo;
            static const double steps[] = { 10, 20, 25, 50, 100, 200, 250, 500, 1000, 2000, 2500, 5000, 10000 };
            g_alt.minor = steps[12];
            for (double st : steps) if (st >= span / 14) { g_alt.minor = st; break; }
            g_alt.label = g_alt.minor * 2;
            g_alt.nLab = 0;
            for (double v = std::ceil(g_alt.lo / g_alt.label) * g_alt.label; v <= g_alt.hi && g_alt.nLab < 16; v += g_alt.label)
                g_alt.labVal[g_alt.nLab++] = v;
        }
    }

    static wchar_t num[16] = L"--", other[32] = L"", top[32] = L"";
    if (now - g_lastText > 0.1) {
        g_lastText = now;
        if (g_speed.valid) {
            swprintf_s(num, L"%d", (int)std::lround(mainNow));
            swprintf_s(other, L"%d %s", (int)std::lround(g_speed.smoothed * otherK), g_cfg.mph ? L"KM/H" : L"MPH");
        } else {
            wcscpy_s(num, L"--");
            swprintf_s(other, L"-- %s", g_cfg.mph ? L"KM/H" : L"MPH");
        }
        swprintf_s(top, L"TOP %d", (int)std::lround(topMs * mainK));
        if (g_speed.valid) {
            const double altK = g_cfg.mph ? 3.28084 : 1.0;
            wchar_t b[32]; FmtThousands(g_alt.cur, b, 32);
            swprintf_s(g_alt.pill, L"%s %s", b, g_cfg.mph ? L"ft" : L"m");
            double vzu = g_speed.vz * altK;
            g_alt.vzDir = vzu < -0.5 ? -1 : vzu > 0.5 ? 1 : 0;
            swprintf_s(g_alt.vz, L"%d %s", (int)std::lround(std::fabs(vzu)), g_cfg.mph ? L"FT/S" : L"M/S");
        }
    }
    if (g_visible) g_r.Draw(sc, num, g_cfg.mph ? L"MPH" : L"KM/H", other, top);
    static int frames = 0;
    if (++frames == 1 || frames == 600) Log("frame %d drawn ok", frames);
}

static int g_mode = 2;   // 0 = no hook, 1 = hook but never draw (diagnostic), 2 = full overlay

static void GuardedOverlay(IDXGISwapChain* sc, UINT flags) {
    if (g_mode < 2 || g_r.failed || (flags & DXGI_PRESENT_TEST)) return;
    if (InterlockedExchange(&g_inHook, 1)) return;
    __try { OverlayFrame(sc); }
    __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("exception 0x%08X inside overlay - overlay disabled, game continues", GetExceptionCode());
        g_r.failed = true;
    }
    InterlockedExchange(&g_inHook, 0);
}

static HRESULT STDMETHODCALLTYPE HookPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    static bool first = true; if (first) { first = false; Log("Present called (sc %p)", sc); }
    GuardedOverlay(sc, flags);
    return g_origPresent(sc, sync, flags);
}

static HRESULT STDMETHODCALLTYPE HookPresent1(IDXGISwapChain* sc, UINT sync, UINT flags, const void* params) {
    static bool first = true; if (first) { first = false; Log("Present1 called (sc %p)", sc); }
    GuardedOverlay(sc, flags);
    return g_origPresent1(sc, sync, flags, params);
}

static bool PatchPresent() {
    // A throwaway device + swapchain gives us dxgi's swapchain vtable (shared by every swapchain).
    WNDCLASSEXW wc{ sizeof(wc) }; wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"SteepSpeedoDummy";
    RegisterClassExW(&wc);
    HWND hw = CreateWindowExW(0, wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    DXGI_SWAP_CHAIN_DESC sd{}; sd.BufferCount = 1; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.OutputWindow = hw; sd.SampleDesc.Count = 1; sd.Windowed = TRUE;
    IDXGISwapChain* sc = nullptr; ID3D11Device* d = nullptr; ID3D11DeviceContext* c = nullptr;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                               D3D11_SDK_VERSION, &sd, &sc, &d, nullptr, &c);
    if (FAILED(hr)) {
        hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                           D3D11_SDK_VERSION, &sd, &sc, &d, nullptr, &c);
    }
    bool ok = false;
    if (SUCCEEDED(hr)) {
        void** vt = *(void***)sc;
        DWORD old;
        // slot 8 = IDXGISwapChain::Present, slot 22 = IDXGISwapChain1::Present1 (same vtable)
        IUnknown* sc1 = nullptr;
        static const GUID IID_SC1 = { 0x790a45f7, 0x0d42, 0x4876, { 0x98, 0x3a, 0x0a, 0x55, 0xcf, 0xe6, 0xf4, 0xaa } };
        bool hasSc1 = SUCCEEDED(sc->QueryInterface(IID_SC1, (void**)&sc1));
        if (sc1) sc1->Release();
        if (VirtualProtect(vt, 23 * sizeof(void*), PAGE_READWRITE, &old)) {
            g_origPresent = (PresentFn)vt[8];
            vt[8] = (void*)&HookPresent;
            if (hasSc1) { g_origPresent1 = (Present1Fn)vt[22]; vt[22] = (void*)&HookPresent1; }
            VirtualProtect(vt, 23 * sizeof(void*), old, &old);
            ok = true;
            Log("Present hooked (vtable %p, original %p)%s", vt, g_origPresent, hasSc1 ? " + Present1" : "");
        }
        sc->Release(); c->Release(); d->Release();
    } else {
        Log("dummy device failed 0x%08X", hr);
    }
    DestroyWindow(hw);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return ok;
}

static DWORD WINAPI InitThread(LPVOID) {
    LoadConfig();
    wchar_t ini[MAX_PATH]; swprintf_s(ini, L"%s\\steep_speed.ini", g_dir);
    g_mode = GetPrivateProfileIntW(L"debug", L"mode", 2, ini);
    int delay = GetPrivateProfileIntW(L"debug", L"hook_delay_s", 15, ini);
    Log("mode=%d hook_delay_s=%d", g_mode, delay);
    if (g_mode == 0) { Log("mode 0: input forwarding only, no hook"); return 0; }
    // Stay out of the game's start-up: wait for D3D, then a while longer.
    for (int i = 0; i < 1200 && !GetModuleHandleW(L"d3d11.dll"); i++) Sleep(50);
    Log("d3d11 loaded, waiting %d s before hooking", delay);
    Sleep(delay * 1000);
    if (!PatchPresent()) Log("could not hook Present - overlay disabled, game unaffected");
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(h);
        GetModuleFileNameW(h, g_dir, MAX_PATH);
        if (wchar_t* s = wcsrchr(g_dir, L'\\')) *s = 0;
        wchar_t lp[MAX_PATH]; swprintf_s(lp, L"%s\\steep_speed.log", g_dir);
        // Steep starts a short-lived launcher process first, then the real game; share the log and append.
        g_log = _wfsopen(lp, L"a", _SH_DENYNO);
        Log("steep speedometer loaded into pid %lu", GetCurrentProcessId());
        CloseHandle(CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr));
    }
    return TRUE;
}
