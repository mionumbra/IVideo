param(
    [Parameter(Mandatory = $true)]
    [string]$SourceDir,

    [Parameter(Mandatory = $true)]
    [string]$NdkDir,

    [Parameter(Mandatory = $true)]
    [ValidateSet("arm64-v8a", "armeabi-v7a", "x86_64")]
    [string]$Abi,

    [string]$InstallDir = "",

    [ValidateSet("baseline", "mobile", "smoke")]
    [string]$Profile = "mobile",

    [ValidateRange(21, 99)]
    [int]$ApiLevel = 21,

    [string]$BashExe = "bash",

    [string]$HostCC = "",

    # Overrides FFmpeg's optimization flags via `./configure --optflags=`.
    # Empty means the FFmpeg default (-O3 without --enable-small). The `mobile`
    # profile defaults to -O2: measured -O3 bloats cold C DSP fallback code
    # (+35 % on the final .so) while hot paths are covered by asm; -O2 keeps
    # the CONFIG_SMALL fast paths and costs +17 % instead (see
    # MINIMAL_PROFILES.md and docs/dev/android-size-notes.md §9).
    [string]$OptFlags = "",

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
$resolvedNdkDir = [IO.Path]::GetFullPath($NdkDir)
if ([string]::IsNullOrWhiteSpace($InstallDir)) {
    $InstallDir = Join-Path $PSScriptRoot "android-static\$Abi"
}
$resolvedInstallDir = [IO.Path]::GetFullPath($InstallDir)

foreach ($requiredPath in @(
    $resolvedSourceDir,
    (Join-Path $resolvedSourceDir "configure"),
    (Join-Path $resolvedNdkDir "toolchains\llvm\prebuilt\windows-x86_64\bin\clang.exe"),
    (Join-Path $resolvedNdkDir "toolchains\llvm\prebuilt\windows-x86_64\sysroot"))) {
    if (!(Test-Path -LiteralPath $requiredPath)) {
        throw "Required Android FFmpeg build path not found: $requiredPath"
    }
}

$bashCommand = Get-Command $BashExe -ErrorAction SilentlyContinue
if ($null -ne $bashCommand) {
    $BashExe = $bashCommand.Source
} elseif (!(Test-Path -LiteralPath $BashExe)) {
    throw "Bash executable not found: $BashExe"
}

if ([string]::IsNullOrWhiteSpace($HostCC)) {
    $hostCompiler = Get-Command gcc -ErrorAction SilentlyContinue
    if ($null -ne $hostCompiler) {
        $HostCC = $hostCompiler.Source
    } else {
        $msysRoot = Split-Path -Parent (Split-Path -Parent $BashExe)
        $hostCompilerCandidates = @(
            (Join-Path $msysRoot "ucrt64\bin\gcc.exe"),
            (Join-Path $msysRoot "mingw64\bin\gcc.exe"),
            "D:\msys64\ucrt64\bin\gcc.exe",
            "C:\msys64\ucrt64\bin\gcc.exe"
        )
        $HostCC = $hostCompilerCandidates |
            Where-Object { Test-Path -LiteralPath $_ } |
            Select-Object -First 1
    }
}
if ([string]::IsNullOrWhiteSpace($HostCC) -or !(Test-Path -LiteralPath $HostCC)) {
    throw "A native host C compiler was not found; pass -HostCC"
}
$HostCC = [IO.Path]::GetFullPath($HostCC)

if ($Jobs -le 0) {
    $Jobs = [Environment]::ProcessorCount
}

$arch = switch ($Abi) {
    "arm64-v8a" { "aarch64" }
    "armeabi-v7a" { "arm" }
    "x86_64" { "x86_64" }
}
$compilerTarget = switch ($Abi) {
    "arm64-v8a" { "aarch64-linux-android$ApiLevel" }
    "armeabi-v7a" { "armv7a-linux-androideabi$ApiLevel" }
    "x86_64" { "x86_64-linux-android$ApiLevel" }
}

$toolchainBin = Join-Path $resolvedNdkDir "toolchains\llvm\prebuilt\windows-x86_64\bin"
$sysroot = Join-Path $resolvedNdkDir "toolchains\llvm\prebuilt\windows-x86_64\sysroot"
$bashSourceDir = Convert-ToBashPath $resolvedSourceDir
$bashInstallDir = Convert-ToBashPath $resolvedInstallDir
$bashToolchainBin = Convert-ToBashPath $toolchainBin
$bashSysroot = Convert-ToBashPath $sysroot
$bashHostCC = Convert-ToBashPath $HostCC
$bashHostBin = Convert-ToBashPath (Split-Path -Parent $HostCC)

$extraCFlags = "--target=$compilerTarget -fPIC -ffunction-sections -fdata-sections -fno-asynchronous-unwind-tables -fno-unwind-tables"
$extraLdFlags = "--target=$compilerTarget"
$abiArgs = @()
if ($Abi -eq "armeabi-v7a") {
    $abiArgs = @("--cpu=armv7-a", "--enable-neon")
    $extraCFlags += " -march=armv7-a -mfloat-abi=softfp -mfpu=neon"
    $extraLdFlags += " -Wl,--fix-cortex-a8"
}

$commonArgs = @(
    "--target-os=android",
    "--arch=$arch",
    "--enable-cross-compile",
    "--host-cc=$bashHostCC",
    "--cc=$bashToolchainBin/clang.exe",
    "--cxx=$bashToolchainBin/clang++.exe",
    "--ar=$bashToolchainBin/llvm-ar.exe",
    "--nm=$bashToolchainBin/llvm-nm.exe",
    "--ranlib=$bashToolchainBin/llvm-ranlib.exe",
    "--strip=$bashToolchainBin/llvm-strip.exe",
    "--sysroot=$bashSysroot",
    # Performance-first flags: speed optimization (FFmpeg's -O3/-O2, no
    # --enable-small / CONFIG_SMALL) and no asynchronous unwind tables.
    # FFmpeg is C and IVideo never unwinds through it, so the .eh_frame
    # sections only cost size in the final libIVideo.so.
    "--extra-cflags=$extraCFlags",
    "--extra-ldflags=$extraLdFlags",
    "--enable-pic",
    "--disable-shared",
    "--enable-static",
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
    "--disable-zlib",
    "--disable-bzlib",
    "--disable-lzma",
    "--disable-iconv",
    "--enable-avcodec",
    "--enable-avformat",
    "--enable-avutil",
    "--enable-swscale",
    "--enable-protocol=file",
    "--prefix=$bashInstallDir"
)

$profileArgs = switch ($Profile) {
    "mobile" {
        # Recommended Android default: local MP4/MOV + MKV/WebM, H.264 + HEVC
        # and VP8/VP9 (webm), no mpeg4/mjpeg and no avi/image2. No bitstream
        # filters: IVideo feeds packets straight to avcodec, which handles AVC
        # (avcC) and HEVC (hvcC) extradata itself; annexb conversion is only a
        # muxing-time need.
        @(
            "--enable-demuxer=mov,matroska",
            "--enable-decoder=h264,hevc,vp8,vp9",
            "--enable-parser=h264,hevc,vp8,vp9"
        )
    }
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

if ([string]::IsNullOrWhiteSpace($OptFlags) -and $Profile -eq "mobile") {
    # Measured tradeoff: -O3 = 6.35 MiB final .so, -O2 = 5.53 MiB, both without
    # CONFIG_SMALL. -O2 keeps the H.264 fast paths and only loses mostly-cold
    # C DSP fallback code the asm implementations override at runtime.
    $OptFlags = "-O2"
}

$allArgs = @($commonArgs + $abiArgs + $profileArgs)
if (![string]::IsNullOrWhiteSpace($OptFlags)) {
    $allArgs += "--optflags=$OptFlags"
}
$effectiveOptFlags = "default (-O3)"
if (![string]::IsNullOrWhiteSpace($OptFlags)) {
    $effectiveOptFlags = $OptFlags
}
$configureCommand = "./configure " + (($allArgs | ForEach-Object { Quote-BashArg $_ }) -join " ")

# Windows-host fix for ARM/aarch64 preprocessed assembly (.S): NTFS is
# case-insensitive, so GNU make can match its built-in "%.o: %.s" rule for
# FFmpeg's ".S" sources instead of the C-preprocessing rule. That built-in rule
# runs $(AS) without the preprocessor, so `#include ".../asm.S"`, function/endfunc
# macros and NEON constants are never expanded and every aarch64 NEON object
# fails to assemble. Appending this ASFLAGS line makes the assembler invocation
# preprocess .S sources too. It is a no-op for x86_64 (asm goes through nasm via
# X86ASMFLAGS, ASFLAGS is unused) and for normal (non-case-insensitive) hosts.
$asmPreprocessPatch = "printf '\nASFLAGS += -x assembler-with-cpp\n' >> ffbuild/config.mak"

$buildSteps = @(
    "set -e",
    "export PATH=$(Quote-BashArg $bashHostBin):`$PATH",
    "cd $(Quote-BashArg $bashSourceDir)",
    "if [ -f ffbuild/config.mak ]; then make distclean; fi",
    $configureCommand,
    $asmPreprocessPatch,
    "make -j$Jobs",
    "make install"
)
$buildScript = $buildSteps -join " && "

if ($PrintOnly) {
    $buildScript
    exit 0
}

if ($Clean -and (Test-Path -LiteralPath $resolvedInstallDir)) {
    Remove-Item -LiteralPath $resolvedInstallDir -Recurse -Force
}
if (!(Test-Path -LiteralPath $resolvedInstallDir)) {
    New-Item -ItemType Directory -Path $resolvedInstallDir | Out-Null
}

& $BashExe -lc $buildScript
if ($LASTEXITCODE -ne 0) {
    throw "Android FFmpeg build failed for $Abi with exit code $LASTEXITCODE"
}

$requiredOutputs = @(
    (Join-Path $resolvedInstallDir "include\libavcodec\avcodec.h"),
    (Join-Path $resolvedInstallDir "lib\libavformat.a"),
    (Join-Path $resolvedInstallDir "lib\libavcodec.a"),
    (Join-Path $resolvedInstallDir "lib\libswscale.a"),
    (Join-Path $resolvedInstallDir "lib\libavutil.a")
)
foreach ($requiredOutput in $requiredOutputs) {
    if (!(Test-Path -LiteralPath $requiredOutput)) {
        throw "Android FFmpeg output missing after build: $requiredOutput"
    }
}

$archiveBytes = (Get-Item -LiteralPath ($requiredOutputs | Select-Object -Skip 1) |
    Measure-Object -Property Length -Sum).Sum
$archiveMiB = [Math]::Round($archiveBytes / 1MB, 2)
"Android FFmpeg static SDK ready: $resolvedInstallDir ($archiveMiB MiB archives, abi=$Abi, api=$ApiLevel, profile=$Profile, optflags=$effectiveOptFlags)"
