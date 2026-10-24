# Baseline vs v2 GPU path — final comparison

Measured on the same workstation (Ryzen 5 3500U / Radeon Vega 8, Windows 11,
GameMaker runtime 2026.0.0.23, Windows DX11 runner) with the same media and the same
benchmark project (`tests/bench.ps1`, 60-frame warmup; 300 measured frames for 1080p,
120 for 4K).

- baseline: pre-refactor DLL, SHA-256 `9B21362C...` (software decode, CPU conversion,
  buffer upload, ~16 extension calls/player/frame)
- v2 GPU: current DLL SHA-256 `7EDF64E9A02B8D17379B061B5DC137F74BD6E2EBCD2557FDBA662AAF645A7FAE`
  (FFmpeg D3D11VA hardware decode + `ID3D11VideoProcessor` direct present, 1 extension
  call/frame, 0 CPU pixel copies)

Raw per-mode JSON: `bench/results/raw/baseline-pre-refactor/` and
`bench/results/raw/v2-gpu-final*/`.

## Playback

| mode | game fps base → v2 | presented fps base → v2 | update avg base → v2 | update p95 base → v2 | CPU % (1 core) base → v2 |
| --- | --- | --- | --- | --- | --- |
| 1080p60 single | 60.19 → 60.20 | 54.37 → **60.20** | 5.31 ms → **0.442 ms** (12x) | 7.71 → 0.784 ms | 176.7 % → **34.3 %** |
| 1080p60 2-way | 59.39 → 60.17 | 39.78 → **60.17** | 10.36 ms → **0.798 ms** (13x) | 18.02 → 1.41 ms | 260.5 % → **44.9 %** |
| 1080p60 4-way | 18.80 → **60.38** | 18.80 → **54.75** | 50.32 ms → **1.24 ms** (40x) | 62.73 → 2.25 ms | 438.8 % → **76.2 %** |
| 2160p60 HEVC | 57.79 → 60.45 | 12.04 → **57.94** | 4.65 ms → **0.643 ms** (7x) | 24.10 → 0.964 ms | 121.0 % → **45.2 %** |

`update` is the total main-thread cost of all players in one frame (one
`ivideo_update()` extension call per player per frame). decode/present backend in all
v2 rows: `D3D11VA` / `SurfaceGPU`. CPU % is Runner.exe CPU time / wall time relative
to one logical core (divide by 8 for machine-wide %).

## Latency

| mode | baseline | v2 GPU |
| --- | --- | --- |
| open (20 iterations) | 113.02 ms avg (p50 101.4, p95 144.2) | 644.78 ms avg (p50 635.7, p95 748.3) — first hardware decode pays a one-off driver session init (~0.5-0.7 s) on this AMD GPU |
| seek (5 iterations) | 519.52 ms avg, **3/5 ops timed out** | 872.59 ms avg, **0/5 failed** (p50 785.1, p95 933.1) — accurate result every time; cost is one `avcodec_flush_buffers` → D3D11VA driver re-init stall, reproduced outside GameMaker |

Open and seek are the two remaining regressions. Both are dominated by AMD D3D11VA
driver costs outside our control (see `docs/PERFORMANCE.md` and README "Known
Limitations"): the first hardware decode after open and after every
`avcodec_flush_buffers` pays ~0.5-0.9 s. Playback (the perf goal) is unaffected.
Skipping the flush makes seeks ~2 ms but is unsafe for backward seeks (stale frames),
so it stays opt-in for debugging (`IVIDEO_SEEK_NO_FLUSH=1`).

## Verification

- `project/` GameMaker runner test (GPU path): `IVIDEO_TEST_PASS` — 2 simultaneous
  players, D3D11VA decode + SurfaceGPU present, colour quadrants/alpha/integrity
  (1000+ GM render-state readbacks), 10/10 rapid seek accuracy checks, 180-step
  stability, clean shutdown, no crash.
- `tests/smoke.ps1` (legacy native ABI): PASS on the v2 DLL.
- CPU fallback path (`IVIDEO_TEST_FORCE_CPU=1`): PASS (software decode + upload
  buffer), including the same colour/layout/seek/stability suite.
- Benchmark harness: `bench/results/` (baseline, provisional GPU, final GPU, seek
  isolation, teardown checks, probe findings).
