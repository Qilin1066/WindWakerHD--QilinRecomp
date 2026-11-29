param([string]$Launcher, [int]$LauncherProcessId)
Wait-Process -Id $LauncherProcessId -ErrorAction SilentlyContinue
$dir = Split-Path -Parent $Launcher
& (Join-Path $PSScriptRoot "build-windwakerhd.ps1") -Launcher -LauncherBuild (Split-Path -Parent $dir) *> (Join-Path $dir "launcher-update.log")
if ($LASTEXITCODE -ne 0 -and (Test-Path -LiteralPath $Launcher)) {
    Start-Process -FilePath $Launcher -WorkingDirectory $dir -WindowStyle Hidden
}
