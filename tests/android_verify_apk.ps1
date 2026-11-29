# Offline APK verification for the IVideo GameMaker Android build.
#
#   pwsh -File tests/android_verify_apk.ps1
#   pwsh -File tests/android_verify_apk.ps1 -ApkPath out\android\IVideo.apk -Abis arm64-v8a,armeabi-v7a,x86_64
#   pwsh -File tests/android_verify_apk.ps1 -RequireExtensionLib      # fail if any ABI lacks libIVideo.so
#
# Checks (no emulator, no build, read-only):
#   * APK is a valid zip and reports size / sha256
#   * per-ABI native lib inventory (libyoyo.so runner + libIVideo.so extension)
#   * every packaged .so has 16 KB aligned PT_LOAD segments (llvm-readelf from the Android NDK)
#   * APK signature (apksigner verify --print-certs) when build-tools are available
#   * package id / min-target SDK via aapt2 dump badging when available
#
# Exit code 0 = PASS, 1 = FAIL. Writes nothing outside the console.
param(
    [string]$ApkPath = "",
    [string]$Package = "com.teammio.ivideo",
    [string[]]$Abis = @("arm64-v8a", "armeabi-v7a", "x86_64"),
    [switch]$RequireExtensionLib,
    [string]$SdkPath = "D:\android\sdk",
    [string]$NdkPath = "D:\Android\Sdk\ndk\30.0.15729638",
    [string]$JdkPath = "D:\Program Files\Android\Android Studio\jbr",
    [string]$RepoRoot = ""
)

$ErrorActionPreference = "Stop"
if ([string]::IsNullOrWhiteSpace($RepoRoot)) { $RepoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot "..")) }
if ([string]::IsNullOrWhiteSpace($ApkPath)) { $ApkPath = Join-Path $RepoRoot "out\android\IVideo.apk" }
if (![IO.Path]::IsPathRooted($ApkPath)) { $ApkPath = Join-Path $RepoRoot $ApkPath }
$ApkPath = [IO.Path]::GetFullPath($ApkPath)

$script:Failures = @()
$script:Warnings = @()
function Ok([string]$m) { Write-Host "[PASS] $m" }
function Warn([string]$m) { Write-Host "[WARN] $m"; $script:Warnings += $m }
function Bad([string]$m) { Write-Host "[FAIL] $m"; $script:Failures += $m }

if (!(Test-Path -LiteralPath $ApkPath)) { Bad "APK not found: $ApkPath"; exit 1 }
Add-Type -AssemblyName System.IO.Compression.FileSystem
$apkItem = Get-Item -LiteralPath $ApkPath
$sha = (Get-FileHash -LiteralPath $ApkPath -Algorithm SHA256).Hash
Write-Host "APK: $($apkItem.FullName)"
Write-Host "size: $($apkItem.Length) bytes ($([Math]::Round($apkItem.Length/1MB,2)) MiB)"
Write-Host "sha256: $sha"

# --- zip + native lib inventory -------------------------------------------
$libs = @()
try {
    $zip = [System.IO.Compression.ZipFile]::OpenRead($ApkPath)
    try {
        foreach ($entry in $zip.Entries) {
            if ($entry.FullName -match '^lib/([^/]+)/(.+\.so)$') {
                $libs += [PSCustomObject]@{ Abi = $Matches[1]; Name = $Matches[2]; Entry = $entry.FullName; Size = $entry.Length }
            }
        }
    } finally { $zip.Dispose() }
    Ok "APK is a valid zip with $($libs.Count) native lib entries"
} catch {
    Bad "APK zip is invalid: $($_.Exception.Message)"
    exit 1
}

$problems = $false
foreach ($abi in $Abis) {
    $abiLibs = @($libs | Where-Object { $_.Abi -eq $abi })
    $hasExtension = @($abiLibs | Where-Object { $_.Name -eq "libIVideo.so" }).Count -gt 0
    $hasRunner = @($abiLibs | Where-Object { $_.Name -eq "libyoyo.so" }).Count -gt 0
    if ($abiLibs.Count -eq 0) {
        if ($RequireExtensionLib) { Bad "ABI $abi has no native libs"; $problems = $true } else { Warn "ABI $abi has no native libs" }
        continue
    }
    if (!$hasRunner) { Bad "ABI $abi is missing the GameMaker runner lib libyoyo.so"; $problems = $true }
    if (!$hasExtension) {
        if ($RequireExtensionLib) { Bad "ABI $abi is missing libIVideo.so (extension not built for this ABI)"; $problems = $true }
        else { Warn "ABI $abi is missing libIVideo.so (that device ABI would throw UnsatisfiedLinkError on System.loadLibrary(""IVideo""))" }
    }
    foreach ($lib in $abiLibs) {
        Write-Host ("       {0,-12} {1,-16} {2,12:N0} bytes" -f $abi, $lib.Name, $lib.Size)
    }
}
if (!$problems) { Ok "native lib inventory matches -Abis $($Abis -join ',')" }

# --- 16 KB page alignment -------------------------------------------------
$readelf = Join-Path $NdkPath "toolchains\llvm\prebuilt\windows-x86_64\bin\llvm-readelf.exe"
if (!(Test-Path -LiteralPath $readelf)) {
    Warn "llvm-readelf not found at $readelf; skipping 16 KB alignment check"
} else {
    $temp = Join-Path ([IO.Path]::GetTempPath()) ("ivideo-verify-" + [Guid]::NewGuid().ToString("N"))
    New-Item -ItemType Directory -Path $temp -Force | Out-Null
    try {
        $zip = [System.IO.Compression.ZipFile]::OpenRead($ApkPath)
        try {
            $allPag16 = $true
            foreach ($entry in ($zip.Entries | Where-Object { $_.FullName -match '^lib/[^/]+/.+\.so$' })) {
                $dest = Join-Path $temp ($entry.FullName -replace '/', '\')
                New-Item -ItemType Directory -Path (Split-Path -Parent $dest) -Force | Out-Null
                [System.IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $dest, $true)
                $aligns = @()
                $headers = @(& $readelf --wide --program-headers $dest 2>&1)
                $readelfOk = ($LASTEXITCODE -eq 0)
                foreach ($line in @($headers | Select-String -Pattern '^\s*LOAD')) {
                    $parts = ($line.Line -split '\s+') | Where-Object { $_ -ne '' }
                    $aligns += $parts[-1]
                }
                # No PT_LOAD headers (or a failed readelf invocation) cannot pass.
                $is16 = $readelfOk -and ($aligns.Count -gt 0)
                foreach ($align in $aligns) {
                    if ($align -match '^0x([0-9a-fA-F]+)$' -and [Convert]::ToInt64($Matches[1], 16) -ge 0x4000) { continue }
                    $is16 = $false
                }
                if ($is16) {
                    Ok ("16KB-PAGE-OK {0} (LOAD aligns {1})" -f $entry.FullName, (($aligns | Select-Object -Unique) -join ','))
                } else {
                    Bad ("{0} is not 16 KB aligned (LOAD aligns {1})" -f $entry.FullName, (($aligns | Select-Object -Unique) -join ','))
                    $allPag16 = $false
                }
            }
        } finally { $zip.Dispose() }
    } finally {
        Remove-Item -LiteralPath $temp -Recurse -Force -ErrorAction SilentlyContinue
    }
}

# --- signature ------------------------------------------------------------
$apksigner = ""
$buildTools = Join-Path $SdkPath "build-tools"
if (Test-Path -LiteralPath $buildTools) {
    $bt = Get-ChildItem -LiteralPath $buildTools -Directory | Sort-Object Name -Descending | Select-Object -First 1
    if ($bt) {
        $candidate = Join-Path $bt.FullName "apksigner.bat"
        if (Test-Path -LiteralPath $candidate) { $apksigner = $candidate }
    }
}
if ([string]::IsNullOrWhiteSpace($apksigner)) {
    Warn "apksigner not found; skipping signature check"
} else {
    $env:JAVA_HOME = $JdkPath
    $sig = & $apksigner verify --print-certs $ApkPath 2>&1
    if ($LASTEXITCODE -eq 0) {
        $cert = @($sig | Select-String -Pattern 'certificate DN:') | Select-Object -First 1
        Ok "APK signature verifies ($($cert.Line.Trim()))"
    } else {
        Bad "apksigner verify failed: $(($sig | Select-Object -First 3) -join ' ')"
    }
}

# --- package identity (aapt2) --------------------------------------------
$aapt2 = Join-Path $SdkPath "build-tools\37.0.0\aapt2.exe"
if (!(Test-Path -LiteralPath $aapt2)) {
    $bt2 = Get-ChildItem -LiteralPath (Join-Path $SdkPath "build-tools") -Directory -ErrorAction SilentlyContinue | Sort-Object Name -Descending | Select-Object -First 1
    if ($bt2) { $aapt2 = Join-Path $bt2.FullName "aapt2.exe" }
}
if (!(Test-Path -LiteralPath $aapt2)) {
    Warn "aapt2 not found; skipping package identity check"
} else {
    $badging = & $aapt2 dump badging $ApkPath 2>&1
    if ($LASTEXITCODE -eq 0) {
        $pkgLine = @($badging | Select-String -Pattern "package: name='([^']+)'" | Select-Object -First 1)
        $sdkLine = @($badging | Select-String -Pattern "sdkVersion:'([^']+)'" | Select-Object -First 1)
        if ($pkgLine -and $pkgLine.Line -match "name='([^']+)'") {
            $apkPackage = $Matches[1]
            if ($apkPackage -eq $Package) { Ok "package id is $apkPackage" } else { Bad "package id is '$apkPackage', expected '$Package'" }
        } else { Warn "could not read package id from aapt2 output" }
        if ($sdkLine) { Write-Host "       $($sdkLine.Line.Trim())" }
    } else {
        Warn "aapt2 dump badging failed"
    }
}

# --- summary --------------------------------------------------------------
Write-Host ""
if ($script:Warnings.Count -gt 0) { Write-Host "warnings: $($script:Warnings.Count)" }
if ($script:Failures.Count -gt 0) {
    Write-Host "[FAIL] android-verify-apk ($($script:Failures.Count) failure(s))"
    exit 1
}
Write-Host "[PASS] android-verify-apk"
exit 0
