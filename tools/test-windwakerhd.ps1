# Test The Wind Waker HD: gets the latest code, builds what changed, plays the
# game, and keeps the logs: build_<time>.txt, console_<time>.txt
# and game_<time>.log in the "logs" folder beside the project's folder, which
# opens when the game ends. "Test Wind Waker HD.bat" runs it: double-click.
#
# Keep this file ASCII-only and Windows PowerShell 5.1-compatible.
$ErrorActionPreference = "Continue"
$root = Split-Path -Parent $PSScriptRoot
$logs = Join-Path (Split-Path -Parent $root) "logs"
New-Item -ItemType Directory -Force $logs | Out-Null
$stamp = Get-Date -Format "yyyy-MM-dd_HH-mm"
$build = Join-Path $logs "build_$stamp.txt"
$console = Join-Path $logs "console_$stamp.txt"
$gameLog = Join-Path $logs "game_$stamp.log"

Write-Host "Logs go to $logs" -ForegroundColor Cyan
& powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot "build-windwakerhd.ps1") -Pull 2>&1 | ForEach-Object { "$_" } | Tee-Object -FilePath $build
if ($LASTEXITCODE -ne 0) {
    Write-Host ""
    Write-Host "The build stopped. Send this file with a bug report: $build" -ForegroundColor Red
    explorer $logs
    exit 1
}

# The newest build: Clang's (build-clang) or Visual Studio's (build-game).
$exe = @((Join-Path $root "build-clang\windwakerhd.exe"), (Join-Path $root "build-game\Release\windwakerhd.exe")) |
    Where-Object { Test-Path $_ } | Sort-Object { (Get-Item $_).LastWriteTime } -Descending | Select-Object -First 1
$buildDir = if ($exe -like "*build-clang*") { Join-Path $root "build-clang" } else { Join-Path $root "build-game" }
$game = (Get-Content (Join-Path $buildDir "game-path.txt") -Raw).Trim()
Write-Host "Starting The Wind Waker HD (close its window when you're done)..." -ForegroundColor Cyan
$env:QILIN_PROFILE = "1"  # where the game's time goes, in the log every ten seconds
& $exe $game 2>&1 | ForEach-Object { "$_" } | Tee-Object -FilePath $console

$log = Join-Path $env:LOCALAPPDATA "qilin\windwakerhd\windwakerhd.log"
if (Test-Path $log) { Copy-Item $log $gameLog }
# Shaders the graphics driver couldn't compile (the renderer saves them).
$failed = Get-ChildItem (Join-Path $env:LOCALAPPDATA "qilin\windwakerhd") -Filter "failed_*.spv" -ErrorAction SilentlyContinue
if ($failed) {
    $zip = Join-Path $logs "shaders_$stamp.zip"
    Compress-Archive -Path $failed.FullName -DestinationPath $zip -Force
    Write-Host "The driver refused $($failed.Count / 2) shader pair(s): send $zip with a bug report too" -ForegroundColor Yellow
}
# The executable's map, for the profile's host addresses.
$map = Join-Path $root "build-game\Release\windwakerhd.map"  # (Visual Studio's build only)
if (Test-Path $map) { Copy-Item $map (Join-Path $logs "windwakerhd_$stamp.map") }
# Frames saved with F9 (each draw, its shaders and pictures): moved here.
$frames = Join-Path $env:LOCALAPPDATA "qilin\windwakerhd\frames"
if (Test-Path $frames) {
    $kept = Join-Path $logs "frames_$stamp"
    # Copied then removed: Move-Item can't take a folder to another drive.
    Copy-Item $frames $kept -Recurse -Force
    if ($?) { Remove-Item $frames -Recurse -Force }
    Write-Host "Frames saved with F9 are in $kept" -ForegroundColor Yellow
}
Write-Host ""
Write-Host "Done. Logs: $gameLog and $console" -ForegroundColor Green
explorer $logs
