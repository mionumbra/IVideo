# IVideo v2 — Windows D3D11 GPU backend notes (gpu-backend)

Owner: gpu-backend. Scope: `src/native/gpu/**`, `spike/**`, this note.
Machine probed: AMD Radeon Vega 8 (Ryzen 5 3500U, Raven / VCN 1.0), driver
31.0.21925.1001, Windows 11; FFmpeg 6.0 shared SDK; VS 2026 / Windows SDK 10.0.26100.

## 1. Probe (spike/)

`spike/d3d11va_probe.cpp` is a standalone Win32 probe that mirrors the production
integration: it creates the same device the GameMaker runner creates
(`D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT`), decodes
with FFmpeg D3D11VA on that device, converts/presents with
`ID3D11VideoProcessor` into a surface-like RGBA8 texture, and validates against
libswscale references.

Reproducible build/run (from repo root):

```
cmake -S spike -B spike/build -G "Visual Studio 18 2026" -A x64 -T v145
cmake --build spike/build --config Release
spike\build\Release\d3d11va_probe.exe <video> [--frames N] [--sw-bench]
    [--experiments] [--multithread] [--caps-only] [--no-compare]
```

FFmpeg DLLs are copied next to the exe by the spike CMakeLists
(`FFMPEG_ROOT=D:/Users/User/Documents/ffmpeg`). Test media is generated with the
local `ffmpeg.exe` into `spike/media/` (testsrc2 1080p60 with an *explicit* encode
matrix via `scale=out_color_matrix=bt709|bt470bg:out_range=tv`, plus the supplied
`1-MV-1_new.mp4` HEVC 1080p60 benchmark clip).

## 2. Verified capabilities

| Item | Result |
| --- | --- |
| D3D11 device with BGRA+VIDEO_SUPPORT on Vega 8 | OK, `ID3D11VideoDevice`/`ID3D11VideoContext` QI S_OK |
| `ID3D11VideoContext1` | available (needed for exact colour space API) |
| H.264 D3D11VA decode | yes, NV12 1920x1088 surface, array=20, `frame->data[1]`=slice |
| HEVC Main D3D11VA decode | yes (NV12) |
| HEVC Main10 decode | driver exposes `HEVC_VLD_MAIN10` with P010 (not used in v2) |
| VP input `DXGI_FORMAT_NV12` | `CheckVideoProcessorFormat` = 0x3 (input+output) |
| VP input `P010` | 0x3 (not used in v2) |
| VP output `R8G8B8A8_UNORM` | 0x3, output view created on RTV / RTV|SRV textures |
| VP output `B8G8R8A8_UNORM` | 0x3, output view created |
| VP output `R10G10B10A2_UNORM`, `R16G16B16A16_FLOAT` | 0x3 (future HDR) |
| VP output view on **MSAA** surface texture | rejected (`E_INVALIDARG`) -> backend returns 0 binding (CPU fallback) |
| VP processor created for 1920x1080 -> 1920x1080 and -> 1280x720 | yes; scaling produces valid output |
| VP caps | DeviceCaps=0x19, FeatureCaps=0x8E6, RateConversionCapsCount=1, MaxInputStreams=52 |

### Timings (1080p60 H.264 tagged clip, 180-frame pass after 15-frame warm-up)

| Measurement | Value |
| --- | --- |
| HW decode wall (includes GPU decode wait) | ~4.7 ms/frame |
| VP blit submission (main thread cost) | ~0.21 ms/frame |
| GPU completion after blit (event query) | ~0.3-2.7 ms/frame |
| Serial decode+blit+sync | ~7.6 ms/frame => 130.9 fps |
| SW decode baseline (same clip, no conversion) | 112.8 fps |

Per-frame main-thread cost of the GPU path is only the blit submission
(~0.2 ms); decode happens on the worker thread. HEVC numbers from the supplied
benchmark clip are recorded in the Phase-1 report to Lead.

## 3. Production backend (src/native/gpu/)

`IVideo_d3d11.cpp` implements `ivideo::IVideoGpuBackend` (frozen
`src/native/IVideo_gpu.h`); `IVideo_gpu_null.cpp` provides the null backend and
the factory for non-Windows targets. Exactly one
`ivideo::createVideoGpuBackend()` definition exists per platform build.

- `initialize(device, context, swapchain)`:
  - QI `ID3D11Device`, `ID3D11DeviceContext`, `ID3D11VideoDevice`,
    `ID3D11VideoContext`; optional `ID3D11VideoContext1`.
  - QI `ID3D10Multithread` and `SetMultithreadProtected(TRUE)` — required because
    FFmpeg D3D11VA submit calls happen on the decoder worker thread while
    `presentFrame` blits on the GML main thread, both using the runner's
    immediate context. This is exactly what the runner's built-in Media
    Foundation video player does (`Files/Graphics_API/DirectX11/Video/VideoPlayer.cpp`).
    Protection is intentionally left enabled, matching the runner.
  - Creates the D3D11VA `AVBufferRef` on the GameMaker device
    (`AVD3D11VADeviceContext.device/device_context`, AddRef'd because FFmpeg
    releases them on teardown).
  - `available()` only becomes true after every step succeeded.
- `hwDeviceContext()`/`hwPixelFormat()`: immutable after `initialize()` (safe from
  the decoder worker); return the borrowed D3D11VA buffer and
  `AV_PIX_FMT_D3D11`. `hardware decode init` failure -> `available()==false` and
  the player uses the CPU path.
- `bindCurrentTargetOutput(w,h)`: `OMGetRenderTargets(1)` ->
  `GetResource` -> `ID3D11Texture2D`; validates single-sample
  `R8G8B8A8_UNORM` (also accepts `B8G8R8A8_UNORM`) and exact w/h; AddRef/caches
  and returns an opaque binding id.
- `presentFrame(binding, frame, dest)`: lazily creates per-binding
  `ID3D11VideoProcessorEnumerator`/`VideoProcessor`/`OutputView` from
  `frame->width/height`; NV12-only (P010/10-bit and HDR/BT.2020 frames return
  false -> CPU fallback); input view from `frame->data[0]` (texture) +
  `frame->data[1]` (array slice); video-processor blit with source rect =
  decoded display rect and destination = `dest` (the full bound surface in the
  player's current usage). No CPU sync, no readback.
- `isOutputValid(binding)`: false when the binding is missing/shut down or the
  D3D11 device is removed. Limitation: because the backend holds a reference to
  the GM surface texture, it cannot detect a *GameMaker-side* surface
  recreation for that same binding; the player's own format-generation /
  re-bind path handles that case.
- Only `ID3D11VideoDevice`/`ID3D11VideoContext(1)` calls are made: no OM/RS/PS/IA/
  Viewport state changes, so GameMaker's state cache stays valid.

## 4. Colour-space finding on this AMD driver (important)

The D3D11 video processor is the colour-conversion stage. Probe results with a
true BT.709 limited-range testsrc2 clip (references validated pixel-exact against
`ffmpeg.exe` metadata-aware decode):

| Setting | Result (mean abs diff vs correct sws BT.709 limited reference) |
| --- | --- |
| no colour calls (driver default) | 6.70 (matches BT.601 conversion) |
| legacy `D3D11_VIDEO_PROCESSOR_COLOR_SPACE` matrix=709, nominal 16..235 | 6.70 (ignored) |
| `VideoProcessorSetStreamColorSpace1(STUDIO_G22_P709)` + output `RGB_FULL_G22_P709` | 6.70 (ignored) |
| same, set before output-view creation | 6.70 (ignored) |
| input `FULL_G22_P709` (full-range type) | matches full-range BT.709 conversion (matrix honoured) |

Conclusion: this driver honours *full-range* DXGI colour-space types but silently
ignores any *studio/limited-range* YCbCr colour space for the video processor
input, so limited-range BT.709 content is converted with the driver's fixed
BT.601 matrix. The production backend still applies the correct
`ID3D11VideoContext1` mapping (so Windows driver stacks that implement it behave
correctly and future drivers inherit the fix); the Vega 8 result is BT.601
colour for HD content. This is documented rather than hidden: correctness target
(mean < 2 vs sws BT.709) is **not** met on this driver; mean ~6.7 on synthetic
content.

### 4.1 Two-pass range-expansion workaround: tested and rejected

Idea (option b from Lead): pass 1 converts the decoded limited-range NV12 into a
full-range NV12 texture with the video processor, pass 2 declares the input as
full-range BT.709 (honoured by this driver) and converts to RGBA8 — all inside
the video API, one extra small blit.

Measured result on the validated BT.709-limited testsrc2 clip:

| pass 1 output colour space | vs correct BT.709-limited ref | vs full-range 709 ref |
| --- | --- | --- |
| none | mean 14.78 max 169 | mean 1.94 |
| output FULL_G22_P709 | mean 14.78 max 169 | mean 1.94 |
| output STUDIO_G22_P709 | mean 14.78 max 169 | mean 1.94 |
| output FULL_G22_P601 | mean 17.30 max 151 | mean 13.28 |

Pass 1 NV12 -> NV12 is effectively a copy: the output-side colour space does not
expand the range, so pass 2 sees the original limited-range samples and (correctly
for a full-range declaration) produces the full-range-709 rendering. The two-pass
approach cannot fix the colour on this driver, so it is not shipped (dead code
would only add a blit). v2 decision (Lead): option (a) accept + document the
BT.601-matrix limitation; a GPU shader chroma-correction pass is a future item,
not v2.

## 5. Multithread verification, logging, scaling

- `ID3D10Multithread::SetMultithreadProtected(TRUE)` returns the *previous*
  state; the backend verifies with `GetMultithreadProtected()` and refuses the
  GPU path (`initialize()` returns false, CPU fallback) if protection cannot be
  enabled. Protection is left enabled for the session (same as the runner's
  built-in video player).
- Concurrent probe (decoder worker + main-thread present on the same immediate
  context, 1080p60 H.264): 180 frames, 0 blit failures, `device_removed_reason=S_OK`,
  no decoder errors, sane output frame.
- Scaling: isolated video-processor scaler quality (same colour matrix on both
  sides) = mean abs 1.77 vs swscale bilinear; the earlier ~9.85 headline was
  dominated by the colour-matrix mismatch. VP scaling is kept; PLAYBACK_NORMAL
  and OPTIMAL_QUALITY behave identically.
- Diagnostics: set `IVIDEO_DEBUG_LOG=1` before launching the game to append to
  `%TEMP%\ivideo-gpu.log`. Logged: initialize steps + all QI HRESULTs,
  multithread before/set/after, bind ok/reject reasons, processor (re)creation,
  colour mode chosen (currently always `mode=1-pass`), and the first 8
  `presentFrame` results (binding, frame/surface dims, slice, dest, blit HRESULT)
  plus up to 8 failure reasons. The log is plain append mode and flushed per line;
  it costs nothing when the variable is unset.
- `IVIDEO_MT_PROTECT=0` is a *diagnostic* A/B switch that skips enabling
  `ID3D10Multithread` protection (default `1`). It is unsafe in production (the
  decoder worker and the GML main thread would race on the runner's immediate
  context) and only exists to isolate driver stalls in the GM integration tests.
  With the default `1` the backend still verifies `GetMultithreadProtected()`
  after enabling and refuses the GPU path if protection cannot be enabled.
- Multithread protection state on shutdown: the backend captures the previous
  state before enabling it and deliberately does **not** restore it (it stays
  enabled for the rest of the process, exactly like the runner's built-in Media
  Foundation video player). Restoring it to OFF could break later GPU work in the
  runner; restoring "the previous value we captured" would be possible but would
  still change the state GM's built-in video already relies on, so we match GM's
  behaviour instead. Documented, not silent.

## 6. Lifetime / shutdown contract (P0 hardening)

Reference ownership in the Win32 backend (all released in `shutdown()`, which is
idempotent and safe after a partially failed `initialize()`):

| Object | Owner | Released by |
| --- | --- | --- |
| `ID3D11Device` / `ID3D11DeviceContext` | backend QI ref + one extra AddRef pair handed to FFmpeg | shutdown (FFmpeg pair released by `av_buffer_unref` of the hw device ref) |
| `ID3D11VideoDevice` / `ID3D11VideoContext` / `ID3D11VideoContext1` | backend QI refs | shutdown |
| `ID3D10Multithread` | backend QI ref | shutdown (protection flag intentionally left enabled) |
| D3D11VA `AVBufferRef` | backend (`hwDeviceContext_`) | shutdown; the decoder only ever receives the *borrowed* pointer from `hwDeviceContext()` and must `av_buffer_ref()` it |
| per-binding `ID3D11Texture2D` (GM surface), output view, enumerator, processor, cached input views | binding | `releaseOutput()` / shutdown / `bindings_.clear()` |
| decoder array textures | FFmpeg frames / decoder | not owned by the backend; cached input views only hold references to them |

`shutdown()` order: mark unavailable -> drop all player bindings (releases all
GM surface references) -> unref the D3D11VA hw device context (releases FFmpeg's
device/context references) -> release multithread / VideoContext1 / VideoContext /
VideoDevice / context / device -> reset flags -> close the debug log. It never
releases GameMaker's own device/context/swapchain references (the backend only
ever releases the references it acquired itself), and it does not re-enable
anything on the device.

`releaseOutput(binding)` is idempotent (unknown/zero/stale ids are no-ops), safe
after shutdown and after device removal (it only releases COM views/bindings; it
makes no device calls), and is callable multiple times.

Device-loss handling: the first `isOutputValid()`/`presentFrame()` observation of
a non-S_OK `GetDeviceRemovedReason()` latches `deviceLost_`; afterwards
`bindCurrentTargetOutput()` returns 0, `presentFrame()` returns false and
`isOutputValid()` returns false, so the player falls back to the CPU path.

After `releaseOutput()` the backend holds **no** reference to the GameMaker
surface texture: the binding's texture reference and output view (which holds its
own resource reference) are destroyed together. Only while a binding is active
does the backend keep one AddRef on the bound surface (needed for the output
view). Nothing else in the backend references GM textures/surfaces.

Full ordering of every step is written to `%TEMP%\ivideo-gpu.log` when
`IVIDEO_DEBUG_LOG` is set (bind ok/fail, release, processor recreation, colour
mode, first presents, shutdown steps) — use it to see the last completed step
when triaging a crash during close/game_end.

## 7. Follow-ups / v2 limitations

- 10-bit/P010 and HDR (PQ/HLG/BT.2020) sources use the CPU path (documented v2
  limitation); `presentFrame` returns false and the player falls back.
- Known issue (Vega 8 / AMD driver tested): limited-range HD content is converted
  with the driver's fixed BT.601 matrix (section 4); the correct
  `VideoContext1` mapping is applied but ignored by this driver. Two-pass video
  API workaround rejected (4.1). Future item: optional GPU chroma-correction
  pass; not v2.
- Scaling: video-processor scaling kept (isolated quality mean abs 1.77).
- Rotation/SAR not handled (v2 scope).
