# Compares two benchmark result files produced by tests/bench.ps1 and writes a
# markdown report with absolute values and speed-up factors.
#
#   powershell -File bench/compare.ps1 `
#       -Before bench/results/baseline-pre-refactor.json `
#       -After  bench/results/v2-gpu.json `
#       -Out    bench/results/COMPARISON-baseline-vs-v2-gpu.md
param(
    [Parameter(Mandatory = $true)][string]$Before,
    [Parameter(Mandatory = $true)][string]$After,
    [string]$Out = ""
)

$ErrorActionPreference = "Stop"
function Resolve-Input([string]$Path, [string]$Base) {
    if ([IO.Path]::IsPathRooted($Path)) { return [IO.Path]::GetFullPath($Path) }
    return [IO.Path]::GetFullPath((Join-Path $Base $Path))
}
$repoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot ".."))
$beforeFile = Resolve-Input $Before $repoRoot
$afterFile = Resolve-Input $After $repoRoot
if ([string]::IsNullOrWhiteSpace($Out)) {
    $Out = Join-Path (Split-Path -Parent $After) ("COMPARISON-" + (Split-Path -Leaf $Before) + "-vs-" + (Split-Path -Leaf $After) + ".md")
}
$beforeData = Get-Content -LiteralPath $beforeFile -Raw | ConvertFrom-Json
$afterData = Get-Content -LiteralPath $afterFile -Raw | ConvertFrom-Json

function Get-Mode($json, [string]$Name) {
    if ($null -eq $json.modes) { return $null }
    return $json.modes.$Name
}
function Get-Runner($entry) {
    if ($null -eq $entry -or $null -eq $entry.result) { return $null }
    return $entry.result.runner
}
function Get-Streams($entry) {
    if ($null -eq $entry -or $null -eq $entry.result) { return @() }
    return @($entry.result.streams)
}
function Get-PresentedFps($entry) {
    $runner = Get-Runner $entry
    if ($null -eq $runner) { return 0 }
    $wallSec = [Math]::Max(0.001, $runner.measured_wall_ms / 1000.0)
    $values = @(Get-Streams $entry | ForEach-Object { $_.new_frames / $wallSec })
    if ($values.Count -eq 0) { return 0 }
    return ($values | Measure-Object -Average).Average
}
function Format-Us([double]$us) {
    if ($us -le 0) { return "-" }
    if ($us -ge 1000) { return ("{0:N2} ms" -f ($us / 1000)) }
    return ("{0:N1} us" -f $us)
}
function Format-Ratio([double]$before, [double]$after, [switch]$LowerIsBetter) {
    if ($before -le 0 -or $after -le 0) { return "-" }
    if ($LowerIsBetter) {
        $ratio = $before / $after
        return ("{0:N2}x faster" -f $ratio)
    }
    $ratio = $after / $before
    return ("{0:N2}x" -f $ratio)
}

$md = [System.Text.StringBuilder]::new()
$null = $md.AppendLine("# IVideo benchmark comparison")
$null = $md.AppendLine("")
$null = $md.AppendLine("- before: ``$(Split-Path -Leaf $beforeFile)`` ($($beforeData.metadata.timestamp))")
$null = $md.AppendLine("- after:  ``$(Split-Path -Leaf $afterFile)`` ($($afterData.metadata.timestamp))")
$null = $md.AppendLine("- before assets: $(if ($beforeData.metadata.assets) { $beforeData.metadata.assets }) / DLL ``$($beforeData.metadata.extension_dll.sha256)``")
$null = $md.AppendLine("- after assets:  $(if ($afterData.metadata.assets) { $afterData.metadata.assets }) / DLL ``$($afterData.metadata.extension_dll.sha256)``")
$null = $md.AppendLine("- host: $($afterData.metadata.machine.cpu) ($($afterData.metadata.machine.cores)C/$($afterData.metadata.machine.logical_processors)T)")
if ($afterData.metadata.extra_env) {
    $envText = ($afterData.metadata.extra_env.PSObject.Properties | ForEach-Object { "$($_.Name)=$($_.Value)" }) -join ", "
    $null = $md.AppendLine("- after env: $envText")
}
$null = $md.AppendLine("")
$null = $md.AppendLine("## Playback modes")
$null = $md.AppendLine("")
$null = $md.AppendLine("| mode | update avg before | update avg after | update speed-up | update p95 before | update p95 after | presented fps before | presented fps after | game fps before | game fps after | CPU before (1 core) | CPU after (1 core) |")
$null = $md.AppendLine("| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |")
$playback = @("1080p60-single", "1080p60-2way", "1080p60-4way", "4k60-single")
foreach ($mode in $playback) {
    $b = Get-Mode $beforeData $mode
    $a = Get-Mode $afterData $mode
    $br = Get-Runner $b
    $ar = Get-Runner $a
    if ($null -eq $br -or $null -eq $ar) {
        $null = $md.AppendLine("| $mode | $(if ($null -eq $br) { 'FAILED' } else { 'ok' }) | $(if ($null -eq $ar) { 'FAILED' } else { 'ok' }) | - | - | - | - | - | - | - | - | - |")
        continue
    }
    $null = $md.AppendLine(("| {0} | {1} | {2} | {3} | {4} | {5} | {6:N2} | {7:N2} | {8:N2} | {9:N2} | {10:N1}% | {11:N1}% |" -f `
        $mode, (Format-Us $br.update_total_us.avg), (Format-Us $ar.update_total_us.avg),
        (Format-Ratio $br.update_total_us.avg $ar.update_total_us.avg -LowerIsBetter),
        (Format-Us $br.update_total_us.p95), (Format-Us $ar.update_total_us.p95),
        (Get-PresentedFps $b), (Get-PresentedFps $a),
        $br.fps, $ar.fps,
        $b.cpu_percent, $a.cpu_percent))
}
$null = $md.AppendLine("")
$null = $md.AppendLine("## Latency modes")
$null = $md.AppendLine("")
$null = $md.AppendLine("| mode | before avg | after avg | speed-up | before p95 | after p95 | before failures | after failures |")
$null = $md.AppendLine("| --- | --- | --- | --- | --- | --- | --- | --- |")
foreach ($mode in @("open", "seek")) {
    $b = Get-Mode $beforeData $mode
    $a = Get-Mode $afterData $mode
    if ($null -eq $b -or $null -eq $a -or $null -eq $b.result -or $null -eq $a.result) {
        $null = $md.AppendLine("| $mode | - | - | - | - | - | - | - |")
        continue
    }
    $bs = if ($mode -eq "open") { $b.result.open } else { $b.result.seek }
    $as = if ($mode -eq "open") { $a.result.open } else { $a.result.seek }
    if ($null -eq $bs -or $null -eq $as) {
        $null = $md.AppendLine("| $mode | - | - | - | - | - | - | - |")
        continue
    }
    $null = $md.AppendLine(("| {0} | {1} | {2} | {3} | {4} | {5} | {6} | {7} |" -f `
        $mode, (Format-Us $bs.us.avg), (Format-Us $as.us.avg),
        (Format-Ratio $bs.us.avg $as.us.avg -LowerIsBetter),
        (Format-Us $bs.us.p95), (Format-Us $as.us.p95),
        $bs.failures, $as.failures))
}
$null = $md.AppendLine("")
$null = $md.AppendLine('_update avg = total per-frame main-thread cost of all players (sum of `update()` call times). presented fps = presented video frames / measured wall time. CPU% is Runner.exe CPU / wall on one core._')
$md.ToString() | Set-Content -LiteralPath $Out -Encoding utf8
Write-Host "comparison written: $Out"
