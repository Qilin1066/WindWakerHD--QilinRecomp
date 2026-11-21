# Builds the qilin tool and runs the first analysis on your copy of the game.
#
#   powershell -ExecutionPolicy Bypass -File tools\analyse-game.ps1 [-Game <path>] [-ChooseGame] [-Pull] [-Content]
#
# On Windows, "Analyse game.bat" in the project's folder runs it for you:
# double-click it. It needs Visual Studio 2022 17.10 or newer (with "Desktop
# development with C++") and finds its CMake and Git itself, from any window.
# -Game is your copy: a .wua, a dump's folder (the one holding code and
# content) or the .rpx. With no -Game it uses the one it used last
# (build\game-path.txt), else asks with a file picker. Everything it writes
# goes to analysis-out\ (never committed): the executable's summary, the
# libraries and functions it imports, its symbols, its instruction profile,
# and the game's code and meta folders if your copy is a .wua (with -Content,
# its content folder too, and content-list.txt: "Extract content.bat").
#
# Keep this file ASCII-only and Windows PowerShell 5.1-compatible.
param(
    [string]$Game = "",
    [switch]$ChooseGame,
    [switch]$Pull,
    [switch]$Content
)
$ErrorActionPreference = "Stop"
trap {   # any failure: say what in one red line, and end with an error code
    Write-Host ""
    Write-Host "Stopped: $_" -ForegroundColor Red
    exit 1
}
$root = Split-Path -Parent $PSScriptRoot
$build = Join-Path $root "build"
$out = Join-Path $root "analysis-out"
$gameFile = Join-Path $build "game-path.txt"
$onWindows = ($PSVersionTable.PSEdition -eq "Desktop") -or $IsWindows   # Windows PowerShell 5.1 has no $IsWindows

function Invoke-Step([string]$what, [string]$exe, [string[]]$arguments) {
    Write-Host "== $what" -ForegroundColor Cyan
    & $exe @arguments
    if ($LASTEXITCODE -ne 0) { throw "$what failed (exit code $LASTEXITCODE)" }
}

# qilin's output to a file. Its messages (stderr) stay on the screen.
function Save-Output([string]$what, [string]$exe, [string[]]$arguments, [string]$file) {
    Write-Host "== $what" -ForegroundColor Cyan
    $lines = & $exe @arguments
    if ($LASTEXITCODE -ne 0) { throw "$what failed (exit code $LASTEXITCODE)" }
    Set-Content -Path $file -Value $lines -Encoding UTF8
}

# CMake and Git: on the PATH, else the ones Visual Studio installs, else the usual places.
function Add-Tool([string]$name, [string[]]$folders) {
    if (Get-Command $name -ErrorAction SilentlyContinue) { return $true }
    foreach ($f in $folders) {
        if ($f -and (Test-Path (Join-Path $f "$name.exe"))) {
            $env:PATH = "$f;$env:PATH"
            return $true
        }
    }
    return $false
}
if ($onWindows) {
    $vs = ""
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path $vswhere) { $vs = & $vswhere -latest -products * -property installationPath | Select-Object -First 1 }
    $ide = if ($vs) { Join-Path $vs "Common7\IDE\CommonExtensions\Microsoft" } else { "" }
    $haveCmake = Add-Tool "cmake" @($(if ($ide) { Join-Path $ide "CMake\CMake\bin" }), (Join-Path $env:ProgramFiles "CMake\bin"))
    $haveGit = Add-Tool "git" @((Join-Path $env:ProgramFiles "Git\cmd"), $(if ($ide) { Join-Path $ide "TeamFoundation\Team Explorer\Git\cmd" }))
    if (-not $vs) { throw "Visual Studio 2022 wasn't found. Install it (the free Community edition) with 'Desktop development with C++'." }
    if (-not $haveCmake) { throw "CMake wasn't found. In the Visual Studio Installer, add 'C++ CMake tools for Windows'." }
    if (-not $haveGit) { throw "Git wasn't found. Install Git for Windows (git-scm.com), or add 'Git for Windows' in the Visual Studio Installer." }
} elseif (-not (Get-Command cmake -ErrorAction SilentlyContinue)) {
    throw "CMake isn't installed."
}

if ($Pull) {
    Write-Host "== Getting the latest code" -ForegroundColor Cyan
    & git -C $root pull --ff-only
    if ($LASTEXITCODE -ne 0) { throw "git pull failed (exit code $LASTEXITCODE). If you changed files in the project folder, that's why." }
}

# Your copy of the game: the one used last, else ask.
if (-not $Game -and -not $ChooseGame -and (Test-Path $gameFile)) { $Game = (Get-Content $gameFile -Raw).Trim() }
if (-not $Game -or -not (Test-Path $Game)) {
    if ($Game) { Write-Host "$Game isn't there any more: choose your copy again." -ForegroundColor Yellow }
    if (-not $onWindows) { throw "give your copy of the game with -Game <path>" }
    Add-Type -AssemblyName System.Windows.Forms
    $dialog = New-Object System.Windows.Forms.OpenFileDialog
    $dialog.Title = "Choose your copy of The Wind Waker HD (a .wua, or the .rpx in a dump's code folder)"
    $dialog.Filter = "Wii U game (*.wua;*.rpx)|*.wua;*.rpx|All files (*.*)|*.*"
    if ($dialog.ShowDialog() -ne [System.Windows.Forms.DialogResult]::OK) { throw "no game chosen" }
    $Game = $dialog.FileName
}

# A build folder made before the project folder moved can't be reused: CMake
# refuses it. Its build is thrown away (it's remade); the game's path is kept.
$cache = Join-Path $build "CMakeCache.txt"
if (Test-Path $cache) {
    $made = Select-String -Path $cache -Pattern '^CMAKE_HOME_DIRECTORY:INTERNAL=(.*)$' | Select-Object -First 1
    $here = ($root -replace '\\', '/').TrimEnd('/')
    if ($made -and ($made.Matches[0].Groups[1].Value.TrimEnd('/') -ne $here)) {
        Write-Host "The project folder has moved since the last build; building afresh." -ForegroundColor Yellow
        Get-ChildItem -Path $build -Force | Where-Object { $_.Name -ne "game-path.txt" } | Remove-Item -Recurse -Force
    }
}

$configure = @("-S", $root, "-B", $build)
if ($onWindows -and -not (Test-Path (Join-Path $build "CMakeCache.txt"))) { $configure += @("-G", "Visual Studio 17 2022", "-A", "x64") }
if (-not $onWindows) { $configure += "-DCMAKE_BUILD_TYPE=Release" }
Invoke-Step "Configuring" "cmake" $configure
Set-Content -Path $gameFile -Value $Game -Encoding UTF8
Invoke-Step "Building the qilin tool" "cmake" @("--build", $build, "--config", "Release", "--target", "qilin", "--parallel")
$exe = if ($onWindows) { ".exe" } else { "" }
$qilin = @((Join-Path $build "Release/qilin$exe"), (Join-Path $build "qilin$exe")) | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $qilin) { throw "built, but qilin$exe isn't where it should be" }

New-Item -ItemType Directory -Force -Path $out | Out-Null
if ($Game -match '\.wua$') {
    Save-Output "What the archive holds" $qilin @("wua", $Game) (Join-Path $out "wua.txt")
    # The code and meta folders of every title in the archive (a few megabytes;
    # the game's content stays in the archive).
    $titles = Get-Content (Join-Path $out "wua.txt") | ForEach-Object { if ($_ -match '\s(\S+)/(code|meta)$') { $Matches[1] + "/" + $Matches[2] } }
    foreach ($t in $titles) {
        Invoke-Step "Extracting $t" $qilin @("extract", $Game, "-o", (Join-Path $out "extracted"), "--only", $t)
    }
    # -Content: the game's content folder too (about 1.8 GB), and a list of
    # its files with their sizes, so a session can ask for the ones it needs.
    if ($Content) {
        $contents = Get-Content (Join-Path $out "wua.txt") | ForEach-Object { if ($_ -match '\s(\S+)/content$') { $Matches[1] + "/content" } }
        foreach ($t in $contents) {
            Invoke-Step "Extracting $t (about 1.8 GB: a few minutes)" $qilin @("extract", $Game, "-o", (Join-Path $out "extracted"), "--only", $t)
        }
        $root = Join-Path $out "extracted"
        Write-Host "== Listing the content" -ForegroundColor Cyan
        Get-ChildItem -Path $root -Recurse -File | Where-Object { $_.FullName -match '[\\/]content[\\/]' } |
            ForEach-Object { "{0,12} {1}" -f $_.Length, $_.FullName.Substring($root.Length + 1).Replace('\', '/') } |
            Set-Content -Path (Join-Path $out "content-list.txt") -Encoding UTF8
    }
}
Invoke-Step "The executable" $qilin @("info", $Game, "--json", (Join-Path $out "info.json"))
Save-Output "Its imports" $qilin @("imports", $Game) (Join-Path $out "imports.txt")
Invoke-Step "Its symbols" $qilin @("symbols", $Game, "-o", (Join-Path $out "symbols.txt"))
Save-Output "Its instruction profile" $qilin @("profile", $Game) (Join-Path $out "profile.txt")
Save-Output "Its functions and control flow (this one can take a few minutes)" $qilin @("cfg", $Game) (Join-Path $out "cfg.txt")

Write-Host ""
Write-Host "Done. The results are in $out" -ForegroundColor Green
Write-Host "They are derived from the game: keep them on this PC (the folder is never committed)."
