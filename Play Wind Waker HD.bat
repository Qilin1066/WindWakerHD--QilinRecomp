@echo off
rem Play The Wind Waker HD: double-click. Starts the game; the first time (or
rem if it isn't built yet) it builds it first, which takes a while.
rem (The game doesn't run yet: it stops at the first part of the Wii U's
rem system that isn't written, and says which. docs/runtime.md has the state.)
setlocal
cd /d "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -File "tools\build-windwakerhd.ps1" -Play %*
if errorlevel 1 (
    echo.
    echo The build stopped. The message above says where; copy it for Claude.
    pause
)
