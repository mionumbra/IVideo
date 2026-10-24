# GPU probe findings (GameMaker LTS 2026, Windows VM runner, live D3D11 surface)

Probe source: `bench/project/objects/obj_bench` (`IVIDEO_BENCH_MODE=probe`),
run through the real runner. Raw data:
`bench/results/probe-baseline-probe.json` (GM-side facts, identical for any DLL),
`bench/results/probe-v2-probe.json` (same, live v2 tree).

Host: AMD Ryzen 5 3500U 4C/8T, AMD Radeon(TM) Vega 8 Graphics (iGPU), Windows 11,
GameMaker runtime 2026.0.0.23, Runner.exe -jsonErrors, 1280x720 window on a
1920x1080@60 display.

## os_get_info()

`os_get_info()` returns the runner's **DS map**, not a struct:

* `typeof(...) == "ref"`, `is_real == false`, `is_ptr == false`, `is_struct == false`
* `ds_map_size(...) == 13`; `ds_map_find_first`/`ds_map_find_next`/`ds_map_find_value`
  work; the returned id must be released with `ds_map_destroy`.
* `variable_struct_get_names()` on it returns the *caller instance's* variable
  names (wrong), and struct-style access (`info.video_d3d11_device`) must not be used.

The complete key set observed (13 keys):

| key | type | value |
| --- | --- | --- |
| `video_adapter_description` | string | `AMD Radeon(TM) Vega 8 Graphics` |
| `video_adapter_vendorid` | number | 4098 (0x1002, AMD) |
| `video_adapter_deviceid` | number | 5592 (0x15D8, Vega 8) |
| `video_adapter_subsysid` | number | 422649202 |
| `video_adapter_revision` | number | 194 |
| `video_adapter_dedicatedvideomemory` | number | 2132373504 (2.0 GiB) |
| `video_adapter_dedicatedsystemmemory` | number | 0 |
| `video_adapter_sharedsystemmemory` | number | 9625606144 (9.0 GiB) |
| `video_d3d11_device` | **ptr** (`is_ptr == true`) | `0x0000000002773720` (non-null) |
| `video_d3d11_context` | **ptr** (`is_ptr == true`) | `0x0000000002774EB8` (non-null) |
| `video_d3d11_swapchain` | **ptr** (`is_ptr == true`) | `0x000000000279DDF0` (non-null) |
| `udid` | string | per-machine GUID |
| `is64bit` | number | 1 |

There is **no refresh-rate key** in `os_get_info()`; use
`display_get_frequency()` (60 on this machine). `display_get_refresh_rate()`
does not exist in this runtime.

Correct access pattern (verified working in bench and in the fixed
`IVideoPlayer.__ivideo_ensure_gpu()`):

```gml
var _info = os_get_info();
if (typeof(_info) == "ref"
    && ds_map_exists(_info, "video_d3d11_device")
    && ds_map_exists(_info, "video_d3d11_context")
    && ds_map_exists(_info, "video_d3d11_swapchain")) {
    var _device    = ds_map_find_value(_info, "video_d3d11_device");
    var _context   = ds_map_find_value(_info, "video_d3d11_context");
    var _swapchain = ds_map_find_value(_info, "video_d3d11_swapchain");
    if (is_ptr(_device) && is_ptr(_context) && is_ptr(_swapchain)) {
        ivideo_set_gpu_context(_device, _context, _swapchain);   // -> 1, gpu_status -> 1
    };
};
ds_map_destroy(_info);
```

The three values arrive as GML `ptr` values and can be passed to an extension
function that declares pointer parameters (verified: `ivideo_set_gpu_context`
returned 1 and `ivideo_get_gpu_status()` returned 1 on this machine).

## application_surface / window / display

* In the Create event `application_surface` **does not exist yet**
  (`surface_exists(application_surface) == false`, width/height 0). Any GPU
  binding that queries the current render target must run from Step/Draw after
  the first rendered frame, not from Create.
* Window: 1280x720 (`window_get_width/height`), room 1280x720.
* Display: 1920x1080 @ 60 Hz (`display_get_width/height/frequency`).
* `game_get_speed(gamespeed_fps) == 60`.

## surface_get_texture()

A freshly created 64x64 `surface_rgba8unorm` surface:

* `surface_get_texture(surface)` returns `typeof == "int64"`, value `2` for that
  surface, `is_real == false`, `is_ptr == false`.

=> It is **not** a native `ID3D11Texture2D*`; it is a GameMaker texture id.
Writing video into a GM surface therefore has to go through the currently bound
render target (`surface_set_target` + `draw_flush` + `OMGetRenderTargets`) or
through `buffer_set_surface`, exactly as `docs/ARCHITECTURE-v2.md` describes.

## draw_flush

`draw_flush()` exists in the 2026 runtime and is usable from Create/Step/Draw
(the probe flushes a surface target from Create without issues).

## Probe mode usage

```powershell
powershell -File tests/bench.ps1 -Tag probe -Assets baseline -Modes probe -SkipSync -SkipCompile
# raw data: bench/results/<Tag>-probe.json
```
