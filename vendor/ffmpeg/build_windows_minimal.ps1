param(
    [Parameter(Mandatory = $true)]
    [string]$SourceDir,

    [string]$InstallDir = "",

    [ValidateSet("baseline", "smoke")]
    [string]$Profile = "baseline",

    [ValidateSet("shared", "static")]
    [string]$Linkage = "static",

    [string]$BashExe = "bash",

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

$toolPathEntries = @()
foreach ($toolName in @("cl.exe", "rc.exe")) {
    $tool = Get-Command $toolName -ErrorAction SilentlyContinue
    if ($null -eq $tool) {
        throw "$toolName was not found. Run this script from a Visual Studio x64 developer environment."
    }

    $toolDirectory = Split-Path -Parent $tool.Source
    $bashToolDirectory = Convert-ToBashPath $toolDirectory
    if ($toolPathEntries -notcontains $bashToolDirectory) {
        $toolPathEntries += $bashToolDirectory
    }
}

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

$allArgs = @($commonArgs + $linkageArgs + $profileArgs)
$configureCommand = "./configure " + (($allArgs | ForEach-Object { Quote-BashArg $_ }) -join " ")

if ($Clean -and (Test-Path -LiteralPath $resolvedInstallDir)) {
    Remove-Item -LiteralPath $resolvedInstallDir -Recurse -Force
}

if (!(Test-Path -LiteralPath $resolvedInstallDir)) {
    New-Item -ItemType Directory -Path $resolvedInstallDir | Out-Null
}

$buildSteps = @(
    "set -e",
    "export PATH=$toolPathPrefix`:`$PATH",
    "cd $(Quote-BashArg $bashSourceDir)",
    "if [ -f ffbuild/config.mak ]; then make distclean; fi",
    $configureCommand,
    "make -j$Jobs",
    "make install"
)

$buildScript = $buildSteps -join " && "

if ($PrintOnly) {
    $buildScript
    exit 0
}

& $BashExe -lc $buildScript
if ($LASTEXITCODE -ne 0) {
    throw "FFmpeg build failed with exit code $LASTEXITCODE"
}
