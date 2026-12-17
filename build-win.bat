@echo off
setlocal enabledelayedexpansion

REM Native Windows build script for esp8266emu (MSYS2 UCRT64).
REM Builds build\esp8266emu.exe (headless) and, if SDL2 is installed, build\esp8266emu-gui.exe.
REM
REM Prerequisites (in MSYS2 UCRT64 shell):
REM   pacman -S --needed mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-pkgconf mingw-w64-ucrt-x86_64-SDL2

set "MSYS_BIN=C:\msys64\ucrt64\bin"
if exist "%MSYS_BIN%\gcc.exe" (
    set "PATH=%MSYS_BIN%;%PATH%"
)

where gcc >nul 2>nul
if errorlevel 1 (
    echo [ERROR] gcc not found in PATH or %MSYS_BIN%.
    echo Install MSYS2 UCRT64 and run:
    echo   pacman -S --needed mingw-w64-ucrt-x86_64-gcc mingw-w64-ucrt-x86_64-pkgconf mingw-w64-ucrt-x86_64-SDL2
    exit /b 1
)

if not exist build mkdir build

set "CORE_SRC=src/cpu.c src/soc.c src/rom.c src/crypto.c src/main.c src/chip_profile.c src/net.c src/net_profile.c src/host_net.c src/host_dns.c"
set "CFLAGS=-O3 -std=gnu11 -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare"

echo [1/2] Building build\esp8266emu.exe ...
gcc %CFLAGS% -o build/esp8266emu.exe %CORE_SRC% -lm
if errorlevel 1 (
    echo [ERROR] Headless build failed.
    exit /b 1
)
echo [OK] build\esp8266emu.exe

set "SDL_CFLAGS="
set "SDL_LIBS="
where pkg-config >nul 2>nul
if not errorlevel 1 (
    for /f "delims=" %%i in ('pkg-config --cflags sdl2 2^>nul') do set "SDL_CFLAGS=%%i"
    for /f "delims=" %%i in ('pkg-config --libs sdl2 2^>nul') do set "SDL_LIBS=%%i"
)

if defined SDL_LIBS (
    echo [2/2] Building build\esp8266emu-gui.exe with SDL2 ...
    gcc %CFLAGS% -DHAVE_SDL2 !SDL_CFLAGS! -o build/esp8266emu-gui.exe %CORE_SRC% src/gui_sdl.c -lm !SDL_LIBS! -mconsole -lcomdlg32
    if errorlevel 1 (
        echo [ERROR] SDL2 GUI build failed.
        exit /b 1
    )
    echo [OK] build\esp8266emu-gui.exe
) else (
    echo [2/2] SDL2 not detected via pkg-config; skipping build\esp8266emu-gui.exe.
    echo       To enable the interactive display window:
    echo         pacman -S --needed mingw-w64-ucrt-x86_64-pkgconf mingw-w64-ucrt-x86_64-SDL2
)

echo.
echo Done! Example interactive launch:
echo   build\esp8266emu-gui.exe --flash firmware.bin --flash-size 4194304 --ssd1306-sda 4 --ssd1306-scl 5 --gui --speed 1 --quiet
exit /b 0
