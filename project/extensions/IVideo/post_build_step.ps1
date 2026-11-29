# GameMaker copies every AndroidSource/libs ABI and retains old elibs files.
# Run after asset compilation, using the selected configuration's actual flags.
[CmdletBinding()]
param(
    [string]$ExtensionRoot,
    [string]$CacheRoot = $env:YYtempFolder
)
$ErrorActionPreference = 'Stop'
if ($env:YYPLATFORM_name -ne 'Android') { return }
if (-not $ExtensionRoot) { $ExtensionRoot = $PSScriptRoot }
$extensionDirectory = (Resolve-Path -LiteralPath $ExtensionRoot).Path
$androidSource = Join-Path $extensionDirectory 'AndroidSource'
$activeRoot = Join-Path $androidSource 'libs'
$parkedRoot = Join-Path $androidSource 'libs-disabled'
if (-not $CacheRoot -and $env:YYoutputFolder) {
    $CacheRoot = Split-Path -Parent $env:YYoutputFolder
}
if (-not $CacheRoot -or -not (Test-Path -LiteralPath $CacheRoot -PathType Container)) {
    throw 'IVideo Android hook requires the GameMaker cache directory (YYtempFolder).'
}
$cacheDirectory = (Resolve-Path -LiteralPath $CacheRoot).Path
$cachedAndroid = Join-Path $cacheDirectory 'android'

function Move-IVideoLibrary {
    param([string]$Source, [string]$Destination, [string]$SourceRoot, [string]$DestinationRoot)
    if (-not (Test-Path -LiteralPath $Source -PathType Leaf)) { return }
    $resolvedSource = (Resolve-Path -LiteralPath $Source).Path
    $sourcePrefix = (Resolve-Path -LiteralPath $SourceRoot).Path.TrimEnd('\', '/') + [IO.Path]::DirectorySeparatorChar
    $destinationPath = [IO.Path]::GetFullPath($Destination)
    $destinationPrefix = [IO.Path]::GetFullPath($DestinationRoot).TrimEnd('\', '/') + [IO.Path]::DirectorySeparatorChar
    if (-not $resolvedSource.StartsWith($sourcePrefix, [StringComparison]::OrdinalIgnoreCase) -or
        -not $destinationPath.StartsWith($destinationPrefix, [StringComparison]::OrdinalIgnoreCase) -or
        [IO.Path]::GetFileName($resolvedSource) -ne 'libIVideo.so' -or
        [IO.Path]::GetFileName($destinationPath) -ne 'libIVideo.so') {
        throw "IVideo refused unexpected generated library paths: $resolvedSource -> $destinationPath"
    }
    New-Item -ItemType Directory -Path (Split-Path -Parent $destinationPath) -Force | Out-Null
    Move-Item -LiteralPath $resolvedSource -Destination $destinationPath -Force
}

$architectureOptions = [ordered]@{
    'arm64-v8a' = 'YYPLATFORM_option_android_arch_arm64'
    'armeabi-v7a' = 'YYPLATFORM_option_android_arch_armv7'
    'x86_64' = 'YYPLATFORM_option_android_arch_x86_64'
}
foreach ($abi in $architectureOptions.Keys) {
    $optionValue = [Environment]::GetEnvironmentVariable($architectureOptions[$abi])
    if ($optionValue -notin @('True', 'False', '1', '0')) {
        throw "IVideo Android hook received an invalid architecture flag: $($architectureOptions[$abi])"
    }
    $enabled = $optionValue -in @('True', '1')
    $activeLibrary = Join-Path $activeRoot "$abi/libIVideo.so"
    $parkedLibrary = Join-Path $parkedRoot "$abi/libIVideo.so"
    if ($enabled) {
        if (-not (Test-Path -LiteralPath $activeLibrary -PathType Leaf)) {
            Move-IVideoLibrary $parkedLibrary $activeLibrary $parkedRoot $activeRoot
        }
        if (-not (Test-Path -LiteralPath $activeLibrary -PathType Leaf)) {
            throw "IVideo Android library for enabled ABI $abi is missing; build it with tools/build_android.ps1 -StageProject."
        }
        Write-Output "[IVideo] Android ABI $abi enabled"
    } else {
        Move-IVideoLibrary $activeLibrary $parkedLibrary $activeRoot $parkedRoot
        # Do not touch another extension's libraries. Park only our stale file;
        # Gradle will rebuild its merged/stripped outputs from the changed elibs.
        if (Test-Path -LiteralPath $cachedAndroid -PathType Container) {
            foreach ($configuration in Get-ChildItem -LiteralPath $cachedAndroid -Directory) {
                foreach ($package in Get-ChildItem -LiteralPath $configuration.FullName -Directory) {
                    $cachedLibrary = Join-Path $package.FullName "elibs/$abi/libIVideo.so"
                    $parkedCache = Join-Path $cacheDirectory "ivideo-disabled-libs/$($configuration.Name)/$($package.Name)/$abi/libIVideo.so"
                    Move-IVideoLibrary $cachedLibrary $parkedCache $cachedAndroid (Join-Path $cacheDirectory 'ivideo-disabled-libs')
                }
            }
        }
        Write-Output "[IVideo] Android ABI $abi disabled; source and stale elibs parked"
    }
}
