# IVideo benchmark harness

Measures the GameMaker-visible cost of the IVideo extension: per-frame
`IVideoPlayer.update()` time, presented frame counts, real frame delta/FPS,
process CPU use, and open/seek latency — on the real GameMaker Windows VM
runner (not a mock).

Everything here is a standalone GM project (`bench/project/`) so it never
touches the test project in `project/`.

## Quick start

```powershell
# 1. one-time: generate the deterministic media set (~120 s with ffmpeg)
powershell -File bench/make_media.ps1

# 2. run the full baseline (frozen pre-refactor DLL + generated scripts)
powershell -File tests/bench.ps1 -Tag baseline-pre-refactor -Assets baseline

# 3. after the refactor: compile current sources and measure the live tree
powershell -File tests/bench.ps1 -Tag v2-refactor -Assets live -Build

# v2 A/B: CPU presentation path vs D3D11VA/SurfaceGPU path (same compiled game;
# the player's __ivideo_ensure_gpu() honours IVIDEO_TEST_FORCE_CPU=1)
powershell -File tests/bench.ps1 -Tag v2-cpu -Assets live -Modes "1080p60-single,1080p60-2way,1080p60-4way,4k60-single,open,seek" `
    -SkipSync -SkipCompile -EnvVars "IVIDEO_TEST_FORCE_CPU=1;IVIDEO_BENCH_GPU_STATUS=1"
powershell -File tests/bench.ps1 -Tag v2-gpu -Assets live -Modes "1080p60-single,1080p60-2way,1080p60-4way,4k60-single,open,seek" `
    -SkipSync -SkipCompile -EnvVars "IVIDEO_BENCH_GPU_STATUS=1"

# fast single-mode loop while iterating
powershell -File tests/bench.ps1 -Tag iter -Assets live -Build -Modes "1080p60-single"

# compare two result files into a markdown table
powershell -File bench/compare.ps1 -Before bench/results/baseline-pre-refactor.json -After bench/results/v2-gpu.json
```

Notes:

* `-EnvVars "A=1;B=2"` sets extra environment variables for the game process
  (`-Env` hashtable also works when calling the script in-process). Used for
  `IVIDEO_TEST_FORCE_CPU`, `IVIDEO_BENCH_GPU_STATUS`, `IVIDEO_BENCH_FRAMES`, ...
  `-Env`/`-EnvVars` are recorded in the results metadata.
* One mode per run is cheap: `-Modes <name>`; `-Skip <a,b>` skips modes;
  `-SkipExisting` reuses already-recorded per-mode JSON from
  `bench/results/raw/<tag>/`. Stale `IVideoBench` Runner processes are killed
  before/after every mode so a cancelled window never skews the next CPU sample.
* Machine contention matters: only one Runner.exe benchmark process should run
  at a time, especially for GPU rows (hardware decode/present timings are
  sensitive to other agents' GPU/CPU load).
* `bench/results/PROBE-FINDINGS.md` documents the GM GPU/runtime facts measured
  by probe mode (`os_get_info()` is a DS map, D3D11 pointers are `ptr` values,
  `surface_get_texture` is not a native texture pointer).

Results:

- `bench/results/<tag>.json` — full machine-readable record (metadata, DLL
  sha256, per-mode raw JSON, CPU samples).
- `bench/results/<tag>.md` — markdown table summary.
- `bench/results/raw/<tag>/` — per-mode JSON, `stdout.log` and `compile.log`.

## Modes

| Mode | Media | Streams | What it measures |
| --- | --- | --- | --- |
| `1080p60-single` | 1080p60.mp4 | 1 | `update()` cost, decode/present throughput |
| `1080p60-2way` | 1080p60.mp4 | 2 | scaling of the same |
| `1080p60-4way` | 1080p60.mp4 | 4 | scaling / thread contention |
| `4k60-single` | 2160p60_hevc.mp4 | 1 | 4K decode + present |
| `open` | 1080p24_60s.mp4 | 1 | 20 × open→first-frame latency |
| `seek` | 1080p24_60s.mp4 | 1 | 20 × seek→target-frame latency |
| `probe` | – | – | dumps `os_get_info()` (D3D11 pointers), surface/texture facts, refresh rate |

Playback modes run `warmup` frames first, then record `frames` game frames. The
external clock is advanced from `delta_time`, so the measured scenario is
"real-time playback trough the player API", exactly like a game using it.

## Architecture of the measurement

* `bench/project/objects/obj_bench/` — `Create/Step/Draw/CleanUp` events.
  Configuration comes entirely from environment variables
  (`IVIDEO_BENCH_MODE`, `IVIDEO_BENCH_MEDIA`, `IVIDEO_BENCH_TAG`,
  `IVIDEO_BENCH_OUT_DIR`, `IVIDEO_BENCH_FRAMES`, `IVIDEO_BENCH_WARMUP`,
  `IVIDEO_BENCH_STREAMS`, `IVIDEO_BENCH_AUTO_EXIT`); the same compiled `.win`
  is reused for every mode.
* Timings use `get_timer()` (µs). `update()` is bracketed per player, per
  measured frame; serial changes give the presented-frame count.
* The object writes `IVideoBench_<tag>_<mode>.json` into
  `IVIDEO_BENCH_OUT_DIR` and prints `IVIDEO_BENCH_RESULT <json>`.
* `tests/bench.ps1` samples `Runner.exe`'s `TotalProcessorTime` every 100 ms,
  merges everything, and writes the JSON/markdown above. CPU% is relative to a
  single logical core (100% = one core busy).
* Runs use `Runner.exe -jsonErrors -game <win>` directly (no Igor/recompile per
  mode). Compilation is done once through `gm-cli`; see
  [`tools/gm_build.md`](../tools/gm_build.md) for the machine-specific quirks
  (proxy, licence, Igor cache, prefab-skip ProjectTool shim, FFmpeg DLLs next to
  the `.win`).

## Baseline vs refactor assets

`-Assets baseline` copies the frozen pre-refactor artifacts from
`bench/baseline/` over a fresh copy of the live extension/scripts, so baseline
numbers stay reproducible after the v2 refactor rewrites `src/native/`,
`project/scripts/IVideoPlayer/` and the generated wrappers. See
`bench/baseline/MANIFEST.json`.

`-Assets live` uses the current `project/extensions` and `project/scripts`
(and `-Build` rebuilds `out/build/base` first). For v2 the live GML layer is
responsible for calling `ivideo_set_gpu_context()` from `os_get_info()` — the
bench object only exercises the public `IVideoPlayer` API.

`bench/baseline/ffmpeg/` and `bench/baseline/IVideo.dll` are binaries
(gitignored); if they are missing, copy the five `av*.dll`/`sw*.dll` runtime
DLLs and `IVideo.dll` from `project/extensions/IVideo/` at the commit/time the
baseline was frozen (hashes in `MANIFEST.json`).

## Media

`bench/make_media.ps1` regenerates, with `ffmpeg` (`testsrc2`):

* `1080p60.mp4` — h264 1920×1080@60, 12 s, 8 Mbps
* `2160p60_hevc.mp4` — hevc 3840×2160@60, 12 s, 20 Mbps
* `1080p24_60s.mp4` — h264 1920×1080@24, 60 s, 8 Mbps (seek/open loops)

Files live in `bench/media/` (gitignored). All timings are comparable only for
the same media set and the same GPU/CPU host; the JSON records host and DLL
hashes for that reason.
