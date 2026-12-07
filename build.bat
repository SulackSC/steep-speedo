@echo off
rem Build dinput8.dll. Run from an "x64 Native Tools Command Prompt for VS 2022".
cd /d "%~dp0"
cl /nologo /O2 /MT /EHsc /W3 /LD src\speedo.cpp /Fo:speedo.obj /link /DEF:src\dinput8.def /OUT:dinput8.dll
