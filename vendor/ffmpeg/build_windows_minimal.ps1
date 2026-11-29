param(
    [Parameter(Mandatory = $true)]
    [string]$SourceDir,

    [string]$InstallDir = "",

    [ValidateSet("baseline", "smoke")]
    [string]$Profile = "baseline",

    [ValidateSet("shared", "static")]
    [string]$Linkage = "static",

    [string]$BashExe = "",

    # Directory that provides GNU make and nasm for the MSVC/GNU-make build
    # (for example the WinLibs mingw64\bin directory). It is prepended to PATH
    # inside bash. When omitted, make/nasm are discovered on PATH.
    [string]$HostToolchainBinDir = "",

    # Optional explicit nasm.exe. When omitted, nasm is taken from
    # HostToolchainBinDir or PATH.
    [string]$NasmExe = "",

    # The IVideo Windows GPU presentation path decodes through FFmpeg D3D11VA, so
    # every Windows SDK build must expose it. Present for explicit opt-out only.
    [switch]$DisableHardwareDecode,

    [int]$Jobs = 0,

    [switch]$Clean,

    [switch]$PrintOnly
)

$ErrorActionPreference = "Stop"

function Quote-BashArg {
    param([string]$Value)

    if ($null -eq $Value) {
        return "''"
    }

    return "'" + ($Value -replace "'", "'\''") + "'"
}

function Convert-ToBashPath {
    param([string]$Value)

    $fullPath = [IO.Path]::GetFullPath($Value)
    if ($fullPath -notmatch '^([A-Za-z]):\\(.*)$') {
        throw "Only local Windows drive paths are supported: $fullPath"
    }

    $drive = $Matches[1].ToLowerInvariant()
    $tail = $Matches[2] -replace '\\', '/'
    return "/$drive/$tail"
}

function Find-Executable {
    param([string]$Name)

    $command = Get-Command $Name -ErrorAction SilentlyContinue
    if ($null -ne $command) {
        return $command.Source
    }

    return ""
}

$resolvedSourceDir = [IO.Path]::GetFullPath($SourceDir)
if ([string]::IsNullOrWhiteSpace($InstallDir)) {
    $InstallDir = if ($Linkage -eq "static") {
        "$PSScriptRoot\windows-x64-static"
    } else {
        "$PSScriptRoot\windows-x64"
    }
}
$resolvedInstallDir = [IO.Path]::GetFullPath($InstallDir)
$bashSourceDir = Convert-ToBashPath $resolvedSourceDir
$bashInstallDir = Convert-ToBashPath $resolvedInstallDir

if (!(Test-Path -LiteralPath $resolvedSourceDir)) {
    throw "FFmpeg source directory not found: $resolvedSourceDir"
}

$configurePath = Join-Path $resolvedSourceDir "configure"
if (!(Test-Path -LiteralPath $configurePath)) {
    throw "FFmpeg configure script not found: $configurePath"
}

if ($Jobs -le 0) {
    $Jobs = [Environment]::ProcessorCount
}

# ---------------------------------------------------------------------------
# Bash discovery. configure/make run under a POSIX shell; on Windows that is
# normally Git Bash or MSYS2 bash.
# ---------------------------------------------------------------------------
if ([string]::IsNullOrWhiteSpace($BashExe)) {
    $bashCandidates = @(
        "D:\msys64\usr\bin\bash.exe",
        "C:\msys64\usr\bin\bash.exe",
        "D:\Program Files\Git\bin\bash.exe",
        "C:\Program Files\Git\bin\bash.exe"
    )
    $BashExe = $bashCandidates | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
    if ([string]::IsNullOrWhiteSpace($BashExe)) {
        $bashCommand = Get-Command bash.exe -ErrorAction SilentlyContinue
        if ($null -ne $bashCommand) {
            $BashExe = $bashCommand.Source
        }
    }
}
if ([string]::IsNullOrWhiteSpace($BashExe)) {
    throw "A Bash executable was not found; pass -BashExe (for example 'D:\Program Files\Git\bin\bash.exe')"
}
$bashFullPath = Find-Executable $BashExe
if ([string]::IsNullOrWhiteSpace($bashFullPath) -or !(Test-Path -LiteralPath $bashFullPath)) {
    throw "Bash executable not found: $BashExe"
}
$BashExe = [IO.Path]::GetFullPath($bashFullPath)

# ---------------------------------------------------------------------------
# Build tool discovery.
#
# FFmpeg's `--toolchain=msvc` build still runs through GNU make and needs nasm
# for the x86 assembly. The MSVC compiler itself comes from a Visual Studio x64
# developer environment (vcvars64) that the caller must have loaded.
# ---------------------------------------------------------------------------
$windowsToolDirs = @()

foreach ($toolName in @("cl.exe", "rc.exe")) {
    $tool = Get-Command $toolName -ErrorAction SilentlyContinue
    if ($null -eq $tool) {
        throw "$toolName was not found. Run this script from a Visual Studio x64 developer environment."
    }

    $toolDirectory = Split-Path -Parent $tool.Source
    if ($windowsToolDirs -notcontains $toolDirectory) {
        $windowsToolDirs += $toolDirectory
    }
}

$makeExe = ""
$nasmExePath = ""
$hostToolDirs = @()

if (![string]::IsNullOrWhiteSpace($HostToolchainBinDir)) {
    $resolvedHostBin = [IO.Path]::GetFullPath($HostToolchainBinDir)
    if (!(Test-Path -LiteralPath $resolvedHostBin)) {
        throw "Host toolchain directory not found: $resolvedHostBin"
    }
    foreach ($requiredTool in @("make.exe", "nasm.exe")) {
        if (!(Test-Path -LiteralPath (Join-Path $resolvedHostBin $requiredTool))) {
            throw "Host toolchain directory is missing $requiredTool`: $resolvedHostBin"
        }
    }
    $hostToolDirs += $resolvedHostBin
    $makeExe = Join-Path $resolvedHostBin "make.exe"
    if ([string]::IsNullOrWhiteSpace($NasmExe)) {
        $nasmExePath = Join-Path $resolvedHostBin "nasm.exe"
    }
} else {
    foreach ($candidate in @("make.exe", "make", "mingw32-make.exe", "mingw32-make")) {
        $resolved = Find-Executable $candidate
        if (![string]::IsNullOrWhiteSpace($resolved)) {
            $makeExe = $resolved
            break
        }
    }
    if ([string]::IsNullOrWhiteSpace($NasmExe)) {
        foreach ($candidate in @("nasm.exe", "nasm")) {
            $resolved = Find-Executable $candidate
            if (![string]::IsNullOrWhiteSpace($resolved)) {
                $nasmExePath = $resolved
                break
            }
        }
    }
}

if (![string]::IsNullOrWhiteSpace($NasmExe)) {
    $nasmExePath = [IO.Path]::GetFullPath($NasmExe)
    if (!(Test-Path -LiteralPath $nasmExePath)) {
        throw "nasm executable not found: $nasmExePath"
    }
}

if ([string]::IsNullOrWhiteSpace($makeExe) -or !(Test-Path -LiteralPath $makeExe)) {
    throw "GNU make was not found. Pass -HostToolchainBinDir <dir with make.exe and nasm.exe> or add make to PATH."
}

if ([string]::IsNullOrWhiteSpace($nasmExePath) -or !(Test-Path -LiteralPath $nasmExePath)) {
    throw "nasm was not found. Pass -HostToolchainBinDir or -NasmExe; FFmpeg's x86 assembly needs nasm."
}

foreach ($toolDirectory in @((Split-Path -Parent $makeExe), (Split-Path -Parent $nasmExePath))) {
    if ($hostToolDirs -notcontains $toolDirectory) {
        $hostToolDirs += $toolDirectory
    }
}

# Host tools go first so the exact make/nasm this script validated win over
# unrelated copies that may already be on PATH.
foreach ($hostToolDir in $hostToolDirs) {
    $bashHostToolDir = Convert-ToBashPath $hostToolDir
    if ($windowsToolDirs -notcontains $hostToolDir) {
        $windowsToolDirs = @($hostToolDir) + $windowsToolDirs
    }
}

$bashNasmExe = Convert-ToBashPath $nasmExePath
$toolPathEntries = @($windowsToolDirs | ForEach-Object { Convert-ToBashPath $_ } | Select-Object -Unique)
$toolPathPrefix = ($toolPathEntries | ForEach-Object { Quote-BashArg $_ }) -join ":"

$commonArgs = @(
    "--toolchain=msvc",
    "--arch=x86_64",
    "--target-os=win64",
    "--disable-programs",
    "--disable-doc",
    "--disable-debug",
    "--disable-autodetect",
    "--disable-everything",
    "--disable-gpl",
    "--disable-version3",
    "--disable-nonfree",
    "--disable-network",
    "--disable-avdevice",
    "--disable-avfilter",
    "--disable-swresample",
    "--enable-avcodec",
    "--enable-avformat",
    "--enable-avutil",
    "--enable-swscale",
    "--enable-protocol=file",
    "--enable-small",
    "--x86asmexe=$bashNasmExe",
    "--extra-cflags=-Gy",
    "--extra-cflags=-Gw",
    "--prefix=$bashInstallDir"
)

$linkageArgs = switch ($Linkage) {
    "shared" { @("--enable-shared", "--disable-static") }
    "static" { @("--disable-shared", "--enable-static") }
}

$profileArgs = switch ($Profile) {
    "baseline" {
        @(
            "--enable-demuxer=mov,matroska,avi,image2",
            "--enable-decoder=h264,hevc,vp8,vp9,mpeg4,mjpeg",
            "--enable-parser=h264,hevc,vp8,vp9,mpeg4,mjpeg",
            "--enable-bsf=h264_mp4toannexb,hevc_mp4toannexb"
        )
    }
    "smoke" {
        @(
            "--enable-demuxer=mov",
            "--enable-decoder=h264",
            "--enable-parser=h264",
            "--enable-bsf=h264_mp4toannexb"
        )
    }
}

# D3D11VA hardware decode is what the Windows GPU path (IVideo_d3d11.cpp) uses:
# the decoder receives the GameMaker runner's own ID3D11Device and the
# ID3D11VideoProcessor presents NV12/P010 straight to the surface. Without these
# hwaccels every player silently falls back to software decode.
$hardwareArgs = @()
$expectedHardwareDefines = @()
if (!$DisableHardwareDecode) {
    $hardwareAccelerators = switch ($Profile) {
        "baseline" {
            @(
                "h264_d3d11va", "h264_d3d11va2",
                "hevc_d3d11va", "hevc_d3d11va2",
                "vp9_d3d11va", "vp9_d3d11va2"
            )
        }
        "smoke" {
            @("h264_d3d11va", "h264_d3d11va2")
        }
    }
    $hardwareArgs = @(
        "--enable-d3d11va",
        ("--enable-hwaccel=" + ($hardwareAccelerators -join ","))
    )

    $expectedHardwareDefines = @("CONFIG_D3D11VA", "CONFIG_H264_D3D11VA_HWACCEL", "CONFIG_H264_D3D11VA2_HWACCEL")
    if ($Profile -eq "baseline") {
        $expectedHardwareDefines += @(
            "CONFIG_HEVC_D3D11VA_HWACCEL",
            "CONFIG_HEVC_D3D11VA2_HWACCEL",
            "CONFIG_VP9_D3D11VA_HWACCEL",
            "CONFIG_VP9_D3D11VA2_HWACCEL"
        )
    }
}

$allArgs = @($commonArgs + $linkageArgs + $profileArgs + $hardwareArgs)
$configureCommand = "./configure " + (($allArgs | ForEach-Object { Quote-BashArg $_ }) -join " ")

if ($Clean -and (Test-Path -LiteralPath $resolvedInstallDir)) {
    Remove-Item -LiteralPath $resolvedInstallDir -Recurse -Force
}

if (!(Test-Path -LiteralPath $resolvedInstallDir)) {
    New-Item -ItemType Directory -Path $resolvedInstallDir | Out-Null
}

function Invoke-BashBuildStep {
    param([string]$Script)

    & $BashExe -lc $Script
    if ($LASTEXITCODE -ne 0) {
        throw "FFmpeg build step failed with exit code $LASTEXITCODE"
    }
}

$buildEnvironment = @(
    "set -e",
    "export PATH=$toolPathPrefix`:`$PATH",
    "cd $(Quote-BashArg $bashSourceDir)"
) -join " && "

$configureStep = @(
    $buildEnvironment,
    "if [ -f ffbuild/config.mak ]; then make distclean; fi",
    $configureCommand
) -join " && "

$compileStep = @(
    $buildEnvironment,
    "make -j$Jobs",
    "make install"
) -join " && "

# Native-Win32 GNU make (for example the WinLibs make.exe) loses one backslash
# level when it hands FFmpeg's MSVC dependency-generation recipe to Bash. awk then
# receives `gsub(/\/, "/")` instead of `gsub(/\\/, "/")` and aborts the compile of
# every object. Those recipes only generate the *.d files used for incremental
# rebuilds, and this script always rebuilds from a distclean tree, so blank the
# generated MSVC dependency-generator definitions between configure and make.
# (MSYS2's own make does not need this, but it is harmless there as well.)
function Disable-MsvcDependencyTracking {
    param([string]$SourceDirectory)

    $configMakPath = Join-Path $SourceDirectory "ffbuild\config.mak"
    if (!(Test-Path -LiteralPath $configMakPath)) {
        throw "FFmpeg config.mak not found after configure: $configMakPath"
    }

    $patchedLines = @()
    $patchedCount = 0
    foreach ($line in Get-Content -LiteralPath $configMakPath) {
        if ($line -match "\|\s*awk '/including/") {
            $patchedLines += (($line -split "=")[0] + "=")
            $patchedCount++
        } else {
            $patchedLines += $line
        }
    }
    if ($patchedCount -eq 0) {
        Write-Warning "No FFmpeg MSVC dependency-generator lines found in $configMakPath; leaving it unchanged."
    } else {
        # Preserve the LF line endings produced by configure under Bash.
        [IO.File]::WriteAllText($configMakPath, (($patchedLines -join "`n") + "`n"))
    }

    return $patchedCount
}

$buildScript = "$configureStep && <neutralise MSVC dependency generators in ffbuild/config.mak> && $compileStep"

if ($PrintOnly) {
    $buildScript
    exit 0
}

Invoke-BashBuildStep $configureStep
$null = Disable-MsvcDependencyTracking $resolvedSourceDir
Invoke-BashBuildStep $compileStep

# ---------------------------------------------------------------------------
# Post-build validation: the SDK layout CMake and IVideo depend on must exist,
# and hardware decode must really be compiled in.
# ---------------------------------------------------------------------------
$requiredOutputs = @(
    (Join-Path $resolvedInstallDir "include\libavcodec\avcodec.h"),
    (Join-Path $resolvedInstallDir "lib\libavformat.a"),
    (Join-Path $resolvedInstallDir "lib\libavcodec.a"),
    (Join-Path $resolvedInstallDir "lib\libswscale.a"),
    (Join-Path $resolvedInstallDir "lib\libavutil.a")
)
foreach ($requiredOutput in $requiredOutputs) {
    if (!(Test-Path -LiteralPath $requiredOutput)) {
        throw "FFmpeg output missing after build: $requiredOutput"
    }
}

if (!$DisableHardwareDecode) {
    # FFmpeg 8 keeps core feature flags in config.h and component flags
    # (decoders/demuxers/hwaccels) in config_components.h.
    $configHeader = Join-Path $resolvedSourceDir "config.h"
    $componentHeader = Join-Path $resolvedSourceDir "config_components.h"
    foreach ($requiredHeader in @($configHeader, $componentHeader)) {
        if (!(Test-Path -LiteralPath $requiredHeader)) {
            throw "FFmpeg generated header not found after build: $requiredHeader"
        }
    }
    $configText = (Get-Content -LiteralPath $configHeader -Raw) + "`n" + (Get-Content -LiteralPath $componentHeader -Raw)
    foreach ($define in $expectedHardwareDefines) {
        if ($configText -notmatch "(?m)^#define $define 1\s*$") {
            throw "FFmpeg was built without $define; the D3D11VA hardware decode path would silently fall back to software"
        }
    }
}

$archiveBytes = (Get-Item -LiteralPath ($requiredOutputs | Select-Object -Skip 1) |
    Measure-Object -Property Length -Sum).Sum
$archiveMiB = [Math]::Round($archiveBytes / 1MB, 2)
"FFmpeg Windows static SDK ready: $resolvedInstallDir ($archiveMiB MiB archives, profile=$Profile, linkage=$Linkage, hardwareDecode=$(!$DisableHardwareDecode), jobs=$Jobs)"
