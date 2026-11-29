# Probe the Android GLES backend's texture/colour path without editing the GML
# test: sets debug.ivideo.gles_debug and reads the runner test's layout-failure
# line (actual_rgba/expected_rgba) from logcat for each mode.
#
#   1 = solid red quad     : quad/FBO/readback sanity
#   2 = Y (luma) as grey   : Y upload + orientation
#   3 = U plane as grey    : U upload
#   4 = V plane as grey    : V upload
#   0 = normal colour conversion
#
# Usage: pwsh -File tools/android_gl_debug_probe.ps1 [-ApkPath <apk>] [-Serial emulator-5554]
param(
    [string]$Serial = "emulator-5554",
    [string]$ApkPath = "",
    [int[]]$Modes = @(1, 2, 3, 4),
    [string]$Package = "com.teammio.ivideo",
    [string]$Activity = "com.teammio.ivideo/.RunnerActivity"
)

$ErrorActionPreference = "Stop"
$repo = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot ".."))
$adb = "D:\Android\Sdk\platform-tools\adb.exe"
$stamp = Get-Date -Format "yyyyMMdd-HHmmss"
$outDir = Join-Path $repo "out\android\glprobe-$stamp"
New-Item -ItemType Directory -Force -Path $outDir | Out-Null

if (!$ApkPath) {
    $ApkPath = Get-ChildItem (Join-Path $repo "out\android") -Filter "*.apk" |
        Sort-Object LastWriteTime -Descending | Select-Object -First 1 -ExpandProperty FullName
}
Write-Host "[INFO] apk=$ApkPath"
& $adb -s $Serial uninstall $Package 2>&1 | Out-Null
& $adb -s $Serial install -r $ApkPath 2>&1 | Out-Null
if ($LASTEXITCODE -ne 0) { throw "install failed" }

foreach ($mode in $Modes) {
    & $adb -s $Serial shell setprop debug.ivideo.gles_debug $mode 2>$null | Out-Null
    & $adb -s $Serial logcat -c 2>$null | Out-Null
    & $adb -s $Serial shell am start -W -n $Activity 2>&1 | Out-Null
    Start-Sleep -Seconds 8
    & $adb -s $Serial shell am force-stop $Package 2>$null | Out-Null
    & $adb -s $Serial logcat -d 2>$null | Out-File -Encoding utf8 (Join-Path $outDir "mode-$mode-logcat.txt")
    $lines = Select-String -Path (Join-Path $outDir "mode-$mode-logcat.txt") -Pattern "first layout|limited layout|IVIDEO_TEST_PASS|IVIDEO_TEST_FAIL"
    Write-Host ""
    Write-Host "=== mode $mode ==="
    $lines | ForEach-Object { Write-Host $_.Line }
}
& $adb -s $Serial shell setprop debug.ivideo.gles_debug 0 2>$null | Out-Null
Write-Host ""
Write-Host "[INFO] logs in $outDir"
