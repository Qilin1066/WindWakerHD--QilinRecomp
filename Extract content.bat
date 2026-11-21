@echo off
rem Extract content: double-click. Does what "Analyse game.bat" does, and also
rem writes out the game's content folder (about 1.8 GB) and a list of its
rem files, into analysis-out\ in this folder, which is never committed.
setlocal
cd /d "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -File "tools\analyse-game.ps1" -Content %*
if errorlevel 1 (
    echo.
    echo It stopped. The message above says where; copy it for Claude.
)
pause
