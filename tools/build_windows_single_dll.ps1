param(
    [string]$FFmpegVersion = "n8.0.3",
    [ValidateSet("baseline", "smoke")]
    [string]$Profile = "baseline",
    [string]$SourceDir = "",
    [string]$BashExe = "",
    # Directory providing GNU make + nasm for the FFmpeg MSVC/GNU-make build
    # (e.g. the WinLibs mingw64\bin directory). Auto-detected when omitted.
    [string]$HostToolchainBinDir = "",
    # Optional explicit nasm.exe; defaults to nasm from HostToolchainBinDir/PATH.
    [string]$NasmExe = "",
    [string]$VisualStudioInstallation = "",
    [string]$CMakeExe = "",
    [string]$CMakeGenerator = "Visual Studio 18 2026",
    [string]$CMakeToolset = "v145",
    # Kept below the logical CPU count on purpose: FFmpeg builds are long and
    # this helper is expected to run on workstations that also do other builds.
    [int]$FFmpegJobs = 4,
    [switch]$IgnoreGitProxy,
    [switch]$Clean,
    [switch]$RegenerateBindings,
    # Retained so existing local invocations do not break. Regeneration is opt-in.
    [switch]$SkipExtgen,
    [switch]$SkipFFmpegBuild,
    [switch]$SkipSmoke,
    [switch]$SkipGameMakerCompile,
    [switch]$RunGameMaker
)

$ErrorActionPreference = "Stop"
$repoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot ".."))

function Find-Executable {
    param([string]$Name)

    $command = Get-Command $Name -ErrorAction SilentlyContinue
    if ($null -ne $command) {
        return $command.Source
    }

    return ""
}

function Resolve-HostToolchainBinDir {
    param([string]$Requested)

    if (![string]::IsNullOrWhiteSpace($Requested)) {
        $resolved = [IO.Path]::GetFullPath($Requested)
        if (!(Test-Path -LiteralPath $resolved)) {
            throw "Host toolchain directory not found: $resolved"
        }
        return $resolved
    }

    # 1) make + nasm already on PATH.
    $makeExe = Find-Executable "make.exe"
    if ([string]::IsNullOrWhiteSpace($makeExe)) {
        $makeExe = Find-Executable "make"
    }
    $nasmExe = Find-Executable "nasm.exe"
    if ([string]::IsNullOrWhiteSpace($nasmExe)) {
        $nasmExe = Find-Executable "nasm"
    }
    if (![string]::IsNullOrWhiteSpace($makeExe) -and ![string]::IsNullOrWhiteSpace($nasmExe)) {
        $makeDir = Split-Path -Parent $makeExe
        if (Test-Path -LiteralPath (Join-Path $makeDir "nasm.exe")) {
            return $makeDir
        }
    }

    # 2) Common local toolchain layouts (WinLibs WinGet package, MSYS2).
    $candidates = @()
    $winLibsRoot = Join-Path $env:LOCALAPPDATA "Microsoft\WinGet\Packages"
    if (Test-Path -LiteralPath $winLibsRoot) {
        $candidates += @(Get-ChildItem -LiteralPath $winLibsRoot -Directory -Filter "BrechtSanders.WinLibs*" -ErrorAction SilentlyContinue |
            ForEach-Object { Join-Path $_.FullName "mingw64\bin" })
    }
    $candidates += @(
        "D:\msys64\ucrt64\bin",
        "C:\msys64\ucrt64\bin",
        "D:\msys64\mingw64\bin",
        "C:\msys64\mingw64\bin"
    )
    foreach ($candidate in $candidates) {
        if ((Test-Path -LiteralPath (Join-Path $candidate "make.exe")) -and
            (Test-Path -LiteralPath (Join-Path $candidate "nasm.exe"))) {
            return [IO.Path]::GetFullPath($candidate)
        }
    }

    throw "GNU make + nasm were not found. Pass -HostToolchainBinDir <dir containing make.exe and nasm.exe> (for example the WinLibs mingw64\bin directory) or add both to PATH."
}

function Resolve-CMakeExe {
    param([string]$Requested)

    $candidates = @()
    if (![string]::IsNullOrWhiteSpace($Requested)) { $candidates += $Requested }
    $candidates += @(
        (Find-Executable "cmake.exe"),
        (Find-Executable "cmake"),
        "D:\Program Files\CMake\bin\cmake.exe",
        "C:\Program Files\CMake\bin\cmake.exe"
    )
    foreach ($candidate in $candidates) {
        if (![string]::IsNullOrWhiteSpace($candidate) -and (Test-Path -LiteralPath $candidate)) {
            return [IO.Path]::GetFullPath($candidate)
        }
    }

    throw "CMake was not found. Pass -CMakeExe <path to cmake.exe> or add CMake to PATH."
}

function Resolve-DumpbinExe {
    param([string]$Requested, [string]$VisualStudioPath)

    if (![string]::IsNullOrWhiteSpace($Requested)) {
        $resolved = [IO.Path]::GetFullPath($Requested)
        if (!(Test-Path -LiteralPath $resolved)) {
            throw "dumpbin.exe not found: $resolved"
        }
        return $resolved
    }

    $onPath = Find-Executable "dumpbin.exe"
    if (![string]::IsNullOrWhiteSpace($onPath)) {
        return [IO.Path]::GetFullPath($onPath)
    }

    $toolRoot = Join-Path $VisualStudioPath "VC\Tools\MSVC"
    if (Test-Path -LiteralPath $toolRoot) {
        $toolset = Get-ChildItem -LiteralPath $toolRoot -Directory -ErrorAction SilentlyContinue |
            Sort-Object Name -Descending | Select-Object -First 1
        if ($null -ne $toolset) {
            $candidate = Join-Path $toolset.FullName "bin\Hostx64\x64\dumpbin.exe"
            if (Test-Path -LiteralPath $candidate) {
                return $candidate
            }
        }
    }

    throw "dumpbin.exe was not found. Run from a Visual Studio x64 developer environment or pass -VisualStudioInstallation."
}

if ([string]::IsNullOrWhiteSpace($SourceDir)) {
    $SourceDir = Join-Path $repoRoot ".deps\ffmpeg-$FFmpegVersion"
}
$SourceDir = [IO.Path]::GetFullPath($SourceDir)

if (!$SkipFFmpegBuild) {
    if (!(Test-Path -LiteralPath $SourceDir)) {
        $sourceParent = Split-Path -Parent $SourceDir
        if (!(Test-Path -LiteralPath $sourceParent)) {
            New-Item -ItemType Directory -Path $sourceParent | Out-Null
        }

        $gitArgs = @()
        if ($IgnoreGitProxy) {
            $gitArgs += @("-c", "http.proxy=", "-c", "https.proxy=")
        }
        $gitArgs += @("clone", "--depth", "1", "--branch", $FFmpegVersion,
            "https://github.com/FFmpeg/FFmpeg.git", $SourceDir)
        & git @gitArgs
        if ($LASTEXITCODE -ne 0) {
            throw "Could not clone FFmpeg $FFmpegVersion"
        }
    }
}

if ([string]::IsNullOrWhiteSpace($VisualStudioInstallation)) {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (!(Test-Path -LiteralPath $vswhere)) {
        throw "vswhere.exe was not found; pass -VisualStudioInstallation explicitly"
    }

    $VisualStudioInstallation = (& $vswhere -latest -products * `
        -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
        -property installationPath).Trim()
}

$vcvars = Join-Path $VisualStudioInstallation "VC\Auxiliary\Build\vcvars64.bat"
if (!(Test-Path -LiteralPath $vcvars)) {
    throw "Visual Studio x64 environment script not found: $vcvars"
}

$environmentLines = & cmd.exe /d /s /c "`"$vcvars`" >nul && set"
if ($LASTEXITCODE -ne 0) {
    throw "Could not initialize the Visual Studio x64 environment"
}
foreach ($line in $environmentLines) {
    if ($line -match '^([^=]+)=(.*)$') {
        Set-Item -Path "Env:$($Matches[1])" -Value $Matches[2]
    }
}

if (!$SkipFFmpegBuild) {
    if ([string]::IsNullOrWhiteSpace($BashExe)) {
        $bashCandidates = @(
            "D:\msys64\usr\bin\bash.exe",
            "C:\msys64\usr\bin\bash.exe",
            "D:\Program Files\Git\bin\bash.exe",
            "C:\Program Files\Git\bin\bash.exe"
        )
        $BashExe = $bashCandidates | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
        if ([string]::IsNullOrWhiteSpace($BashExe)) {
            $BashExe = Find-Executable "bash.exe"
        }
    }
    if ([string]::IsNullOrWhiteSpace($BashExe) -or !(Test-Path -LiteralPath $BashExe)) {
        throw "A Bash executable was not found; pass -BashExe explicitly"
    }
    $HostToolchainBinDir = Resolve-HostToolchainBinDir $HostToolchainBinDir
}

$cmakeExe = Resolve-CMakeExe $CMakeExe

if ($RegenerateBindings -and !$SkipExtgen) {
    $extgen = Get-Command extgen -ErrorAction SilentlyContinue
    if ($null -eq $extgen) {
        throw "extgen was not found; install it or omit -RegenerateBindings"
    }

    & $extgen.Source --config (Join-Path $repoRoot "config.json")
    if ($LASTEXITCODE -ne 0) {
        throw "extgen regeneration failed"
    }
}

$ffmpegRoot = Join-Path $repoRoot "vendor\ffmpeg\windows-x64-static"
if (!$SkipFFmpegBuild) {
    $ffmpegBuildArgs = @{
        SourceDir = $SourceDir
        InstallDir = $ffmpegRoot
        Profile = $Profile
        Linkage = "static"
        BashExe = $BashExe
        HostToolchainBinDir = $HostToolchainBinDir
        Jobs = $FFmpegJobs
    }
    if (![string]::IsNullOrWhiteSpace($NasmExe)) {
        $ffmpegBuildArgs.NasmExe = $NasmExe
    }
    if ($Clean) {
        $ffmpegBuildArgs.Clean = $true
    }
    & (Join-Path $repoRoot "vendor\ffmpeg\build_windows_minimal.ps1") @ffmpegBuildArgs
}

$buildDir = Join-Path $repoRoot "out\build\win-single-dll"
$configureArgs = @(
    "-S", $repoRoot,
    "-B", $buildDir,
    "-G", $CMakeGenerator,
    "-A", "x64",
    "-DEXT_OUTPUT_DIR=$repoRoot/project/extensions/IVideo",
    "-DFFMPEG_ROOT=$ffmpegRoot",
    "-DIVIDEO_LINK_FFMPEG_STATIC=ON",
    "-DIVIDEO_BUNDLE_FFMPEG_RUNTIME=OFF"
)
if (![string]::IsNullOrWhiteSpace($CMakeToolset)) {
    $configureArgs += @("-T", $CMakeToolset)
}
if ($Clean) {
    $configureArgs += "--fresh"
}

& $cmakeExe @configureArgs
if ($LASTEXITCODE -ne 0) {
    throw "Single-DLL CMake configuration failed"
}
& $cmakeExe --build $buildDir --config Release
if ($LASTEXITCODE -ne 0) {
    throw "Single-DLL build failed"
}

# A single-DLL release ships exactly one Windows extension binary. Any FFmpeg
# runtime DLLs still sitting next to the extension are stale shared-runtime
# leftovers from the incremental/dev setup; keep them in the scratch folder
# instead of deleting them so a shared-runtime comparison stays possible.
$extensionDir = Join-Path $repoRoot "project\extensions\IVideo"
$staleRuntimeDir = Join-Path $repoRoot "out\windows-build\stale-ffmpeg-dlls"
$stalePatterns = @(
    "avcodec-*.dll",
    "avformat-*.dll",
    "avutil-*.dll",
    "swscale-*.dll",
    "swresample-*.dll",
    "avfilter-*.dll",
    "avdevice-*.dll",
    "postproc-*.dll"
)
$movedStaleDlls = @()
foreach ($pattern in $stalePatterns) {
    foreach ($runtime in @(Get-ChildItem -LiteralPath $extensionDir -Filter $pattern -File -ErrorAction SilentlyContinue)) {
        if (!(Test-Path -LiteralPath $staleRuntimeDir)) {
            New-Item -ItemType Directory -Path $staleRuntimeDir -Force | Out-Null
        }
        Move-Item -LiteralPath $runtime.FullName -Destination (Join-Path $staleRuntimeDir $runtime.Name) -Force
        $movedStaleDlls += $runtime.Name
    }
}
if ($movedStaleDlls.Count -gt 0) {
    "Moved stale shared FFmpeg runtime DLLs to ${staleRuntimeDir}: $($movedStaleDlls -join ', ')"
}

$extensionDlls = @(Get-ChildItem -LiteralPath $extensionDir -Filter "*.dll")
if ($extensionDlls.Count -ne 1 -or $extensionDlls[0].Name -ne "IVideo.dll") {
    throw "Expected IVideo.dll to be the only DLL in $extensionDir (found: $($extensionDlls.Name -join ', '))"
}

$dumpbinExe = Resolve-DumpbinExe "" $VisualStudioInstallation
$dependencies = & $dumpbinExe /nologo /dependents $extensionDlls[0].FullName
if ($LASTEXITCODE -ne 0) {
    throw "Could not inspect IVideo.dll dependencies"
}
$ffmpegDependency = $dependencies | Select-String -Pattern '(?i)\b(?:avutil|avcodec|avformat|avfilter|avdevice|swscale|swresample|postproc)-\d+\.dll\b'
if ($null -ne $ffmpegDependency) {
    throw "IVideo.dll still depends on a shared FFmpeg runtime: $ffmpegDependency"
}

if (!$SkipSmoke) {
    & (Join-Path $repoRoot "tests\smoke.ps1") -Dll $extensionDlls[0].FullName
}

$projectDir = Join-Path $repoRoot "project"
if (!$SkipGameMakerCompile -or $RunGameMaker) {
    $gmCli = Get-Command gm-cli -ErrorAction SilentlyContinue
    if ($null -eq $gmCli) {
        throw "gm-cli was not found; install it or pass -SkipGameMakerCompile without -RunGameMaker"
    }
}

if (!$SkipGameMakerCompile) {
    Push-Location $projectDir
    try {
        & $gmCli.Source compile "IVideo.yyp" --target=windows --runtime=vm
        if ($LASTEXITCODE -ne 0) {
            throw "gm-cli compile failed"
        }
    } finally {
        Pop-Location
    }
}

if ($RunGameMaker) {
    $previousAutoExit = $env:IVIDEO_TEST_AUTO_EXIT
    try {
        $env:IVIDEO_TEST_AUTO_EXIT = "1"
        Push-Location $projectDir
        & $gmCli.Source run "IVideo.yyp" --target=windows --runtime=vm
        if ($LASTEXITCODE -ne 0) {
            throw "gm-cli run failed"
        }
    } finally {
        Pop-Location
        $env:IVIDEO_TEST_AUTO_EXIT = $previousAutoExit
    }
}

$extensionDll = $extensionDlls[0]
$sizeMiB = [Math]::Round($extensionDll.Length / 1MB, 2)
$dependencyList = @($dependencies | Select-String -Pattern '^\s+\S+\.dll$' | ForEach-Object { $_.Line.Trim() })
"IVideo.dll dependencies: $($dependencyList -join ', ')"
"Single-DLL pipeline ready: $($extensionDll.FullName) ($sizeMiB MiB, profile=$Profile, extgen=$($RegenerateBindings -and !$SkipExtgen), ffmpegBuild=$(!$SkipFFmpegBuild), gmCompile=$(!$SkipGameMakerCompile), gmRun=$RunGameMaker, staleRuntimesMoved=$($movedStaleDlls.Count))"
