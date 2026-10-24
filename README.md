# IVideo

Platform-independent, performance-first video playback for GameMaker.

IVideo exists for one reason: to play video inside a GameMaker game with the lowest
possible CPU cost and the most stable frame pacing. On Windows it decodes with FFmpeg
hardware acceleration and presents decoded frames on the GPU with zero CPU pixel work;
other targets fall back to a fully optimized CPU pipeline.

## Platform Status

| Target | Decode | Presentation | Status |
| --- | --- | --- | --- |
| Windows x64 (DX11) | FFmpeg D3D11VA hardware | GPU (VideoProcessor → GM surface) | GPU path implemented in v2 |
| Windows x64 (fallback) | FFmpeg software (multithreaded) | GPU colour/shader or CPU upload | supported |
| Android arm64-v8a / x86_64 | FFmpeg software | CPU upload | supported |
| macOS / iOS | FFmpeg software | CPU upload | build integration ready |

`ivideo_is_supported()` and `ivideo_get_backend()` report the library backend. The
per-player decode/present path is reported by `player.decode_backend`
(`IVideoDecodeBackend`) and `player.present_mode` (`IVideoPresentMode`).

## Architecture

```text
GML (IVideoPlayer)
  -> one native call per frame: ivideo_update(handle, clock, paused)
  -> native player core (single lock-light hot path, SPSC frame ring)
  -> FFmpeg decoder worker thread
       Windows: D3D11VA hardware decode on the runner's own ID3D11Device
       other:   multithreaded software decode + GPU-shader/CPU conversion
  -> presentation
       SurfaceGPU: ID3D11VideoProcessor blits NV12/P010 -> RGBA8 directly into the
                   bound GameMaker surface (colour conversion + scaling on the GPU,
                   no CPU copies, main thread only submits the blit)
       BufferCPU:  decoded RGBA is written straight into a registered upload buffer;
                   GML uploads the new frame with one buffer_set_surface()
  -> draw_surface(player.surface, ...) (or player.draw(...))
```

Key v2 rules:

* The GML hot path is exactly **one native extension call per frame**
  (`ivideo_update`). Metadata is read from a 64-byte status buffer only when the
  format generation changes; the frame timestamp is read only when a new frame is
  presented.
* No GML-side scaling fallback. Output limiting is applied natively (GPU scaling or
  `sws_scale` in the CPU path) so the surface is already the final size.
* The decoder never retains a GameMaker buffer pointer across frames and never calls
  GameMaker APIs from the worker thread. GPU presentation runs on the main thread.
* Legacy ABI entry points (`ivideo_set_external_clock`, `ivideo_copy_frame`, scalar
  getters) remain supported for existing games.

Design details: [docs/ARCHITECTURE-v2.md](docs/ARCHITECTURE-v2.md) and
[docs/ABI-v2.md](docs/ABI-v2.md). Baseline audit of the pre-refactor code:
[docs/audit-baseline.md](docs/audit-baseline.md). Measured results:
[docs/PERFORMANCE.md](docs/PERFORMANCE.md).

## Build

### Requirements

- CMake 3.25 or newer
- A C++20 compiler for the target platform
- YoYoGames Extension Generator (`extgen`)
- An FFmpeg SDK for the target platform (Windows hardware decode needs a build with
  D3D11VA enabled; the repo helper scripts enable it)
- GameMaker for compiling the included test project

Generate bindings with the installed Extension Generator:

```powershell
extgen --config config.json
```

The generated preset targets Visual Studio 2022; this workstation uses Visual Studio
2026, so its ignored `CMakeUserPresets.json` provides `win-vs18-x64-release`:

```powershell
cmake --preset win-vs18-x64-release --fresh
cmake --build --preset win-vs18-x64-release
```

The resulting DLL is copied to `project/extensions/IVideo/IVideo.dll`.

The repository prefers vendored FFmpeg SDKs under `vendor/ffmpeg/<platform>`. You can
override the path with the `FFMPEG_ROOT` environment variable or CMake cache
variables. FFmpeg SDK payloads are intentionally not committed; populate the
documented layout locally or set `FFMPEG_ROOT` before configuring. See
`vendor/ffmpeg/README.md` and `vendor/ffmpeg/MINIMAL_PROFILES.md`.

The recommended Windows build is a single `IVideo.dll` with the trimmed FFmpeg
backend and the MSVC runtime linked statically. The helper script runs the full
Release pipeline (static FFmpeg SDK preparation, extension build, PE dependency
validation, smoke test, GameMaker compile and optional run):

```powershell
pwsh -File tools/build_windows_single_dll.ps1 -Clean -RunGameMaker
```

Pass `-Profile smoke` for the smallest FFmpeg; pass `-RegenerateBindings` only when
`api.gmidl` or generator configuration changed. The resulting
`project/extensions/IVideo/IVideo.dll` is the only Windows extension binary required
by the GameMaker project.

The recommended Android Release build also embeds a trimmed static FFmpeg backend:

```powershell
pwsh -File tools/build_android_single_so.ps1 -Clean
```

Development builds can link shared FFmpeg instead (see `third_party/CMakeLists.txt`
and the `IVIDEO_BUNDLE_FFMPEG_RUNTIME` option).

## Smoke Test

The Windows smoke test exercises the legacy native ABI (two simultaneous players,
external clocks, frame copy, seek, output reconfiguration):

```powershell
pwsh -File tests/smoke.ps1
```

## Performance Benchmark

A dedicated GameMaker benchmark project and driver script measure the real
end-to-end cost (main-thread update time, frame pacing, CPU usage, open/seek latency)
across 1080p60 single/multi-player, 4K60, open and seek scenarios, on both the GPU
and CPU presentation paths:

```powershell
pwsh -File tests/bench.ps1 -Tag baseline
```

Results land under `bench/results/`. See [docs/PERFORMANCE.md](docs/PERFORMANCE.md)
for the before/after tables and methodology.

## GameMaker Integration

Add these generated sources to the extension package:

- `project/scripts/IVideo_Wrappers/IVideo_Wrappers.gml`
- `project/scripts/GMExtCore/GMExtCore.gml`
- `project/extensions/IVideo/IVideo.dll`

`project/scripts/IVideoPlayer/IVideoPlayer.gml` is the supported GameMaker owner.
Call `update(chart_time, paused)` once from Step, draw `player.surface` with ordinary
`draw_surface` functions (or call `player.draw(x, y, ...)`), and call `close()` from
Clean Up:

```gml
video = new IVideoPlayer(working_directory + "video.mp4");
video.update(chart_time_seconds, paused);
if (video.ready()) draw_surface(video.surface, x, y);
```

On Windows the DX11 GPU backend is enabled lazily on first open by calling
`ivideo_set_gpu_context()` with the runner's own device/context/swapchain
(`os_get_info()`); this happens automatically inside `IVideoPlayer` and requires no
game-side code. A game can opt into the CPU-only path for testing with the
`IVIDEO_TEST_FORCE_CPU=1` environment variable (used by the test/bench projects).

The optional constructor arguments configure an aspect-preserving output limit:

```gml
video = new IVideoPlayer(
	working_directory + "video.mp4",
	IVideoOutputLimitMode.Contain,
	1280,
	720
);
```

Output limit modes:

- `IVideoOutputLimitMode.None`: preserve the source dimensions. This is the default.
- `IVideoOutputLimitMode.Contain`: fit within both limits without upscaling.
- `IVideoOutputLimitMode.Cover`: cover the limit rectangle without upscaling.

Call `player.setOutputLimit(mode, width, height)` to change the mode at runtime.
`player.width` / `player.height` describe the output surface; `player.source_width` /
`player.source_height` describe the decoded source frame.

The player exposes `open()`, `reopen()`, `play()`, `pause()`, `seek()`, `getState()`,
`getDuration()`, `getTimestamp()`, `getError()` and the public fields `state`,
`duration`, `timestamp`, `frame_rate`, `supported`, `backend`, `decode_backend`,
`present_mode`. Surfaces are recreated automatically after device/window events
invalidate them.

Audio output is intentionally not part of this library yet; timing is driven by the
game's clock (`update(chart_time, paused)`), which is the exact model used by rhythm
games and cutscene controllers.

## GameMaker Test Project

The `project` directory contains a deterministic GameMaker Runner test. It opens two
simultaneous players, reads the public surfaces back and checks decoded colour
channels and orientation, verifies seek accuracy and long-run frame stability, reports
the active decode/present backend, and optionally exits automatically when
`IVIDEO_TEST_AUTO_EXIT=1`:

```powershell
gm-cli compile "IVideo.yyp" --target=windows --runtime=vm
gm-cli run "IVideo.yyp" --target=windows --runtime=vm
```

Run these commands with `project` as the working directory. The repository helper
`pwsh -File tools/gm_build.ps1 -Action runner` automates the same (and works around
the environment's GameMaker CLI tool download restrictions).

## Known Limitations (v2)

**Accurate seek latency on the Windows GPU path.** On some AMD drivers (observed on
Radeon Vega 8), the hardware decoder pays a one-off 0.5-0.9 s driver cost on the
first decode after `avcodec_flush_buffers` (which every accurate seek requires).
The seek is fully accurate and runs on the decode worker (the main thread only
submits), but a seek can take ~0.6-1.1 s on that hardware. Measured cost is
independent of GameMaker, multithread protection, FFmpeg pool sizing and frame
threading (reproduced in a standalone FFmpeg probe). The CPU fallback seeks in
4-34 ms. `IVIDEO_SEEK_NO_FLUSH=1` skips the flush (seek becomes ~2 ms) but is
**unsafe for backward seeks** (stale decoded frames can be presented); it exists for
debugging only. A future version can add a fast/keyframe-only seek mode or a
CPU-assisted seek hand-off.

**Colour matrix on some drivers.** The GPU path converts colours with
`ID3D11VideoProcessor`. Drivers that ignore studio/limited-range DXGI colour spaces
(observed: AMD Vega 8) resolve limited-range BT.709 material with a BT.601 matrix,
which shifts greens/reds slightly (mean error ~6.7/255 on synthetic content, worst
~38 at hard edges). Drivers that honour the requested colour space are correct. A
shader-based correction pass is not part of v2.

**10-bit / HDR sources** (P010/HDR) use the CPU fallback in v2; the decoded image is
converted on the CPU and uploaded. GPU HDR handling is planned.

**Rotation / sample-aspect-ratio** metadata is not applied; frames are presented
pixel-square. Videos stored rotated are shown as stored.

**GameMaker GPU-context requirement.** The zero-copy path requires the runner to
expose its D3D11 device/context through `os_get_info()` (Windows DX11 runner). Other
targets automatically use the optimized CPU path.

## License


IVideo source code is available under the MIT License. FFmpeg is a separate project
with its own LGPL/GPL licensing terms. Review the configuration and license of the
FFmpeg build you distribute with your game.

See `THIRD_PARTY_NOTICES.md` for additional details.
