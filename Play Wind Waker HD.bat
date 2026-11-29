@echo off
rem Double-click to open the shared launcher. The first run builds the launcher.
setlocal
cd /d "%~dp0"
if not "%~1"=="" (
    powershell -NoProfile -ExecutionPolicy Bypass -File "tools\build-windwakerhd.ps1" -Play %*
    exit /b
)
for %%B in (build-clang build-game) do (
    if exist "%%B\launcher\Play The Wind Waker HD.exe" (
        start "" "%%B\launcher\Play The Wind Waker HD.exe"
        exit /b
    )
)
powershell -NoProfile -ExecutionPolicy Bypass -File "tools\build-windwakerhd.ps1" -Launcher
if errorlevel 1 (
    echo.
    echo The build stopped. The message above says where; copy it for Claude.
    pause
)
