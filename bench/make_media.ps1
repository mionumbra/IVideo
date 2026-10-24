# Generates the deterministic benchmark media set under bench/media/.
# Files are gitignored; regenerate with:
#   pwsh -File bench/make_media.ps1
param(
    [string]$FFmpeg = "D:\Users\User\Documents\ffmpeg\bin\ffmpeg.exe",
    [string]$OutDir = "",
    [switch]$Force
)

$ErrorActionPreference = "Stop"
$repoRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot ".."))
if ([string]::IsNullOrWhiteSpace($OutDir)) {
    $OutDir = Join-Path $repoRoot "bench\media"
}
$OutDir = [IO.Path]::GetFullPath($OutDir)

if (!(Test-Path -LiteralPath $FFmpeg)) {
    throw "ffmpeg not found: $FFmpeg"
}
if (!(Test-Path -LiteralPath $OutDir)) {
    New-Item -ItemType Directory -Path $OutDir | Out-Null
}

$jobs = @(
    @{
        Name = "1080p60.mp4"
        Args = @(
            "-hide_banner", "-loglevel", "error", "-y",
            "-f", "lavfi", "-i", "testsrc2=size=1920x1080:rate=60:duration=12",
            "-c:v", "libx264", "-preset", "veryfast", "-pix_fmt", "yuv420p",
            "-b:v", "8M", "-maxrate", "8M", "-bufsize", "16M", "-g", "120",
            "-movflags", "+faststart"
        )
    },
    @{
        Name = "2160p60_hevc.mp4"
        Args = @(
            "-hide_banner", "-loglevel", "error", "-y",
            "-f", "lavfi", "-i", "testsrc2=size=3840x2160:rate=60:duration=12",
            "-c:v", "libx265", "-preset", "ultrafast", "-pix_fmt", "yuv420p",
            "-b:v", "20M", "-maxrate", "20M", "-bufsize", "40M", "-g", "120",
            "-tag:v", "hvc1", "-movflags", "+faststart"
        )
    },
    @{
        # 60 s @ 24 fps used for open/seek latency loops.
        Name = "1080p24_60s.mp4"
        Args = @(
            "-hide_banner", "-loglevel", "error", "-y",
            "-f", "lavfi", "-i", "testsrc2=size=1920x1080:rate=24:duration=60",
            "-c:v", "libx264", "-preset", "veryfast", "-pix_fmt", "yuv420p",
            "-b:v", "8M", "-maxrate", "8M", "-bufsize", "16M",
            "-movflags", "+faststart"
        )
    }
)

$total = [Diagnostics.Stopwatch]::StartNew()
foreach ($job in $jobs) {
    $dest = Join-Path $OutDir $job.Name
    if ((Test-Path -LiteralPath $dest) -and !$Force) {
        Write-Host "exists: $dest"
        continue
    }
    $sw = [Diagnostics.Stopwatch]::StartNew()
    Write-Host "generating: $($job.Name) ..."
    & $FFmpeg @($job.Args) $dest
    if ($LASTEXITCODE -ne 0) {
        throw "ffmpeg failed for $($job.Name)"
    }
    $sw.Stop()
    $size = (Get-Item -LiteralPath $dest).Length
    Write-Host ("generated: {0} ({1:N2} MiB, {2:N1}s)" -f $job.Name, ($size / 1MB), $sw.Elapsed.TotalSeconds)
}
$total.Stop()
Write-Host ("media ready in {0:N1}s: {1}" -f $total.Elapsed.TotalSeconds, $OutDir)
