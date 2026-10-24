# IVideo v2 Architecture (performance-first)

Status: FROZEN for implementation. Owner: Lead. Updated: 2026-10-24.

## 1. Goal

Make IVideo the fastest way to play video inside a GameMaker game. The public
GML usage stays familiar (`IVideoPlayer` + `update()` + `surface`), but the hot
path must stop doing CPU work that the GPU can do for free.

Measured acceptance targets (bench project, see `bench/`):

| Scenario | Target |
| --- | --- |
| 1080p60, 1 player | main-thread `update()` < 0.5 ms, no CPU frame copy |
| 1080p60, 2-4 players | linear scaling of the above, stable 60 fps |
| 4K60, 1 player | hardware decode + GPU present, main thread < 0.5 ms |
| open | < 150 ms for local MP4 (no redundant first seek) |
| seek | < 40 ms typical, target frame only (no pre-target conversion) |

## 2. Presentation strategies

### 2.1 GPU path (primary, Windows DX11 in v2)

```
GML init:
  info = os_get_info()
  ivideo_set_gpu_context(info.video_d3d11_device,
                         info.video_d3d11_context,
                         info.video_d3d11_swapchain)

open:
  native open  -> FFmpeg D3D11VA hardware decode on the runner's own
                  ID3D11Device (device created with VIDEO_SUPPORT, so
                  ID3D11VideoDevice / decoder are available)
  GML creates one surface_rgba8unorm output surface at the negotiated size
  GML binds it once:
      surface_set_target(surf); draw_flush()
      ok = ivideo_bind_surface(handle)          // native caches the surface's
      surface_reset_target()                    // ID3D11Texture2D (queried from
                                                // the current render target)

per frame (Step):
  packed = ivideo_update(handle, clock, paused) // ONE extension call
      -> worker already decoded the newest due frame on the GPU
      -> main thread: ID3D11VideoProcessor Blt NV12 -> bound RGBA8 surface
         (colour conversion + scaling, zero CPU copies)
  read timestamp/geometry from the status buffer (buffer_peek only)

draw:
  draw_surface(player.surface, x, y)            // ordinary GameMaker draw
```

Why this is the fastest feasible path inside a GameMaker extension:

* decoding happens in the GPU's fixed-function video decoder (FFmpeg D3D11VA);
* the decoded frame never leaves GPU memory;
* colour conversion and output scaling happen in `ID3D11VideoProcessor`;
* the only per-frame CPU work is clock math, queue bookkeeping and one Blt
  submission; the main thread never touches pixels;
* GameMaker's graphics pipeline state is not modified (video API only), so
  `draw_surface` afterwards behaves exactly as before.

The output surface is obtained through the currently bound render target
(`OMGetRenderTargets` -> `GetResource`). `surface_get_texture()` returns a
GameMaker texture id, which is not a native texture pointer, so it is not used
for writing. It remains usable for read-only shader sampling by game code.

### 2.2 CPU fallback (portable: all other targets, unsupported codecs/HW)

```
open: native open -> FFmpeg software decode
      GML allocates one persistent buffer of slots * frame_bytes and binds it
          ivideo_bind_upload_buffer(handle, buffer) -> slot count (>=1)
per frame:
      packed = ivideo_update(handle, clock, paused)   // ONE extension call
      worker thread: sws_scale / plane copy writes RGBA directly into the
                     upload slot (no intermediate heap frame)
      GML (inside update, only when a new frame arrived):
          buffer_set_surface(buffer, surface, slot * frame_bytes)
```

All legacy optimisations apply here: multithreaded FFmpeg decode, pooled
frames, drop-late-frames-before-conversion, seek frame skipping, tuned
`probesize`/`analyzeduration`, direct-to-buffer conversion.

### 2.3 Null / compatibility

Legacy ABI functions (`ivideo_set_external_clock`, `ivideo_copy_frame`, the
scalar getters) remain exported and keep their old semantics so existing games
keep working. The v2 player uses the new hot path only.

## 3. Threading and ownership (native)

* `Player` owns one decode worker thread. The worker decodes + converts/presents
  into GPU or into a registered upload slot; it never calls GameMaker APIs and
  never touches the GML thread.
* The GML thread only runs `ivideo_update`/`ivideo_bind_*` and trusts packed
  atomics for snapshots. No mutex is held while pixels are copied.
* Frame queue: bounded ring of preallocated frame objects (capacity tuned for
  4K memory: default 3 for SW, hardware frames are lightweight handles).
* Handle = (index, generation). Stale handles are rejected, never aliased.
* The GPU backend is process-wide (device/context shared). VideoProcessor and
  output views are per-player bindings. `ivideo_shutdown()` closes players,
  then the backend.

## 4. Module layout

```
src/native/
  IVideo_core.h/.cpp            Frame, OutputLimit, helpers, Player core object
  IVideo_ffmpeg_decoder.h/.cpp  FFmpeg demux/decode/seek/conversion + hw decode
  IVideo_gpu.h                  ABSTRACT GPU backend interface (frozen)
  gpu/IVideo_d3d11.cpp          Windows DX11 backend (D3D11VA + VideoProcessor)
  gpu/IVideo_gpu_null.cpp       Null backend (always available, reports None)
  IVideo_native.cpp             ABI implementation, registry, Player glue
  IVideo_native.h               includes generated code_gen/native/... header
```

`IVideo_gpu.h` is the only interface between the decoder/player and the GPU
backend. `gpu-backend` owns `gpu/`; `native-core` owns the rest.

## 5. GML layer

`project/scripts/IVideoPlayer/IVideoPlayer.gml` (owner: gml-layer):

* one `ivideo_update()` call per frame in all modes;
* a 64-byte status buffer bound once per player (timestamp, geometry, frame
  bytes, backend, present mode) read with `buffer_peek` only when a new frame
  or a new format generation appears;
* one output surface, (re)created and re-bound only on format change, surface
  loss or output-limit change; CPU mode additionally keeps one upload buffer;
* no GML-side scaling pass, no dual-surface fallback chain, no per-frame
  metadata getters.

## 6. Correctness / fallback rules

1. GPU init failed or codec unsupported by the hardware decoder -> CPU fallback
   (reported via `ivideo_get_decode_backend` / status buffer).
2. GPU present failed for a frame (surface lost) -> bit 52 of the packed update
   value asks GML to re-create and re-bind the surface; CPU fallback remains
   valid for that frame.
3. 10-bit / P010 / HDR sources: v2 uses the CPU path (documented limitation);
   GPU HDR is a follow-up.
4. Rotation / SAR / non-square pixels: follow-up (documented).
5. Audio: out of scope for v2.

## 7. Verification

* `tests/smoke.ps1` (native ABI) updated for v2.
* GameMaker test project (`project/`) keeps the colour/layout/seek/serial
  checks and reports the active decode backend.
* `bench/` project measures baseline vs refactor: update time, presented frame
  count, real frame delta, process CPU, open/seek latency.
* Performance report: `docs/PERFORMANCE.md` (Lead) with before/after tables.
