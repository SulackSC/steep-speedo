# Steep Speedo

An in-game speedometer, speed graph and altitude line for **Steep** on PC. It works with both the Steam and Ubisoft Connect versions.

![Steep Speedo overlay](docs/preview.png)

## Features

- **Speed panel** in the top-left corner shows speed in KM/H with MPH beside it (or the other way round), a colour bar that heats up as you go faster, and your top speed for the session.
- **Speed graph:** the last 30 seconds of speed, drawn under the bar.
- **Altitude line** down the left edge of the screen:
  - The range scales itself to your session's highest and lowest points, and resets when you fast travel.
  - A lit trail shows how far you've dropped from your session high.
  - A marker shows your current altitude, plus your climb or descent rate.
  - Heights are in metres, or in feet when you use mph.
- **F8** shows or hides everything.

## Install

1. Download `SteepSpeedo.zip` from [Releases](../../releases).
2. Copy `dinput8.dll` into the folder that contains `Steep.exe`:
   - **Steam:** right-click Steep > Manage > Browse local files.
   - **Ubisoft Connect:** Steep > Properties > Open folder.
3. Start the game. The overlay appears about 15 seconds after the game window opens.

**Uninstall:** delete `dinput8.dll`, `steep_speed.ini` and `steep_speed.log` from the game folder.

## Settings

The first launch creates `steep_speed.ini` next to the DLL. Edit it with Notepad.

| Key | Default | What it does |
|---|---|---|
| `units` | `kmh` | `kmh` or `mph` (mph also switches the altitude line to feet) |
| `x`, `y` | `36` | Panel position in pixels at 1080p. Negative values count from the right or bottom. |
| `size` | `1.0` | Scales the panel |
| `bar_max` | `160` | Speed that fills the bar |
| `sparkline` | `1` | Speed graph on (1) or off (0) |
| `sparkline_seconds` | `30` | How many seconds of history the graph shows |
| `smoothing` | `0.15` | Seconds of speed averaging |
| `altimeter` | `1` | Altitude line on (1) or off (0) |
| `alt_offset` | `0` | Metres added to the altitude reading |
| `toggle_key` | `0x77` | Key that shows or hides the overlay ([virtual-key code](https://learn.microsoft.com/windows/win32/inputdev/virtual-key-codes); F8 by default) |

## How it works

- **Loading:** `dinput8.dll` is a proxy. The game loads it from its own folder, and every DirectInput call is forwarded untouched to the real `System32\dinput8.dll`.
- **Drawing:** a background thread hooks `IDXGISwapChain::Present` (and `Present1`). Each frame, the mod draws the panel with a small D3D11 pixel shader. Text is rendered by GDI into a texture.
- **Reading position:** the rider's position is read through a pointer chain listed in the `[chains]` section of the ini. Reads are read-only and exception-guarded.
- **Calculating:** speed is the change in position over time. Altitude is the height coordinate.
- **Failing safely:** if anything fails, the overlay turns itself off and the game keeps running. Details go to `steep_speed.log`.

The mod does **not** write to game memory or change gameplay.

## Building

You need Visual Studio 2022 or the Build Tools (C++ workload). From a *x64 Native Tools Command Prompt*:

```bat
build.bat
```

The build produces `dinput8.dll` in the repo folder.

## If a game update breaks it

The speed shows `--` and the game runs normally. The pointer chains in `[chains]` then need updating for the new build.

## Disclaimer

This is an unofficial fan mod, not affiliated with or endorsed by Ubisoft. Use it at your own risk, especially online. Antivirus software may flag an unsigned proxy DLL. If you don't trust the release binary, build it yourself from source.

## License

MIT, see [LICENSE](LICENSE).
