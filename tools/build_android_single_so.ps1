param(
    [string]$FFmpegVersion = "n8.0.3",

    [ValidateSet("baseline", "mobile", "smoke")]
    [string]$Profile = "mobile",

    [ValidateSet("arm64-v8a", "armeabi-v7a", "x86_64")]
    [string[]]$Abis = @("arm64-v8a", "armeabi-v7a", "x86_64"),

    [string]$SourceDir = "",

    [string]$NdkDir = "",

    [ValidateRange(21, 99)]
    [int]$FFmpegApiLevel = 21,

    [ValidateRange(21, 99)]
    [int]$AndroidPlatform = 34,

    [string]$BashExe = "",

    [string]$CMakeExe = "",

    [string]$NinjaExe = "",

    [int]$Jobs = 0,

    [switch]$IgnoreGitProxy,

    [switch]$Clean,

    [switch]$RegenerateBindings,

    # Retained so existing local invocations do not break. Regeneration is opt-in.
    [switch]$SkipExtgen,

    [switch]$SkipFFmpegBuild
)

$ErrorActionPreference = "Stop"
$repoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot ".."))

function Resolve-FirstExistingPath {
    param([string[]]$Candidates)

    foreach ($candidate in $Candidates) {
        if (![string]::IsNullOrWhiteSpace($candidate) -and (Test-Path -LiteralPath $candidate)) {
            return [IO.Path]::GetFullPath($candidate)
        }
    }
    return ""
}

if ([string]::IsNullOrWhiteSpace($SourceDir)) {
    $SourceDir = Join-Path $repoRoot ".deps\ffmpeg-$FFmpegVersion"
}
$SourceDir = [IO.Path]::GetFullPath($SourceDir)

if ([string]::IsNullOrWhiteSpace($NdkDir)) {
    $ndkCandidates = @($env:ANDROID_NDK_ROOT, $env:ANDROID_NDK_HOME)
    $sdkCandidates = @(
        $env:ANDROID_SDK_ROOT,
        $env:ANDROID_HOME,
        "D:\android\sdk",
        "C:\android\sdk",
        (Join-Path ([Environment]::GetFolderPath("LocalApplicationData")) "Android\Sdk")
    )
    foreach ($sdkCandidate in $sdkCandidates) {
        if ([string]::IsNullOrWhiteSpace($sdkCandidate)) {
            continue
        }
        $ndkRoot = Join-Path $sdkCandidate "ndk"
        if (Test-Path -LiteralPath $ndkRoot) {
            $ndkCandidates += Get-ChildItem -LiteralPath $ndkRoot -Directory |
                Sort-Object Name -Descending |
                Select-Object -ExpandProperty FullName
        }
    }
    $NdkDir = Resolve-FirstExistingPath $ndkCandidates
}
if ([string]::IsNullOrWhiteSpace($NdkDir)) {
    throw "Android NDK not found; pass -NdkDir or set ANDROID_NDK_ROOT"
}
$NdkDir = [IO.Path]::GetFullPath($NdkDir)

if (!$SkipFFmpegBuild) {
    if ([string]::IsNullOrWhiteSpace($BashExe)) {
        $bashCommand = Get-Command bash -ErrorAction SilentlyContinue
        $BashExe = if ($null -ne $bashCommand) {
            $bashCommand.Source
        } else {
            Resolve-FirstExistingPath @(
                "D:\msys64\usr\bin\bash.exe",
                "C:\msys64\usr\bin\bash.exe",
                "D:\Program Files\Git\bin\bash.exe",
                "C:\Program Files\Git\bin\bash.exe"
            )
        }
    }
    if ([string]::IsNullOrWhiteSpace($BashExe)) {
        throw "Bash not found; pass -BashExe"
    }
}

if ([string]::IsNullOrWhiteSpace($CMakeExe)) {
    $cmakeCommand = Get-Command cmake -ErrorAction SilentlyContinue
    if ($null -eq $cmakeCommand) {
        throw "CMake not found; pass -CMakeExe"
    }
    $CMakeExe = $cmakeCommand.Source
}

if ([string]::IsNullOrWhiteSpace($NinjaExe)) {
    # A real ninja.exe is required: CMake's -DCMAKE_MAKE_PROGRAM cannot use the
    # depot_tools ninja.bat wrapper (it exits with "Could not find Ninja"), and
    # a stale wrapper earlier in PATH must not shadow the Visual Studio copy.
    $ninjaCandidates = @()
    $ninjaCommand = Get-Command ninja -ErrorAction SilentlyContinue
    if ($null -ne $ninjaCommand) {
        $ninjaCandidates += $ninjaCommand.Source
    }
    $ninjaCandidates += @(
        "D:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe",
        "C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe",
        "D:\Program Files\Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe",
        "C:\Program Files\Microsoft Visual Studio\2022\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja\ninja.exe"
    )
    foreach ($candidate in $ninjaCandidates) {
        if ([string]::IsNullOrWhiteSpace($candidate) -or !(Test-Path -LiteralPath $candidate)) {
            continue
        }
        if ($candidate -match '(?i)depot_tools|\.(bat|cmd|ps1)$') {
            continue
        }
        $version = & $candidate --version 2>$null
        if (($LASTEXITCODE -eq 0) -and ("$version" -match '^\d+\.\d+')) {
            $NinjaExe = [IO.Path]::GetFullPath($candidate)
            break
        }
    }
}
if ([string]::IsNullOrWhiteSpace($NinjaExe)) {
    throw "A working ninja.exe was not found; pass -NinjaExe <path-to-ninja.exe>"
}

$toolchainFile = Join-Path $NdkDir "build\cmake\android.toolchain.cmake"
$readElf = Join-Path $NdkDir "toolchains\llvm\prebuilt\windows-x86_64\bin\llvm-readelf.exe"
$requiredTools = @($CMakeExe, $NinjaExe, $toolchainFile, $readElf)
if (!$SkipFFmpegBuild) {
    $requiredTools += $BashExe
}
foreach ($requiredTool in $requiredTools) {
    if (!(Test-Path -LiteralPath $requiredTool)) {
        throw "Required Android single-library tool not found: $requiredTool"
    }
}

if (!$SkipFFmpegBuild -and !(Test-Path -LiteralPath $SourceDir)) {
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

$results = @()
foreach ($abi in $Abis) {
    $ffmpegRoot = Join-Path $repoRoot "vendor\ffmpeg\android-static\$abi"
    if (!$SkipFFmpegBuild) {
        $ffmpegBuildArgs = @{
            SourceDir = $SourceDir
            NdkDir = $NdkDir
            Abi = $abi
            InstallDir = $ffmpegRoot
            Profile = $Profile
            ApiLevel = $FFmpegApiLevel
            BashExe = $BashExe
            Jobs = $Jobs
        }
        if ($Clean) {
            $ffmpegBuildArgs.Clean = $true
        }
        & (Join-Path $repoRoot "vendor\ffmpeg\build_android_minimal.ps1") @ffmpegBuildArgs
    }

    $buildDir = Join-Path $repoRoot "out\build\android-$abi-single-so"
    $configureArgs = @(
        "-S", $repoRoot,
        "-B", $buildDir,
        "-G", "Ninja",
        "-DCMAKE_MAKE_PROGRAM=$NinjaExe",
        "-DCMAKE_TOOLCHAIN_FILE=$toolchainFile",
        "-DANDROID_ABI=$abi",
        "-DANDROID_PLATFORM=android-$AndroidPlatform",
        "-DANDROID_STL=c++_static",
        "-DCMAKE_BUILD_TYPE=Release",
        "-DEXT_ANDROID_OUTPUT_DIR=$repoRoot/project/extensions/IVideo/AndroidSource",
        "-DFFMPEG_ROOT=$ffmpegRoot",
        "-DIVIDEO_LINK_FFMPEG_STATIC=ON",
        "-DIVIDEO_BUNDLE_FFMPEG_RUNTIME=OFF"
    )
    if ($Clean) {
        $configureArgs += "--fresh"
    }

    & $CMakeExe @configureArgs
    if ($LASTEXITCODE -ne 0) {
        throw "Android single-library CMake configuration failed for $abi"
    }
    & $CMakeExe --build $buildDir --config Release
    if ($LASTEXITCODE -ne 0) {
        throw "Android single-library build failed for $abi"
    }

    $abiOutputDir = Join-Path $repoRoot "project\extensions\IVideo\AndroidSource\libs\$abi"
    foreach ($runtimeName in @(
        "libavutil.so",
        "libavcodec.so",
        "libavformat.so",
        "libswscale.so",
        "libswresample.so")) {
        $runtimePath = Join-Path $abiOutputDir $runtimeName
        if (Test-Path -LiteralPath $runtimePath) {
            Remove-Item -LiteralPath $runtimePath -Force
        }
    }

    $extensionLibraries = @(Get-ChildItem -LiteralPath $abiOutputDir -Filter "*.so")
    if ($extensionLibraries.Count -ne 1 -or $extensionLibraries[0].Name -ne "libIVideo.so") {
        $foundNames = ($extensionLibraries | Select-Object -ExpandProperty Name) -join ", "
        throw "Expected libIVideo.so to be the only $abi library; found: $foundNames"
    }

    $dynamicSection = & $readElf -d $extensionLibraries[0].FullName
    if ($LASTEXITCODE -ne 0) {
        throw "Could not inspect Android ELF dependencies for $abi"
    }
    $ffmpegDependency = $dynamicSection | Select-String -Pattern 'Shared library: \[(libav|libsw)'
    if ($null -ne $ffmpegDependency) {
        throw "Android $abi output still depends on a shared FFmpeg library: $ffmpegDependency"
    }

    $programHeaders = & $readElf -lW $extensionLibraries[0].FullName
    if ($LASTEXITCODE -ne 0) {
        throw "Could not inspect Android ELF program headers for $abi"
    }
    $loadSegments = @($programHeaders | Select-String -Pattern '^\s*LOAD\s')
    if ($loadSegments.Count -eq 0 -or @($loadSegments | Where-Object { $_.Line -notmatch '\s0x4000\s*$' }).Count -gt 0) {
        throw "Android $abi output must use 0x4000 (16 KB) alignment for every PT_LOAD segment"
    }

    $elfHeader = & $readElf -h $extensionLibraries[0].FullName
    if ($LASTEXITCODE -ne 0) {
        throw "Could not inspect Android ELF machine type for $abi"
    }
    $expectedMachine = switch ($abi) {
        "arm64-v8a" { "AArch64" }
        "armeabi-v7a" { "ARM" }
        "x86_64" { "X86-64" }
    }
    if ($null -eq ($elfHeader | Select-String -Pattern ('^\s*Machine:\s*(?:Advanced Micro Devices )?' + [regex]::Escape($expectedMachine) + '\s*$'))) {
        throw "Android $abi output has the wrong ELF machine type; expected $expectedMachine"
    }

    $dynamicSymbols = & $readElf --dyn-syms --wide $extensionLibraries[0].FullName
    if ($LASTEXITCODE -ne 0) {
        throw "Could not inspect Android ELF exports for $abi"
    }
    foreach ($requiredSymbol in @(
        "JNI_OnLoad",
        "Java_com_gamemaker_ExtensionCore_ExtBridge_IVideoBridge_nativeRegister")) {
        if ($null -eq ($dynamicSymbols | Select-String -SimpleMatch $requiredSymbol)) {
            throw "Android $abi output is missing required export: $requiredSymbol"
        }
    }

    $sizeMiB = [Math]::Round($extensionLibraries[0].Length / 1MB, 2)
    $results += [PSCustomObject]@{
        Abi = $abi
        Path = $extensionLibraries[0].FullName
        SizeBytes = $extensionLibraries[0].Length
        SizeMiB = $sizeMiB
        LoadAlignment = "0x4000"
    }
}

$results | Format-Table -AutoSize
$effectiveProfile = if ($SkipFFmpegBuild) { "prebuilt SDK under vendor/ffmpeg/android-static (canonical: mobile -O2)" } else { $Profile }
"Android single-library pipeline ready: profile=$effectiveProfile, FFmpeg=$FFmpegVersion, FFmpegApi=$FFmpegApiLevel, AndroidPlatform=$AndroidPlatform"
