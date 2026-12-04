@echo off
rem Test The Wind Waker HD: double-click. Gets the latest code, builds it,
rem plays it, and keeps the logs (the "logs" folder beside the project's
rem folder opens at the end: send the newest files there with a bug report).
setlocal
cd /d "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -File "tools\test-windwakerhd.ps1"
pause
