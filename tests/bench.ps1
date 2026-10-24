# IVideo benchmark harness.
#
# Compiles the standalone bench GameMaker project against either the frozen
# pre-refactor baseline assets (bench/baseline/) or the current live tree, then
# runs every benchmark mode against the built .win via Runner.exe directly
# (fast, no Igor per-run overhead) while sampling Runner.exe CPU time.
#
# Results: bench/results/<tag>.json + bench/results/<tag>.md (+ raw per-mode JSON
# under bench/results/raw/<tag>/).
#
# Examples:
#   powershell -File tests/bench.ps1 -Tag baseline-pre-refactor -Assets baseline
#   powershell -File tests/bench.ps1 -Tag v2-refactor -Assets live -Build
#   powershell -File tests/bench.ps1 -Tag quick -Assets baseline -Modes "1080p60-single,probe"
#   powershell -File tests/bench.ps1 -Tag v2-cpu -Assets live -SkipSync -SkipCompile `
#       -EnvVars "IVIDEO_TEST_FORCE_CPU=1;IVIDEO_BENCH_GPU_STATUS=1"
param(
    [string]$Tag = "baseline-pre-refactor",
    [ValidateSet("baseline", "live")]
    [string]$Assets = "baseline",
    [string]$Modes = "all",
    [string]$Skip = "",
    [switch]$SkipExisting,
    [int]$Frames1080 = 300,
    [int]$Frames4K = 120,
    [int]$Warmup = 60,
    [switch]$SkipSync,
    [switch]$SkipCompile,
    [switch]$Build,
    [string]$BenchProject = "",
    [string]$ResultsDir = "",
    [hashtable]$Env = @{},
    # CLI-friendly form of -Env: "KEY=VALUE" entries (hashtables do not survive
    # `pwsh -File` argument marshalling).
    [string[]]$EnvVars = @(),
    [int]$TimeoutSeconds = 300
)

$ErrorActionPreference = "Stop"
# Accept both "A=1;B=2" (single CLI token, survives `pwsh -File`) and array input.
foreach ($entry in (($EnvVars -join ";") -split ";")) {
    if ([string]::IsNullOrWhiteSpace($entry)) { continue }
    $separator = $entry.IndexOf("=")
    if ($separator -lt 1) { throw "invalid -EnvVars entry (expected KEY=VALUE): $entry" }
    $Env[$entry.Substring(0, $separator).Trim()] = $entry.Substring($separator + 1).Trim()
}
$repoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot ".."))
$benchDir = Join-Path $repoRoot "bench"
$mediaDir = Join-Path $benchDir "media"
if ([string]::IsNullOrWhiteSpace($BenchProject)) {
    $BenchProject = Join-Path $benchDir "project\IVideoBench.yyp"
}
if (![IO.Path]::IsPathRooted($BenchProject)) {
    $BenchProject = Join-Path $repoRoot $BenchProject
}
$BenchProject = [IO.Path]::GetFullPath($BenchProject)
$benchProjectDir = Split-Path -Parent $BenchProject
$benchProjectName = [IO.Path]::GetFileNameWithoutExtension($BenchProject)
if ([string]::IsNullOrWhiteSpace($ResultsDir)) {
    $ResultsDir = Join-Path $benchDir "results"
}
$ResultsDir = [IO.Path]::GetFullPath($ResultsDir)
$rawDir = Join-Path $ResultsDir "raw\$Tag"

function Write-Step([string]$Text) {
    Write-Host ""
    Write-Host "=== $Text ==="
}

function Get-OutputDir([string]$ProjectDir, [string]$ProjectName) {
    $candidates = @(Get-ChildItem -LiteralPath (Join-Path $ProjectDir ".gmcache") -Directory -Filter "build-gms2-*" -ErrorAction SilentlyContinue)
    $best = $null
    $bestTime = [DateTime]::MinValue
    foreach ($candidate in $candidates) {
        $output = Join-Path $candidate.FullName "output"
        $win = Join-Path $output "$ProjectName.win"
        if (!(Test-Path -LiteralPath $win)) { continue }
        $time = (Get-Item -LiteralPath $win).LastWriteTime
        if ($time -gt $bestTime) { $bestTime = $time; $best = $output }
    }
    return $best
}

function Get-RunnerPath {
    $runner = Get-ChildItem -Path (Join-Path $env:LOCALAPPDATA "GameMakerCLI\cache\runtimes-gms2") -Filter "Runner.exe" -Recurse -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -match "Windows\\x64" } | Sort-Object FullName -Descending | Select-Object -First 1
    if ($null -eq $runner) {
        throw "Runner.exe not found under %LOCALAPPDATA%\GameMakerCLI\cache\runtimes-gms2"
    }
    return $runner.FullName
}

function Get-MachineInfo {
    $cpu = Get-CimInstance Win32_Processor | Select-Object -First 1
    $gpus = @(Get-CimInstance Win32_VideoController | ForEach-Object { $_.Name })
    $os = Get-CimInstance Win32_OperatingSystem
    return @{
        cpu               = $cpu.Name.Trim()
        cores             = $cpu.NumberOfCores
        logical_processors = $cpu.NumberOfLogicalProcessors
        gpu               = $gpus
        os                = "$($os.Caption) $($os.Version)"
        total_memory_mb   = [Math]::Round($os.TotalVisibleMemorySize / 1024)
        powershell        = $PSVersionTable.PSVersion.ToString()
    }
}

function Invoke-BenchMode {
    param(
        [hashtable]$Mode,
        [string]$RunnerPath,
        [string]$WinPath,
        [string]$OutputDir,
        [string]$OutRawDir,
        [string]$RunTag,
        [int]$TimeoutSec,
        [hashtable]$ExtraEnv
    )
    $mediaPath = ""
    if (![string]::IsNullOrWhiteSpace($Mode.media)) {
        $mediaPath = Join-Path $mediaDir $Mode.media
        if (!(Test-Path -LiteralPath $mediaPath)) {
            throw "media missing: $mediaPath (run bench/make_media.ps1)"
        }
    }
    if (!(Test-Path -LiteralPath $OutRawDir)) {
        New-Item -ItemType Directory -Path $OutRawDir -Force | Out-Null
    }
    $resultFile = Join-Path $OutRawDir ("IVideoBench_" + $RunTag + "_" + $Mode.name + ".json")
    if (Test-Path -LiteralPath $resultFile) { Remove-Item -LiteralPath $resultFile -Force }

    $startInfo = [System.Diagnostics.ProcessStartInfo]::new()
    $startInfo.FileName = $RunnerPath
    $startInfo.Arguments = "-jsonErrors -game `"$WinPath`""
    $startInfo.WorkingDirectory = $OutputDir
    $startInfo.UseShellExecute = $false
    $startInfo.RedirectStandardOutput = $true
    $startInfo.RedirectStandardError = $true
    foreach ($key in [System.Environment]::GetEnvironmentVariables().Keys) {
        $startInfo.Environment[$key] = [string][System.Environment]::GetEnvironmentVariable($key)
    }
    $startInfo.Environment["IVIDEO_BENCH_MODE"] = $Mode.name
    $startInfo.Environment["IVIDEO_BENCH_MEDIA"] = $mediaPath
    $startInfo.Environment["IVIDEO_BENCH_TAG"] = $RunTag
    $startInfo.Environment["IVIDEO_BENCH_OUT_DIR"] = $OutRawDir
    $startInfo.Environment["IVIDEO_BENCH_FRAMES"] = [string]$Mode.frames
    $startInfo.Environment["IVIDEO_BENCH_WARMUP"] = [string]$Mode.warmup
    $startInfo.Environment["IVIDEO_BENCH_STREAMS"] = [string]$Mode.streams
    $startInfo.Environment["IVIDEO_BENCH_AUTO_EXIT"] = "1"
    if ($null -ne $ExtraEnv) {
        foreach ($key in $ExtraEnv.Keys) {
            $startInfo.Environment[$key] = [string]$ExtraEnv[$key]
        }
    }

    $wall = [System.Diagnostics.Stopwatch]::StartNew()
    # Keep native ABI debug logs per-mode when the caller enables them
    # (IVIDEO_DEBUG_LOG=1 writes %TEMP%\ivideo-abi.log).
    $abiLogPath = Join-Path $env:TEMP "ivideo-abi.log"
    $abiLogEnabled = ($ExtraEnv -and $ExtraEnv.ContainsKey("IVIDEO_DEBUG_LOG") -and [string]$ExtraEnv["IVIDEO_DEBUG_LOG"] -eq "1")
    if ($abiLogEnabled -and (Test-Path -LiteralPath $abiLogPath)) {
        Remove-Item -LiteralPath $abiLogPath -Force -ErrorAction SilentlyContinue
    }
    $dllHashBeforeRun = if (Test-Path -LiteralPath (Join-Path $OutputDir "IVideo.dll")) { (Get-FileHash -LiteralPath (Join-Path $OutputDir "IVideo.dll") -Algorithm SHA256).Hash } else { "" }
    $existingRunnerIds = @(Get-Process -Name "Runner" -ErrorAction SilentlyContinue | ForEach-Object { $_.Id })
    $foreignRunnerSeen = @{}
    $foreignRunnerIds = @()
    $process = [System.Diagnostics.Process]::Start($startInfo)
    $stdoutTask = $process.StandardOutput.ReadToEndAsync()
    $stderrTask = $process.StandardError.ReadToEndAsync()
    $cpuSamples = [System.Collections.Generic.List[double]]::new()
    $timedOut = $false
    $pollCounter = 0
    while (!$process.HasExited) {
        try { $cpuSamples.Add($process.TotalProcessorTime.TotalMilliseconds) } catch { }
        if ($wall.Elapsed.TotalSeconds -gt $TimeoutSec) {
            $timedOut = $true
            try { $process.Kill($true) } catch { }
            break
        }
        $pollCounter++
        if (($pollCounter % 3) -eq 0) {
            foreach ($candidate in @(Get-Process -Name "Runner" -ErrorAction SilentlyContinue)) {
                if (($candidate.Id -eq $process.Id) -or ($existingRunnerIds -contains $candidate.Id)) { continue }
                if (!$foreignRunnerSeen.ContainsKey($candidate.Id)) {
                    $foreignRunnerSeen[$candidate.Id] = $true
                    $foreignRunnerIds += $candidate.Id
                    Write-Warning "foreign Runner.exe pid=$($candidate.Id) started during mode $($Mode.name); timings are contended"
                }
            }
        }
        Start-Sleep -Milliseconds 100
    }
    $process.WaitForExit()
    $wall.Stop()
    $stdout = $stdoutTask.Result
    $stderr = $stderrTask.Result
    try {
        $finalCpu = $process.TotalProcessorTime.TotalMilliseconds
        $cpuSamples.Add($finalCpu)
    } catch {
        $finalCpu = if ($cpuSamples.Count -gt 0) { $cpuSamples[$cpuSamples.Count - 1] } else { 0 }
    }

    $parsed = $null
    if (Test-Path -LiteralPath $resultFile) {
        try {
            $parsed = Get-Content -LiteralPath $resultFile -Raw | ConvertFrom-Json
        } catch {
            Write-Warning "could not parse $resultFile : $($_.Exception.Message)"
        }
    }
    if ($null -eq $parsed) {
        # Fall back to the IVIDEO_BENCH_RESULT line in stdout.
        $match = [regex]::Match($stdout, "IVIDEO_BENCH_RESULT (\{.*\})")
        if ($match.Success) {
            try { $parsed = $match.Groups[1].Value | ConvertFrom-Json } catch { }
        }
    }

    $savedStdout = Join-Path $OutRawDir ("IVideoBench_" + $RunTag + "_" + $Mode.name + ".stdout.log")
    $stdout | Set-Content -LiteralPath $savedStdout -Encoding utf8
    $abiLogCopy = ""
    if ($abiLogEnabled -and (Test-Path -LiteralPath $abiLogPath)) {
        $abiLogCopy = Join-Path $OutRawDir ("ivideo-abi-" + $Mode.name + ".log")
        Copy-Item -LiteralPath $abiLogPath -Destination $abiLogCopy -Force
    }
    if (![string]::IsNullOrWhiteSpace($stderr)) {
        $savedStderr = Join-Path $OutRawDir ("IVideoBench_" + $RunTag + "_" + $Mode.name + ".stderr.log")
        $stderr | Set-Content -LiteralPath $savedStderr -Encoding utf8
    }

    # Crash / contention forensics. GM's game_end() exits 0; a native crash shows
    # up as a large negative/NTSTATUS exit code (e.g. -1073741819 = 0xC0000005 AV).
    $exitCodeValue = $process.ExitCode
    $crashed = ($exitCodeValue -ne 0 -and !$timedOut)
    $crashDirectory = ""
    $dllHashAfterRun = if (Test-Path -LiteralPath (Join-Path $OutputDir "IVideo.dll")) { (Get-FileHash -LiteralPath (Join-Path $OutputDir "IVideo.dll") -Algorithm SHA256).Hash } else { "" }
    if ($crashed) {
        $crashDirectory = Join-Path $OutRawDir ("crash-" + $Mode.name)
        if (!(Test-Path -LiteralPath $crashDirectory)) { New-Item -ItemType Directory -Path $crashDirectory -Force | Out-Null }
        $crashInfo = @{
            mode            = $Mode.name
            exit_code       = $exitCodeValue
            exit_code_hex   = ("0x{0:X8}" -f [uint32]([int64]$exitCodeValue -band 0xFFFFFFFF))
            wall_ms         = [Math]::Round($wall.Elapsed.TotalMilliseconds, 1)
            dll_hash_before = $dllHashBeforeRun
            dll_hash_after  = $dllHashAfterRun
            dll_rebuilt_mid_run = ($dllHashBeforeRun -ne $dllHashAfterRun)
            foreign_runner_pids = $foreignRunnerIds
            stdout_log      = $savedStdout
            stdout_tail     = @(($stdout -split "`r?`n") | Where-Object { $_.Trim() -ne "" } | Select-Object -Last 60)
            last_progress   = @(($stdout -split "`r?`n") | Where-Object { $_ -match "IVIDEO_BENCH_PROGRESS|IVIDEO_BENCH_RESULT" } | Select-Object -Last 5)
        }
        $crashInfo | ConvertTo-Json -Depth 8 | Set-Content -LiteralPath (Join-Path $crashDirectory "crash.json") -Encoding utf8
        foreach ($artifact in @("$winPath", (Join-Path $OutputDir "IVideo.dll"))) {
            if (Test-Path -LiteralPath $artifact) {
                Copy-Item -LiteralPath $artifact -Destination $crashDirectory -Force
            }
        }
        Write-Warning "mode $($Mode.name) crashed with exit code $exitCodeValue; artifacts in $crashDirectory"
    }

    return @{
        mode            = $Mode.name
        media           = $Mode.media
        streams         = $Mode.streams
        exit_code       = $exitCodeValue
        crashed         = $crashed
        crash_dir       = $crashDirectory
        timed_out       = $timedOut
        wall_ms         = [Math]::Round($wall.Elapsed.TotalMilliseconds, 1)
        cpu_total_ms    = [Math]::Round($finalCpu, 1)
        cpu_percent     = if ($wall.Elapsed.TotalMilliseconds -gt 0) { [Math]::Round($finalCpu / $wall.Elapsed.TotalMilliseconds * 100, 1) } else { 0 }
        cpu_samples     = @($cpuSamples | ForEach-Object { [Math]::Round($_, 1) })
        foreign_runner_pids = $foreignRunnerIds
        dll_hash_before = $dllHashBeforeRun
        dll_hash_after  = $dllHashAfterRun
        result          = $parsed
        stdout_log      = $savedStdout
        stdout_tail     = (($stdout -split "`r?`n") | Where-Object { $_.Trim() -ne "" } | Select-Object -Last 20)
        stderr_tail     = (($stderr -split "`r?`n") | Where-Object { $_.Trim() -ne "" } | Select-Object -Last 20)
    }
}

# ---------------------------------------------------------------------------
# Mode table
# ---------------------------------------------------------------------------
$allModes = @(
    @{ name = "1080p60-single"; media = "1080p60.mp4"; streams = 1; frames = $Frames1080; warmup = $Warmup },
    @{ name = "1080p60-2way"; media = "1080p60.mp4"; streams = 2; frames = $Frames1080; warmup = $Warmup },
    @{ name = "1080p60-4way"; media = "1080p60.mp4"; streams = 4; frames = [Math]::Max(120, [int]($Frames1080 / 2)); warmup = $Warmup },
    @{ name = "4k60-single"; media = "2160p60_hevc.mp4"; streams = 1; frames = $Frames4K; warmup = [Math]::Max(10, [int]($Warmup / 2)) },
    @{ name = "open"; media = "1080p24_60s.mp4"; streams = 1; frames = 0; warmup = 0 },
    @{ name = "seek"; media = "1080p24_60s.mp4"; streams = 1; frames = 0; warmup = 0 },
    @{ name = "probe"; media = ""; streams = 0; frames = 0; warmup = 0 }
)
if ($Modes -ne "all") {
    $selected = $Modes -split "," | ForEach-Object { $_.Trim() } | Where-Object { $_ -ne "" }
    $filtered = @()
    foreach ($name in $selected) {
        $match = $allModes | Where-Object { $_.name -eq $name }
        if ($null -eq $match) { throw "unknown benchmark mode: $name (valid: $($allModes.name -join ', '))" }
        $filtered += $match
    }
    $allModes = $filtered
}
if (![string]::IsNullOrWhiteSpace($Skip)) {
    $skipNames = $Skip -split "," | ForEach-Object { $_.Trim() }
    $allModes = @($allModes | Where-Object { $skipNames -notcontains $_.name })
}

# Best-effort WER crash dump configuration for Runner.exe. Prefers HKCU (no admin
# needed); HKLM is attempted too when writable. If neither works, crash runs still
# get the .win/DLL/stdout archived by Invoke-BenchMode.
function Enable-WerLocalDumps([string]$DumpDirectory) {
    if (!(Test-Path -LiteralPath $DumpDirectory)) {
        New-Item -ItemType Directory -Path $DumpDirectory -Force | Out-Null
    }
    $enabled = $false
    $targets = @(
        "HKCU:\Software\Microsoft\Windows\Windows Error Reporting\LocalDumps\Runner.exe",
        "HKLM:\SOFTWARE\Microsoft\Windows\Windows Error Reporting\LocalDumps\Runner.exe"
    )
    foreach ($target in $targets) {
        try {
            if (!(Test-Path -LiteralPath $target)) { New-Item -Path $target -Force | Out-Null }
            New-ItemProperty -Path $target -Name "DumpFolder" -Value $DumpDirectory -PropertyType ExpandString -Force | Out-Null
            New-ItemProperty -Path $target -Name "DumpType" -Value 1 -PropertyType DWord -Force | Out-Null
            New-ItemProperty -Path $target -Name "DumpCount" -Value 4 -PropertyType DWord -Force | Out-Null
            $enabled = $true
        } catch {
            # not writable (usually HKLM without elevation); keep trying the next one
        }
    }
    return $enabled
}

function Remove-StaleBenchRunner {
    $stale = @(Get-Process -Name "Runner" -ErrorAction SilentlyContinue |
        Where-Object { $_.MainWindowTitle -like "*IVideoBench*" -or $_.MainWindowTitle -like "*IVideo Bench*" })
    foreach ($process in $stale) {
        Write-Warning "killing stale Runner.exe pid=$($process.Id) title='$($process.MainWindowTitle)'"
        try { $process.Kill($true) } catch { }
    }
    return $stale.Count
}

# ---------------------------------------------------------------------------
# 1. Build the extension from current sources (only when measured assets are live).
# ---------------------------------------------------------------------------
Write-Step "preparing assets ($Assets)"
if ($Build) {
    if ($Assets -ne "live") { throw "-Build requires -Assets live (baseline uses the frozen snapshot)" }
    $buildDir = Join-Path $repoRoot "out\build\base"
    $cmakeBuild = @("--build", $buildDir, "--config", "Release", "--parallel")
    & cmake @cmakeBuild 2>&1 | ForEach-Object { "$_" }
    if ($LASTEXITCODE -ne 0) { throw "cmake build failed" }
    $builtDll = Join-Path $buildDir "Release\IVideo.dll"
    if (!(Test-Path -LiteralPath $builtDll)) { throw "built DLL not found: $builtDll" }
    $targetDll = Join-Path $repoRoot "project\extensions\IVideo\IVideo.dll"
    Copy-Item -LiteralPath $builtDll -Destination $targetDll -Force
    "extension rebuilt: $builtDll -> $targetDll"
}

if (!$SkipSync) {
    & pwsh -NoProfile -File (Join-Path $benchDir "sync_project.ps1") -Assets $Assets 2>&1 | ForEach-Object { "$_" }
    if ($LASTEXITCODE -ne 0) { throw "bench project sync failed" }
}

# ---------------------------------------------------------------------------
# 2. Compile the bench GameMaker project.
# ---------------------------------------------------------------------------
$gmBuild = Join-Path $repoRoot "tools\gm_build.ps1"
if (!$SkipCompile) {
    Write-Step "compiling bench project"
    $compileLog = Join-Path $ResultsDir "raw\$Tag\compile.log"
    & pwsh -NoProfile -File $gmBuild -Project $BenchProject -Action compile -Verbose -LogPath $compileLog 2>&1 |
        ForEach-Object { "$_" }
    if ($LASTEXITCODE -ne 0) { throw "bench project compile failed; see $compileLog" }
} else {
    Write-Step "skipping compile (reusing existing build)"
}

$outputDir = Get-OutputDir $benchProjectDir $benchProjectName
if ($null -eq $outputDir) { throw "no built .win found under $benchProjectDir\.gmcache" }
$winPath = Join-Path $outputDir "$benchProjectName.win"
$runnerPath = Get-RunnerPath
"output: $winPath"
"runner: $runnerPath"

# Extension runtimes (shared FFmpeg DLLs) must sit next to the .win. See tools/gm_build.md.
$extensionDir = Join-Path $benchProjectDir "extensions\IVideo"
$copiedDlls = @()
if (Test-Path -LiteralPath $extensionDir) {
    foreach ($dll in Get-ChildItem -LiteralPath $extensionDir -Filter "*.dll") {
        Copy-Item -LiteralPath $dll.FullName -Destination (Join-Path $outputDir $dll.Name) -Force
        $copiedDlls += $dll.Name
    }
}
"copied runtime DLLs: $($copiedDlls -join ', ')"

if (!(Test-Path -LiteralPath $rawDir)) { New-Item -ItemType Directory -Path $rawDir -Force | Out-Null }
$werDumpsEnabled = Enable-WerLocalDumps (Join-Path $rawDir "dumps")
"WER LocalDumps for Runner.exe: $(if ($werDumpsEnabled) { 'enabled' } else { 'unavailable (no writable registry hive)' })"

# ---------------------------------------------------------------------------
# 3. Metadata snapshot.
# ---------------------------------------------------------------------------
$dllPath = Join-Path $extensionDir "IVideo.dll"
if (!(Test-Path -LiteralPath $dllPath)) { throw "extension DLL missing in bench project: $dllPath" }
$dllHash = (Get-FileHash -LiteralPath $dllPath -Algorithm SHA256).Hash
$dllSize = (Get-Item -LiteralPath $dllPath).Length
$dllTime = (Get-Item -LiteralPath $dllPath).LastWriteTime.ToString("o")
$gitCommit = ""
try { $gitCommit = (& git -C $repoRoot rev-parse HEAD 2>$null).Trim() } catch { }
$gitBranch = ""
try { $gitBranch = (& git -C $repoRoot rev-parse --abbrev-ref HEAD 2>$null).Trim() } catch { }
$runtimeDir = Split-Path -Parent (Split-Path -Parent (Split-Path -Parent $runnerPath))
$seededDlls = @()
foreach ($name in @("avcodec-60.dll", "avformat-60.dll", "avutil-58.dll", "swscale-7.dll", "swresample-4.dll")) {
    $p = Join-Path $extensionDir $name
    if (Test-Path -LiteralPath $p) { $seededDlls += @{ name = $name; sha256 = (Get-FileHash -LiteralPath $p -Algorithm SHA256).Hash } }
}

$metadata = @{
    tag             = $Tag
    timestamp       = (Get-Date).ToString("o")
    assets          = $Assets
    tool            = "tests/bench.ps1"
    repo            = $repoRoot
    git_commit      = $gitCommit
    git_branch      = $gitBranch
    extension_dll   = @{ path = $dllPath; sha256 = $dllHash; size = $dllSize; built = $dllTime }
    ffmpeg_runtimes = $seededDlls
    runner          = $runnerPath
    runtime_dir     = $runtimeDir
    extra_env       = $Env
    wer_localdumps  = $werDumpsEnabled
    machine         = Get-MachineInfo
    modes_requested = @($allModes | ForEach-Object { $_.name })
}

# ---------------------------------------------------------------------------
# 4. Run the modes.
# ---------------------------------------------------------------------------
$modeResults = @{}
Remove-StaleBenchRunner | Out-Null
foreach ($mode in $allModes) {
    if ($SkipExisting) {
        $existing = Join-Path $rawDir ("IVideoBench_" + $Tag + "_" + $mode.name + ".json")
        if (Test-Path -LiteralPath $existing) {
            Write-Host "  $($mode.name): already recorded ($existing), skipping (-SkipExisting)"
            try {
                $existingResult = Get-Content -LiteralPath $existing -Raw | ConvertFrom-Json
                $modeResults[$mode.name] = @{
                    mode = $mode.name; media = $mode.media; streams = $mode.streams
                    exit_code = 0; timed_out = $false; wall_ms = 0; cpu_total_ms = 0; cpu_percent = 0
                    cpu_samples = @(); result = $existingResult; error = ""
                    stdout_log = ""; stdout_tail = @(); stderr_tail = @()
                }
            } catch { }
            continue
        }
    }
    Write-Step ("benchmark mode: " + $mode.name)
    Remove-StaleBenchRunner | Out-Null
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    try {
        $entry = Invoke-BenchMode -Mode $mode -RunnerPath $runnerPath -WinPath $winPath `
            -OutputDir $outputDir -OutRawDir $rawDir -RunTag $Tag -TimeoutSec $TimeoutSeconds -ExtraEnv $Env
    } catch {
        $entry = @{
            mode = $mode.name
            media = $mode.media
            streams = $mode.streams
            exit_code = -1
            timed_out = $false
            wall_ms = [Math]::Round($sw.Elapsed.TotalMilliseconds, 1)
            cpu_total_ms = 0
            cpu_percent = 0
            cpu_samples = @()
            result = $null
            error = $_.Exception.Message
            stdout_log = ""
            stdout_tail = @()
            stderr_tail = @()
        }
    }
    $sw.Stop()
    $modeResults[$mode.name] = $entry
    Remove-StaleBenchRunner | Out-Null

    $summary = "  $($mode.name): wall=$($entry.wall_ms)ms cpu=$($entry.cpu_total_ms)ms exit=$($entry.exit_code)"
    if ($null -ne $entry.result) {
        $r = $entry.result
        if ($null -ne $r.runner) {
            $summary += " fps=$([Math]::Round($r.runner.fps, 2)) frames=$($r.runner.measured_frames)"
        }
        if ($null -ne $r.open) { $summary += " open_avg_ms=$([Math]::Round($r.open.us.avg / 1000, 2))" }
        if ($null -ne $r.seek) { $summary += " seek_avg_ms=$([Math]::Round($r.seek.us.avg / 1000, 2))" }
        if (![string]::IsNullOrWhiteSpace([string]$r.error)) { $summary += " error=$($r.error)" }
    } else {
        if (![string]::IsNullOrWhiteSpace([string]$entry.error)) {
            $summary += " error=$($entry.error)"
        }
    }
    $summary
}

# ---------------------------------------------------------------------------
# 5. Merge + markdown.
# ---------------------------------------------------------------------------
$merged = @{
    metadata = $metadata
    modes    = $modeResults
}
if (!(Test-Path -LiteralPath $ResultsDir)) { New-Item -ItemType Directory -Path $ResultsDir -Force | Out-Null }
$jsonPath = Join-Path $ResultsDir "$Tag.json"
$merged | ConvertTo-Json -Depth 16 | Set-Content -LiteralPath $jsonPath -Encoding utf8

function Format-Us([double]$us) {
    if ($us -le 0) { return "-" }
    if ($us -ge 1000) { return ("{0:N2} ms" -f ($us / 1000)) }
    return ("{0:N1} us" -f $us)
}

$md = [System.Text.StringBuilder]::new()
$null = $md.AppendLine("# IVideo benchmark: $Tag")
$null = $md.AppendLine("")
$null = $md.AppendLine("- generated: $($metadata.timestamp)")
$null = $md.AppendLine("- assets: **$Assets** (extension DLL sha256 ``$dllHash``, size $dllSize B, built $dllTime)")
$null = $md.AppendLine("- git: ``$gitBranch`` @ ``$gitCommit``")
$null = $md.AppendLine("- host: $($metadata.machine.cpu) / $($metadata.machine.cores)C$($metadata.machine.logical_processors)T / $($metadata.machine.gpu -join ', ') / $($metadata.machine.os)")
$null = $md.AppendLine("- runner: ``$runnerPath``")
$null = $md.AppendLine("")
$null = $md.AppendLine("## Playback throughput")
$null = $md.AppendLine("")
$null = $md.AppendLine("| mode | streams | game fps | presented fps | measured frames | update avg | update p95 | update p99 | update max | new frames/stream | decode/present | CPU total | CPU % (1 core) | CPU % (machine) | wall |")
$null = $md.AppendLine("| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |")
foreach ($mode in $allModes) {
    if (@("open", "seek", "probe") -contains $mode.name) { continue }
    $entry = $modeResults[$mode.name]
    $r = $entry.result
    if ($null -eq $r -or $null -eq $r.runner) {
        $null = $md.AppendLine("| $($mode.name) | $($mode.streams) | FAILED | - | - | - | - | - | - | - | - | - | - | - | - |")
        continue
    }
    $u = $r.runner.update_total_us
    $newFrames = @($r.streams | ForEach-Object { $_.new_frames }) -join "/"
    $perStreamAvg = @($r.streams | ForEach-Object { [Math]::Round($_.update_us.avg, 1) }) -join "/"
    $wallSec = [Math]::Max(0.001, $r.runner.measured_wall_ms / 1000.0)
    $presentedSamples = @($r.streams | ForEach-Object { [Math]::Round($_.new_frames / $wallSec, 2) })
    $presentedAvg = if ($presentedSamples.Count -gt 0) { [Math]::Round(($presentedSamples | Measure-Object -Average).Average, 2) } else { 0 }
    $decode = @($r.streams | ForEach-Object {
        $decodeValue = "-"; $presentValue = "-"
        if ($_.PSObject.Properties.Name -contains "decode_backend") { $decodeValue = $_.decode_backend }
        if ($_.PSObject.Properties.Name -contains "present_mode") { $presentValue = $_.present_mode }
        "$decodeValue/$presentValue"
    }) -join "/"
    $machinePercent = if ($null -ne $metadata.machine.logical_processors -and $metadata.machine.logical_processors -gt 0) { $entry.cpu_percent / $metadata.machine.logical_processors } else { 0 }
    $null = $md.AppendLine(("| {0} | {1} | {2:N2} | {3:N2} | {4} | {5} | {6} | {7} | {8} | {9} | {10} | {11:N1} ms | {12:N1}% | {13:N1}% | {14:N0} ms |" -f `
        $mode.name, $mode.streams, $r.runner.fps, $presentedAvg, $r.runner.measured_frames,
        (Format-Us $u.avg), (Format-Us $u.p95), (Format-Us $u.p99), (Format-Us $u.max),
        $newFrames, $decode,
        $entry.cpu_total_ms, $entry.cpu_percent, $machinePercent, $entry.wall_ms))
}
$null = $md.AppendLine("")
$null = $md.AppendLine("_update avg/p95/p99/max and ``new frames/stream`` are per measured frame; ``update avg`` is the sum over all players in that frame. ``presented fps`` = presented video frames / measured wall time (per stream, averaged) - the video decode throughput, distinct from the game-loop fps. ``CPU % (1 core)`` is Runner.exe CPU time / wall time; ``CPU % (machine)`` divides that by the logical processor count (``$($metadata.machine.logical_processors)``)._")
$null = $md.AppendLine("")
$null = $md.AppendLine("## Latency modes")
$null = $md.AppendLine("")
$null = $md.AppendLine("| mode | ops | failures | avg | p50 | p95 | max | CPU total | wall |")
$null = $md.AppendLine("| --- | --- | --- | --- | --- | --- | --- | --- | --- |")
foreach ($name in @("open", "seek")) {
    if (!$modeResults.ContainsKey($name)) { continue }
    $entry = $modeResults[$name]
    $r = $entry.result
    if ($null -eq $r) {
        $null = $md.AppendLine("| $name | - | FAILED | - | - | - | - | - | - |")
        continue
    }
    $section = if ($name -eq "open") { $r.open } else { $r.seek }
    if ($null -eq $section) {
        $null = $md.AppendLine("| $name | - | no data | - | - | - | - | - | - |")
        continue
    }
    $null = $md.AppendLine(("| {0} | {1} | {2} | {3} | {4} | {5} | {6} | {7:N1} ms | {8:N0} ms |" -f `
        $name, $section.total, $section.failures,
        (Format-Us $section.us.avg), (Format-Us $section.us.p50), (Format-Us $section.us.p95), (Format-Us $section.us.max),
        $entry.cpu_total_ms, $entry.wall_ms))
}
$null = $md.AppendLine("")
$crashedModes = @($modeResults.Keys | Where-Object { $modeResults[$_].crashed })
if ($crashedModes.Count -gt 0) {
    $null = $md.AppendLine("**Native crashes:** " + (($crashedModes | ForEach-Object { "$_ (exit $($modeResults[$_].exit_code), artifacts: $($modeResults[$_].crash_dir))" }) -join "; "))
    $null = $md.AppendLine("")
}
$contendedModes = @($modeResults.Keys | Where-Object { @($modeResults[$_].foreign_runner_pids).Count -gt 0 })
if ($contendedModes.Count -gt 0) {
    $null = $md.AppendLine("**Contention warning:** foreign Runner.exe processes overlapped: " + (($contendedModes | ForEach-Object { "$_ (pids $((@($modeResults[$_].foreign_runner_pids)) -join ','))" }) -join "; "))
    $null = $md.AppendLine("")
}
$null = $md.AppendLine("_open/seek latency CPU includes the polling spin (this runtime has no ``sleep()``); compare CPU in those rows only against other runs of the same mode._")
$mdPath = Join-Path $ResultsDir "$Tag.md"
$md.ToString() | Set-Content -LiteralPath $mdPath -Encoding utf8

# Probe findings are useful raw evidence for the refactor work.
$probeEntry = @($allModes | Where-Object { $_.name -eq "probe" })
if ($probeEntry.Count -gt 0 -and $modeResults.ContainsKey("probe")) {
    $probe = $modeResults["probe"].result
    if ($null -ne $probe) {
        $probeJson = Join-Path $ResultsDir "$Tag-probe.json"
        $probe.probe | ConvertTo-Json -Depth 12 | Set-Content -LiteralPath $probeJson -Encoding utf8
        "$probeJson"
    }
}

Write-Step "results"
"json: $jsonPath"
"md:   $mdPath"
Write-Host ""
Get-Content -LiteralPath $mdPath -Raw
exit 0
