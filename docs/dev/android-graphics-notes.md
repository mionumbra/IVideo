# IVideo v2 — Android graphics / zero-copy feasibility notes

Owner: android-gpu-recon. Scope: Android feasibility + design evidence for a
GPU presentation path (`IVideoPresentMode.SurfaceGPU`) on the GameMaker Android
runner. This note is evidence-first: every non-obvious claim carries a
`file:line` reference into the **authoritative runner source**
`D:\Users\User\Documents\GitHub\OpenGM\runtime\GMS2-Runner-Main`
(git `9d9f04262fa167cb479fb8c095ae11db6279183b`), cross-checked against the
**shipped LTS 2026 Java** in
`C:\ProgramData\GameMakerStudio2-LTS2026\Cache\runtimes\runtime-2026.0.0.23\android\runner`.
IVideo-side references use the working tree at HEAD `c098fdd` **plus the
uncommitted Android WIP** that was present while this note was written
(`src/native/gpu/IVideo_gles.cpp`, `tools/gm_android.ps1`, core/native diffs).
That WIP was actively changing; line numbers there are a snapshot (2026-10-25
00:22–00:30) and are marked as such.

Device probe target: MuMu emulator `emulator-5554` (SDK 35, host-GPU GLES 3.2)
plus one physical device for contrast (`10AG840FKR0098N`, vivo PD2505, SDK 36,
Adreno 840). See §4.6.

---

## 0. TL;DR

| Rank | Option | Main-thread cost / frame (1080p60) | Decode CPU | Status | Risk |
| --- | --- | --- | --- | --- | --- |
| **1 (ship now)** | **(A)** SW decode → YUV AVFrames retained → **GL thread uploads Y/U/V planes** and draws one YUV→RGB quad into the bound GM FBO | ~1.0–3.0 ms (3 × `glTexSubImage2D`, no PBO in GLES2) — **must be measured** | SW (unchanged) | implemented in WIP `IVideo_gles.cpp` | main-thread budget (target < 0.5 ms, `docs/ARCHITECTURE-v2.md:15`) may be missed |
| **2 (A+, if A is upload-bound)** | Same, but the **decode worker uploads planes** from a *sharing* EGL context; GL thread only samples/binds and draws | ~0.15–0.5 ms (1 draw + binds, no upload) | SW | not implemented | EGL share-context + pbuffer lifecycle, cross-context sync, driver variance on emulators |
| **3 (phase 2)** | **(B)** MediaCodec HW decode → `SurfaceTexture` → `GL_TEXTURE_EXTERNAL_OES` quad | ~0.2–0.5 ms (release/updateTexImage/draw) | HW (zero CPU) | blocked on FFmpeg rebuild + Java/NDK glue | requires `--enable-jni --enable-mediacodec` FFmpeg build; emulator codec quality; crop/rotation/colorspace |
| 4 | **(C)** MediaCodec → CPU-readable YUV → same upload as A | A's main-thread cost + extra device→CPU copy | HW | not recommended | worst of both worlds |
| — | **(A′)** SW decode kept as-is | n/a | SW | — | — |

No new GML enum value is needed: Android option A/A+ is `IVideoPresentMode.SurfaceGPU=1`
with `IVideoDecodeBackend.Software=1`; option B reports `MediaCodec=4`
(`api.gmidl:33-47`, `docs/ABI-v2.md:13-14`).

**Single most important risk:** option A keeps a **~3.1 MB/frame main-thread
texture upload** (NV12 1920×1080) with no PBO/async path in GLES2 — if that
costs more than the ~0.5 ms main-thread budget, the design misses the primary
v2 performance goal and must move the upload to the worker (A+). Measure on
MuMu *and* a real phone before declaring the Android GPU path done.

Second-order correctness risk (already visible in WIP): the **YUV→RGB colour
matrices are transposed for BT.709 / BT.2020 / full-range** (only limited-range
BT.601 happens to be correct) — §6.1.

---

## 1. Evidence master table

### 1.1 Threading / EGL / GML execution

| # | Claim | Evidence |
| --- | --- | --- |
| T1 | GLSurfaceView renders with an **OpenGL ES 2.0 context** (`setEGLContextClientVersion(2)`), not ES3. | `VC_Runner/Android_runner/src/.../DemoGLSurfaceView.java:529`, renderer choice `:537`; cross-check shipped `...\src\main\java\...\DemoGLSurfaceView.java:529` |
| T2 | The GL2 renderer class is `DemoRendererGL2 extends DemoRenderer` and **inherits `onDrawFrame`**. | `DemoRendererGL2.java:61`, `DemoRenderer.java:340` |
| T3 | `onDrawFrame` runs the runner's frame pump: state `Process` → `RunnerJNILib.Process(...)` in a `do/while(canFlip()==false)` loop. One swap can run multiple game ticks. | `DemoRenderer.java:494-531` (`Process` call `:516`, loop `:529`) |
| T4 | `RunnerJNILib.Process` is a `native` method on the **fixed** class `com.yoyogames.runner.RunnerJNILib`. | `RunnerJNILib.java:1,77,137`; fixed package/class strings `VC_Runner/Android/package_name.h:8-9` |
| T5 | The native `Process` JNI entry calls `MainLoop_Process()` on the calling (GL) thread. | `VC_Runner/Android/GameMakerM.cpp:962-963,1069` |
| T6 | `MainLoop_Process` runs `DoAStep()` (all GML Step/async/extension calls), `IO_Render()` (Draw events), then `GR_D3D_Finish_Frame()`. | `Files/Run/Run_Main.cpp:2441,2666,2669,2672` |
| T7 | Async events (Java callbacks queued with `CreateAsynEventWithDSMap`) are **dispatched inside `DoAStep`**, i.e. on the GL thread. | queue creation `Files/IO/LoadSaveFOpen.cpp:177-199`; dispatch `Files/Run/Run_Main.cpp:1953` → `Files/Run/Run_Handle_Others.cpp:205,243-244,283-284` |
| T8 | The runner does **no EGL context management** on Android — no `eglMakeCurrent`/`eglCreateContext` in any Android C++ path; the GLSurfaceView owns the only context. | grep of `VC_Runner` (only Java `DemoGLSurfaceView.java:115-183,283-317` temp probe contexts and Pi/Linux backends) |
| T9 | The renderer callback runs with the context current: `onSurfaceCreated` immediately queries `GL_FRAMEBUFFER_BINDING` and caches the default FBO. | `DemoRendererGL2.java:77-79`; `RunnerJNILib.GetDefaultFrameBuffer()` `RunnerJNILib.java:235-237`; native readback `GameMakerM.cpp:761` |
| T10 | GML extension functions are dispatched on Android through **JNI reflection into a Java extension object**, not `dlsym` of the `.so`. | `Files/Support/Android/Support_DLLM.cpp:68,78-138`; `Files/Extension/Extension_Main.cpp:606-607,1170-1185`; `RunnerJNILib.java:384-496,499-670`; `RunnerActivity.java:1701-1757` |
| T11 | Therefore the native extension function body runs on the **GL thread with the runner EGL context current** (it is called synchronously from the VM step/draw). | T3+T5+T6+T10 chain; `IVideo_gles.cpp` WIP uses this contract (`:20-29,141-150`) |
| T12 | The Java extension instance is created reflectively from `${YYAndroidPackageName}.<androidclassname>` and is expected to subclass `RunnerSocial`. | `RunnerActivity.java:1729-1731`; `AndroidSource/Java/IVideo.java:1-5`; `AndroidSource/Java/code_gen/IVideoInternal.java:1-6` |
| T13 | Extension Java may freely call `com.yoyogames.runner.RunnerJNILib` public statics (fixed package); e.g. `GMExtUtils` already does. | `ExtensionCore/AndroidSource/Java/GMExtUtils.java:1-9`; `RunnerJNILib.java:79-88` |
| T14 | **There is no supported way to obtain the EGL context/display from Java.** `mGLView` is `private` and only exposed through a friend-token accessor for `RunnerVsyncHandler`. | `RunnerActivity.java:141,153-158` |
| T15 | The extension `.so` is loaded from a static initializer on the class that performs `RegisterNatives`, so `JNI_OnLoad` runs on the GL thread at first extension call. | `AndroidSource/Java/code_gen/IVideoBridge.java:6-13`; `code_gen/android/IVideoInternal_jni.cpp:20,380-442` |

### 1.2 Surfaces / renderer / GL state

| # | Claim | Evidence |
| --- | --- | --- |
| S1 | Android compiles the **common OpenGL renderer** with runtime GL1/GL2 switch; `SUPPORT_MRTS` is defined; `USE_COMMON_OPENGL` is defined. | `Files/Graphics_API/Graphics.h:175-210` (`SUPPORT_MRTS` `:177`, `INCLUDE_GL2` `:180`, `USE_COMMON_OPENGL` `:187`) |
| S2 | Android GL entry points are imported by `dlopen("libGLESv2.so")` + `dlsym`; linking the extension against `libGLESv2.so` uses the same library. | `CommonOpenGL/GLfuncimport.cpp:29,57-63`; imports used include `glGetFramebufferAttachmentParameteriv` `:217` |
| S3 | Runtime GL version is parsed from `glGetString(GL_VERSION)`; on an ES2 context this reports `OpenGL ES 2.0`, so the renderer runs the GL2 path with **ES2 feature level** (no ES3 entry points). | `CommonOpenGL/Graphics_DisplayM.cpp:238-295`; `DemoRendererGL2.java:79` |
| S4 | A GM surface is **one RGBA texture + one FBO** with that texture as `GL_COLOR_ATTACHMENT0`; a depth/stencil texture is attached by default. | `Files/Graphics/Graphics_Surface.cpp:157-220` (depth default `:188-202`, `g_createsurfacedepthbuffers=true` `Files/Graphics/Graphics_Texture.cpp:66`); texture/FBO creation `CommonOpenGL/TexturesM.cpp:2232-2266`; `_SetupRenderTargetFBO` `:1284-1342` |
| S5 | Default surface format `A8R8G8B8` maps on GLES to **`GL_RGBA` / `GL_RGBA` / `GL_UNSIGNED_BYTE`** (unsized internal format). | `CommonOpenGL/TexturesM.cpp:1344-1373` (`:1347,1354`); `surface_create` default `Files/Function/Function_Graphics.cpp:944,995,5092` (3rd arg optional at `:944-950`) |
| S6 | `surface_set_target()` binds the surface FBO immediately (`Graphics::SetRenderTarget` → `bindFBO`, which calls `glBindFramebuffer`), sets `g_RenderTargetActive = -1`, viewport 0,0,w,h and a default camera. | `Files/Graphics/Graphics_Surface.cpp:622-840` (`SetRenderTarget` `:774`; viewport/camera `:781-787`); `CommonOpenGL/TexturesM.cpp:3023-3132` (`bindFBO` `:3066`, `g_RenderTargetActive=-1` `:3067`); `bindFBO` implementation `:422-454` |
| S7 | `surface_reset_target()` restores the saved FBO via `Graphics::RestoreRenderTarget()`. | `Graphics_Surface.cpp:866-927`; `CommonOpenGL/TexturesM.cpp:2919-3012` |
| S8 | `draw_flush()` == `Graphics::Flush()`: flushes pending vertex batches, pending render/sampler state (`g_States.Flush`) and the shader commit. | `Files/Function/Function_3D.cpp:163-169`; `CommonOpenGL/VertexBuilderM.cpp:1387-1436`; `CommonOpenGL/ShaderManagerM.cpp:825-849` |
| S9 | The runner tracks render state in a lazy cache (`RenderStateManager g_States`) plus a **current-program cache** (`g_currentNativeShaderID`), texture-pointer cache and FBO caches; it does **not** re-query GL for them. | `Files/Graphics/Graphics_D3D.cpp:318-370,415-447`; `CommonOpenGL/ShaderManagerM.cpp:825-849,851-882,974-983`; `CommonOpenGL/TexturesM.cpp:142,422-454`; `CommonOpenGL/Graphics_DisplayM.cpp:1145-1150` |
| S10 | Drawing a texture maps texture **v=0 to the top edge** of the drawn quad. | `Files/Graphics/Graphics_Texture.cpp:3406-3414` (`GR_Texture_Draw_Part`: top vertices get `v = ys`) |
| S11 | Surface rendering has **no Y flip** in the projection (`g_RenderTargetActive == -1` → raw projection); backbuffer rendering multiplies a Y-flip matrix. | `Files/Graphics/Graphics_Support.cpp:485-529`; `CommonOpenGL/TexturesM.cpp:3067`; ortho matrix `Platform/Matrix.cpp:360-381` |
| S12 | CPU upload `buffer_set_surface()` writes RGBA with **buffer row 0 → texture row 0** via `glTexSubImage2D`, i.e. v=0 = first buffer row = GM top. | `Files/Buffer/IBuffer.cpp:2033-2058`; `CommonOpenGL/Graphics_FunctionsM.cpp:498-560` |
| S13 | The runner's own "render something into an FBO" pattern (SurfaceCopy) is: bind FBO → set viewport/scissor → flush → rebind `g_CurrentFrameBuffer`. This is the same pattern the extension uses. | `CommonOpenGL/Graphics_FunctionsM.cpp:646-707` (rebind `:706`) |
| S14 | `g_CurrViewSurfaceTexture` is a **view-FBO restore helper**, not a video/external-texture mechanism. | `Files/Run/Run_Global.cpp:79`; `Files/Room/Room_Draw.cpp:3737,3758-3770,3822-3826`; consumed only in non-MRT `RestoreRenderTarget` `CommonOpenGL/TexturesM.cpp:2943-2956` (Android defines `SUPPORT_MRTS`, so this branch is not used on Android) |
| S15 | Built-in Android video (`video_open`/`video_draw`) is **CPU readback into a GM surface**, not GL compositing: GM allocates a surface+buffer, Java writes a `Bitmap` from `TextureView.getBitmap()`, then `buffer_set_surface()`. | `Files/Function/YoYo_Functions.cpp:1104-1266` (`GR_Surface_Create` `:1220`, buffer `:1222`, `YYVideoDraw` `:1227`, `SetSurface` `:1248`); `Files/Function/Android/YoYo_FunctionsM.cpp:270,278-288`; `VideoPlayback.java:113-119,169-175,255-285` (`getBitmap` `:263`) |
| S16 | `os_get_info()` on Android exposes only GL strings (no GPU handles), so `ivideo_set_gpu_context(device, context, swapchain)` cannot receive anything meaningful on Android. | `Files/Function/Android/YoYo_FunctionsM.cpp:411-448` (`glVer/glR/glV/glSV/glTS` `:440-444`); `docs/ABI-v2.md:23` |

### 1.3 IVideo ABI / packaging

| # | Claim | Evidence |
| --- | --- | --- |
| I1 | Frozen enums already contain everything needed (`SurfaceGPU=1`, `BufferCPU=2`, `MediaCodec=4`). | `api.gmidl:33-47`; `docs/ABI-v2.md:13-14` |
| I2 | `ivideo_bind_surface` contract: call while the GM surface is the active render target, after `draw_flush()`; 1 bound, 0 unavailable, -1 invalid handle. | `docs/ABI-v2.md:30,110-119,138-142`; `IVideoPlayer.gml:227-250`; native return `IVideo_native.cpp:316-326`; core `IVideo_core.cpp:1738-1772` |
| I3 | `ivideo_update` packed flags: bit 50 GPU active, bit 46 new frame, bit 52 re-bind requested. | `docs/ABI-v2.md:39-63`; `IVideo_core.h:49-61` |
| I4 | Fast path on GPU: worker owns decode; **main thread** selects/presents one due frame and returns a packed snapshot. | `docs/ARCHITECTURE-v2.md:93-105`; `IVideo_core.cpp:700-917` |
| I5 | Android extension functions are JNI wrappers generated by extgen; `JNI_OnLoad` stores `JavaVM`, and a `RegisterNatives` call binds all wrappers (package-independent symbol names). | `code_gen/android/IVideoInternal_jni.cpp:11-20,378-442` |
| I6 | Android build links `libGLESv2`/`libEGL` and outputs exactly `libIVideo.so` per ABI into `project/extensions/IVideo/AndroidSource/libs/<abi>/`. | WIP `cmake/android/extgen_post_project.cmake` (GLES/EGL link); `cmake/android/extgen_post_build.cmake:14-23`; `tools/build_android_single_so.ps1` (`-DANDROID_PLATFORM=android-34`, `ANDROID_STL=c++_static`, static FFmpeg) |
| I7 | The current Android FFmpeg static SDK has **no MediaCodec/JNI support** (the build profile does not pass `--enable-jni`/`--enable-mediacodec`). | `vendor/ffmpeg/build_android_minimal.ps1` `$commonArgs` (`--disable-everything`, no mediacodec flags); `vendor/ffmpeg/MINIMAL_PROFILES.md`; `findstr h264_mediacodec libavcodec.a` → no match |
| I8 | GMS2 packages extension Java from `AndroidSource/Java` into the app package; `IVideoInternal extends RunnerSocial` and `IVideoBridge` lives in its own fixed package. | `project/extensions/IVideo/AndroidSource/Java/...`; `IVideoBridge.java:1-13`; `IVideoInternal.java:1-6`; `ExtensionCore/AndroidSource/Java/GMExtUtils.java:1` |

---

## 2. Threading and EGL context — answers

### 2.1 The exact call chain

```
Android GLSurfaceView "GLThread"                       (framework-owned EGL context, ES2)
  └─ GLSurfaceView.Renderer.onDrawFrame(GL10)            DemoRendererGL2 inherits DemoRenderer.onDrawFrame
       DemoRenderer.java:340
     └─ state == Process: do {                           DemoRenderer.java:494
          RunnerJNILib.Process(w,h,...)                  DemoRenderer.java:516
            └─ JNI Java_com_yoyogames_runner_RunnerJNILib_Process
                 GameMakerM.cpp:962
               └─ MainLoop_Process()                     GameMakerM.cpp:1069
                    Run_Main.cpp:2441
                  ├─ DoAStep()                           Run_Main.cpp:2666
                  │    ├─ GML Step events (VM)           -> extension functions are called here
                  │    └─ HandleAsyncEvents()            Run_Main.cpp:1953
                  ├─ IO_Render()                         Run_Main.cpp:2669
                  │    └─ GML Draw events                -> extension functions are called here too
                  └─ GR_D3D_Finish_Frame(...)            Run_Main.cpp:2672
        } while (RunnerJNILib.canFlip() == false)        DemoRenderer.java:529
     (returns; GLSurfaceView then eglSwapBuffers for the window surface)
```

Extension invocation is synchronous inside that stack: VM → `Extension_Call_DLL_Function`
(`Extension_Main.cpp:1170-1195`) → `Ext_Call` (`Support/Android/Support_DLLM.cpp:68`)
→ `RunnerJNILib.CallExtensionFunction` (`RunnerJNILib.java:499-670`) → reflective
Java method on the extension object (`RunnerActivity.java:1729-1731`) →
`IVideoInternal.__EXT_NATIVE__*` → `IVideoBridge.__EXT_JNI__*` native →
`__JNI_WRAPPER__*` (`code_gen/android/IVideoInternal_jni.cpp`) → C++ ABI.

### 2.2 Is the EGL context current for the whole GML frame?

**Yes, for every GML-originated call.** The runner does not create, destroy or
re-bind an EGL context on Android (T8); `GLSurfaceView` makes its context current
on the GL thread before `onDrawFrame` and swaps after it returns, so the context
stays current for the whole `Process()`/`MainLoop_Process()` frame — including
Step, Draw, async-event dispatch and all extension calls made from them.

Consequences for the extension `.so` (called from a GML function):

* `eglGetCurrentDisplay()`, `eglGetCurrentContext()` and `eglGetCurrentSurface()`
  are legal and return the runner's context/surface. WIP already does this at
  `IVideo_gles.cpp:141-150`.
* All GLES2 calls are legal on this thread. The extension must link
  `libGLESv2.so`/`libEGL.so` (same libraries the runner `dlopen`s, T2/S2).
* `SurfaceTexture.updateTexImage()`/`getTransformMatrix()` (option B) are also
  legal from this thread **because the OES texture belongs to this context**.
* The context is **ES2**, not ES3. Do not use ES3-only entry points. Prefer
  `GL_LUMINANCE`/`GL_LUMINANCE_ALPHA` (ES2 core) over `GL_R8`/`GL_RED` (ES3).
  NPOT + `CLAMP_TO_EDGE` + `LINEAR` is legal in ES2.

### 2.3 Where can GML (or extension GL code) run off the GL thread?

* **GML never runs off the GL thread in the runner's normal flow.** The VM is
  driven only from `MainLoop_Process` (T5/T6), and async events are queued and
  dispatched inside `DoAStep` (T7). Java callbacks (HTTP results, `MediaPlayer`
  completion, `SurfaceTexture.onFrameAvailable`, `MediaCodec` callbacks) arrive
  on arbitrary Java threads; they only enqueue a DS-map async event
  (`CreateAsynEventWithDSMap`, `LoadSaveFOpen.cpp:177-199`) which GML observes
  later on the GL thread.
* **Extension-owned threads** (the FFmpeg decode worker; any future MediaCodec
  feeder) are off-thread. They must never call GL, `SurfaceTexture.updateTexImage`
  or the runner's GL caches. They must attach to the JVM before JNI calls
  (`JNI_OnLoad` VM + `AttachCurrentThread`; generated code already has a
  `ScopedEnv` helper: `code_gen/android/IVideoInternal_jni.cpp:31-49`).
* The extension may safely call `RunnerJNILib.jCreateDsMap`/`CreateAsynEventWithDSMap`
  from a worker thread: the event path takes locks and the payload is a DS map
  (`LoadSaveFOpen.cpp:29-78,177-199`).

### 2.4 How to detect "am I on the GL thread with the right context?"

Cheap, robust checks (in order):

1. `EGLContext ctx = eglGetCurrentContext()` — `EGL_NO_CONTEXT` ⇒ not on a GL
   thread (or the context is lost).
2. Compare `ctx` **and** `eglGetCurrentDisplay()` with the values captured at
   `ivideo_bind_surface()` / backend init. Identity comparison is required to
   survive Android context loss/recreate (see §3.7); WIP currently only checks
   "not null" (`IVideo_gles.cpp:202,295,336`) — see §6.2.
3. Optional primary check: store `pthread_self()` of the thread that ran
   `ivideo_bind_surface` and require equality for all backend calls.

There is **no** public `RunnerJNILib` API for "is GL thread"; the EGL identity
check is the authoritative one.

### 2.5 Async / reentrancy notes

* `onDrawFrame` may run several `Process()` ticks per swap (`do/while` T3), so
  `ivideo_update()` can be called multiple times between two presents. The core
  already handles this (external clock; newest-due-frame selection).
* The runner is paused via `m_pauseRunner` (`DemoRenderer.java:366-374`) and
  resumed in `Process` (`g_AndroidResume` block, `GameMakerM.cpp:969-1044`). On
  resume the runner invalidates its own GPU resources (texture IDs, surfaces,
  FBO state) and increments `g_AndroidActivationNum`; **the EGL context may be a
  new one** because `GLSurfaceView` destroys/recreates its context around pause
  by default (`setPreserveEGLContextOnPause` is never called in the runner).
  The extension must treat `eglGetCurrentContext() != cached_context` as context
  loss: delete/recreate GL objects and request a re-bind.

---

## 3. Surfaces and renderer state

### 3.1 Which context / version

`GLSurfaceView` with `setEGLContextClientVersion(2)` (T1) ⇒ **ES2 context**,
`DemoRendererGL2` renderer. The engine imports GLESv2 symbols dynamically (S2)
and detects `OpenGL ES 2.0` from `GL_VERSION` (S3). The runner's GL2 renderer is
used for all modern devices (fallback to GL1 only if `libGLESv2.so`/ES2 config
creation fails). Android compiles the **common OpenGL backend** with
`SUPPORT_MRTS` (S1), so surface render targets are managed by the MRT/stack code
paths (`bindFBO`/`RestoreRenderTarget`), not by the older Android-specific
`Files/Graphics_API/Android/TexturesM.cpp` (that file is compiled out by
`#ifndef USE_COMMON_OPENGL`).

### 3.2 What a GameMaker surface is on Android

* `surface_create(w,h[,format])` → `GR_Surface_Create` → `GR_Texture_Create_Empty`
  (empty RGBA8 texture) + optional depth/stencil texture, then `_CreateTexture`
  allocates `glGenTextures` + `glTexImage2D(GL_RGBA, w, h, NULL)` and
  `_SetupRenderTargetFBO` creates an FBO with `GL_COLOR_ATTACHMENT0 = texture`
  and `GL_LINEAR/CLAMP_TO_EDGE` filtering (S4).
* On the FBO path the engine sets `g_CurrentFrameBuffer` to the FBO,
  `g_CurrFBOWidth/Height` to the surface size, and `g_RenderTargetActive = -1`
  (S6). `surface_reset_target` pops and restores (S7).
* Depth/stencil: attached by default (`g_createsurfacedepthbuffers = true`,
  S4). An extension that renders into its **own** FBO must not rely on depth
  being present and must disable `GL_DEPTH_TEST`/`GL_STENCIL_TEST`; if rendering
  into the GM FBO directly, depth is present but should still be disabled.

### 3.3 Binding sequence and what `draw_flush()` guarantees

GML contract (`docs/ABI-v2.md:110-119`):

```gml
surface_set_target(surface);   // binds GM FBO now (S6)
draw_flush();                  // Graphics::Flush(): pending verts + state + shader commit (S8)
var ok = ivideo_bind_surface(handle);
surface_reset_target();
```

`draw_flush()` matters for two reasons: (a) any GM draw queued before the
binding is committed, and (b) the runner's lazy state/shader caches are flushed,
so the state the extension snapshots from GL is exactly the state the runner
believes is current (S8/S9). This is why `ivideo_bind_surface` must run after
`draw_flush()`.

### 3.4 Orientation convention (proved)

Derivation from the actual matrices and draw code:

1. GM renders a surface with the raw 2D ortho projection: `g_RenderTargetActive
   == -1` ⇒ no Y-flip (`Graphics_Surface.cpp:793-800`, `Graphics_Support.cpp:514-525`);
   `Build2DView` uses `OrthoLH(w,h)` + `LookAtLH` (`Graphics_Support.cpp:1004-1021`;
   `Matrix.cpp:360-381`). GM's "top" (smaller y) therefore lands at **NDC y = -1**
   (bottom of the GL viewport, which is framebuffer row 0).
2. An FBO's framebuffer row 0 is GL texture row 0, which is sampled at **v = 0**.
3. `draw_surface` maps **v = 0 to the top edge** of the drawn quad
   (`GR_Texture_Draw_Part`: `pVerts[…].v = ys` for the "top" vertices,
   `Graphics_Texture.cpp:3406-3414`).
4. CPU `buffer_set_surface` uploads buffer row 0 to texture row 0 (S12), and the
   existing CPU video path is upright, confirming the convention.

⇒ **For a full-screen quad drawn into the bound GM surface, the video's top row
must reach NDC y = -1 with `v = 0`.** Since FFmpeg plane uploads put video row 0
at texture row 0 (v = 0), the quad is the *unflipped* one:

```
vertices: (-1,-1) uv(0,0)   (+1,-1) uv(1,0)   (-1,+1) uv(0,1)   (+1,+1) uv(1,1)
```

That is exactly the WIP quad (`IVideo_gles.cpp:521-526`); the stale comment
mentioning a later `flipY` (`:516-520`) is misleading — **no flip is needed for
this pipeline** as long as the upload row order and this UV mapping are kept
together. If a different source order is used (e.g. `glPixelStorei` tricks or a
MediaCodec SurfaceTexture with a transform matrix), the mapping must be updated
in one place only.

### 3.5 Identifying the destination from `ivideo_bind_surface`

Legal ES2 sequence (all of these are ES2 core; the runner itself uses the
attachment query macro `CGL_GET_FRAMEBUFFER_ATTACHMENT_PARAMETER`,
`CommonGLESfuncs.h:45`, and imports `glGetFramebufferAttachmentParameteriv`,
`GLfuncimport.cpp:217`):

```c
// 0) must be on the GL thread with the runner context current
if (eglGetCurrentContext() == EGL_NO_CONTEXT) return 0;

// 1) current render target
GLint fbo = 0;
glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);
if (fbo == 0) return 0;                 // backbuffer: bind without surface_set_target
// optional stricter check: if (fbo == RunnerJNILib.GetDefaultFrameBuffer()) return 0;

// 2) colour attachment must be an owned texture
GLint type = 0, tex = 0;
glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
        GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &type);
glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
        GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &tex);
if (type != GL_TEXTURE || tex == 0) return 0;

// 3) size validation (recommended; GM surface size must match the output size)
GLint prevTex=0, tw=0, th=0;
glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTex);
glBindTexture(GL_TEXTURE_2D, tex);
glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH,  &tw);
glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &th);
glBindTexture(GL_TEXTURE_2D, prevTex);
// use (tw,th) for the viewport; reject/log if it differs from the requested output size

// 4) create/reuse our own FBO with the GM texture as attachment (do not disturb GM's FBO)
glGenFramebuffers(1, &myFbo);                         // once per binding slot
glBindFramebuffer(GL_FRAMEBUFFER, myFbo);
glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { ... return 0; }
glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)fbo);       // restore GM FBO binding
```

Notes:
* `fbo == 0` is the normal backbuffer on Android (`GLSurfaceView` does not wrap
  the window in an FBO), but the robust check is against the runner's captured
  default FBO (`RunnerJNILib.GetDefaultFrameBuffer()`, `RunnerJNILib.java:235-237`).
* Attachment object type can be a renderbuffer on some drivers/devices (MSAA or
  unusual surface paths); return 0 so the player falls back to the CPU path.
* Using our own FBO (vs drawing into the GM FBO) avoids touching GM's depth
  attachment/draw-buffer configuration and is the recommended strategy; it costs
  one `glBindFramebuffer` pair per frame. The runner's own `SurfaceCopy` uses
  the same "bind another FBO, draw, rebind `g_CurrentFrameBuffer`" pattern (S13).
* The GM surface may be recreated by the game (`surface_free`/`surface_create`,
  resize, format change). The core already handles it: `isOutputValid()` →
  bit 52 re-bind request (`IVideo_core.h:61`, `IVideo_core.cpp:966-978`).

### 3.6 Runner GL state caching — what the extension must save/restore

The runner caches state and **does not re-query GL** (S9), so the extension must
leave the *actual* GL state exactly as it found it. Minimum set for a
YUV-quad pass (order matters):

| State | Why | Notes |
| --- | --- | --- |
| `GL_FRAMEBUFFER_BINDING` | we bind our own FBO | restore the GM FBO id |
| `GL_VIEWPORT`, `GL_SCISSOR_BOX`, `GL_SCISSOR_TEST` | we draw full-screen | GM's SetViewPort always enables scissor (`Graphics_FunctionsM.cpp:97-116`); restore box+enable |
| `GL_CURRENT_PROGRAM` | we bind our program | restore previous id; runner caches program id in `g_currentNativeShaderID` (`ShaderManagerM.cpp:974-983`) so *actual* must match its cache |
| `GL_ACTIVE_TEXTURE` + `GL_TEXTURE_BINDING_2D` on every unit we touch (0..2) | plane textures | restore active unit last, as `SceneEnd` leaves it at 0 (`Graphics_DisplayM.cpp:1145-1150`) |
| `GL_UNPACK_ALIGNMENT` | we set 1 for tightly packed planes | restore (default 4) |
| `GL_ARRAY_BUFFER_BINDING` | we bind a quad VBO | ES2 has no VAO; restore |
| vertex attrib arrays 0..1: enabled + pointer/size/type/stride/normalized/buffer | we enable 0/1 | GM re-issues its own attribs per draw (`VertexBuilderM.cpp:762-881,1224-1291`), so this is belt-and-braces, but restore anyway |
| `GL_BLEND`, `GL_DEPTH_TEST`, `GL_CULL_FACE`, `GL_DITHER` enables | we disable them | restore enables only; we never change blend/depth *functions* |
| `GL_COLOR_WRITEMASK` | we force all channels on | restore (GM may use colour-write masks for clears) |
| (if touched) `GL_STENCIL_TEST`, `GL_STENCIL_WRITEMASK`, `GL_DEPTH_WRITEMASK` | not needed for the minimal pass | do not touch if possible |

Do **not** rely on calling back into the runner (`Graphics::Flush`, `g_States.Force`)
from the extension: `libyoyo.so` is loaded with the default local symbol scope by
`System.loadLibrary` and its C++ symbols are not a supported extension ABI. The
save/restore-to-observed-values approach makes the runner caches stay coherent
without touching them.

If the extension is invoked from a Draw event while GM has pending batched
vertices, restoring all state means the batch still flushes correctly later; the
ABI hot path calls `update()` from Step, when no GM batch is pending after the
previous frame's `GR_D3D_Finish_Frame` (`Run_Main.cpp:2672`).

### 3.7 Context loss / re-bind strategy

- Cache `EGLDisplay`/`EGLContext` at backend init (or first bind). On every
  entry: `if (eglGetCurrentContext() != cachedCtx) → context lost`.
- On context loss: mark all GL objects invalid (`program`, VBOs, plane
  textures, FBOs), set `available_ = false`, and mark bindings invalid so the
  core requests a re-bind (bit 52). Re-initialize lazily on the next
  `ivideo_bind_surface` (context current by contract).
- The GM surface texture id is re-created by the runner on resume
  (`GameMakerM.cpp:969-1044`); the extension only keeps the *id* it observed and
  must not delete it.

---

## 4. Zero-copy options

Reference numbers: v2 Windows measurements (`docs/PERFORMANCE.md:24-47`) show the
CPU path (sws + upload + `buffer_set_surface`) costing 5.31 ms main-thread at
1080p60 vs 0.44 ms for the GPU path — the Android designs below try to reach the
latter shape. All Android numbers are *estimates* to be measured (§7).

### 4.1 (A) SW decode → YUV planes uploaded on the GL thread → one shader quad — **implemented in WIP**

Mechanics: worker decodes to `AV_PIX_FMT_YUV420P/NV12` and moves the `AVFrame`
into the GPU ring (core `PresentationMode::Gpu`, `IVideo_core.cpp:546-586`; the
ring retains frames instead of converting them). GL thread `presentFrame()`:
`glTexSubImage2D` Y (and U/V or interleaved UV) into 2–3 `GL_LUMINANCE`/
`GL_LUMINANCE_ALPHA` textures, then draws a full-screen quad with a BT.601/709
fragment shader into the bound GM FBO (own FBO with the GM texture attached).
This is what `src/native/gpu/IVideo_gles.cpp` (uncommitted WIP) does.

* **Pros:** no Java, no FFmpeg rebuild, no EGL share-context complexity; keeps
  all colour conversion on the GPU; robust across devices/emulators; removes the
  worker's sws_scale and the RGBA upload; the core needs only
  `supportsCpuFrames()` (`IVideo_gpu.h:75-80` WIP) + a mode choice.
* **Cons:** GLES2 has no PBO/async upload, so the 1.5 bytes/pixel plane upload is
  synchronous-ish main-thread work (~3.1 MB per 1080p frame, ~187 MB/s at 60 fps;
  on Adreno-class hardware realistically ~1–3 ms/frame including driver overhead)
  and the upload may stall on pending GPU work. This is the main-thread budget
  risk.
* **Risk:** medium (main-thread performance), low functional risk.

### 4.2 (A+) Shared EGL context — worker uploads planes (or pre-converts) — **recommended if A is upload-bound**

Mechanics: on the GL thread (context current) create a **sharing** EGL context
and a 1×1 pbuffer for the worker; the worker makes them current once, creates
its plane textures (names are visible in the share group), and uploads each
decoded frame's planes; the GL thread only binds the 3 textures + 1 draw.
Optionally the worker renders YUV→RGB into a shared RGBA texture (own FBO in the
worker context) so the GL thread samples just one RGB texture.

EGL setup (all on the GL thread, context current):

```c
EGLDisplay dpy = eglGetCurrentDisplay();
EGLContext gmCtx = eglGetCurrentContext();
EGLint cfgId = 0;
eglQueryContext(dpy, gmCtx, EGL_CONFIG_ID, &cfgId);
// find EGLConfig with that id (eglGetConfigs + eglGetConfigAttrib(EGL_CONFIG_ID))
EGLConfig cfg = ...;
const EGLint ctxAttr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
EGLContext workerCtx = eglCreateContext(dpy, cfg, gmCtx /* share */, ctxAttr);
const EGLint pbAttr[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
EGLSurface pb = eglCreatePbufferSurface(dpy, cfg, pbAttr);
// pass dpy/workerCtx/pb to the worker thread; worker does:
eglMakeCurrent(dpy, pb, pb, workerCtx);   // once, kept current for worker lifetime
// upload textures here (shared names are visible to gmCtx)
glFlush(); glFinish();                    // ensure completion before publishing the frame
```

* Why this is legal: EGL contexts on the same display that share a `share_context`
  share texture/buffer objects; both may be current on different threads.
  `EGL_KHR_fence_sync`/`eglCreateSyncKHR` exists on Android (MuMu's
  SurfaceFlinger advertises it) for proper cross-context ordering; a worker-side
  `glFinish()` before publishing is the simple, portable option (cost stays on
  the worker).
* **Pros:** main-thread cost becomes ~1 draw + binds (order 0.2–0.5 ms);
  eliminates the main-thread upload entirely; worker already burns milliseconds
  on decode.
* **Cons:** extra context/pbuffer lifetime management, context-loss handling
  (recreate share context on GL context loss), driver variance (esp. emulators),
  and the worker touch of EGL must be sequenced with pause/resume.
* **Risk:** medium; prototype and A/B measure before committing.

### 4.3 (B) Hardware decode with MediaCodec → external OES texture

Three sub-variants; all end in a `GL_TEXTURE_EXTERNAL_OES` quad drawn into the
GM FBO (requires `GL_OES_EGL_image_external`, present on both probed devices —
§4.6). On the GL thread the per-frame work is: release/trigger the decoder
output, `SurfaceTexture.updateTexImage()`, `getTransformMatrix()`, bind OES
texture, one draw.

**B1 — Java `MediaPlayer` + `SurfaceTexture` (no FFmpeg change).**
Create the OES texture + `SurfaceTexture` on the GL thread (native `glGenTextures`
+ JNI `new SurfaceTexture(texId)`; then `new Surface(surfaceTexture)`).
`MediaPlayer.setSurface(surface)` on the UI thread; `prepareAsync`; the player
drives its own clock. On the GL thread each `ivideo_update`: if a frame arrived,
`updateTexImage()` + draw. Pros: smallest Java/native glue, uses platform A/V
sync. Cons: **no external clock control** (IVideo's hot path is clock-driven;
`seekTo` is slow), MediaPlayer owns demux/decode (no IVideo packet-level clock,
no drop-late policy, no format probing), and error/format control is limited.
⇒ suitable only as a special "wall-clock mode", not for the v2 contract.

**B2 — FFmpeg `mediacodec` decoders + SurfaceTexture (best fit for v2, needs FFmpeg rebuild).**
FFmpeg n8 has `h264_mediacodec`/`hevc_mediacodec`/`*_mediacodec` decoders that
output `AV_PIX_FMT_MEDIACODEC` frames and render into an `android.view.Surface`.
Integration shape:

* At init: create OES texture + `SurfaceTexture` + `Surface` on the GL thread;
  obtain `ANativeWindow*` via `ANativeWindow_fromSurface(env, surface)`.
* Create an FFmpeg hw device context of type `AV_HWDEVICE_TYPE_MEDIACODEC` and
  set `AVMediaCodecDeviceContext.surface`/`native_window` to that surface
  (`libavutil/hwcontext_mediacodec.h` in the vendored source). Call
  `av_jni_set_java_vm(vm, NULL)` once (we already capture `JavaVM` in
  `JNI_OnLoad`, `code_gen/android/IVideoInternal_jni.cpp:20`).
* Request `get_format` → `AV_PIX_FMT_MEDIACODEC` (the decoder's
  `hw_device_ctx` is passed through the existing `HwDecodeDevice` hook,
  `IVideo_ffmpeg_decoder.h:20-25,58`), decode on the worker.
* Present on the GL thread when the frame is due:
  `av_mediacodec_release_buffer((AVMediaCodecBuffer*)frame->data[3], 1)` (renders
  to the Surface; `av_mediacodec_render_buffer_at_time` can schedule it), then
  `SurfaceTexture.updateTexImage()` + draw the OES quad with the transform matrix.
* **Blocked today:** the Android FFmpeg build does not enable JNI/MediaCodec
  (I7). Rebuild flags: `--enable-jni --enable-mediacodec
  --enable-decoder=h264_mediacodec,hevc_mediacodec,...` (and keep the SW decoders
  as fallback). This is a Lead decision because it changes the FFmpeg build.
* Pitfalls: SurfaceTexture crop/rotation via `getTransformMatrix()`
  (`MediaFormat.KEY_ROTATION` / display matrix), `updateTexImage` on the GL
  thread only, default buffer size = video size, colour metadata (OES sampling
  usually applies the platform YUV matrix; HDR/PQ needs extra handling), frame
  pacing (`releaseOutputBuffer(index, ptsNs)`), decoder re-init on seek
  (surface persists), and MediaCodec output format changes.

**B3 — NDK `AMediaCodec` + `AImageReader`/`AHardwareBuffer` + EGLImage.**
More work than B2, no benefit for display-to-OES; importing multi-plane YUV
hardware buffers as GL textures via `EGL_ANDROID_image_native_buffer` is not
reliably supported for YUV formats. Only interesting if a *single-plane* RGB
hardware buffer output is available (rare for video decoders). **Not recommended.**

### 4.4 (C) Hybrid: MediaCodec → CPU-readable YUV → upload

`MediaCodec` in ByteBuffer/`ImageReader` mode, copy YUV to CPU, then use path A's
upload/shader. Pros: HW decode with the already-written GL present code. Cons:
adds a device→CPU copy (or `ImageReader` acquire/copy/release per frame), keeps
the main-thread upload cost, and HW codecs often make ByteBuffer output slow.
**Not recommended** unless decode CPU is proven to be the bottleneck and B2 is
not yet available.

### 4.5 Built-in runner video — what it is (and is not)

Confirmed: Android's `video_playback`/`video_draw` is a **Java `TextureView`
overlay + CPU readback** (`VideoPlayback.java:113-119,169-175,255-285`; native
wrapper `YoYo_Functions.cpp:1104-1266`, `Android/YoYo_FunctionsM.cpp:270-288`),
not a GL external-texture surface. The `TextureView` is added to the activity
view hierarchy behind the GL view and the pixels come back via
`getBitmap()` → `buffer_set_surface()`. `g_CurrViewSurfaceTexture` is a
view-FBO restore helper (S14), not a video mechanism. ⇒ **There is no official
Android "external texture surface" the extension could reuse or imitate**; a GL
video path must create and own its own EGL/GL/SurfaceTexture objects. (On
Windows the analogous built-in player is Media-Foundation/D3D11 inside the
runner, which is why `ivideo_set_gpu_context` works there.)

### 4.6 Device/emulator probe (verified 2026-10-25)

MuMu (adb serial `emulator-5554`):

```
ro.product.model=SDY-AN00  ro.build.version.sdk=35  ro.opengles.version=196610 (0x30002 = ES 3.2)
ro.build.hv.platform=vbox                     (identifies the emulator)
SurfaceFlinger: GLES: Qualcomm, Adreno (TM) 640, OpenGL ES 3.2
  extensions include GL_OES_EGL_image_external (+essl3), GL_OES_EGL_image,
  EGL_ANDROID_image_native_buffer, EGL_KHR_image_base, EGL_KHR_fence_sync
media codecs: only /system/etc/media_codecs*.xml (no /vendor/etc codec xml);
  media_codecs_google_video.xml declares OMX.qcom.video.decoder.avc (AVC) and
  OMX.google.{h264,hevc,vp8,vp9}.decoder (SW); SDK 35 has Codec2, and
  `dumpsys media.codec` does not exist on this image.
```

Physical contrast (`10AG840FKR0098N`, vivo PD2505, SDK 36, Adreno 840): vendor
Codec2 HW decoders present (`c2.qti.avc.decoder`, `c2.qti.hevc.decoder`,
`c2.qti.vp9.decoder`, `c2.qti.av1.decoder`, plus low_latency/secure variants).

Implications:
* **GL/EGL correctness and option A/A+ can be validated on MuMu** (host-GPU GLES
  3.2 with the OES/EGL extensions needed by B as well).
* **MediaCodec HW decode should be validated on the physical device first.**
  MuMu's declaration set is AOSP-style: HEVC has only Google SW decoders, and the
  single qcom AVC entry may be an emulated component. A runtime
  `MediaCodecList` query (`isHardwareAccelerated()`/`isSoftwareOnly()`) is the
  only reliable check (see §7.3); `dumpsys media.codec` is absent on SDK 35.

### 4.7 Ranking rationale

| Option | Main thread (est. 1080p60) | Worker/HW | Build/JVM deps | Emulator-friendly | Recommendation |
| --- | --- | --- | --- | --- | --- |
| A (WIP) | 1–3 ms (upload-bound, no PBO) | SW decode | none | yes | ship as fallback / first cut |
| A+ | 0.2–0.5 ms | SW decode + worker upload | none | share-context risk | implement if A blows the budget |
| B1 (MediaPlayer) | 0.2–0.5 ms | HW | Java only | codec risk | only for a future wall-clock mode |
| B2 (FFmpeg mediacodec) | 0.2–0.5 ms | HW decode | FFmpeg rebuild (`--enable-jni --enable-mediacodec`) + JNI/SurfaceTexture | codec risk; test on device | phase 2, highest ceiling |
| B3 (AImageReader/EGLImage) | n/a | HW | native | poor YUV support | reject |
| C (hybrid) | A + extra copy | HW | JNI | yes | reject |

---

## 5. Recommended path and pseudocode

### 5.1 Recommendation

1. **Ship A now** (the WIP path) — it is simple, portable and already fits the
   frozen ABI (`SurfaceGPU=1` + `Software=1`).
2. **Measure the GL-thread cost on MuMu + physical device** immediately
   (§7.4). If `presentFrame()` (upload+draw) p50 > ~1.0 ms at 1080p, implement
   **A+** (worker shared-context upload) behind the same backend interface; the
   core/GML contract does not change.
3. **Evaluate B2 as phase 2** only after (a) the Lead decides to extend the
   Android FFmpeg build with `--enable-jni --enable-mediacodec`, and (b) HW
   codecs are verified on a physical device. Do not block v2 Android on B.

### 5.2 Present pseudocode (option A/A+)

```c
// backend init: called from ivideo_get_gpu_status()/ivideo_set_gpu_context() on GL thread
bool init() {
    if (eglGetCurrentContext() == EGL_NO_CONTEXT) return false;
    cache dpy, ctx;
    compile planar/NV12 programs, create VBO, create 3 plane textures;
    return true;
}

// ivideo_bind_surface(): GL thread, after draw_flush(), surface target active
int bindCurrentTargetOutput(int w, int h) {
    if (eglGetCurrentContext() != cachedCtx) return 0;      // context lost -> rebind later
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo); if (!fbo) return 0;
    glGetFramebufferAttachmentParameteriv(... OBJECT_TYPE / OBJECT_NAME ...);
    if (type != GL_TEXTURE) return 0;
    (optional) query tw/th via glGetTexLevelParameteriv, require tw==w && th==h;
    create-or-reuse outFbo; attach tex to COLOR_ATTACHMENT0; check complete;
    rebind fbo; store binding {outFbo, tex, tw, th}; return id;
}

// ivideo_update() -> presentFrame(): GL thread, Step event (no GM batch pending)
bool presentFrame(binding, AVFrame* f, dest) {
    SavedGlState s; save(&s);                      // §3.6 table
    bool ok = false;
    switch (f->format) {
      case YUV420P/YUVJ420P: upload Y,U,V   (GL_LUMINANCE, UNPACK_ALIGNMENT=1);
                             ok = draw(planarProgram, sRGB-ish matrix); break;
      case NV12:             upload Y + UV   (GL_LUMINANCE / GL_LUMINANCE_ALPHA);
                             ok = draw(nv12Program); break;
      default:               ok = false;          // 10-bit/HDR -> CPU fallback
    }
    restore(&s);
    return ok;
}

// draw() = 1 full-screen quad; no flip (§3.4):
//   bind outFbo; viewport(0,0,tw,th); disable blend/depth/cull/scissor/dither;
//   colorMask all; useProgram; bind textures; uniform matrix/offset;
//   draw 4-vertex TRIANGLE_STRIP (-1,-1,uv0,0) (1,-1,uv1,0) (-1,1,uv0,1) (1,1,uv1,1);
//   restore all.
```

### 5.3 YUV→RGB colour matrices (GLSL `mat3`, column-major, `rgb = M * (yuv - offset)`)

`yuv = (Y, U, V)` sampled as UNORM. The flat array passed to
`glUniformMatrix3fv(..., GL_FALSE, m)` is **column-major**: `m[0..2]` are the Y
coefficients for R,G,B; `m[3..5]` the U coefficients; `m[6..8]` the V
coefficients.

| Range / matrix | offset (Y,U,V) | m[0..8] |
| --- | --- | --- |
| BT.601 limited (SMPTE 170M) | 16/255, 128/255, 128/255 | `1.164384,1.164384,1.164384, 0,-0.391762,2.017232, 1.596027,-0.812968,0` |
| BT.709 limited | 16/255, 128/255, 128/255 | `1.164384,1.164384,1.164384, 0,-0.213249,2.112402, 1.792741,-0.532909,0` |
| BT.2020 NCL limited | 16/255, 128/255, 128/255 | `1.164384,1.164384,1.164384, 0,-0.187326,2.141770, 1.678670,-0.650420,0` |
| BT.601 full (JPEG) | 0, 0.5, 0.5 | `1,1,1, 0,-0.344136,1.772, 1.402,-0.714136,0` |
| BT.709 full | 0, 0.5, 0.5 | `1,1,1, 0,-0.187324,1.8556, 1.5748,-0.468124,0` |
| BT.2020 full | 0, 0.5, 0.5 | `1,1,1, 0,-0.164553,1.8814, 1.4746,-0.571353,0` |

Selection rule: `frame->color_range == AVCOL_RANGE_JPEG` or
`AV_PIX_FMT_YUVJ420P` ⇒ full; `frame->colorspace == AVCOL_SPC_BT709`
(or unspecified + height ≥ 720) ⇒ 709; `BT2020_NCL/CL` ⇒ 2020; else 601.
This matches what sws_scale does by default and what the Windows note documents.

### 5.4 Integration contract on Android

* `ivideo_set_gpu_context(device, context, swapchain)`: on Android there is
  nothing to hand over (S16). Recommended ABI-compatible behaviour: if all three
  are null/zero, attempt the lazy GLES init on the current GL thread and return
  `true` when a context is current; otherwise keep returning false. This lets
  games that call it unconditionally (and gate on its return value) get the GPU
  path. Current WIP instead exposes the lazy init through
  `ivideo_get_gpu_status()` and leaves `ivideo_set_gpu_context` rejecting null
  pointers (`IVideo_native.cpp:204-245,247-...` WIP); GML calls
  `ivideo_get_gpu_status()` first (`IVideoPlayer.gml:66-73`). Both work, but the
  former is friendlier to existing games.
* `ivideo_bind_surface(handle)`: bind current FBO/texture as described (§3.5);
  return 1 on success, 0 if the target is not a texture FBO or GC is unavailable
  (core then requests/keeps CPU fallback: `IVideo_core.cpp:1757-1761`),
  -1 for invalid handle (`IVideo_native.cpp:316-326`).
* `ivideo_update(handle, clock, paused)`: unchanged ABI. On Android GPU mode the
  main thread uploads/draws one frame; return packed value with bit 50 set,
  bit 46 when a new frame was presented, bit 52 when a re-bind is needed
  (`IVideo_core.h:49-61`; `IVideo_core.cpp:943-978`).
* `ivideo_get_present_mode` / `ivideo_get_decode_backend`: report
  `SurfaceGPU (1)` / `Software (1)` for option A/A+; `MediaCodec (4)` only when
  B2 actually lands. No new enum values needed. (`GpuBackendKind::GLES = 2` is a
  C++-internal enum extension in `IVideo_gpu.h`, not part of the GML ABI.)
* Fallbacks: unsupported pixel formats (10-bit/HDR) → `presentFrame` false; core
  counts 3 consecutive failures and forces software/CPU mode
  (`IVideo_core.cpp:799-822,884-888`). Bind failure downgrades present mode
  (`:1757-1761`). Context loss → bit 52, GML recreates/re-binds the surface
  (`IVideoPlayer.gml:473-478`).
* Threading: every backend method is called on the GL thread by the core
  (`IVideo_core.cpp:1738-1772,776-889`); workers never call GL. Enforce with the
  EGL identity check and `pthread_self`.

### 5.5 Java requirements and what is reachable

* Option A/A+: **no Java needed.** Everything is C++/JNI-free (EGL/GLES calls).
* Option B: create the OES texture and `SurfaceTexture` on the GL thread; Java
  objects can be created from C++ via JNI (`new SurfaceTexture(int texName)`,
  `new Surface(jobject)`), and `ANativeWindow_fromSurface` for FFmpeg. If a Java
  helper is preferred, an app-package class (like the existing
  `GMExtUtils`) can be added under `project/extensions/IVideo/AndroidSource/Java`;
  it may import `com.yoyogames.runner.RunnerJNILib` (public statics: `ms_context`,
  `GetDefaultFrameBuffer()`, `CallExtensionFunction(...)`) — see T13/T14.
* The extension **cannot** get an EGL context from Java; the only way is
  `eglGetCurrentContext()` on the GL thread (T8/T14). The runner `mGLView` is
  private and only friend-accessible, so don't use it; you don't need it.
* Because GML extension calls already execute on the GL thread (T11), a Java
  helper would also run there when invoked through the extension; background Java
  callbacks must not touch GL.

### 5.6 Packaging / build notes

* Add the backend to `src/native/gpu/IVideo_gles.cpp` (globbed for Android by
  `src/CMakeLists.txt:37-38`; the null backend already documents this file name
  and the "exactly one factory" rule, `IVideo_gpu_null.cpp:5-11`). Keep it
  `#if defined(__ANDROID__)` so desktop/Windows builds are unaffected.
* Link `libGLESv2`/`libEGL` (NDK sysroot) in `cmake/android/extgen_post_project.cmake`
  (WIP already does); do not link a second GLES implementation.
* Build both ABIs with `tools/build_android_single_so.ps1`; output lands in
  `project/extensions/IVideo/AndroidSource/libs/<abi>/libIVideo.so` (I6).
* FFmpeg for Android is static (`-DIVIDEO_LINK_FFMPEG_STATIC=ON`,
  `-DIVIDEO_BUNDLE_FFMPEG_RUNTIME=OFF`), API level 21, platform 34. For option B2
  the FFmpeg build script must gain `--enable-jni --enable-mediacodec
  --enable-decoder=...,h264_mediacodec,hevc_mediacodec` (and the Java VM must be
  installed with `av_jni_set_java_vm`, available from `JNI_OnLoad`).
* Deployment/test harness already exists: `tools/gm_android.ps1`
  (`build|install|run|logcat|devices|all`, default serial `emulator-5554`,
  package `com.teammio.ivideo`, logcat markers `IVIDEO_TEST_PASS/FAIL`).

---

## 6. Review of the in-progress `IVideo_gles.cpp` (snapshot 2026-10-25 00:22)

The WIP implements option A with correct fundamentals (own FBO attached to the
GM surface texture, full state save/restore, ES2-only API, no Java). Findings to
resolve before calling it done:

### 6.1 P0 correctness — YUV→RGB matrices are transposed for 709/2020/full-range

`IVideo_gles.cpp:696-789` fills `ColorTransform.matrix` as if it were **row-major**
and passes it with `glUniformMatrix3fv(..., GL_FALSE, ...)` (`:836`), which expects
**column-major**. Only the limited-range BT.601 branch happens to be correct by
construction; for BT.709 limited/full, BT.2020 and full-range 601 the U and V
coefficients land in the wrong columns (e.g. red gets the U coefficient 1.793
instead of the V coefficient). HD MP4 content is typically BT.709 limited, so
this would visibly wreck colours. Use the column-major tables in §5.3 and add a
unit test that checks a few known YUV triples against the reference formulas
(and/or compare a rendered frame to `sws_scale` output).

### 6.2 P1 — context-loss detection: identity, not just non-null

WIP checks only `eglGetCurrentContext() == EGL_NO_CONTEXT`
(`IVideo_gles.cpp:202,295,336`). After a pause/resume cycle the runner may get a
**new** EGL context; the backend's program/VBO/textures/FBOs are then invalid
handles and `available_` stays true. Cache `EGLContext` (+`EGLDisplay`) and treat
mismatch as loss: invalidate GL objects, make `isOutputValid()` false, and re-init
lazily (see §3.7).

### 6.3 P1 — validate attachment size / destination geometry

`bindCurrentTargetOutput()` stores the requested `(width,height)` without
checking the actual attachment texture size (`IVideo_gles.cpp:263-275`), and
`drawBoundFrame()` sets the viewport from those values (`:815`). If the GML
surface and the decoder output size ever disagree (mid-format-change, resized
surface), the video draws scaled/clipped with no error. Query
`GL_TEXTURE_WIDTH/HEIGHT` and reject or use the real size (§3.5).

### 6.4 P1 — main-thread upload cost is unmeasured

`uploadFrame()` does 2–3 synchronous `glTexSubImage2D` calls plus optional stride
repack on the GL thread (`:608-685`); there is no PBO in GLES2. This is the
budget risk in §0. Measure before optimizing; if needed move to A+ (§4.2).

### 6.5 P2 — robustness items

* `isOutputValid()` uses `glIsTexture()` (`:333-340`). After GM frees the
  surface, the name may be recycled by another texture, producing a false
  positive; prefer ALSO checking `eglGetCurrentContext()==cached` and keeping the
  binding generation. Low risk because the core also reacts to failed
  `presentFrame`.
* `kMaxOutputs = 4` (`:343`) caps simultaneous bound players; either raise it or
  document the limit (4-player bench case is within it).
* Multi-device texture units: restore loops over units 0..2 only; if a future
  shader uses more, extend the table.
* `glGetError()` is used as success test (`:534,551,640,856`); it only reports
  the oldest error and can be polluted by pre-existing GM errors. Clear errors
  once at entry (`while (glGetError()!=GL_NO_ERROR){})` before measuring).
* 10-bit/HDR frames return false by design (`:588-603`) — this matches the
  Windows v2 policy, but note that on Android the fallback then goes through the
  **RGBA CPU upload path** (`BufferCPU`), which is the slow path; acceptable for
  v2 (document it in the Android limitations).
* Consider `glPixelStorei(GL_UNPACK_ALIGNMENT, 1)` save/restore already present
  (`:870,902`); for NV12 the `GL_LUMINANCE_ALPHA` row width is `2*chromaWidth`
  and needs alignment 1 as well (WIP sets 1 unconditionally — fine).
* Vertex attribute restore only covers 0/1 (which the extension itself uses);
  GM re-issues its own attribs per draw (`VertexBuilderM.cpp:1224-1291`), so this
  is acceptable — keep the comment so future code doesn't assume more.

### 6.6 Integration observations

* The core change (`supportsCpuFrames()` + `PresentationMode::Gpu` retention) is
  minimal and keeps the frozen ABI; good.
* The GML `__ivideo_ensure_gpu()` now short-circuits on Android through
  `ivideo_get_gpu_status() == 1` (`IVideoPlayer.gml:66-73`). Note the static
  `__done` latch: if the first call ever happens without a current context,
  Android would stay on the CPU path for the whole process. Either remove the
  latch on failure (retry until true) or make the native call idempotent/retrying
  (it is, but GML caches the false result).
* `test_stage` assertions in `obj_ivideo_test` already accept
  `SurfaceGPU + Software` (`Step_0.gml:50-70` WIP) — good, that is exactly the
  Android A/A+ contract.

---

## 7. Test / validation plan on MuMu (+ physical device)

### 7.1 Harness

```powershell
# MuMu is serial emulator-5554; adb lives at D:\Program Files\Netease\MuMu\nx_main\adb.exe
# (not on PATH; tools/gm_android.ps1 resolves it).
pwsh -File tools/gm_android.ps1 -Action devices -Serial emulator-5554
pwsh -File tools/gm_android.ps1 -Action all     -Serial emulator-5554 -WaitSeconds 180
pwsh -File tools/gm_android.ps1 -Action logcat   # dumps main/crash/system into out/android/
```

The harness builds with `gm-cli package` (`compile` is broken in LTS 2026 — see
the script's header), installs, launches, polls logcat for `IVIDEO_TEST_PASS`/
`IVIDEO_TEST_FAIL`, then dumps logs. Use the physical device with
`-Serial 10AG840FKR0098N` for HW-decode tests.

### 7.2 Functional checks (GL path)

| Test | Method | Pass criterion |
| --- | --- | --- |
| Orientation (no flip/rotation) | asymmetric marker video (`testsrc2` + `drawtext` + L-shaped overlay, generated with local ffmpeg) drawn full-screen; `adb exec-out screencap -p` → PNG | marker matches reference orientation (no vertical/horizontal flip), video fills the surface |
| Colour — BT.601 limited | clip encoded with explicit `scale=out_color_matrix=bt470bg:out_range=tv`; compare captured frame against `ffmpeg -vf scale=...` reference | mean abs diff < 3/255 |
| Colour — BT.709 limited | same with `out_color_matrix=bt709:out_range=tv` | mean abs diff < 3/255 on **physical device**; document emulator result |
| Colour — full range | `out_range=pc` clip | mean abs diff < 3/255 |
| Present/decode reporting | existing `obj_ivideo_test` asserts `present_mode == SurfaceGPU`, `decode_backend == Software` (A) or `MediaCodec` (B) | logcat `IVIDEO_TEST_PASS` |
| Surface re-bind | resize/recreate the surface in GML (`surface_free`+`surface_create`, and `setOutputLimit`) while playing | next frames present; no stuck/black frames; bit 52 handled |
| Pause/resume (context loss) | `adb shell input keyevent 3` (home) then relaunch; also screen off/on | video resumes without GL errors; backend re-inits (log lines) |
| 4 players | bench/test project with 4 IVideoPlayer instances | all bind (< `kMaxOutputs`), no FBO ring exhaustion |
| CPU fallback forced | `IVIDEO_TEST_FORCE_CPU=1` env / `ivideo_set_gpu_context` skipped | `BufferCPU` still works (regression) |

### 7.3 Codec verification on the emulator (option B gate)

* Inventory on SDK 35 (no `dumpsys media.codec`): parse
  `adb shell cat /system/etc/media_codecs*.xml` (and `/vendor/etc/...` if
  present) for `<MediaCodec name=... type="video/avc|video/hevc">`.
  MuMu currently shows `OMX.qcom.video.decoder.avc` + Google SW decoders;
  physical device shows `c2.qti.avc/hevc/vp9/av1.decoder`.
* Runtime truth: add a one-off Java probe in the extension
  (`MediaCodecList(MediaCodecList.REGULAR_CODECS)`; for each
  `MediaCodecInfo` log `name`, `isHardwareAccelerated()`, `isSoftwareOnly()`,
  supported types) and read it from logcat. Treat HW only if
  `isHardwareAccelerated()` is true.
* While playing, `adb logcat -s MediaCodec CCodec ACodec` shows whether the
  platform chose a HW (c2.*/OMX.qcom) or SW (OMX.google/c2.android) component.

### 7.4 Performance measurement (primary goal)

Extend the GML bench object (or a small test room) on Android:

* Time `player.update()` with `get_timer()` around each call for N=600 frames at
  1080p60; log p50/p95 via `show_debug_message` (appears in logcat).
* Count presented frames (serial deltas), game fps, and
  `environment_get_variable("IVIDEO_TEST_FORCE_CPU")` A/B.
* System side: `adb shell dumpsys gfxinfo com.teammio.ivideo` (frame stats),
  `adb shell top -H -p <pid>` (thread CPU), and `adb shell dumpsys
  SurfaceFlinger --latency` if needed.

Acceptance (proposed, align with `docs/ARCHITECTURE-v2.md:15,17`):

| Path | Main-thread `ivideo_update` p50 (1080p60) | Notes |
| --- | --- | --- |
| CPU RGBA path (current) | measure baseline | this is what we replace |
| A (GL-thread upload) | target < 1.0 ms; hard ceiling 2.0 ms | if exceeded → implement A+ |
| A+ (worker upload) | target < 0.5 ms | |
| B2 (HW decode + OES) | target < 0.5 ms | phase 2, physical device |

Also record dropped frames at 60 fps and 4-player scaling (main-thread cost should
be ~linear in players for A/A+, dominated by the draws).

### 7.5 Emulator-specific caveats

* MuMu's GLES is host-GPU passthrough (Adreno 640 string) — good for GL
  correctness, but its timing is **not** representative of mobile GPUs (no
  thermal/power limits, different memory path). Use MuMu for correctness and
  relative A/B, and the physical device for absolute performance.
* MuMu has no vendor codec XML set (HEVC is software per the XML); do not judge
  option B feasibility on the emulator.
* EGL share-context support is standard but emulator drivers are less exercised;
  A+ must be tested on the physical device too.

---

## 8. Open questions / decisions for the Lead

1. **FFmpeg rebuild for option B:** do we extend `build_android_minimal.ps1`
   with `--enable-jni --enable-mediacodec` (+ mediacodec decoders) now, or keep
   Android SW-only for v2 and revisit? Without it, B2/B3 are impossible and B1 is
   only viable as a wall-clock mode.
2. **Performance budget:** is `main-thread update < 0.5 ms` a hard requirement on
   Android (forces A+/B) or a target for 1080p (A may pass at 720p)? This decides
   whether A+ is scheduled now or after measurements.
3. **minSdk:** currently platform 34 / FFmpeg API 21. All chosen APIs (EGL,
   GLES2, SurfaceTexture, `ANativeWindow_fromSurface`) are API 21-safe; if
   `AImageReader`/`AHardwareBuffer` is ever wanted it needs 24/26. Confirm the
   supported device floor.
4. **HDR/10-bit Android policy:** CPU fallback matches Windows v2; confirm we
   document it as a v2 limitation rather than implementing a P010/GLES3 path.
5. **Emulator support statement:** MuMu GL path yes (validated here), MuMu
   MediaCodec HW no guarantee. Confirm the product matrix for the store/QA.
6. **Context-loss contract:** confirm that extension-side re-init on
   `eglGetCurrentContext() != cached` is acceptable (it is invisible to GML;
   bit 52 covers the re-bind).
7. **`ivideo_set_gpu_context` on Android:** should it lazily init GLES and return
   true when null pointers are passed (better compatibility with existing games),
   or keep the WIP behaviour and require `ivideo_get_gpu_status()` first?
8. **A+ ownership:** if A is upload-bound, who owns the worker EGL context work
   (this design is ready to implement behind `supportsCpuFrames`)?

---

## Appendix A — full GL state save/restore template (ES2)

```c
struct SavedGl {
    GLint fbo, program, activeTex, arrayBuf, unpackAlign;
    GLint viewport[4], scissor[4];
    GLboolean colorMask[4];
    GLboolean blend, depth, cull, scissorEn, dither;
    struct { GLint tex2d; } unit[3];
    struct { GLint en, buf, size, type, stride, norm; void* ptr; } attr[2];
};
void save(SavedGl& s) {
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &s.fbo);
    glGetIntegerv(GL_CURRENT_PROGRAM, &s.program);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &s.activeTex);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &s.arrayBuf);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &s.unpackAlign);
    glGetIntegerv(GL_VIEWPORT, s.viewport);
    glGetIntegerv(GL_SCISSOR_BOX, s.scissor);
    glGetBooleanv(GL_COLOR_WRITEMASK, s.colorMask);
    s.blend = glIsEnabled(GL_BLEND); s.depth = glIsEnabled(GL_DEPTH_TEST);
    s.cull = glIsEnabled(GL_CULL_FACE); s.scissorEn = glIsEnabled(GL_SCISSOR_TEST);
    s.dither = glIsEnabled(GL_DITHER);
    for (int i=0;i<3;i++){ glActiveTexture(GL_TEXTURE0+i); glGetIntegerv(GL_TEXTURE_BINDING_2D,&s.unit[i].tex2d); }
    glActiveTexture(s.activeTex);
    for (int i=0;i<2;i++){
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &s.attr[i].en);
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &s.attr[i].buf);
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_SIZE, &s.attr[i].size);
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_TYPE, &s.attr[i].type);
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &s.attr[i].stride);
        glGetVertexAttribiv(i, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &s.attr[i].norm);
        glGetVertexAttribPointerv(i, GL_VERTEX_ATTRIB_ARRAY_POINTER, &s.attr[i].ptr);
    }
}
void restore(const SavedGl& s) {
    glUseProgram(s.program);
    glBindFramebuffer(GL_FRAMEBUFFER, s.fbo);
    glViewport(s.viewport[0], s.viewport[1], s.viewport[2], s.viewport[3]);
    glScissor(s.scissor[0], s.scissor[1], s.scissor[2], s.scissor[3]);
    glPixelStorei(GL_UNPACK_ALIGNMENT, s.unpackAlign);
    glColorMask(s.colorMask[0], s.colorMask[1], s.colorMask[2], s.colorMask[3]);
    if (s.blend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
    if (s.depth) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
    if (s.cull) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
    if (s.scissorEn) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
    if (s.dither) glEnable(GL_DITHER); else glDisable(GL_DITHER);
    for (int i=0;i<2;i++){
        glBindBuffer(GL_ARRAY_BUFFER, s.attr[i].buf);
        glVertexAttribPointer(i, s.attr[i].size, s.attr[i].type, s.attr[i].norm, s.attr[i].stride, s.attr[i].ptr);
        if (s.attr[i].en) glEnableVertexAttribArray(i); else glDisableVertexAttribArray(i);
    }
    glBindBuffer(GL_ARRAY_BUFFER, s.arrayBuf);
    for (int i=0;i<3;i++){ glActiveTexture(GL_TEXTURE0+i); glBindTexture(GL_TEXTURE_2D, s.unit[i].tex2d); }
    glActiveTexture(s.activeTex);
}
```

## Appendix B — file:line index (runner source, unless prefixed)

```
demo renderer / threading
  DemoRenderer.java:340,366,494-531,516,529
  DemoGLSurfaceView.java:497,501,529,537        (shipped copies: :529, :537)
  DemoRendererGL2.java:61,70-79
  RunnerJNILib.java:1,77,79,137,230,231,235-237,384,499
  GameMakerM.cpp:588,592,596,601-610,761,962-963,969-1044,1069,2789-2796,2799-2812
  package_name.h:8-9,86-87
  Support/Android/Support_DLLM.cpp:68,78-138
  Extension/Extension_Main.cpp:606-607,1170-1195
  RunnerActivity.java:134,141,153-158,1701-1757,1729-1731,1836
  VideoPlayback.java:113-119,169-175,255-285
  Run_Main.cpp:1953,2441,2666,2669,2672
  Run_Handle_Others.cpp:205,243-244,283-284
  LoadSaveFOpen.cpp:177-199
surfaces / renderer
  Graphics.h:175-210
  Graphics_Surface.cpp:157-220,622-840,774,781-801,866-927,1120-1130
  CommonOpenGL/TexturesM.cpp:142,422-454,1284-1342,1344-1373,2232-2266,2919-3012,3023-3132,2943-2956
  CommonOpenGL/Graphics_FunctionsM.cpp:76-119,498-560,646-707
  CommonOpenGL/GraphicsM.cpp:61-135,236-452
  CommonOpenGL/VertexBuilderM.cpp:762-881,1224-1291,1387-1436,1449-1517
  CommonOpenGL/ShaderManagerM.cpp:825-849,851-882,974-983
  CommonOpenGL/Graphics_DisplayM.cpp:238-295,1126-1158,1175-1179
  CommonOpenGL/GLfuncimport.cpp:29,57-63,169-221
  CommonGLESfuncs.h:6,11,45
  Graphics_D3D.cpp:318-370,415-447
  Graphics_Support.cpp:485-529,1004-1021
  Graphics_Texture.cpp:66,3406-3414
  IBuffer.cpp:2033-2058
  Matrix.cpp:360-381
  Room_Draw.cpp:3737,3758-3770,3822-3826
  Run_Global.cpp:79
IVideo (HEAD + WIP)
  api.gmidl:33-47
  docs/ABI-v2.md:13-14,23,30,39-63,110-119,138-142
  docs/ARCHITECTURE-v2.md:15,17,93-105
  docs/PERFORMANCE.md:24-47
  IVideo_gpu.h:35-39,75-80 (WIP),82-107
  IVideo_gpu_null.cpp:5-11
  IVideo_core.h:49-61
  IVideo_core.cpp:546-586,700-917,943-978,1738-1772
  IVideo_native.cpp:204-245,316-326
  IVideo_ffmpeg_decoder.h:20-25,58
  IVideo_gles.cpp (WIP):20-33,95-125,141-150,197-276,290-340,521-526,608-685,696-789,795-857,863-931
  IVideoPlayer.gml:55-112,227-250,473-478
  code_gen/android/IVideoInternal_jni.cpp:11-20,31-49,378-442
  cmake/android/extgen_post_build.cmake:14-23
  vendor/ffmpeg/build_android_minimal.ps1 (configure args; no mediacodec)
  tools/build_android_single_so.ps1 (-DANDROID_PLATFORM=android-34, static FFmpeg)
  tools/gm_android.ps1 (Android build/install/run/logcat harness)
```
