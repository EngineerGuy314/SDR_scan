@echo off
rem Builds app\SDR_scan.exe with gcc from w64devkit (must be on PATH).
setlocal
cd /d "%~dp0"

where gcc >nul 2>nul
if errorlevel 1 (
    echo ERROR: gcc not found. Make sure w64devkit\bin is on your PATH.
    exit /b 1
)

if not exist app mkdir app

gcc -O2 -Wall -Wextra -static -o app\SDR_scan.exe src\main.c src\cat.c src\audio.c src\radio.c src\scan.c src\record.c -lws2_32 -lshell32 -lwinmm
if errorlevel 1 (
    echo.
    echo BUILD FAILED
    exit /b 1
)

echo.
echo Build OK: app\SDR_scan.exe
endlocal
