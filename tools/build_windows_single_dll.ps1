param(
    [string]$FFmpegVersion = "n8.0.3",
    [ValidateSet("baseline", "smoke")]
    [string]$Profile = "baseline",
    [string]$SourceDir = "",
    [string]$BashExe = "",
    [string]$VisualStudioInstallation = "",
    [string]$CMakeGenerator = "Visual Studio 18 2026",
    [string]$CMakeToolset = "v145",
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
    }
    if ([string]::IsNullOrWhiteSpace($BashExe) -or !(Test-Path -LiteralPath $BashExe)) {
        throw "A Bash executable was not found; pass -BashExe explicitly"
    }
}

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
    "-T", $CMakeToolset,
    "-DEXT_OUTPUT_DIR=$repoRoot/project/extensions/IVideo",
    "-DFFMPEG_ROOT=$ffmpegRoot",
    "-DIVIDEO_LINK_FFMPEG_STATIC=ON",
    "-DIVIDEO_BUNDLE_FFMPEG_RUNTIME=OFF"
)
if ($Clean) {
    $configureArgs += "--fresh"
}

& cmake @configureArgs
if ($LASTEXITCODE -ne 0) {
    throw "Single-DLL CMake configuration failed"
}
& cmake --build $buildDir --config Release
if ($LASTEXITCODE -ne 0) {
    throw "Single-DLL build failed"
}

$extensionDir = Join-Path $repoRoot "project\extensions\IVideo"
foreach ($runtimeName in @(
    "avutil-60.dll",
    "avcodec-62.dll",
    "avformat-62.dll",
    "swscale-9.dll",
    "swresample-6.dll")) {
    $runtimePath = Join-Path $extensionDir $runtimeName
    if (Test-Path -LiteralPath $runtimePath) {
        Remove-Item -LiteralPath $runtimePath -Force
    }
}

$extensionDlls = @(Get-ChildItem -LiteralPath $extensionDir -Filter "*.dll")
if ($extensionDlls.Count -ne 1 -or $extensionDlls[0].Name -ne "IVideo.dll") {
    throw "Expected IVideo.dll to be the only DLL in $extensionDir"
}

$dependencies = & dumpbin.exe /nologo /dependents $extensionDlls[0].FullName
if ($LASTEXITCODE -ne 0) {
    throw "Could not inspect IVideo.dll dependencies"
}
$ffmpegDependency = $dependencies | Select-String -Pattern '(?i)\b(?:avutil|avcodec|avformat|swscale|swresample)-\d+\.dll\b'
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

$sizeMiB = [Math]::Round($extensionDlls[0].Length / 1MB, 2)
"Single-DLL pipeline ready: $($extensionDlls[0].FullName) ($sizeMiB MiB, profile=$Profile, extgen=$($RegenerateBindings -and !$SkipExtgen), ffmpegBuild=$(!$SkipFFmpegBuild), gmCompile=$(!$SkipGameMakerCompile), gmRun=$RunGameMaker)"
