# Builds windwakerhd in one go from the source, as the other Qilin recomps'
# build scripts do: configures (the first time), lifts your copy's
# executable and builds the game. Run it again after a `git pull`: only what
# changed is rebuilt.
#
#   powershell -ExecutionPolicy Bypass -File tools\build-windwakerhd.ps1 [-Game <path>] [-Run] [-Pull] [-ChooseGame]
#
# On Windows, "Play Wind Waker HD.bat" and "Update Wind Waker HD.bat" in the
# project's folder run it for you: double-click them. It needs Visual Studio
# 2022 17.10 or newer (with "Desktop development with C++") and finds its
# CMake, Ninja and Git itself, from any window. On Windows it compiles with
# Clang, from zig (Python's "ziglang" package, installed for you with pip if
# Python is there and it isn't): the game's code runs about a third faster
# than with Visual Studio's compiler. Without Python, or with -Msvc, it uses
# Visual Studio's compiler (in build-game; Clang's build is in build-clang).
# -Game is your copy: a .wua, a dump's
# folder (the one holding code and content) or the .rpx. With no -Game it uses
# the one it used last (build-game\game-path.txt), else asks with a file
# picker. -Run starts the game after; -Pull fetches the latest code first;
# -Play starts it straight away if it's already built.
#
# Keep this file ASCII-only and Windows PowerShell 5.1-compatible.
param(
    [string]$Game = "",
    [switch]$Run,
    [switch]$Pull,
    [switch]$ChooseGame,
    [switch]$Play,     # start the game if it's built (Play Wind Waker HD.bat); else build it, then start it
    [switch]$Msvc,     # Visual Studio's compiler, not Clang
    [switch]$Launcher, # build and open the controller-compatible menu
    [string]$LauncherBuild = "", # the running launcher build, used on update
    [switch]$Clean     # clean and rebuild the game when the launcher requests it
)
$ErrorActionPreference = "Stop"
trap {   # any failure: say what in one red line, and end with an error code
    Write-Host ""
    Write-Host "Stopped: $_" -ForegroundColor Red
    exit 1
}
$root = Split-Path -Parent $PSScriptRoot
$onWindows = ($PSVersionTable.PSEdition -eq "Desktop") -or $IsWindows   # Windows PowerShell 5.1 has no $IsWindows

# Clang from zig on Windows (a Python package), unless asked for Visual
# Studio's compiler or there's no Python to get it with.
$zig = ""
if ($onWindows -and -not $Msvc) {
    $python = ""
    foreach ($candidate in @("python", "py")) {
        if (Get-Command $candidate -ErrorAction SilentlyContinue) { $python = $candidate; break }
    }
    if ($python) {
        $zig = (& $python -c "import ziglang, os; print(os.path.join(os.path.dirname(ziglang.__file__), 'zig.exe'))" 2>$null)
        if (-not $zig -or -not (Test-Path $zig)) {
            Write-Host "== Getting Clang (zig, from Python's package index)" -ForegroundColor Cyan
            & $python -m pip install --user --quiet ziglang
            $zig = (& $python -c "import ziglang, os; print(os.path.join(os.path.dirname(ziglang.__file__), 'zig.exe'))" 2>$null)
        }
        if (-not $zig -or -not (Test-Path $zig)) { $zig = "" }
    }
    if (-not $zig) { Write-Host "Clang (zig) isn't available (it needs Python): using Visual Studio's compiler, which makes a slower game." -ForegroundColor Yellow }
}
$build = if ($zig) { Join-Path $root "build-clang" } else { Join-Path $root "build-game" }
$gameFile = Join-Path $build "game-path.txt"
# The copy of the game used last, by either build.
if (-not (Test-Path $gameFile)) {
    foreach ($other in @("build-game", "build-clang")) {
        $was = Join-Path (Join-Path $root $other) "game-path.txt"
        if (Test-Path $was) {
            New-Item -ItemType Directory -Force $build | Out-Null
            Copy-Item $was $gameFile
            break
        }
    }
}

if ($Play) {
    $built = @((Join-Path $build "windwakerhd.exe"), (Join-Path $build "Release\windwakerhd.exe")) | Where-Object { Test-Path $_ } | Select-Object -First 1
    if ($built -and (Test-Path $gameFile)) {
        $last = (Get-Content $gameFile -Raw).Trim()
        Start-Process -FilePath $built -ArgumentList "`"$last`"" -WorkingDirectory (Split-Path -Parent $built)
        exit 0
    }
    Write-Host "The Wind Waker HD isn't built yet: building it now. The first build takes a while."
    $Run = $true
}

function Invoke-Step([string]$what, [string]$exe, [string[]]$arguments) {
    Write-Host "== $what" -ForegroundColor Cyan
    & $exe @arguments
    if ($LASTEXITCODE -ne 0) { throw "$what failed (exit code $LASTEXITCODE)" }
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
    $ninja = if ($ide) { Join-Path $ide "CMake\Ninja\ninja.exe" } else { "" }
    if ($zig -and -not (Test-Path $ninja)) {
        Write-Host "Ninja (part of Visual Studio's CMake tools) wasn't found: using Visual Studio's compiler." -ForegroundColor Yellow
        $zig = ""
        $build = Join-Path $root "build-game"
        $gameFile = Join-Path $build "game-path.txt"
    }
} elseif (-not (Get-Command cmake -ErrorAction SilentlyContinue)) {
    throw "CMake isn't installed."
}

if ($Launcher) {
    if (-not $onWindows) { throw "The source launcher is built on Windows." }
    if (-not $LauncherBuild) {
        $LauncherBuild = if (Test-Path (Join-Path $build "CMakeCache.txt")) { $build } else { Join-Path $root "build-game" }
    }
    $launcherConfigure = @("-S", $root, "-B", $LauncherBuild, "-DSDL_RENDER=ON", "-DQILIN_HOST=ON")
    if (-not (Test-Path (Join-Path $LauncherBuild "CMakeCache.txt"))) {
        $launcherConfigure += @("-G", "Visual Studio 17 2022", "-A", "x64")
    }
    Invoke-Step "Configuring the launcher" "cmake" $launcherConfigure
    Invoke-Step "Building the launcher" "cmake" @("--build", $LauncherBuild, "--config", "Release", "--target", "qilin_launcher", "--parallel")
    $launcherExe = Join-Path $LauncherBuild "launcher/Play The Wind Waker HD.exe"
    Start-Process -FilePath $launcherExe -WorkingDirectory (Split-Path -Parent $launcherExe) -WindowStyle Hidden
    exit 0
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

$configure = @("-S", $root, "-B", $build, "-DQILIN_GAME=$Game")
# How many of the game's files to compile at once: one per core, but no more
# than the memory free now holds (about 3 GB each with Visual Studio's
# compiler, and 2 GB kept back), so other programs running at the same time
# (another build, say) don't run the PC out of memory.
if ($onWindows) {
    $cores = [Environment]::ProcessorCount
    $os = Get-CimInstance Win32_OperatingSystem
    $memoryGB = [int][math]::Floor($os.TotalVisibleMemorySize / 1MB)
    $freeGB = [int][math]::Floor($os.FreePhysicalMemory / 1MB)
    $byMemory = [int][math]::Floor(($freeGB - 2) / 3)  # (Clang needs less, but the same margin does no harm)
    $jobs = [int][math]::Max(1, [math]::Min([int]$cores, $byMemory))
    Write-Host "Compiling $jobs files at once ($cores cores; $freeGB of $memoryGB GB of memory free)"
    # Given to MSBuild at build time (CL_MPCount), not to CMake: a count in
    # the compiler's options would rebuild the whole game whenever it changed.
    if (-not $zig) { $configure += "-DQILIN_MSVC_JOBS=0" }
}
$started = Get-Date
if ($zig -and -not (Test-Path (Join-Path $build "CMakeCache.txt"))) {
    # zig's archiver and its index maker, as the single programs CMake wants.
    New-Item -ItemType Directory -Force $build | Out-Null
    $ar = Join-Path $build "zig-ar.cmd"
    $ranlib = Join-Path $build "zig-ranlib.cmd"
    Set-Content -Path $ar -Value "@`"$zig`" ar %*" -Encoding ASCII
    Set-Content -Path $ranlib -Value "@`"$zig`" ranlib %*" -Encoding ASCII
    $configure += @("-G", "Ninja", "-DCMAKE_MAKE_PROGRAM=$ninja", "-DCMAKE_BUILD_TYPE=Release",
        "-DCMAKE_C_COMPILER=$zig", "-DCMAKE_C_COMPILER_ARG1=cc", "-DCMAKE_CXX_COMPILER=$zig", "-DCMAKE_CXX_COMPILER_ARG1=c++",
        "-DCMAKE_AR=$ar", "-DCMAKE_RANLIB=$ranlib", "-DCMAKE_CXX_SCAN_FOR_MODULES=OFF")
} elseif ($onWindows -and -not (Test-Path (Join-Path $build "CMakeCache.txt"))) {
    $configure += @("-G", "Visual Studio 17 2022", "-A", "x64")
}
if (-not $onWindows) { $configure += "-DCMAKE_BUILD_TYPE=Release" }
Invoke-Step "Configuring" "cmake" $configure
Set-Content -Path $gameFile -Value $Game -Encoding UTF8
$buildArgs = @("--build", $build, "--config", "Release", "--target", "windwakerhd", "--parallel")
# Clean only the game's build graph. The launcher may be running from this build tree.
if ($zig) {
    if ($Clean) { Invoke-Step "Cleaning the game" $ninja @("-C", $build, "-t", "clean", "windwakerhd") }
    $buildArgs += "$jobs"
} elseif ($onWindows) {
    $buildArgs += @("--", "/p:CL_MPCount=$jobs")
    if ($Clean) { $buildArgs += "/t:Rebuild" }
} elseif ($Clean) {
    $buildArgs += "--clean-first"
}
Invoke-Step "Building The Wind Waker HD (the first time lifts and compiles the whole game: a long while)" "cmake" $buildArgs
$exe = if ($onWindows) { ".exe" } else { "" }
$built = @((Join-Path $build "Release/windwakerhd$exe"), (Join-Path $build "windwakerhd$exe")) | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $built) { throw "built, but windwakerhd$exe isn't where it should be" }

$took = (Get-Date) - $started
Write-Host ("Built: $built (in {0:N0} minutes)" -f $took.TotalMinutes) -ForegroundColor Green
if ($Run) {
    Write-Host "Starting The Wind Waker HD..."
    Start-Process -FilePath $built -ArgumentList "`"$Game`"" -WorkingDirectory (Split-Path -Parent $built)
} else {
    Write-Host "Run it with:  & `"$built`" `"$Game`""
}
