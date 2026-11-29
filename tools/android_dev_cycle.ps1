# Fast Android dev cycle for the IVideo extension (Lead workflow).
#
#   pwsh -File tools/android_dev_cycle.ps1               # rebuild .so + APK, install, run, capture
#   pwsh -File tools/android_dev_cycle.ps1 -SkipSo       # reuse the current libIVideo.so
#   pwsh -File tools/android_dev_cycle.ps1 -SkipBuild    # reuse the newest APK
#   pwsh -File tools/android_dev_cycle.ps1 -NoRun        # build + install only
#
# Pipeline:
#   1. tools/build_android_single_so.ps1 -Abis x86_64 (single stripped libIVideo.so,
#      static FFmpeg baseline SDK under vendor/ffmpeg/android-static/x86_64)
#   2. tools/gm_android.ps1 -Action build (Igor Package -> APK under out\android)
#   3. adb setprop debug.ivideo.log 1 / debug.ivideo.gles 1 (native diagnostics to
#      logcat tags IVideoDBG / IVideoGLES; debug.ivideo.gles=0 forces the CPU path)
#   4. install, clear logcat, launch RunnerActivity, poll for the test markers
#      IVIDEO_TEST_PASS / IVIDEO_TEST_FAIL / fatal crash, dump the full logcat and
#      stop the package.
#
# Everything lands under out\android\devcycle-<timestamp>\ (build + run logs).
param(
    [string]$Serial = "emulator-5554",
    [string]$Abi = "x86_64",
    [switch]$SkipSo,
    [switch]$SkipBuild,
    [switch]$NoInstall,
    [switch]$NoRun,
    [switch]$ForceCpu,
    [int]$WaitSeconds = 40,
    [string]$ApkPath = "",
    # Optional 1080p60 clip staged into the app's save directory so the test's
    # performance stage can measure the presentation path at 1080p
    # (e.g. -PerfClip bench\media\1080p60.mp4). Requires a rooted emulator/device
    # because the file is copied into /data/data/<package>/files.
    [string]$PerfClip = "",
    [int]$PerfSteps = 240
)

$ErrorActionPreference = "Stop"
$repo = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot ".."))
$adb = "D:\Android\Sdk\platform-tools\adb.exe"
$package = "com.teammio.ivideo"
$activity = "$package/.RunnerActivity"
$stamp = Get-Date -Format "yyyyMMdd-HHmmss"
$outDir = Join-Path $repo "out\android\devcycle-$stamp"
New-Item -ItemType Directory -Force -Path $outDir | Out-Null

function Invoke-Step([string]$Name, [scriptblock]$Body) {
    $log = Join-Path $outDir "$Name.log"
    $start = Get-Date
    $code = 0
    try {
        & $Body *> $log
        $code = $LASTEXITCODE
        if ($null -eq $code) { $code = 0 }
    } catch {
        $_ | Out-String | Add-Content $log
        $code = 1
    }
    $seconds = [Math]::Round(((Get-Date) - $start).TotalSeconds, 1)
    if ($code -ne 0) {
        Write-Host "[FAIL] $Name ($seconds s) - see $log"
        Get-Content $log -Tail 25
        exit $code
    }
    Write-Host "[PASS] $Name ($seconds s)"
}

# GameMaker's gm-cli does not always exit after the APK has been produced
# ("Igor complete." is logged but the node/gm-cli process tree keeps running).
# Watch the output APK instead of the process exit: once the APK is newer than
# the start of this step, kill the hung process tree and treat the build as
# successful when the file exists. This makes the dev loop deterministic.
function Invoke-GmAndroidPackage([string]$ApkTarget, [int]$TimeoutSeconds = 300) {
    $log = Join-Path $outDir "apk.log"
    $start = Get-Date
    $before = if (Test-Path $ApkTarget) { (Get-Item $ApkTarget).LastWriteTimeUtc } else { [datetime]::MinValue }
    $pwshPath = (Get-Process -Id $PID).Path
    $psi = Start-Process -FilePath $pwshPath -NoNewWindow -PassThru `
        -ArgumentList @("-NoProfile", "-File", (Join-Path $repo "tools\gm_android.ps1"), "-Action", "package") `
        -RedirectStandardOutput $log -RedirectStandardError "$log.err"
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    $produced = $false
    while ((Get-Date) -lt $deadline) {
        Start-Sleep -Milliseconds 1500
        if (Test-Path $ApkTarget) {
            $now = (Get-Item $ApkTarget).LastWriteTimeUtc
            if ($now -gt $before -and ((Get-Date) - $now).TotalSeconds -gt 3) {
                $produced = $true
                break
            }
        }
        if ($psi.HasExited) { break }
    }
    if (!$psi.HasExited) {
        # gm-cli hang after a successful build is expected; terminate the tree.
        & taskkill /T /F /PID $psi.Id 2>$null | Out-Null
        $psi.WaitForExit(10000) | Out-Null
    }
    if (!$produced -and (Test-Path $ApkTarget)) {
        $after = (Get-Item $ApkTarget).LastWriteTimeUtc
        $produced = $after -gt $before
    }
    $seconds = [Math]::Round(((Get-Date) - $start).TotalSeconds, 1)
    if (!$produced) {
        Write-Host "[FAIL] apk ($seconds s) - no new APK; see $log"
        Get-Content $log -Tail 30
        exit 1
    }
    Write-Host "[PASS] apk ($seconds s)"
}

# 1) single .so
if (!$SkipSo) {
    Invoke-Step "so-x86_64" {
        & pwsh -NoProfile -File (Join-Path $repo "tools\build_android_single_so.ps1") `
            -Abis $Abi -SkipFFmpegBuild -SkipExtgen
    }
} else {
    Write-Host "[SKIP] so build"
}

# 2) APK
if (!$SkipBuild) {
    $targetApk = if ($ApkPath) { $ApkPath } else { Join-Path $repo "out\android\IVideo.apk" }
    Invoke-GmAndroidPackage -ApkTarget $targetApk
} else {
    Write-Host "[SKIP] apk build"
}

if (!$ApkPath) {
    $newest = Get-ChildItem (Join-Path $repo "out\android") -Filter "*.apk" |
        Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if ($null -eq $newest) { throw "no APK found under out\android" }
    $ApkPath = $newest.FullName
}
Write-Host "[INFO] apk=$ApkPath ($([math]::Round((Get-Item $ApkPath).Length / 1MB, 2)) MiB)"

if ($NoInstall) { exit 0 }

# 3) diagnostics properties + install
& $adb -s $Serial shell setprop debug.ivideo.log 1 2>$null | Out-Null
if ($ForceCpu) {
    & $adb -s $Serial shell setprop debug.ivideo.gles 0 2>$null | Out-Null
} else {
    & $adb -s $Serial shell setprop debug.ivideo.gles 1 2>$null | Out-Null
}
& $adb -s $Serial shell setprop debug.ivideo.gles_perf 1 2>$null | Out-Null
& $adb -s $Serial uninstall $package 2>&1 | Out-File (Join-Path $outDir "uninstall.log")
& $adb -s $Serial install -r $ApkPath 2>&1 | Tee-Object -FilePath (Join-Path $outDir "install.log")
if ($LASTEXITCODE -ne 0) {
    Write-Host "[FAIL] adb install"
    exit 1
}
Write-Host "[PASS] install"

# Optional 1080p60 performance clip. Two staging routes:
#  * rooted device/emulator: copy into /data/data/<package>/files (game_save_id)
#  * unrooted device:        push into /sdcard/Android/data/<package>/files and
#                            let the GML test probe that absolute path too.
if ($PerfClip) {
    if (!(Test-Path -LiteralPath $PerfClip)) { throw "perf clip not found: $PerfClip" }
    $isRoot = ((& $adb -s $Serial shell id 2>$null) -match 'uid=0')
    $staged = $false
    if ($isRoot) {
        & $adb -s $Serial push $PerfClip "/sdcard/Download/ivideo-perf.mp4" 2>&1 | Out-Null
        if ($LASTEXITCODE -eq 0) {
            $filesDir = "/data/data/$package/files"
            $stageCmd = "cp /sdcard/Download/ivideo-perf.mp4 $filesDir/perf-1080p60.mp4 && chown `$(stat -c %u:%g $filesDir) $filesDir/perf-1080p60.mp4 && chmod 600 $filesDir/perf-1080p60.mp4 && ls -l $filesDir/perf-1080p60.mp4"
            $staged = [bool](& $adb -s $Serial shell $stageCmd 2>&1)
        }
    }
    if (!$staged) {
        $external = "/sdcard/Android/data/$package/files"
        & $adb -s $Serial shell "mkdir -p $external" 2>&1 | Out-Null
        & $adb -s $Serial push $PerfClip "$external/perf-1080p60.mp4" 2>&1 | Out-Null
        $staged = ($LASTEXITCODE -eq 0)
    }
    if ($staged) { Write-Host "[PASS] perf clip staged: $PerfClip" }
    else { Write-Host "[WARN] could not stage perf clip - the test will skip the 1080p perf stage" }
}

if ($NoRun) { exit 0 }

# 4) launch + poll
& $adb -s $Serial logcat -c 2>$null | Out-Null
& $adb -s $Serial shell am start -W -n $activity 2>&1 | Tee-Object -FilePath (Join-Path $outDir "launch.log")

$deadline = (Get-Date).AddSeconds($WaitSeconds)
$marker = $null
while ((Get-Date) -lt $deadline) {
    Start-Sleep -Milliseconds 700
    $snapshot = & $adb -s $Serial logcat -d -s yoyo:V IVideoGLES:V IVideoDBG:V DEBUG:V AndroidRuntime:E libc:F 2>$null
    $pass = $snapshot | Select-String -Pattern "IVIDEO_TEST_PASS"
    $fail = $snapshot | Select-String -Pattern "IVIDEO_TEST_FAIL"
    $crash = $snapshot | Select-String -Pattern "Fatal signal|FATAL EXCEPTION|UnsatisfiedLinkError"
    if ($pass) { $marker = "PASS"; break }
    if ($fail) { $marker = "FAIL"; break }
    if ($crash) { $marker = "CRASH"; break }
}

& $adb -s $Serial logcat -d 2>$null | Out-File -Encoding utf8 (Join-Path $outDir "logcat-full.txt")
& $adb -s $Serial shell am force-stop $package 2>$null | Out-Null

$full = Get-Content (Join-Path $outDir "logcat-full.txt")
$interesting = $full | Select-String -Pattern "IVIDEO_TEST|IVideoGLES|IVideoDBG|Fatal signal|FATAL EXCEPTION|UnsatisfiedLinkError"
$interesting | Out-File -Encoding utf8 (Join-Path $outDir "logcat-interesting.txt")

Write-Host ""
Write-Host "=== interesting log lines ($($outDir)) ==="
$interesting | Select-Object -Last 80 | ForEach-Object { $_.Line }
Write-Host ""
Write-Host "marker=$marker dir=$outDir"
if ($marker -eq "PASS") { exit 0 }
if ($null -eq $marker) { Write-Host "[WARN] no test marker within $WaitSeconds s"; exit 3 }
exit 2
