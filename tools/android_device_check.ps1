# Real-device acceptance + pause/resume (EGL context loss) validation for IVideo.
#
#   pwsh -File tools/android_device_check.ps1 [-Serial 10AG840FKR0098N] [-ApkPath ...]
#
# What it does:
#   1. install -r the APK (retries once; some vivo devices ask for on-device approval)
#   2. launch RunnerActivity, then poll `adb logcat -d --pid=<game pid>` for
#      IVIDEO_TEST_PASS / IVIDEO_TEST_FAIL (app logs can be pushed out of the
#      default ring buffer by system spam, so the per-pid dump is the reliable way
#      to see the game's lines; the device log buffer is raised to 8 MB first)
#   3. press HOME (Android destroys the GLSurfaceView EGL context when the app is
#      backgrounded) and bring the activity back: the lock-screen style
#      context-loss path the GLES backend must recover from
#   4. wait, dump the per-pid log again and print interesting lines, force-stop
param(
    [string]$Serial = "10AG840FKR0098N",
    [string]$ApkPath = "",
    [string]$Package = "com.teammio.ivideo",
    [string]$Activity = "com.teammio.ivideo/.RunnerActivity",
    [int]$PassTimeoutSeconds = 60,
    [int]$ResumeWaitSeconds = 12,
    [switch]$SkipInstall
)

$ErrorActionPreference = "Stop"
$repo = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot ".."))
$adb = "D:\Android\Sdk\platform-tools\adb.exe"
$stamp = Get-Date -Format "yyyyMMdd-HHmmss"
$outDir = Join-Path $repo "out\android\device-check-$stamp"
New-Item -ItemType Directory -Force -Path $outDir | Out-Null

if (!$ApkPath) {
    $ApkPath = Join-Path $repo "out\android\IVideo.apk"
}
Write-Host "[INFO] device=$Serial apk=$ApkPath"

if (!$SkipInstall) {
    & $adb -s $Serial install -r $ApkPath 2>&1 | Tee-Object -FilePath (Join-Path $outDir "install.log")
    if ($LASTEXITCODE -ne 0) {
        Write-Host "[WARN] install failed (device approval?); retrying once after 8 s"
        Start-Sleep -Seconds 8
        & $adb -s $Serial install -r $ApkPath 2>&1 | Tee-Object -FilePath (Join-Path $outDir "install-retry.log")
        if ($LASTEXITCODE -ne 0) { throw "install failed twice" }
    }
}

# Bigger ring buffer so the game's verbose native logging survives until the dump.
& $adb -s $Serial logcat -G 8M 2>$null | Out-Null
& $adb -s $Serial logcat -c 2>$null | Out-Null
& $adb -s $Serial shell am force-stop $Package 2>$null | Out-Null
& $adb -s $Serial shell am start -W -n $Activity 2>&1 | Tee-Object -FilePath (Join-Path $outDir "launch.log")

$appPid = ""
$deadline = (Get-Date).AddSeconds(10)
while (((Get-Date) -lt $deadline) -and [string]::IsNullOrWhiteSpace($appPid)) {
    Start-Sleep -Milliseconds 500
    $appPid = (& $adb -s $Serial shell pidof $Package 2>$null | Out-String).Trim()
}
if ([string]::IsNullOrWhiteSpace($appPid)) { throw "game process did not start" }
Write-Host "[INFO] game pid=$appPid"

$deadline = (Get-Date).AddSeconds($PassTimeoutSeconds)
$marker = ""
while ((Get-Date) -lt $deadline) {
    Start-Sleep -Milliseconds 800
    $snap = & $adb -s $Serial logcat -d --pid=$appPid 2>$null
    if ($snap | Select-String -Pattern "IVIDEO_TEST_PASS") { $marker = "PASS"; break }
    if ($snap | Select-String -Pattern "IVIDEO_TEST_FAIL") { $marker = "FAIL"; break }
}
Write-Host "[INFO] test marker: $marker"
& $adb -s $Serial logcat -d --pid=$appPid 2>$null | Out-File -Encoding utf8 (Join-Path $outDir "logcat-before-pause.txt")

# Pause/resume: HOME then bring the task back (GL context loss path).
Write-Host "[INFO] HOME -> resume (EGL context loss simulation)"
& $adb -s $Serial shell input keyevent 3 2>&1 | Out-Null
Start-Sleep -Seconds 4
& $adb -s $Serial shell am start -W -n $Activity 2>&1 | Tee-Object -FilePath (Join-Path $outDir "relaunch.log")
Start-Sleep -Seconds $ResumeWaitSeconds

$afterPid = (& $adb -s $Serial shell pidof $Package 2>$null | Out-String).Trim()
Write-Host "[INFO] pid after resume='$afterPid'"
& $adb -s $Serial logcat -d --pid=$appPid 2>$null | Out-File -Encoding utf8 (Join-Path $outDir "logcat-after-resume.txt")
& $adb -s $Serial logcat -d -b crash 2>$null | Out-File -Encoding utf8 (Join-Path $outDir "logcat-crash.txt")
& $adb -s $Serial shell am force-stop $Package 2>$null | Out-Null

$all = @()
foreach ($name in @("logcat-before-pause.txt", "logcat-after-resume.txt")) {
    $p = Join-Path $outDir $name
    if (Test-Path $p) { $all += Get-Content $p }
}
$interesting = $all | Select-String -Pattern "IVIDEO_TEST|IVideoGLES|IVideoDBG.*(context|rebuild|bindCurrentTargetOutput|presentFrame #)|FATAL|UnsatisfiedLink"
$interesting | Out-File -Encoding utf8 (Join-Path $outDir "interesting.txt")

Write-Host ""
Write-Host "=== test / GL / context-loss lines ==="
$interesting | Select-Object -Last 90 | ForEach-Object { $_.Line }
Write-Host ""
Write-Host "marker=$marker dir=$outDir"
if ($marker -eq "PASS") { exit 0 }
exit 2
