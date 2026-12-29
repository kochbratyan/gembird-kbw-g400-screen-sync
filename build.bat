@echo off
setlocal
set "PATH=C:\tools\winlibs\mingw64\bin;%PATH%"
cd /d "%~dp0"

if not exist build mkdir build
set "TEMP=%CD%\build"
set "TMP=%TEMP%"
windres -I . -i src/app.rc -O coff -o build/app.res.o
if errorlevel 1 exit /b 1
g++ -std=c++20 -O2 -Wall -Wextra -DUNICODE -D_UNICODE -DNOMINMAX -D_WIN32_WINNT=0x0A00 ^
    -municode -mwindows -static -static-libgcc -static-libstdc++ ^
    -o ambient_sync.exe src/main.cpp src/settings.cpp src/pipeline.cpp src/capture.cpp ^
    src/gpu_reduce.cpp src/color.cpp src/hid.cpp src/ui.cpp build/app.res.o ^
    -ld3d11 -ldxgi -ld3dcompiler -lhid -lsetupapi -lole32 -luuid -luser32 -lgdi32 -lshell32 -Wl,-Bstatic -lwinpthread
if errorlevel 1 exit /b 1
echo Built ambient_sync.exe
