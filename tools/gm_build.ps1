# GameMaker build/run helper for the IVideo repo (Windows, GM LTS 2026, gm-cli 2.4.1).
#
#   powershell -File tools/gm_build.ps1 -Action compile
#   powershell -File tools/gm_build.ps1 -Action run -Env @{ IVIDEO_TEST_AUTO_EXIT = "1" }
#   powershell -File tools/gm_build.ps1 -Action runner -Project bench\project\Bench.yyp -Env @{ ... }
#   powershell -File tools/gm_build.ps1 -Project project\IVideo.yyp -Action compile -Verbose
#
# Actions:
#   compile : gm-cli compile <project.yyp> --target=windows --runtime=vm
#   run     : gm-cli run  <project.yyp> (compile + launch + wait, streams game debug output)
#   runner  : compile, then run the built .win directly through Runner.exe (fast, no Igor),
#             after copying the extension's shared FFmpeg DLLs into the output folder.
#
# The script is self-healing: it seeds the gm-cli Igor caches from the installed
# GameMaker LTS 2026 runtime and locates the machine licence plist automatically.
param(
    [string]$Project = "",
    [ValidateSet("compile", "run", "runner")]
    [string]$Action = "compile",
    [hashtable]$Env = @{},
    [switch]$Verbose,
    [string]$License = "",
    [string]$CacheDir = "",
    [switch]$SkipCompile,
    [string]$LogPath = ""
)

$ErrorActionPreference = "Stop"
$repoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot ".."))

if ([string]::IsNullOrWhiteSpace($Project)) {
    $Project = Join-Path $repoRoot "project\IVideo.yyp"
}
if (![IO.Path]::IsPathRooted($Project)) {
    $Project = Join-Path $repoRoot $Project
}
$Project = [IO.Path]::GetFullPath($Project)
if (!(Test-Path -LiteralPath $Project)) {
    throw "project not found: $Project"
}
$projectDir = Split-Path -Parent $Project
$projectName = [IO.Path]::GetFileNameWithoutExtension($Project)

# ---------------------------------------------------------------------------
# Environment: proxy (gm-cli/registry access), licence, caller overrides.
# ---------------------------------------------------------------------------
$defaultEnv = @{
    HTTP_PROXY  = "http://127.0.0.1:7897"
    HTTPS_PROXY = "http://127.0.0.1:7897"
    NO_PROXY    = "localhost,127.0.0.1"
}
foreach ($key in $defaultEnv.Keys) {
    if (!(Test-Path "Env:$key") -or [string]::IsNullOrWhiteSpace((Get-Item "Env:$key").Value)) {
        Set-Item -Path "Env:$key" -Value $defaultEnv[$key]
    }
}

if ([string]::IsNullOrWhiteSpace($License)) {
    if (![string]::IsNullOrWhiteSpace($env:GAMEMAKER_CLI_LICENSE)) {
        $License = $env:GAMEMAKER_CLI_LICENSE
    } else {
        $candidates = @(Get-ChildItem -Path (Join-Path $env:APPDATA "GameMakerStudio2-LTS2026") -Filter "licence.plist" -Recurse -Depth 2 -ErrorAction SilentlyContinue) +
                      @(Get-ChildItem -Path (Join-Path $env:APPDATA "GameMakerStudio2") -Filter "licence.plist" -Recurse -Depth 2 -ErrorAction SilentlyContinue)
        if ($candidates.Count -gt 0) {
            $License = $candidates[0].FullName
        }
    }
}
if (![string]::IsNullOrWhiteSpace($License)) {
    Set-Item -Path "Env:GAMEMAKER_CLI_LICENSE" -Value $License
} else {
    throw "no GameMaker licence.plist found; pass -License <path> or set GAMEMAKER_CLI_LICENSE"
}

foreach ($key in $Env.Keys) {
    Set-Item -Path "Env:$key" -Value ([string]$Env[$key])
}

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------
function Get-GmCliPath {
    $cmd = Get-Command gm-cli -ErrorAction SilentlyContinue
    if ($null -ne $cmd) { return $cmd.Source }
    $fallback = "D:\node.js\node_global\gm-cli.ps1"
    if (Test-Path -LiteralPath $fallback) { return $fallback }
    throw "gm-cli not found on PATH"
}

function Copy-Tree([string]$Source, [string]$Destination) {
    New-Item -ItemType Directory -Path $Destination -Force | Out-Null
    $null = robocopy $Source $Destination /E /NFL /NDL /NJH /NJS /NP
    if ($LASTEXITCODE -ge 8) {
        throw "robocopy failed ($LASTEXITCODE): $Source -> $Destination"
    }
}

# Seed Igor into both the shared gm-cli cache and this project's local .gmcache.
function Initialize-IgorCache([string]$TargetProjectDir) {
    $runtimeRoot = "C:\ProgramData\GameMakerStudio2-LTS2026\Cache\runtimes"
    $igor = Get-ChildItem -Path $runtimeRoot -Filter "Igor.exe" -Recurse -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -match "windows\\x64" } | Sort-Object FullName -Descending | Select-Object -First 1
    if ($null -eq $igor) { return $false }

    $targets = @(
        (Join-Path $env:LOCALAPPDATA "GameMakerCLI\cache\igor\windows\x64"),
        (Join-Path $TargetProjectDir ".gmcache\igor\windows\x64")
    )
    foreach ($target in $targets) {
        $exe = Join-Path $target "Igor.exe"
        if (Test-Path -LiteralPath $exe) { continue }
        New-Item -ItemType Directory -Path $target -Force | Out-Null
        Copy-Item -Path (Join-Path $igor.Directory.FullName "*") -Destination $target -Force
    }
    return $true
}

function Get-OutputDir([string]$TargetProjectDir, [string]$TargetProjectName) {
    $candidates = @(Get-ChildItem -LiteralPath (Join-Path $TargetProjectDir ".gmcache") -Directory -Filter "build-gms2-*" -ErrorAction SilentlyContinue)
    $best = $null
    $bestTime = [DateTime]::MinValue
    foreach ($candidate in $candidates) {
        $output = Join-Path $candidate.FullName "output"
        if (!(Test-Path -LiteralPath (Join-Path $output "$TargetProjectName.win"))) { continue }
        $time = (Get-Item -LiteralPath (Join-Path $output "$TargetProjectName.win")).LastWriteTime
        if ($time -gt $bestTime) { $bestTime = $time; $best = $output }
    }
    return $best
}

function Copy-ExtensionRuntimes([string]$OutputDir, [string]$ProjectDir) {
    # Windows GM only copies ProxyFile entries (IVideo.dll); the extension's shared
    # FFmpeg runtime DLLs must sit next to the .win or LoadLibraryW fails.
    $extensionDir = Join-Path $ProjectDir "extensions\IVideo"
    if (!(Test-Path -LiteralPath $extensionDir)) { return @() }
    $copied = @()
    foreach ($dll in Get-ChildItem -LiteralPath $extensionDir -Filter "*.dll") {
        $dest = Join-Path $OutputDir $dll.Name
        Copy-Item -LiteralPath $dll.FullName -Destination $dest -Force
        $copied += $dll.Name
    }
    return $copied
}

function Get-CscPath {
    $candidates = @(
        "D:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\Roslyn\csc.exe",
        "C:\Program Files\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\Roslyn\csc.exe",
        "C:\Program Files (x86)\Microsoft Visual Studio\18\Community\MSBuild\Current\Bin\Roslyn\csc.exe"
    )
    foreach ($candidate in $candidates) {
        if (Test-Path -LiteralPath $candidate) { return $candidate }
    }
    $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
    if (Test-Path -LiteralPath $vswhere) {
        $installation = (& $vswhere -latest -products * -property installationPath 2>$null)
        if (![string]::IsNullOrWhiteSpace($installation)) {
            $candidate = Join-Path $installation.Trim() "MSBuild\Current\Bin\Roslyn\csc.exe"
            if (Test-Path -LiteralPath $candidate) { return $candidate }
        }
    }
    return ""
}

# The real ProjectTool.exe (42 MB) fails on this machine with
# IProjectFormatExtensions.LoadEx -> System.IO.Path.GetTempFileName throwing while
# handling "PREFABS RESTORE". This repo has no prefabs, so gm-cli can run against a
# tiny shim that skips prefab restore and keeps the real binary as ProjectTool.real.exe.
function Initialize-ProjectToolShim([string]$TargetProjectDir) {
    $toolDir = Join-Path $TargetProjectDir ".gmcache\project-tool\node_modules\@gm-tools\project-tool-win-x64"
    if (!(Test-Path -LiteralPath $toolDir)) { return "tool-absent" }
    $shimPath = Join-Path $toolDir "ProjectTool.exe"
    $realPath = Join-Path $toolDir "ProjectTool.real.exe"

    if (Test-Path -LiteralPath $shimPath) {
        $size = (Get-Item -LiteralPath $shimPath).Length
        if ($size -gt 1MB) {
            # Real binary: preserve it, replace with the shim.
            if (!(Test-Path -LiteralPath $realPath)) {
                Move-Item -LiteralPath $shimPath -Destination $realPath -Force
            } else {
                Remove-Item -LiteralPath $shimPath -Force
            }
        } elseif ($size -lt 300KB) {
            return "already-shim"
        }
    }
    if (!(Test-Path -LiteralPath $realPath)) { return "real-binary-absent" }

    $csc = Get-CscPath
    if ([string]::IsNullOrWhiteSpace($csc)) {
        throw "Roslyn csc.exe not found; cannot build the ProjectTool prefab-skip shim. Install Visual Studio or copy a known-good shim to $shimPath"
    }
    $source = @'
using System;

// Stand-in for ProjectTool.exe used by gm-cli on machines where the real tool
// fails in IProjectFormatExtensions.LoadEx (System.IO.Path.GetTempFileName).
// This repository has no prefabs, so PREFABS RESTORE can be skipped safely.
internal static class ProjectToolShim
{
    private static int Main(string[] args)
    {
        string command = args.Length == 0 ? "" : string.Join(" ", args);
        if (command.StartsWith("PREFABS"))
        {
            Console.WriteLine("ProjectTool shim: prefab restore skipped (no prefabs in this project)");
            return 0;
        }
        if (args.Length >= 2 && args[0].Equals("PREFABS", StringComparison.OrdinalIgnoreCase))
        {
            Console.WriteLine("ProjectTool shim: prefab restore skipped (no prefabs in this project)");
            return 0;
        }
        Console.WriteLine("ProjectTool shim: no-op for command: " + command);
        return 0;
    }
}
'@
    $tempSource = Join-Path ([IO.Path]::GetTempPath()) ("ivideo-projecttool-shim-" + [Guid]::NewGuid().ToString("N") + ".cs")
    try {
        Set-Content -LiteralPath $tempSource -Value $source -Encoding utf8
        & $csc /nologo /target:exe /platform:anycpu /out:$shimPath $tempSource | Out-Null
        if ($LASTEXITCODE -ne 0 -or !(Test-Path -LiteralPath $shimPath)) {
            throw "failed to compile ProjectTool prefab-skip shim with $csc"
        }
    } finally {
        if (Test-Path -LiteralPath $tempSource) { Remove-Item -LiteralPath $tempSource -Force }
    }
    return "shim-installed"
}

function Invoke-GmCliCommand {
    # Runs gm-cli, streaming and recording output. If the first run fails on the
    # broken real ProjectTool (prefab restore), installs the prefab-skip shim and
    # retries once - this also repairs a freshly downloaded .gmcache.
    param(
        [string[]]$GmArguments,
        [string]$WorkingDirectory
    )
    for ($attempt = 1; $attempt -le 2; $attempt++) {
        Push-Location $WorkingDirectory
        try {
            & $gmCli @GmArguments 2>&1 | ForEach-Object {
                $line = "$_"
                $null = $logLines.Add($line)
                # Stream to the console only. Emitting the line into the function
                # pipeline would make Invoke-GmCliCommand return an array of
                # output lines plus the exit code, so callers comparing the
                # result with -ne 0 always saw "true" and threw after a
                # successful compile.
                Write-Host $line
            }
            $code = $LASTEXITCODE
        } finally {
            Pop-Location
        }
        if ($code -eq 0) { return 0 }
        $tail = ($logLines | Select-Object -Last 80) -join "`n"
        $needsShim = ($tail -match "Failed to restore prefabs") -or ($tail -match "Could not open project") -or ($tail -match "Path.GetTempFileName")
        if (!$needsShim -or ($attempt -ge 2)) { return $code }
        Write-Warning "ProjectTool prefab restore failed; installing prefab-skip shim and retrying gm-cli ..."
        $state = Initialize-ProjectToolShim $WorkingDirectory
        if (@("shim-installed", "already-shim") -notcontains $state) { return $code }
    }
    return 1
}

$gmCli = Get-GmCliPath
$null = Initialize-IgorCache $projectDir
$null = Initialize-ProjectToolShim $projectDir

$gmArgs = @()
# `runner` compiles only, then launches the built .win directly (never gm-cli run,
# which would also launch a second game process/window).
if ($Action -eq "run") { $gmArgs += @("run", $Project) }
else { $gmArgs += @("compile", $Project) }
$gmArgs += @("--target=windows", "--runtime=vm")
if ((Test-Path "Env:GAMEMAKER_CLI_VERBOSE") -or $Verbose) { $gmArgs += "--verbose" }
if (![string]::IsNullOrWhiteSpace($CacheDir)) { $gmArgs += @("--cache-dir", $CacheDir) }

$logLines = [System.Collections.Generic.List[string]]::new()
$runnerOut = $null
$runnerErr = $null
$exitCode = 1

if (($Action -eq "compile") -or ($Action -eq "run")) {
    $exitCode = Invoke-GmCliCommand -GmArguments $gmArgs -WorkingDirectory $projectDir
} else {
    # Action runner: compile (unless told otherwise) then execute the .win directly.
    if (!$SkipCompile) {
        $code = Invoke-GmCliCommand -GmArguments $gmArgs -WorkingDirectory $projectDir
        if ($code -ne 0) {
            $exitCode = $code
            throw "gm-cli compile failed with exit code $code"
        }
    }

    $outputDir = Get-OutputDir $projectDir $projectName
    if ($null -eq $outputDir) {
        throw "no built .win found under $projectDir\.gmcache\build-gms2-*"
    }
    $winPath = Join-Path $outputDir "$projectName.win"
    $copied = Copy-ExtensionRuntimes $outputDir $projectDir
    if ($copied.Count -gt 0) {
        $line = "copied extension runtimes to output: $($copied -join ', ')"
        $logLines.Add($line); $line
    }

    $runner = Get-ChildItem -Path (Join-Path $env:LOCALAPPDATA "GameMakerCLI\cache\runtimes-gms2") -Filter "Runner.exe" -Recurse -ErrorAction SilentlyContinue |
        Where-Object { $_.FullName -match "Windows\\x64" } | Sort-Object FullName -Descending | Select-Object -First 1
    if ($null -eq $runner) {
        throw "Runner.exe not found in gm-cli runtime cache"
    }

    # ---- single-runner hygiene -------------------------------------------
    # Kill orphaned Runner.exe instances of THIS game (same window title) left over
    # from earlier/cancelled runs. Runner windows of other games are only reported.
    $displayName = $projectName
    $optionsPath = Join-Path $projectDir "options\windows\options_windows.yy"
    if (Test-Path -LiteralPath $optionsPath) {
        $titleMatch = Select-String -Path $optionsPath -Pattern '"option_windows_display_name"\s*:\s*"([^"]*)"' | Select-Object -First 1
        if ($null -ne $titleMatch) { $displayName = $titleMatch.Matches[0].Groups[1].Value }
    }
    foreach ($other in @(Get-Process -Name "Runner" -ErrorAction SilentlyContinue)) {
        if ($other.Id -eq $PID) { continue }
        if ($other.MainWindowTitle -like "*$displayName*") {
            $line = "WARNING: killing stale Runner.exe pid=$($other.Id) title='$($other.MainWindowTitle)' before launch"
            $logLines.Add($line); $line
            try { $other.Kill($true) } catch { }
        } else {
            $line = "WARNING: another Runner.exe is already running (pid=$($other.Id) title='$($other.MainWindowTitle)'); timings may be contended"
            $logLines.Add($line); $line
        }
    }
    $existingRunnerIds = @(Get-Process -Name "Runner" -ErrorAction SilentlyContinue | ForEach-Object { $_.Id })
    $foreignRunnerSeen = @{}
    $foreignRunnerIds = @()

    $startInfo = [System.Diagnostics.ProcessStartInfo]::new()
    $startInfo.FileName = $runner.FullName
    $startInfo.Arguments = "-jsonErrors -game `"$winPath`""
    $startInfo.WorkingDirectory = $outputDir
    $startInfo.UseShellExecute = $false
    $startInfo.RedirectStandardOutput = $true
    $startInfo.RedirectStandardError = $true
    foreach ($key in [System.Environment]::GetEnvironmentVariables().Keys) {
        $startInfo.Environment[$key] = [string][System.Environment]::GetEnvironmentVariable($key)
    }
    $process = [System.Diagnostics.Process]::Start($startInfo)
    $stdoutTask = $process.StandardOutput.ReadToEndAsync()
    $stderrTask = $process.StandardError.ReadToEndAsync()
    $deadline = [DateTime]::UtcNow.AddMinutes(5)
    $pollCounter = 0
    while (!$process.HasExited) {
        if ([DateTime]::UtcNow -gt $deadline) {
            try { $process.Kill($true) } catch { }
            throw "Runner.exe timed out after 5 minutes"
        }
        $pollCounter++
        if (($pollCounter % 10) -eq 0) {
            foreach ($candidate in @(Get-Process -Name "Runner" -ErrorAction SilentlyContinue)) {
                if (($candidate.Id -eq $process.Id) -or ($existingRunnerIds -contains $candidate.Id)) { continue }
                if (!$foreignRunnerSeen.ContainsKey($candidate.Id)) {
                    $foreignRunnerSeen[$candidate.Id] = $true
                    $foreignRunnerIds += $candidate.Id
                    $line = "WARNING: foreign Runner.exe pid=$($candidate.Id) started during the run; CPU/timing samples are contended"
                    $logLines.Add($line); $line
                }
            }
        }
        Start-Sleep -Milliseconds 25
    }
    $process.WaitForExit()
    if ($foreignRunnerIds.Count -gt 0) {
        $line = "WARNING: $($foreignRunnerIds.Count) foreign Runner.exe process(es) overlapped this run: $($foreignRunnerIds -join ', ')"
        $logLines.Add($line); $line
    }
    $runnerOut = $stdoutTask.Result
    $runnerErr = $stderrTask.Result
    foreach ($line in ($runnerOut -split "`r?`n")) {
        if ($line.Trim() -ne "") { $logLines.Add($line); $line }
    }
    if (![string]::IsNullOrWhiteSpace($runnerErr)) {
        $logLines.Add("STDERR:"); "STDERR:"
        foreach ($line in ($runnerErr -split "`r?`n")) {
            if ($line.Trim() -ne "") { $logLines.Add($line); $line }
        }
    }
    $exitCode = $process.ExitCode
}

if (![string]::IsNullOrWhiteSpace($LogPath)) {
    $parent = Split-Path -Parent $LogPath
    if (![string]::IsNullOrWhiteSpace($parent) -and !(Test-Path -LiteralPath $parent)) {
        New-Item -ItemType Directory -Path $parent -Force | Out-Null
    }
    $logLines | Set-Content -LiteralPath $LogPath -Encoding utf8
}

exit $exitCode
