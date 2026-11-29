# IVideo v2 ABI (FROZEN)

Source of truth: `api.gmidl` (extgen regenerates `code_gen/`, the GML wrappers and
`project/extensions/IVideo/IVideo.yy`). This document adds the semantics that
the schema cannot express. Do not change names/layouts without Lead approval.

## Enums (api.gmidl)

```
IVideoState           Closed=0 Opening=1 Ready=2 Playing=3 Paused=4 Seeking=5 Ended=6 Error=7
IVideoOutputLimitMode None=0 Contain=1 Cover=2
IVideoBackend         None=0 FFmpeg=1                     (library backend)
IVideoDecodeBackend   None=0 Software=1 D3D11VA=2 VideoToolbox=3 MediaCodec=4
IVideoPresentMode     None=0 SurfaceGPU=1 BufferCPU=2
```

## Function list (v2 additions in bold)

| Function | Purpose |
| --- | --- |
| `ivideo_init()`, `ivideo_shutdown()` | process lifecycle (start/finish hooks) |
| `ivideo_is_supported() : bool`, `ivideo_get_backend() : int32` | capability discovery |
| **`ivideo_set_gpu_context(device, context, swapchain : pointer) : bool`** | global GPU init; pass `os_get_info()`'s `video_d3d11_device` / `video_d3d11_context` / `video_d3d11_swapchain` (pointer values). Call once after `ivideo_init`, before opening players. Returns false when no GPU backend is available (players use CPU path). |
| **`ivideo_get_gpu_status() : int32`** | 0 = no GPU backend, 1 = initialised |
| `ivideo_open(path) : int32`, `ivideo_open_ex(path, mode, width, height) : int32` | open, returns handle (`0` = failure) |
| `ivideo_close(handle) : bool` | close + free resources |
| `ivideo_play/pause(handle)`, `ivideo_seek(handle, seconds)` | playback control |
| `ivideo_set_external_clock(handle, seconds, paused) : bool` | legacy clock entry |
| **`ivideo_update(handle, seconds, paused) : real`** | hot path: clock + due-frame select + present; packed return below |
| **`ivideo_bind_surface(handle) : int32`** | bind the currently active GM render target as GPU output; 1 bound, 0 GPU unavailable, -1 error |
| **`ivideo_bind_upload_buffer(handle, buffer) : int32`** | register the CPU upload buffer; returns slot count (>=1) or 0 |
| **`ivideo_bind_status_buffer(handle, buffer) : bool`** | register the 64-byte status buffer (layout below) |
| **`ivideo_get_decode_backend(handle) : int32`**, **`ivideo_get_present_mode(handle) : int32`** | one-time capability queries |
| `ivideo_set_output_limit(handle, mode, width, height) : bool` | output scaling limit |
| scalar getters (`get_state/size/source_size/format_generation/duration/frame_serial/frame_timestamp/frame_bytes`) | legacy compatibility; v2 player uses them only on generation change |
| `ivideo_copy_frame(handle, buffer) : bool` | legacy CPU copy (still supported) |
| `ivideo_get_error(handle) : string` | last error message |

## Packed return value of `ivideo_update`

`double`, exact integer < 2^53. `-1.0` = invalid/closed handle.

| Bits | Field |
| --- | --- |
| 0..31 | frame serial (uint32, `0` = no frame presented yet) |
| 32..43 | format generation id (12 bits, wraps) |
| 44..45 | CPU upload slot (0..3; 0 on GPU path) |
| 46 | this call presented a new frame |
| 47 | playing |
| 48 | ended |
| 49 | error |
| 50 | GPU presentation path active for this player |
| 51 | seeking |
| 52 | GPU output surface needs (re)binding |

GML extraction (signed-safe for values < 2^53):

```gml
var serial = ret & 0xFFFFFFFF;
var gen    = (ret >> 32) & 0xFFF;
var slot   = (ret >> 44) & 3;
var newFrame = (ret & (1 << 46)) != 0;
```

## Status buffer (64 bytes, little endian)

| Offset | Type | Field |
| --- | --- | --- |
| 0 | f64 | presented frame timestamp seconds (`-1` = none) |
| 8 | f64 | duration seconds |
| 16 | i32 | source width |
| 20 | i32 | source height |
| 24 | i32 | output width |
| 28 | i32 | output height |
| 32 | i32 | frame bytes (RGBA) |
| 36 | i32 | current frame serial |
| 40 | i32 | format generation |
| 44 | i32 | decode backend (`IVideoDecodeBackend`) |
| 48 | f64 | source frame rate (fps, 0 = unknown) |
| 56 | i32 | present mode (`IVideoPresentMode`) |
| 60 | i32 | last presented CPU upload slot |

> **GML note:** `buffer_peek()` returns `int64`; `int64 / int64` is integer division
> (`1280 / 720 == 1`). Cast sizes with `real()` before computing aspect ratios or scales;
> the bundled `IVideoPlayer` already publishes `width`/`height`/`source_*` as reals.

The native side writes the buffer during `ivideo_update`, before returning.
The buffer must stay alive until `ivideo_close`/`ivideo_shutdown`.

## Required GML call sequences

GPU initialisation (once, after `ivideo_init`):

```gml
var _info = os_get_info();
var _gpu = ivideo_set_gpu_context(
    _info[? "video_d3d11_device"],
    _info[? "video_d3d11_context"],
    _info[? "video_d3d11_swapchain"]);
```

Open / format-generation change (per player):

```gml
// 1. status buffer once per player, >= 64 bytes, persistent
if (!buffer_exists(status)) status = buffer_create(64, buffer_fixed, 1);
ivideo_bind_status_buffer(handle, status);

// 2. after generation is known (poll update once):
//    read output width/height/frame bytes from the status buffer
if (surface_exists(surface)) surface_free(surface);
surface = surface_create(out_w, out_h, surface_rgba8unorm);

// 3. GPU path (present_mode from status buffer == SurfaceGPU):
surface_set_target(surface);
draw_flush();
var _ok = ivideo_bind_surface(handle);   // 1 = bound
surface_reset_target();

// 4. CPU path (present_mode == BufferCPU): upload buffer, slots from native
var _slots = ivideo_bind_upload_buffer(handle, upload_buffer);
// upload_buffer size = _slots * frame_bytes (frame_bytes from status buffer)
```

Per frame:

```gml
var _ret = ivideo_update(handle, clock_seconds, paused);
if (_ret >= 0 && (_ret & (1 << 46))) {
    if (present_mode == 1) {                       // SurfaceGPU
        // native already wrote the latest frame into the bound surface
    } else {                                       // BufferCPU
        var _slot = (_ret >> 44) & 3;
        buffer_set_surface(upload_buffer, surface, _slot * frame_bytes);
    }
    timestamp = buffer_peek(status, 0, buffer_f64);
}
```

Notes:

* `ivideo_bind_surface` must be called while the surface is the active target,
  after a `draw_flush()` so the runner has really bound the render target; the
  native side then queries the current render target texture and caches it.
* When packed bit 52 is set, GML must recreate the surface if needed and repeat
  the GPU binding sequence.
* `ivideo_bind_upload_buffer` may be called again after any format-generation
  change (frame bytes changed).
* On `close()` the native side releases surface bindings/buffers; GML frees the
  GameMaker resources.

## Error conventions

* `int32` returning functions: `0` = failure/unavailable, `1` = success;
  `ivideo_bind_surface` and `ivideo_bind_upload_buffer` additionally use `-1`
  for "invalid handle".
* `bool` functions: `false` = failure.
* Detailed messages: `ivideo_get_error(handle)`; `0` handles return a generic
  message.
* All functions are safe to call with stale/closed handles (no crash, return
  failure sentinel).
