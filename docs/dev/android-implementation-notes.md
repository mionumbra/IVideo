# Android GPU presentation — implementation and validation notes

Status: the Android refactor is implemented and validated on both an x86_64
emulator (MuMu, Android 15/SDK 35) and a physical arm64 phone (vivo V2505A,
Android 16/SDK 36). This document records what was built, the bugs found during
bring-up (with root causes), the measured performance, and the remaining work.

Companion documents:

* [android-graphics-notes.md](android-graphics-notes.md) — the pre-implementation
  recon: GameMaker runner source analysis, threading proof, surface/orientation
  investigation, option ranking (A / A+ / B2), GL state list, colour matrices.
* [android-size-notes.md](android-size-notes.md) — FFmpeg profile/size audit and
  the final `mobile` profile numbers.
* [windows-single-dll-notes.md](windows-single-dll-notes.md) — the Windows side of
  the same single-binary refactor.

## What was built

One stripped `libIVideo.so` per ABI with a trimmed **static** FFmpeg inside (no
`libav*.so` next to it), plus a GLES2 presentation backend that converts decoded
YUV frames on the GPU directly into the GameMaker surface texture:

```text
GameMaker GML (IVideoPlayer.update)          GL thread, runner EGL context current
  -> ivideo_update(handle, clock, paused)
       -> native VideoPlayerCore::update
            -> presentation (SurfaceGPU): yuv planes -> glTexSubImage2D
               -> GLES2 shader quad -> FBO attaching the GM surface texture
            <- one packed uint64 result (serial/generation/slot/flags)
       -> CPU path alternative: worker converts to RGBA, GML buffer_set_surface
```

Key implementation points:

* Decode stays on the existing FFmpeg worker thread; the worker keeps YUV
  `AVFrame`s for the GPU path (no `sws_scale`, no RGBA conversion on the CPU).
* `ivideo_get_gpu_status()` lazily installs the GLES backend the first time it is
  called on the GL thread (`__ivideo_ensure_gpu()` in the GML wrapper). Android
  has no platform pointers to hand over, so the backend binds to
  `eglGetCurrentContext()` / `eglGetCurrentDisplay()` itself.
* The GameMaker surface is discovered from the currently bound FBO:
  `glGetIntegerv(GL_FRAMEBUFFER_BINDING)` +
  `glGetFramebufferAttachmentParameteriv(GL_COLOR_ATTACHMENT0, ...)`. The backend
  creates its own FBO that attaches that texture, uploads Y/U/V planes
  (`GL_LUMINANCE`, or `GL_LUMINANCE_ALPHA` for NV12), draws one full-screen quad
  with a YUV→RGB shader and then restores every GL state the runner may care
  about (FBO, program, active texture, texture bindings 0–2, array buffer,
  attribute 0/1 enables and pointers, viewport, scissor, colour mask, blend/
  depth/cull/dither enables, `GL_UNPACK_ALIGNMENT`).
* Colour conversion is a generic column-major BT.601/709/2020 matrix derived from
  the frame's `colorspace`/`color_range` (limited vs full range), matching the
  values documented in `android-graphics-notes.md` §5.3.
* No Y flip: the first decoded row is uploaded to texture row 0, which samples at
  v=0 / NDC y=-1, i.e. the top row of the GM surface texture.

## Bugs found and fixed during bring-up

1. **Black luma plane (colour quadrants wrong).**
   `uploadFrame()` pre-filled `planeY_.width/height` before calling
   `uploadPlane()`, so the first Y upload took the `glTexSubImage2D` "already
   allocated" path on a texture that had no storage → the luma texture never got
   data and the surface showed a constant chroma colour. Fixed by only assigning
   the texture name and letting `uploadPlane()` decide
   `glTexImage2D` vs `glTexSubImage2D` from its cached size.
   Diagnosed with the debug shader hook `debug.ivideo.gles_debug`
   (1 = solid red quad, 2 = luma as grey, 3 = U, 4 = V): modes 3/4 showed the
   correct chroma while mode 2 was black.

2. **GPU path demoted to CPU on Android immediately.**
   `IVideo_core.cpp` forced a software fallback whenever
   `mode == PresentationMode::Gpu && decoder backend != D3D11VA` — a Windows
   hardware-decode assumption. Android's GPU path intentionally uploads
   software-decoded frames, so it always fell back. Fixed by only enforcing the
   hardware-frame expectation when the backend reports a hardware pixel format
   (`hwPixelFormat() > 0`).

3. **Stale `glGetError()` results made valid GL work look like failure.**
   The runner can leave a pending GL error behind. `bindCurrentTargetOutput()`
   rejected a valid FBO, and shader/buffer creation reported failure, because the
   checks read stale errors. Fixed by draining errors at the start of every
   strict check (`drainGlErrors()`) and only then evaluating the operation's own
   error.

4. **Lock screen / app switch destroyed the EGL context.**
   GameMaker's Android window uses a `GLSurfaceView` equivalent that does not
   preserve the EGL context across a pause: on resume a new context exists and
   every GL name our backend created belongs to the dead context. The backend now
   caches the `EGLContext`/`EGLDisplay` identity and, on any GL entry point
   (`bindCurrentTargetOutput`, `presentFrame`), detects a change and lazily
   rebuilds its programs/textures/buffers and clears the output binding table
   (`EGL context changed ... rebuilding GL resources` → `GL resources rebuilt for
   new EGL context`). Rebuild failures are retried (up to 3 attempts) instead of
   disabling the backend; if it still fails, `VideoPlayerCore::bindSurface()`
   requests the CPU fallback so a player published as `SurfaceGPU` degrades
   instead of retrying `bind_surface()` forever. The GML wrapper re-binds the
   recreated GameMaker surfaces automatically (it detects the lost surface), and
   the runner test now tolerates a status serial of 0 after a surface/context
   change. Verified on the vivo phone with HOME → resume: the log shows the
   rebuild, new bindings, and the game keeps rendering.

5. **Test harness bugs (project test object).**
   `save_directory` is not a GameMaker builtin (only `game_save_id` /
   `working_directory` exist) and aborted the Android Create event; the status
   serial monotonicity check rejected a legitimate serial reset after a surface
   change; the runner test used process environment variables which cannot be
   set for an Android app — the 1080p performance stage now uses an included
   asset (`project/datafiles/perf-1080p60.mp4`) instead.

## Validation matrix

| Test | Device | Result |
| --- | --- | --- |
| Functional runner test (layout/alpha/seek/stress/integrity) | MuMu x86_64, Android 15 | PASS, `decode=1 present=1`, tolerance 40 |
| Functional runner test | vivo V2505A arm64, Android 16 | PASS, `decode=1 present=1`, tolerance 40 |
| Both ABI slices in one APK | emulator + phone | PASS; `lib/arm64-v8a/libIVideo.so` and `lib/x86_64/libIVideo.so` both packaged |
| 16 KB page alignment (static) | APK analysis | all packaged `.so` have `PT_LOAD p_align 0x4000` |
| Lock/unlock (EGL context loss) | vivo V2505A | context rebuild logged, surfaces re-bound, rendering continues |

The vivo phone is a foldable: folding/unfolding also triggers the same surface/
context recreation and is handled by the same path.

## Measured performance (main thread, `ivideo_update()` call per frame)

Measured by the runner test's performance stage (one extra player on the
1920x1080@60 test clip, 240 updates) and the long-run stability stage (two
320x180 players). `perf_avg_us` is the per-call main-thread cost at 1080p60;
`update_avg_us` is both smoke players together (≈ two 320x180 calls per frame).

| Device / path | update_avg_us (2×320x180) | perf_avg_us (1080p60) | perf_max_us |
| --- | ---: | ---: | ---: |
| vivo V2505A — GPU (GLES) | 227 | **313** | 1854 |
| vivo V2505A — CPU fallback | 164 | 408 | 5738 |
| MuMu emulator (x86_64) — GPU (GLES) | 2206 | 1446 | 10177 |

Interpretation:

* On real phone hardware the GPU presentation path keeps the main thread at
  ~0.31 ms per 1080p60 frame (budget in `ARCHITECTURE-v2.md` is <0.5 ms), and it
  is ~23 % cheaper on the main thread than the CPU upload path while also
  removing the worker-thread RGBA conversion and shrinking the per-frame
  transfer from 8.3 MB (RGBA) to 3.1 MB (YUV planes).
* At 320x180 the two paths are close (the CPU path is trivial at that size), so
  the GPU path matters at real video resolutions.
* The MuMu emulator translates GL calls through a host-GPU layer, so its absolute
  numbers (≈1.4 ms per 1080p frame, backend-internal `present_avg_us=1354`) are
  not representative of phone hardware; the emulator was used for correctness of
  the x86_64 slice, not for performance conclusions.
* Possible future optimisation (documented in the recon as option A+): upload the
  YUV planes from the decoder worker through a shared EGL context, so the main
  thread only issues the draw. Not required for the current budget.

## Size

| Artifact | Size |
| --- | ---: |
| static FFmpeg `mobile` profile, x86_64 archives | 10.51 MiB |
| static FFmpeg `mobile` profile, arm64-v8a archives | 7.16 MiB |
| stripped `lib/x86_64/libIVideo.so` | 5.53 MiB |
| stripped `lib/arm64-v8a/libIVideo.so` | 3.83 MiB |
| APK with both ABI slices (extension + runner libs) | 43.3 MB |
| pre-refactor Windows shared-FFmpeg payload (same repo, comparison) | ~93 MiB in 6 DLLs |

The Android extension payload is one file per ABI; nothing else has to be
shipped next to it. Profile/size details: `android-size-notes.md`.

## Building and running

```powershell
# 1. static FFmpeg SDKs (NDK r30, Git Bash + GNU make + nasm on the host)
pwsh -File vendor/ffmpeg/build_android_minimal.ps1 -Abi arm64-v8a -Profile mobile -Clean
pwsh -File vendor/ffmpeg/build_android_minimal.ps1 -Abi x86_64  -Profile mobile -Clean

# 2. extension .so for every ABI enabled in the GameMaker Android options
pwsh -File tools/build_android_single_so.ps1 -Clean

# 3. GameMaker APK (uses `gm-cli package`, see the harness header for the
#    Igor Compile-vs-Package bug) and install/run/logcat
pwsh -File tools/gm_android.ps1 -Action package
pwsh -File tools/gm_android.ps1 -Action run
```

Fast iteration for native changes:

```powershell
# rebuild .so + APK, install, launch, poll markers, dump logcat, force-stop
pwsh -File tools/android_dev_cycle.ps1
# force the CPU path for an A/B run (needs no rebuild)
pwsh -File tools/android_dev_cycle.ps1 -ForceCpu
# also stage the 1080p60 performance clip (rooted emulator)
pwsh -File tools/android_dev_cycle.ps1 -PerfClip bench\media\1080p60.mp4
```

Real-device acceptance including the pause/resume (context loss) scenario:

```powershell
pwsh -File tools/android_device_check.ps1 -Serial <serial>
```

Native diagnostics (no rebuild needed):

```bash
adb shell setprop debug.ivideo.gles 0          # force the portable CPU path
adb shell setprop debug.ivideo.gles_debug 2    # 1=solid quad, 2=luma, 3=U, 4=V
adb logcat -s IVideoGLES IVideoDBG yoyo        # GL backend, core, GML markers
```

The 1080p performance clip is committed as `project/datafiles/perf-1080p60.mp4`
(452 KB, 2 s, 1920x1080@60, `testsrc2`). Regenerate it with:

```powershell
ffmpeg -f lavfi -i "testsrc2=size=1920x1080:rate=60:duration=2" `
  -c:v libx264 -preset veryfast -crf 34 -pix_fmt yuv420p -movflags +faststart `
  project/datafiles/perf-1080p60.mp4
```

## Remaining work / limitations

* **Hardware decode (MediaCodec, option B2)** is not implemented. It needs FFmpeg
  built with `--enable-jni --enable-mediacodec` plus a `SurfaceTexture`/OES
  presentation path, and validation on real hardware (the MuMu emulator's codecs
  are too weak to judge it). The current software decode + GPU conversion path is
  the supported Android path.
* **16 KB page devices**: static alignment is proven (`p_align 0x4000`), runtime
  behaviour on a 16 KB-page device is not tested. The MuMu emulator and the vivo
  phone both use 4 KB pages.
* **Codec coverage of the `mobile` profile**: mov/matroska demuxers,
  h264/hevc/vp8/vp9 decoders, file protocol. avi/mpeg4/mjpeg/image sequences are
  not included (see `android-size-notes.md` for the tradeoff and the `baseline`
  profile that keeps more).
* **Sustained multi-player load** on lower-end GPUs was not benchmarked; the
  emulator's numbers are not representative. The A+ worker upload remains the
  next step if a low-end target needs the main thread even cheaper.
