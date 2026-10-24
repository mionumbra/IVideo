# IVideo Audit Baseline

**Scope:** static audit of the C++/GML video playback extension at `D:\Users\User\Documents\gml_ext\IVideo` (commit `e208d54`, working tree dirty; see §1).  
**Purpose:** establish an evidence baseline for a performance-focused refactor.  
**Method:** source reading only. No build, benchmark, GameMaker run, or FFmpeg execution was performed. GPU-runner claims come from reading the runner sources at `D:\Users\User\Documents\GitHub\OpenGM\runtime\GMS2-Runner-Main\VC_Runner\Files` and are marked `[runner]`.  
**Deliverable constraint:** no existing file was modified. This is the only new file (`/docs` is git-ignored by `.gitignore:14`).

---

## Summary Table

Severity scale: **Critical** = crash/UB/memory corruption possible; **High** = deterministic wrong behavior, leak, or multi-millisecond per-frame cost; **Medium** = conditional correctness issue or noticeable but bounded cost; **Low** = minor/portability/docs.

| ID | Area | Severity | Finding | Key evidence | Impact |
|---|---|---|---|---|---|
| C-01 | Correctness/lifetime | High | Failed async open leaves a live `Player` and partially opened FFmpeg contexts in the registry until explicit `close()`; every failure path in `FFmpegDecoder::open` returns without cleanup. | `src/native/IVideo_native.cpp:306-311`, `:489-516`, `:575-589`; `src/native/IVideo_ffmpeg_decoder.cpp:198-283` | fd/heap leak on corrupt/unsupported media; repeated retries exhaust file handles/memory. |
| C-02 | Correctness/errors | High | Open is asynchronous but GML treats handle creation as success; native open failures surface only in a later `update()`. `ivideo_get_error(0)` returns the generic "Invalid video handle", and `__syncState` erases `last_error` on the next non-Error poll, so even that message is transient. | `project/scripts/IVideoPlayer/IVideoPlayer.gml:81-89`, `:27-32`, `:126-140`; `src/native/IVideo_native.cpp:625-629`, `:691-695` | apps believe a bad file opened; useful error text is lost; encourages retry loops that trigger C-01. |
| C-03 | Correctness/ABI safety | Critical (latent) | Generated copy path calls `__buffer_queue.front()`/`pop()` with no empty-queue or pairing check. The hidden GML functions are callable; a stale wrapper, direct hidden call, or exception while decoding args leaves the queue desynchronized. Queue is global and persists across `ivideo_shutdown`. | `code_gen/native/IVideoInternal_native.cpp:9-18`, `:152-165`; `project/scripts/IVideo_Wrappers/IVideo_Wrappers.gml:119-136`; `project/extensions/IVideo/IVideo.yy:404-455` | UB/crash, stale-pointer `memcpy` into a freed GM buffer; memory corruption under ABI mismatch. Normal generated wrapper pairs the calls, so this is latent in normal use. |
| C-04 | Correctness/clock | High | The media clock keeps advancing while a seek is in flight. `seek()` stamps the clock at request time, then `setExternalClock()` continues accepting later times; when the seek completes, the first decoded frame is already late and must be dropped/decoded up to the new clock. The first external-clock call also always triggers a seek (even to 0), discarding decoder read-ahead. | `src/native/IVideo_native.cpp:104-124`, `:126-151`, `:241-252`; `project/scripts/IVideoPlayer/IVideoPlayer.gml:25-28`, `:143` | seeks land later than requested, cause a catch-up decode burst, and cost an extra seek at every player start. |
| C-05 | Correctness/clock | Medium | Backward external-clock jumps ≤0.5 s do not seek and do not rewind `presentedFrame_`; the last (future) frame stays on screen until the clock catches up. The 0.5 s threshold is a hard-coded discontinuity policy with no hysteresis. | `src/native/IVideo_native.cpp:29`, `:126-151`, `:254-275` | visible freeze/stutter on clock correction in rhythm-style external clocks. |
| C-06 | Correctness/frame identity | Medium | `frameSerial`, `copyFrame`, and `frameTimestamp` each independently call `promoteFrameLocked(currentClockSecondsLocked())`. With the internal clock, a frame can be promoted between the serial read and the copy, so copied pixels may be newer than the serial cached by GML; the timestamp read can promote again. | `src/native/IVideo_native.cpp:184-209`, `:254-275`; `project/scripts/IVideoPlayer/IVideoPlayer.gml:212-224` | one-frame duplication and timestamp/pixel mismatch when using play/pause rather than the external clock. |
| C-07 | Correctness/locking | Medium | The 8 MB frame copy is executed while holding `Player::mutex_`; `copyFrame` also does not check `isUsableLocked()`, so it can copy a stale frame after close/Error. | `src/native/IVideo_native.cpp:200-209`, `:218-222`, `:50-65` | main thread and decoder worker block for the copy duration; stale data after close. |
| C-08 | Correctness/format | Medium | No display-matrix/rotation or sample-aspect-ratio handling. Dimensions come from `codecContext`/decoded frames only. | `src/native/IVideo_ffmpeg_decoder.cpp:127-139`, `:264-271`; no rotation/SAR code in `src/` (grep) | portrait phone videos play rotated/squeezed; output-limit math assumes square pixels. |
| C-09 | Correctness/error path | Medium | `avcodec_send_packet()` returning `AVERROR(EAGAIN)` is treated as a fatal decode error instead of “drain output and retry”. | `src/native/IVideo_ffmpeg_decoder.cpp:386-392` | rare valid FFmpeg state terminates playback as Error. |
| C-10 | Correctness/lifetime | Low | Handle allocation relies on `nextHandle.fetch_add`; after `INT32_MAX`, handles go ≤0 and `openPlayer` permanently fails. `players.emplace` failure (handle collision after wrap) is ignored. | `src/native/IVideo_native.cpp:496-503` | theoretical after 2^31 opens; no generation-tagged handles despite README wording. |
| C-11 | Correctness/portability | Low | `std::abs` is used on a `double` without including `<cmath>`. | `src/native/IVideo_native.cpp:6-21`, `:137` | relies on transitive includes; on a toolchain where only the integer overload is visible the 0.5 s comparison truncates to 0. |
| C-12 | Correctness/GML | Medium | `IVideoPlayer` constructor short-circuits: if `setOutputLimit()` rejects arguments, `open()` is never called, with no error. | `project/scripts/IVideoPlayer/IVideoPlayer.gml:268`, `:51-57` | a valid path plus invalid/zero limit silently yields an unopened player. |
| P-01 | Performance/data movement | High | Every decoded frame allocates a new `Frame`, value-initializes (zero-fills) an 8.3 MB `std::vector` at 1080p, converts into it, then `memcpy`s it into the GM buffer. Three full-frame memory passes plus the upload read. | `src/native/IVideo_ffmpeg_decoder.cpp:141-172`; `src/native/IVideo_native.cpp:200-208`; `project/scripts/IVideoPlayer/IVideoPlayer.gml:213-214` | ~1.0-2.0 ms/frame avoidable at 1080p (assumption: 10-20 GB/s effective copy, zero-fill included). |
| P-02 | Performance/CPU conversion | High | All pixel conversion is CPU `sws_scale` to RGBA; no D3D11VA/hardware decode, no GPU YUV shader, no zero-copy surface. `SWS_BILINEAR` is used even for 1:1 conversion. | `src/native/IVideo_ffmpeg_decoder.cpp:93-105`, `:160-167` | ~2-4 ms/frame at 1080p on a typical desktop core (assumption; single-thread swscale); also wastes power on Android. |
| P-03 | Performance/GPU upload | High | Each new frame calls `buffer_set_surface`, which flushes graphics and performs a full-texture `UpdateSubresource` of the whole RGBA surface. | `project/scripts/IVideoPlayer/IVideoPlayer.gml:214`; `[runner] Buffer/IBuffer.cpp:2033-2058`; `[runner] DirectX11/Graphics_FunctionsM.cpp:375-431` (flush `:378`, upload `:418`) | ~0.5-1.5 ms/frame plus PCIe traffic at 1080p (assumption); CPU→GPU copy is a hard sync point. |
| P-04 | Performance/seek & drop policy | High | Frames are converted to RGBA before the presentation policy runs. Late frames are dropped only in `promoteFrameLocked`; frames between seek keyframe and target are fully converted, queued, then discarded. Queue capacity is only 3 converted frames. | `src/native/IVideo_ffmpeg_decoder.cpp:127-182`; `src/native/IVideo_native.cpp:28`, `:254-275`, `:410-415`; `src/native/IVideo_ffmpeg_decoder.cpp:329-347` | a 2 s/30 fps GOP seek can convert/drop ~60 frames ≈120-240 ms of worker CPU and ~500 MB of allocations (assumptions); late frames cost 2-4 ms each. |
| P-05 | Performance/call overhead | Medium | `update()` performs 14 scalar extension calls plus 2 extension calls inside the copy wrapper (16 native calls per player per new frame), plus ~14-16 GML builtin queries. Most scalars are immutable or generation-guarded. Every native getter takes the global registry lock and copies a `shared_ptr`. | `project/scripts/IVideoPlayer/IVideoPlayer.gml:133-148`, `:171-172`, `:212-226`; `src/native/IVideo_native.cpp:482-487`, `:625-695`; `project/scripts/IVideo_Wrappers/IVideo_Wrappers.gml:124-136` | ~960 extension calls/s per 60 fps player; unnecessary lock/refcount churn and GML interpreter overhead. Absolute CPU is small but it blocks API redesign. |
| P-06 | Performance/lock hold | Medium | `copyFrame` holds `mutex_` for the full-frame `memcpy`; the decoder worker and all other player APIs are blocked for that duration. | `src/native/IVideo_native.cpp:200-209` | ~0.4-0.8 ms of global-player lock hold at 1080p (10-20 GB/s assumption). |
| P-07 | Performance/memory | Medium | Frame lifetime churns: up to 3 queued + 1 presented + 1 converting frame, each with a heap vector; frees happen on the GML thread when `presentedFrame_` is replaced. | `src/native/IVideo_native.cpp:28`, `:438-439`, `:254-275`; `src/native/IVideo_ffmpeg_decoder.cpp:141-142` | 33.2 MB/player at 1080p, 132.7 MB/player at 4K (decimal), plus allocator/free jitter on the main thread. |
| P-08 | Performance/decoder setup | Medium | `avcodec_open2` is called with `nullptr` options and no `thread_count`/`thread_type`/low-delay settings; no hwaccel; `avformat_find_stream_info` uses defaults. FFmpeg may auto-enable frame threading (so “no threading” is not strictly true), but latency is unconfigured and untested. | `src/native/IVideo_ffmpeg_decoder.cpp:216-220`, `:230-246`; no `thread_count`/`hwaccel`/`LOW_DELAY` hits in `src/` | frame-thread buffering can add latency and memory; startup probe time and seek latency are not tuned. |
| P-09 | Performance/synchronization | Low | `condition_.notify_all()` is issued on every clock update, frame promotion, and frame push; the same mutex protects all scalar state. | `src/native/IVideo_native.cpp:148-149`, `:251`, `:273`, `:424` | one or more unnecessary futex wakeups per frame. |
| P-10 | Performance/GML polling | Low | Width/height/bytes/source dimensions and duration are fetched every frame; format generation is fetched twice; surface/buffer existence and dimensions are re-queried every frame. | `project/scripts/IVideoPlayer/IVideoPlayer.gml:144-148`, `:160-172`, `:212-226` | ~9 avoidable queries/frame; small but pure overhead. |
| P-11 | Performance/fallback scaling | Medium | A second scaling implementation exists in GML. If native and GML dimensions diverge at all, every frame switches render target and performs an extra stretch blit. | `project/scripts/IVideoPlayer/IVideoPlayer.gml:178-222`; native formula `src/native/IVideo_ffmpeg_decoder.cpp:77-85` | normally inactive, but when active it adds a full-surface draw and render-target switch per frame; duplicate logic can itself cause the mismatch. |
| A-01 | Architecture | High | Presentation policy is split across threads: the worker only converts/pushes; promotion, dropping, and clock interpretation happen opportunistically inside GML-driven getters/copy. The worker cannot drop late frames before conversion. | `src/native/IVideo_native.cpp:184-209`, `:254-275`, `:410-424`; `project/scripts/IVideoPlayer/IVideoPlayer.gml:212-225` | blocks P-04 and makes frame identity (C-06), pacing, and seeking hard to reason about/test. |
| A-02 | Architecture/API | High | The hot API is scalar-per-property, keyed through a global `unordered_map<int32, shared_ptr<Player>>` on every call. There is no “one snapshot per frame” call and no way to return serial+timestamp+dimensions atomically. | `src/native/IVideo_native.cpp:469-487`, `:625-695`; `api.gmidl:68-99` | forces per-frame call storms, inconsistency windows, and lock/refcount overhead; constrains refactors. |
| A-03 | Architecture/generated ABI | High | The generated ABI wraps the only buffer call in a global `std::queue<GMBuffer>` plus an args buffer, instead of passing pointer/length directly. The wire codec itself is trivial here; the queueing, extra extension call, and unchecked state are the cost/risk. | `code_gen/native/IVideoInternal_native.cpp:9-18`, `:152-165`; `project/scripts/GMExtCore/GMExtCore.gml:189-196`; `project/scripts/IVideo_Wrappers/IVideo_Wrappers.gml:124-136` | couples hot-path design to a generated artifact; prevents a clean native-frame-handoff API. |
| A-04 | Architecture/duplication | Medium | Native and GML independently implement contain/cover scaling and dimension rounding; GML also keeps a fallback path for a disagreement. | `src/native/IVideo_ffmpeg_decoder.cpp:77-85`; `project/scripts/IVideoPlayer/IVideoPlayer.gml:178-209` | two sources of truth; a rounding change silently activates the expensive fallback. |
| A-05 | Architecture/testing | Medium | `Player` owns the thread, FFmpeg decoder, clock, queue, registry policy, and error state in one 430-line anonymous-namespace class with no interface seam. | `src/native/IVideo_native.cpp:31-467` | no unit-testable clock/queue/decoder boundary; race/seek tests must go through the DLL. |
| A-06 | Architecture/features | Medium | There is no audio path, no A/V sync, and no native GPU contract. GML owns surfaces and uploads, so a GPU path requires new API surface/display bridge (device pointer, native texture registration, shader) not present today. `texture_set_stage` resolves GM texture ids/TPEs, not arbitrary D3D11 textures. | `README.md:46`; `api.gmidl:32-102`; `project/scripts/IVideoPlayer/IVideoPlayer.gml:214`; `[runner] Shader/Shader_Main.cpp:1087-1119` | video-only product scope; CPU pipeline is structural, not a local optimization. |
| B-01 | Build/packaging | High | FFmpeg version/ABI is not enforced end-to-end. Build scripts default to `n8.0.3`; `third_party` hard-codes FFmpeg 8 Windows DLL names; the observed local extension directory still contains FFmpeg 6.1 DLLs (`avcodec-60`, `avformat-60`, `avutil-58`, `swscale-7`, `swresample-4`) next to `IVideo.dll`, and the stale `out/build/base` cache points at those 6.1 paths. The script cleans only the 8.x names, so the “only IVideo.dll” assertion then fails. | `tools/build_windows_single_dll.ps1:2`, `:143-158`; `third_party/CMakeLists.txt:123-127`; observed `project/extensions/IVideo/` and `out/build/base/CMakeCache.txt` | fresh builds/upgrades fail or ship mismatched FFmpeg runtimes; dynamic/static modes are easy to confuse. |
| B-02 | Build/reproducibility | High | Generated native bindings, GML wrappers, and `GMExtCore.gml` are git-ignored; the GM project references them. The build regenerates only with an opt-in switch. A fresh clone cannot build the project or load the GM project until `extgen` is run. | `.gitignore:4-8`; `README.md:87`; `tools/build_windows_single_dll.ps1:90-100`; `project/IVideo.yyp:32-33`; `config.json:9-25` | non-reproducible CI/developer setup; risk of running stale generated ABI against a newer DLL. |
| B-03 | Build/CI | Medium | There is no CI workflow (only issue/PR templates). The Windows pipeline requires VS “18 2026”/v145, `vswhere`, MSYS2/Git Bash, `dumpbin`, and optionally `ffmpeg`/`gm-cli`; paths are workstation-specific. | `tools/build_windows_single_dll.ps1:8-9`, `:49-88`, `:117-206`; `.github/` contents | builds are not exercised on every change; console/Apple/Android regressions go unnoticed. |
| B-04 | Build/docs | Medium | Presets are stale: C++17 in presets vs C++20 in CMake/README; VS2022/v143 in presets vs VS2026/v145 in the script; README references `win-vs18-x64-release`, which is not present in `CMakePresets.json` (the user-preset template only adds PS4/PS5/Switch). | `CMakePresets.json:16`, `:24`, `:32`, `:36`; `CMakeLists.txt:44`; `README.md:53`, `:64-68`; `templates/CMakeUserPresets.json.template:9-122` | instructions cannot be followed verbatim; toolchain drift. |
| B-05 | Build/platforms | Medium | CMake references `cmake/switch`, `cmake/ps4`, `cmake/ps5`, `cmake/xbox_one`, `cmake/xbox_scarlett`; none exist. Options/presets for those platforms remain enabled. | `CMakeLists.txt:20-34`, `:150-172`, `:244-263`; `cmake/` directory list | enabling any advertised console option fails at configure time. |
| B-06 | Build/Apple | Medium | `src/CMakeLists.txt` force-overwrites `EXT_GM_XCODEPROJ_OVERRIDE` with `/ABS/PATH/TO/GAME.xcodeproj` and clears the app-target override on every configure. | `src/CMakeLists.txt:6-7` | user-supplied Apple integration paths are ignored; iOS/tvOS Xcode integration is broken. |
| B-07 | Build/Apple | Medium | `config.json` generates only Windows and Android targets. iOS/tvOS hooks expect `src/ios`, `src/tvos`, `code_gen/ios`, `code_gen/tvos`, and public headers under those dirs; none exist (the iOS “standard” flavour also excludes `SRC_NATIVE`). macOS uses `code_gen/native`, but there is still no macOS target in config. README describes Apple integration as ready. | `config.json:30-39`; `src/CMakeLists.txt:14-20`; `cmake/ios/extgen_post_project.cmake:13-18`, `:36-44`; `cmake/macos/extgen_post_project.cmake:11-16`; `README.md:12-13` | Apple targets cannot produce a working extension from this tree; claims are unvalidated. |
| B-08 | Licensing/packaging | Medium | Static FFmpeg is linked into a single DLL; the notices correctly mention LGPL relinking obligations, but no relinkable objects/source offer or release automation exists. Android uses `c++_static` too. | `third_party/CMakeLists.txt:80-121`; `THIRD_PARTY_NOTICES.md:7-11`; `README.md:79-85` | distribution compliance risk for the recommended binary. |
| B-09 | Testing | Medium | Only a Windows native smoke test and one GM runner scenario exist. `smoke.ps1` defaults to `tests/smoke.mp4`, not the shipped `project/datafiles/smoke.mp4`, and generates it with an external `ffmpeg` if absent. No error-path, internal-clock, race, leak, format-change, Android, or Apple test. | `tests/smoke.ps1:2-20`; `project/IVideo.yyp:17-20`; `project/objects/obj_ivideo_test/Step_0.gml:16-114` | regressions in exactly the risky areas (seek/error/concurrency) are invisible. |
| B-10 | Docs | Low | Version/instruction drift: CMake minimum 3.18 vs README 3.25 vs presets 3.21; `config.json` docs output folder `./docs` while `api.md` is at repo root; generated docs contain only `@function_partial` stubs. | `CMakeLists.txt:1`; `CMakePresets.json:5-7`; `README.md:53`; `config.json:41-47`; `api.md:1-205` | onboarding/documentation quality; no behavioral impact. |
| B-11 | Baseline hygiene | Low | Working tree is dirty: substantive uncommitted change replaces `AV_TIME_BASE_Q` with `av_make_q(1, AV_TIME_BASE)` in the decoder; 18 other paths show line-ending-only modifications. Line numbers here are for the working tree. | `git status`; `git diff -- src/native/IVideo_ffmpeg_decoder.cpp` | audit baseline is not reproducible from HEAD alone. |

---

## 1. Baseline, Method, and Estimation Assumptions

### 1.1 Repository state

- HEAD: `e208d54a0b43e9e738478861fd62280f4cd38af4`.
- `git status --porcelain` reports 21 modified paths. `git diff --stat` shows only three substantive files: `api.md` (100 lines), `cmake/apple_mobile/extgen_xcode_integrate.cmake` (+51), and `src/native/IVideo_ffmpeg_decoder.cpp` (4 lines). The rest are line-ending-only changes.
- The substantive decoder diff replaces `AV_TIME_BASE_Q` with `av_make_q(1, AV_TIME_BASE)` in `startTimestamp`/`seek` (`src/native/IVideo_ffmpeg_decoder.cpp:255-262`, `:329-339`). Line references in this report are to the working tree.
- The local build artifact directory is stale/inconsistent: `project/extensions/IVideo/` contains `IVideo.dll` (57,856 bytes) plus FFmpeg 6.1 runtime DLLs, while `third_party/CMakeLists.txt:123-127` expects FFmpeg 8 names. `out/build/base/CMakeCache.txt` points at `D:/Users/User/Documents/ffmpeg` with `avcodec-60`/`avformat-60`/`avutil-58`/`swscale-7`/`swresample-4`.

### 1.2 Files read for this audit

Native: `src/native/IVideo_native.cpp/.h`, `IVideo_ffmpeg_decoder.cpp/.h`, `IVideo_core.cpp/.h`; generated ABI: `code_gen/native/IVideoInternal_native.cpp/.h`, `IVideoInternal_exports.h`; wire/runtime: `code_gen/core/GMExtWire.h/.cpp`, `GMExtCore.gml`, `IVideo_Wrappers.gml`.  
GML: `IVideoPlayer.gml`, all four `obj_ivideo_test` event files, `IVideo.yyp`.  
Build/docs/tests: `api.gmidl`, `config.json`, `CMakeLists.txt`, `CMakePresets.json`, `src/CMakeLists.txt`, `third_party/CMakeLists.txt`, Windows/Android platform hooks, `tests/smoke.ps1`, `tools/build_windows_single_dll.ps1`, `tools/build_android_single_so.ps1`, `README.md`, `THIRD_PARTY_NOTICES.md`, `.gitignore`.  
Runner context: buffer/surface upload, D3D11 device creation, `os_get_info`, `surface_get_texture`, `texture_set_stage` (absolute paths in §Appendix B).

### 1.3 Estimation assumptions

All performance figures are **engineering estimates**, not measurements:

- Windows x64, DDR4-class memory, 10-20 GB/s effective for `memcpy`/zero-fill/upload reads.
- 1080p RGBA frame = 1920·1080·4 = **8,294,400 B (8.29 MB / 7.91 MiB)**; 4K = 3840·2160·4 = **33,177,600 B (33.18 MB / 31.64 MiB)**.
- `sws_scale` YUV420p→RGBA 1080p at 1:1, `SWS_BILINEAR`, single-threaded: **2-4 ms/frame** on a typical desktop core. Actual cost varies with CPU, source format, and whether scaling is active.
- D3D11 `UpdateSubresource` from a default texture plus `Graphics::Flush()`: **0.5-1.5 ms/frame** for 8.29 MB; driver/GPU dependent.
- Heap allocation plus zero-initialization of 8.29 MB: **0.3-0.6 ms/frame**; full-frame `memcpy`: **0.4-0.8 ms/frame**.
- Seek GOP assumption "2 s at 30 fps" = up to ~60 frames converted before the target frame.

Where a number depends on a different assumption, it is stated inline.

---

## 2. Current Data Flow and Per-Frame Budget

### 2.1 Flow

```text
GML IVideoPlayer.update(clock, paused)                    project/scripts/IVideoPlayer/IVideoPlayer.gml:126
  -> 14 scalar extension calls + 1 wrapper call           :133-148, :171-172, :212-224, :226
  -> ivideo_set_external_clock(handle, clock, paused)     src/native/IVideo_native.cpp:609-613 -> setExternalClock :126
  -> ivideo_get_frame_serial() -> promoteFrameLocked()    :184-189, :254-275
  -> ivideo_copy_frame(handle, gm_buffer)                 :685-689 -> copyFrame :200-209
       generated wrapper queues buffer, calls native       code_gen/native/IVideoInternal_native.cpp:152-165
       native memcpy 8.29 MB under mutex_                  src/native/IVideo_native.cpp:207
  -> buffer_set_surface(buffer, frame_surface, 0)         project/scripts/IVideoPlayer/IVideoPlayer.gml:214
       [runner] Graphics::Flush + UpdateSubresource        [runner] DirectX11/Graphics_FunctionsM.cpp:378, :418
  -> ivideo_get_frame_timestamp()                         project/scripts/IVideoPlayer/IVideoPlayer.gml:224
  -> __syncState() (state + duration)                     :27-32, :226

Worker thread (Player::workerMain)                        src/native/IVideo_native.cpp:297-431
  FFmpegDecoder::readFrame -> avcodec_receive_frame       src/native/IVideo_ffmpeg_decoder.cpp:350-397
  convertFrame: make_shared<Frame> + rgba.resize()        :141-142
                av_image_fill_arrays + sws_scale          :144-167
  push_back into deque (capacity 3)                       src/native/IVideo_native.cpp:28, :410-423
```

### 2.2 Native extension call count per `update()`

Exact count for one player when a new frame is copied (line numbers in `IVideoPlayer.gml`):

| # | Call | Line |
|---|---|---|
| 1-2 | `ivideo_get_state`, `ivideo_get_duration` (first `__syncState`) | 133 → 28-29 |
| 3 | `ivideo_set_external_clock` | 143 |
| 4 | `ivideo_get_format_generation` | 144 |
| 5-7 | `ivideo_get_width`, `ivideo_get_height`, `ivideo_get_frame_bytes` | 145-147 |
| 8 | `ivideo_get_format_generation` (second check) | 148 |
| 9-10 | `ivideo_get_source_width`, `ivideo_get_source_height` | 171-172 |
| 11 | `ivideo_get_frame_serial` | 212 |
| 12 | `__IVideo_queue_buffer` (inside copy wrapper) | `IVideo_Wrappers.gml:132` |
| 13 | `__ivideo_copy_frame` (inside copy wrapper) | `IVideo_Wrappers.gml:134` |
| 14 | `ivideo_get_frame_timestamp` | 224 |
| 15-16 | `ivideo_get_state`, `ivideo_get_duration` (final `__syncState`) | 226 → 28-29 |

Plus `extension_exists("IVideo")` once per copy wrapper call (`IVideo_Wrappers.gml:121, 149-152`), and ~14-16 GML builtin queries (`buffer_exists`, `buffer_get_size`, `surface_exists`, `surface_get_width/height`, `buffer_get_address`, `buffer_tell`, `buffer_write`) at `IVideoPlayer.gml:160-169`, `:195-210`, `IVideo_Wrappers.gml:124-136`.

**Consequence:** at 60 fps this is ~960 native extension invocations/s per player just for metadata/copy, and two players in the test project double it. Every native getter performs `findPlayer()` → `registryMutex` lock, `unordered_map` lookup, `shared_ptr` copy/x2 atomic refcount (`src/native/IVideo_native.cpp:482-487`, `:625-695`). The absolute CPU may be sub-millisecond per frame, but it is pure avoidable overhead and a direct blocker to a “one native call per frame” design.

### 2.3 Frame data movement and memory

Per displayed 1080p frame, the current pipeline touches the frame data at least four times:

1. `converted->rgba.resize(8.29 MB)` — zero-initialize.
2. `sws_scale` writes 8.29 MB RGBA.
3. `memcpy` native → GameMaker buffer under lock — 8.29 MB read + write.
4. `UpdateSubresource` reads the GM buffer — 8.29 MB CPU→GPU transfer (plus driver staging).

That is ~33 MB of frame traffic per frame, ~2.0 GB/s at 60 fps from these passes alone, before decoder output reads. At 4K it is ~132 MB/frame and ~8 GB/s at 60 fps.

Frame residency (`src/native/IVideo_native.cpp:28`, `:438-439`): 3 queued + 1 presented (+ transient converting) = up to 5 allocations, but steady-state queue+presented is 4 → **33.2 MB/player at 1080p, 132.7 MB/player at 4K**. Each replacement frees the previous 8.29 MB on the thread performing `promoteFrameLocked` (normally GML).

### 2.4 Seek budget

`FFmpegDecoder::seek()` uses `av_seek_frame(..., AVSEEK_FLAG_BACKWARD)` (`src/native/IVideo_ffmpeg_decoder.cpp:329-348`), which lands on the preceding keyframe. Playback then decodes every frame to the target, and `convertFrame` converts each one to RGBA before `promoteFrameLocked` discards those with PTS ≤ clock. With a 2 s/30 fps GOP, that is up to 60 × (2-4 ms) ≈ **120-240 ms of worker CPU per seek**, plus ~500 MB of allocate/free/convert work — all for at most one visible frame. This is the single largest avoidable cost around seeking/looping.

---

## 3. Correctness, Lifetime, and Concurrency

**Concurrency summary:** the core mutex discipline is mostly sound. `stop_`, `paused_`, the clock fields, queue, and `presentedFrame_` are all accessed under `Player::mutex_`; `stopRequested_` is atomic and is the FFmpeg interrupt source; the worker never calls GML/graphics APIs; handles are monotonic and never reused, so stale-handle calls cannot alias a newly opened player. I found no normal-path deadlock or use-after-free of `Player`/`Frame`. The defects below are error-path leaks, clock/frame-identity races, one latent generated-ABI UB, and a few FFmpeg API-handling issues.

### C-01 — High — Failed asynchronous opens retain resources

`FFmpegDecoder::open()` begins at `src/native/IVideo_ffmpeg_decoder.cpp:198` and has failure returns at `:210-214`, `:216-220`, `:222-226`, `:230-234`, `:236-240`, `:242-246`, `:248-253`, and `:264-271`. Only the constructor/destructor and a subsequent `open()` call invoke `close()` (`:285-317`); a failed `open()` does not. `Player::workerMain` converts that failure into `setError()` and returns (`src/native/IVideo_native.cpp:305-311`). The `Player` remains in `players` until `ivideo_close()` (`:575-589`) or `ivideo_shutdown()` (`:529-549`). So an unreadable/unsupported file leaves the file handle, `AVFormatContext`, partially created codec context, and packet/frame allocations alive.

GML makes this easy to hit because `IVideoPlayer.open()` returns `true` whenever a handle is produced (`project/scripts/IVideoPlayer/IVideoPlayer.gml:81-90`), while the failure appears only later in `update()` (`:134-140`). A retry loop that calls `open()` on a new path does close the previous player (line 72 calls `close()` first) when using the wrapper, but native users and error-handling paths that abandon the handle leak until shutdown.

### C-02 — High — “Open” is not an open; the error text is lost

`ivideo_open_ex` returns a handle before `decoder_.open()` has even run (`src/native/IVideo_native.cpp:489-516`, `:566-573`). `IVideoPlayer.open()` interprets `handle > 0` as success (`project/scripts/IVideoPlayer/IVideoPlayer.gml:81-90`). If the decoder fails, state becomes `Error` asynchronously and only `update()` notices.

Worse, the synchronous failure path calls `ivideo_get_error(handle)` with `handle` = 0 (`IVideoPlayer.gml:82-84`), and `ivideo_get_error(0)` returns `"Invalid video handle"` because `findPlayer(0)` fails (`src/native/IVideo_native.cpp:691-695`). Any real message stored in `last_error` is then erased by the next `__syncState()` whenever state is not `Error` (`IVideoPlayer.gml:27-32`, `:127-133`). Result: a synchronously rejected open reports a generic message that the next update wipes, while a corrupt file that fails asynchronously appears to open successfully until `update()` notices the Error state.

### C-03 — Critical (latent) — Unchecked global buffer queue in generated ABI

`code_gen/native/IVideoInternal_native.cpp:9-18` defines a process-global `std::queue<gm::wire::GMBuffer>`. `__EXT_NATIVE__ivideo_copy_frame` reads the handle from the args buffer and then unconditionally executes:

```cpp
gm::wire::GMBuffer destination = __buffer_queue.front();
__buffer_queue.pop();
```

at `:160-161`, with no size check. `__IVideo_queue_buffer` and `__ivideo_copy_frame` are hidden but exposed extension functions (`project/extensions/IVideo/IVideo.yy:404-455`), and the generated wrapper (`project/scripts/IVideo_Wrappers/IVideo_Wrappers.gml:124-134`) is the only thing pairing them. Any of the following yields undefined behavior:

- calling `__ivideo_copy_frame` directly without a preceding queue (stale wrapper/DLL mismatch, scripted call);
- an exception in `readValue` before the pop (queue keeps a stale entry);
- a queue/pop pairing bug in future generated code;
- queued entries surviving `ivideo_shutdown` into a later game session, pointing at freed GM buffers.

The wire codec itself is not the problem: this call reads a single raw `int32` (`:157`), so codec overhead is trivial. The unchecked global queue is the hazard and an architectural block to a zero-copy API.

### C-04 — High — Clock runs during seek; first external update always seeks

`seek()` sets the clock epoch at request time:

- internal mode: `internalClockSeconds_ = seconds; clockEpochSeconds_ = seconds; clockEpoch_ = now;` (`src/native/IVideo_native.cpp:115-121`)
- request: `requestSeekLocked(seconds)` sets `Seeking`, clears frames/presented, increments generation (`:241-252`)

Then `setExternalClock()` runs every GML update (`IVideoPlayer.gml:143`) and does not rebase the seek target. If the seek takes 100-300 ms, the clock is already 100-300 ms past the target when the first frame arrives; `promoteFrameLocked` drops everything ≤ that later clock (`src/native/IVideo_native.cpp:261-265`). The visible result is a seek that lands late, and extra decode/convert work to catch up. This is especially relevant to the “rhythm game” use case stated in `README.md:40` and `:127`.

Separately, the first external-clock call always calls `requestSeekLocked(seconds)` because `!externalClock_` is true (`src/native/IVideo_native.cpp:137-140`). Starting a video at clock 0 therefore discards any frames the worker already decoded and performs an unnecessary keyframe seek. `Step_0.gml:27-28` drives exactly this pattern; the smoke test masks the cost because its clock is paused/anchored (`tests/smoke.ps1:100-105`).

### C-05 — Medium — Small backward clock jumps freeze the picture

If the external clock moves backward by ≤0.5 s, `setExternalClock` does not request a seek (`src/native/IVideo_native.cpp:137-140`). `promoteFrameLocked` only moves forward through `frames_`; it never rewinds `presentedFrame_` (`:254-275`). The already-presented future frame remains on screen until the clock catches up. For rhythm games with audio/clock correction, this is a visible stall. The 0.5 s constant (`:29`) is also the only hysteresis; a hitch just above 0.5 s causes a full re-seek, so frame-time cost is non-monotonic around the threshold.

### C-06 — Medium — Serial, pixels, and timestamp can describe different frames

`frameSerial()` calls `promoteFrameLocked(currentClockSecondsLocked())` (`:184-189`); `copyFrame()` calls it again (`:200-203`); `frameTimestamp()` calls it again (`:191-195`). With the internal clock, `currentClockSecondsLocked()` advances with `steady_clock` between these calls (`:229-239`). If a frame becomes due between the serial query and the copy, the copy writes a newer frame while GML records the old serial (`IVideoPlayer.gml:212-224`). The next update sees the serial changed again and re-copies the same pixels. The timestamp is queried after the copy and can promote yet another frame, so it may not match the bytes either. External-clock mode freezes the clock between calls and is not affected, but the play/pause API exposes the race.

### C-07 — Medium — Full-frame copy under the player mutex; stale copy after close

`copyFrame` holds `mutex_` for `promoteFrameLocked`, size check, and the 8.29 MB `memcpy` (`src/native/IVideo_native.cpp:200-208`). All other player operations (play/pause/seek/setExternalClock/error/close’s stop flag) contend on that mutex. It also does not call `isUsableLocked()`, so a caller that already has a handle/`shared_ptr` can copy after close or Error; `close()` only sets `stop_` and joins (`:50-65`). This is not a data race (all access is under the mutex), but it is a semantics and latency defect.

### C-08 — Medium — Rotation/SAR ignored

Dimensions are taken from the codec context (`src/native/IVideo_ffmpeg_decoder.cpp:264-271`) and per-frame width/height (`:127-139`); there is no `av_display_rotation_get`/display-matrix or sample-aspect-ratio handling in `src/` (grep for `rotate|rotation|display_matrix|sample_aspect|SAR` returns no matches). Phone-recorded MP4s with a 90°/180° display matrix will render sideways/upside-down, and anamorphic content will be distorted. FFmpeg does not auto-rotate decoded frames without a filter, so this is a real playback gap.

### C-09 — Medium — `EAGAIN` from `avcodec_send_packet` is fatal

`src/native/IVideo_ffmpeg_decoder.cpp:386-392` treats any negative return from `avcodec_send_packet` as fatal. FFmpeg legally returns `AVERROR(EAGAIN)` when the decoder has not drained all output; the correct response is to receive frames and retry the send. The loop receives at the top, so this is rare, but it can terminate valid playback. `AVERROR_EOF` from `send_packet` (after flush) is likewise not handled explicitly.

### C-10 — Low — Handle exhaustion makes all future opens fail

`openPlayer` does `nextHandle.fetch_add(1)` and rejects `handle <= 0` (`src/native/IVideo_native.cpp:496-503`). On signed overflow the counter continues into negatives forever, so every future open returns 0. If the counter instead wraps back to an existing handle, `players.emplace` failure is ignored and the new `Player` is not the one returned by the handle. No generation tag is attached to handles, despite `README.md:23` describing a “generation-checked player registry” (the generation checks in code are for format, not handles). A positive consequence of never reusing handles is that a stale handle cannot silently address a different player; it simply returns 0/false.

### C-11 — Low — Missing direct `<cmath>` include for `std::abs(double)`

`src/native/IVideo_native.cpp` includes `<algorithm>`, `<atomic>`, `<chrono>`, etc. (lines 6-21) but not `<cmath>`, and uses `std::abs(seconds - externalClockSeconds_)` at line 137. On toolchains where only the `<cstdlib>` integer overload is visible, the difference would be converted to `int` before comparison, breaking the 0.5 s threshold. It compiles on the current MSVC setup via transitive includes; fix the include rather than relying on that.

### C-12 — Medium — Constructor silently refuses to open on invalid limit

The constructor’s final line is:

```gml
if (setOutputLimit(_limit_mode, _limit_width, _limit_height) && (_path != "")) open(_path);
```

`project/scripts/IVideoPlayer/IVideoPlayer.gml:268`. If `setOutputLimit` rejects (mode/size validation, `:51-57`), it returns `false`, short-circuits the `&&`, and `open()` is never called. No `last_error` is set. A caller passing a limit of 0/0 or an invalid enum gets a handle of -1 and no explanation. This is a straightforward logic bug.

---

## 4. Performance Findings

### P-01 — High — Per-frame allocation + zero-fill + conversion + memcpy

`convertFrame` does:

```cpp
auto converted = std::make_shared<Frame>();
converted->rgba.resize(static_cast<std::size_t>(decodedFrameBytes));
```

at `src/native/IVideo_ffmpeg_decoder.cpp:141-142`. `std::vector::resize` value-initializes new bytes, so this zero-fills the entire RGBA buffer before `sws_scale` overwrites it (`:160-167`). The frame then waits in the queue, is copied into the GM buffer by `copyFrame` (`src/native/IVideo_native.cpp:200-208`), and is uploaded. At 1080p that is 8.29 MB of allocation + zero-fill per frame plus 8.29 MB memcpy. The allocation/free also causes page-fault/allocator jitter; the free happens on the GML thread when `presentedFrame_` is replaced (`:254-275`).

**Estimated avoidable cost:** 0.7-1.4 ms/frame at 1080p (zero-fill 0.3-0.6 + memcpy 0.4-0.8, assumptions in §1.3), before accounting for allocator jitter. At 4K, ~4× that.

### P-02 — High — CPU `sws_scale`, no hardware or GPU conversion

`configureScaling` creates `sws_getContext(..., AV_PIX_FMT_RGBA, SWS_BILINEAR, ...)` (`src/native/IVideo_ffmpeg_decoder.cpp:93-105`) and `convertFrame` calls `sws_scale` (`:160-167`). There is no `hwaccel`, `AV_PIX_FMT_D3D11`, video processor, or GPU shader path anywhere in `src/` (grep). Even at 1:1 size, this is a full-frame YUV→RGBA color conversion on the worker thread. At 1080p, roughly 2-4 ms/frame single-threaded (assumption); at 4K, roughly 8-16 ms and likely below 60 fps on many CPUs.

**Opportunity:** hardware decode (D3D11VA/Media Foundation/VideoToolbox/MediaCodec) plus GPU YUV→RGB sampling would eliminate both CPU decode and `sws`, and removes the RGBA write/upload entirely. See §7 and Appendix B.

### P-03 — High — Full-surface synchronous upload every new frame

GML calls `buffer_set_surface(buffer, frame_surface, 0)` (`project/scripts/IVideoPlayer/IVideoPlayer.gml:214`). `[runner] IBuffer.cpp:2033-2058` resolves the surface texture and calls `Graphics::Surface_SetRect`; `[runner] DirectX11/Graphics_FunctionsM.cpp:375-431` does `Graphics::Flush()` (`:378`) and a full-texture `UpdateSubresource` (`:414-418`). The runner’s D3D11 device is created with `D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT` (`[runner] DirectX11/Graphics_DisplayM.cpp:231`), and `os_get_info()` exposes `video_d3d11_device/context/swapchain` (`[runner] Function/Win32/YoYo_FunctionsM.cpp:519-538`), so a GPU-resident path is technically possible, but the current extension API never uses it.

**Estimated cost:** 0.5-1.5 ms/frame at 1080p for the upload + flush (assumption); ~497 MB/s of PCIe traffic at 60 fps, plus a pipeline sync point. The `Graphics::Flush()` can also break batching if `update()` is called mid-draw.

### P-04 — High — Convert-then-drop policy; seek re-converts every frame

The worker always converts a decoded frame before it can be presented. It pushes up to 3 converted frames (`src/native/IVideo_native.cpp:28`, `:410-423`); only later, when GML calls a getter/copy, does `promoteFrameLocked` discard all but the last due frame (`:254-275`). Therefore:

- every late frame that will be dropped has already paid `sws_scale` + 8.29 MB allocation/zero-fill;
- every seek converts all frames from the keyframe to the target before dropping them (`src/native/IVideo_ffmpeg_decoder.cpp:329-348`);
- a loop implemented by wrapping the external clock back to 0 re-seeks and re-converts the first GOP each time.

**Estimated impact:** each dropped late frame wastes 2-4 ms of worker CPU; a 2 s GOP seek wastes 120-240 ms (assumptions). Checking the frame PTS against a clock snapshot **before** `convertFrame` (or keeping compressed frames until due) would remove most of this. It also reduces queue memory, since only due/next frames need RGBA.

### P-05 — Medium — Per-frame scalar call storm and registry indirection

The exact 16-call budget is in §2.2. `findPlayer` does a global mutex + map lookup + `shared_ptr` copy on every call (`src/native/IVideo_native.cpp:482-487`), and each getter repeats it (`:625-695`). `ivideo_get_state`/`duration` are called twice per update via `__syncState` (`IVideoPlayer.gml:27-32`, `:133`, `:226`). Width/height/bytes/source dimensions/duration are immutable between format generations but are fetched unconditionally; the generation is queried twice (`:144`, `:148`). The GML layer additionally calls ~14-16 builtins.

**Impact:** exact CPU cost is small (order 0.01-0.1 ms/frame), but this is the API shape that prevents a native `update(clock, paused) -> frame snapshot` and keeps the GML thread doing bookkeeping every frame. It is the highest-ROI *structural* cleanup after the pixel path.

### P-06 — Medium — Copy under lock blocks worker and main thread

Measured from code: `copyFrame` holds `mutex_` for `memcpy` of 8.29 MB (`src/native/IVideo_native.cpp:207`). At 10-20 GB/s that is 0.4-0.8 ms. During that window the worker cannot push, seek, or reconfigure, and any other thread calling a player API blocks. The copy is on the main thread, so it directly consumes frame budget. A double-buffered `presentedFrame_` snapshot (copy the `shared_ptr`, unlock, then memcpy) would remove the lock hold while keeping lifetime safety.

### P-07 — Medium — Queue memory and allocator churn

`kFrameQueueCapacity = 3` (`src/native/IVideo_native.cpp:28`) plus `presentedFrame_` (`:439`) means 4 live RGBA frames per player in steady state. Each is a separate heap vector (`src/native/IVideo_core.h:10-15`; allocation at `IVideo_ffmpeg_decoder.cpp:141-142`). At 1080p: 33.2 MB/player; at 4K: 132.7 MB/player. A pool/ring with 3-4 preallocated buffers at the negotiated size removes per-frame allocation/free and bounds memory. Exposing queue capacity (or at least an option) matters for 4K/multi-player titles.

### P-08 — Medium — Decoder threading/hardware settings are unconfigured

`avformat_find_stream_info` is called with defaults (`src/native/IVideo_ffmpeg_decoder.cpp:216-220`), and `avcodec_open2` is called with `nullptr` options (`:242`). There is no assignment of `codecContext->thread_count`, `thread_type`, `flags2`, `AV_CODEC_FLAG_LOW_DELAY`, or `skip_loop_filter` anywhere in `src/` (grep). This does **not** mean FFmpeg is single-threaded: for many decoders, default `thread_count=0` auto-enables frame threading. The actionable issues are:

- frame threading buffers multiple frames, which adds latency and memory and interacts badly with a 3-frame RGBA queue and seeks;
- for low-latency video, `FF_THREAD_SLICE` (or an explicit small thread count) is often preferable;
- `avformat_find_stream_info` defaults can spend significant time/memory probing before the first frame;
- no hardware decode means all decode work is CPU.

**Estimated impact:** seek/start latency reduction and CPU/power reduction; exact values require measurement.

### P-09 — Low — `notify_all` and mutex churn per frame

`condition_.notify_all()` is called in `setExternalClock` (`:148-149`), `requestSeekLocked` (`:251`), `promoteFrameLocked` (`:273`), and after every push (`:424`). Each frame therefore issues at least one condition notification; when the worker is waiting this is a futex wake, and `setExternalClock` + `get_frame_serial` + `copyFrame` + `get_frame_timestamp` each take the same mutex. A clock atomic + `wait_until` (or a single native update call) would reduce wakeups. Low absolute cost, but it is avoidable.

### P-10 — Low — Redundant GML metadata queries

`IVideoPlayer.update` queries format generation twice, then width/height/bytes, then source width/height, then serial/timestamp/state/duration, every frame (`project/scripts/IVideoPlayer/IVideoPlayer.gml:133-148`, `:171-172`, `:212-226`). Most of these only change when `format_generation` changes; the second generation read (`:148`) exists only to detect a race. The checks at `:160-169` (`buffer_exists`, `buffer_get_size`, `surface_exists`, `surface_get_width/height`) and `:197-210` also run every frame. Reordering to “generation changed? then query metadata” would remove ~9 calls/frame. This is small compared with the pixel path but free to fix.

### P-11 — Medium — Permanent GML fallback scaling path

GML recomputes contain/cover scaling and output dimensions (`project/scripts/IVideoPlayer/IVideoPlayer.gml:178-193`) using a separate formula from native (`src/native/IVideo_ffmpeg_decoder.cpp:77-85`). If `_fallback` is true even once, it allocates a second surface and every frame does:

```gml
surface_set_target(output_surface);
draw_clear_alpha(c_black, 0);
draw_surface_stretched(frame_surface, 0, 0, width, height);
```

(`:215-222`). That is a render-target switch, clear, and full-surface blit per frame, on top of the native conversion and upload. Normally the formulas agree, so the path is inactive; but divergence (rounding mode, float precision, a native rejection) silently activates it and adds a full-screen pass. It also duplicates the source of truth for output dimensions. Prefer a single native-reported output size and remove the fallback, or at least cache/verify once and surface an error instead of silently scaling every frame.

---

## 5. Architecture / Design Smells Blocking Performance Work

### A-01 — Presentation policy is split between worker and GML polling

The worker’s only policy is “queue if generation unchanged” (`src/native/IVideo_native.cpp:410-423`). Dropping, clock comparison, and frame selection happen in `promoteFrameLocked`, which is called only from GML-facing getters (`:184-209`). The decoder therefore cannot know that a frame is late before it spends CPU converting it, and the GML layer cannot request a frame atomically (serial + copy + timestamp are three calls). This is the root cause of P-04 and C-06 and makes the system hard to test deterministically.

### A-02 — Scalar-per-property API with global registry lookup

`api.gmidl:68-99` defines one function per field. Every call goes through `findPlayer(handle)` → `registryMutex` + `unordered_map` + `shared_ptr` (`src/native/IVideo_native.cpp:482-487`, `:625-695`). There is no struct return, no per-frame snapshot, and no way to batch metadata with the copy. A refactor should introduce a single `ivideo_update(handle, clock, paused, out_snapshot)` (or a frame-info struct) that returns state/dims/bytes/serial/timestamp and performs the copy with one lock acquisition. That enables dropping the 14-call sequence and the 14 registry lookups, and it makes frame identity atomic.

### A-03 — Generated buffer-queue ABI on the hottest path

The only non-trivial generated wrapper is for the buffer parameter (`project/scripts/IVideo_Wrappers/IVideo_Wrappers.gml:119-137`). It writes a 4-byte args buffer, queues the destination pointer, and calls two native functions. The wire decode is one `int32` (`code_gen/native/IVideoInternal_native.cpp:157`), so the wire codec is **not** the cost; the queue, the extra extension call, and the unchecked global state are. A direct `ivideo_copy_frame(handle, ptr, size)` generated binding (or better, a native frame handle) would remove the queue and the hidden-function hazard (C-03) entirely.

### A-04 — Duplicated scaling/dimension logic

`src/native/IVideo_ffmpeg_decoder.cpp:77-85` and `project/scripts/IVideoPlayer/IVideoPlayer.gml:178-193` implement the same contain/cover math in C++ and GML, then GML adds a fallback for disagreement (`:193-209`). Two implementations must be kept bit-identical in rounding; any divergence triggers a permanent extra render pass. The native layer should be the sole owner of output dimensions; GML should consume the reported size (and report a hard error if it cannot).

### A-05 — One monolithic `Player` with no seams

`Player` (`src/native/IVideo_native.cpp:31-467`) owns the thread, `FFmpegDecoder`, clock, queue, registry-facing state, and error handling, in an anonymous namespace. There is no injectable clock, frame queue, or decoder interface, so race/seek/drop behavior can only be tested through the DLL/GML. This is why the existing tests exercise only a happy path (see §8). Splitting `FrameQueue` (presentation policy), `MediaClock`, and `Decoder` behind small interfaces is a prerequisite for reliable performance regression tests.

### A-06 — No audio, no GPU contract, GML owns surfaces

`README.md:46` explicitly defers audio and native GPU presentation. The current design makes GML the owner of the surface and upload path (`IVideoPlayer.gml:214`), so the native library cannot present directly. The runner exposes the D3D11 device/context/swapchain (`[runner] YoYo_FunctionsM.cpp:519-538`), creates the device with `VIDEO_SUPPORT` (`[runner] Graphics_DisplayM.cpp:231`), and `surface_get_texture()` returns a GM texture id (`[runner] Function_Graphics.cpp:5267-5270`). However, `texture_set_stage` only resolves GM texture ids or TPEs to a GM texture (`[runner] Shader/Shader_Main.cpp:1087-1119`); it does not accept an arbitrary `ID3D11Texture2D` pointer. A GPU path is feasible, but it requires a new API/display contract (pass device/context or register a native texture with the runner, return a bindable GM texture, plus shader/color-space handling). That contract does not exist today.

---

## 6. Build, Packaging, and Project Issues

### B-01 — High — FFmpeg version/soname mismatch and stale runtime cleanup

The Windows script defaults to `n8.0.3` (`tools/build_windows_single_dll.ps1:2`), while `third_party/CMakeLists.txt:123-127` hard-codes `avutil-60`, `avcodec-62`, `avformat-62`, `swscale-9`, `swresample-6` (FFmpeg 8 sonames). The observed local `project/extensions/IVideo/` contains FFmpeg 6.1 sonames (`avcodec-60`, `avformat-60`, `avutil-58`, `swscale-7`, `swresample-4`) plus a 57 KB `IVideo.dll`; `out/build/base/CMakeCache.txt` points at `D:/Users/User/Documents/ffmpeg` with those 6.1 paths. The cleanup loop at `tools/build_windows_single_dll.ps1:143-153` removes only the hard-coded 8.x names, then asserts that `IVideo.dll` is the **only** DLL (`:155-158`). Consequences:

- a fresh build against FFmpeg 8 fails the “only DLL” assertion because stale 6.x DLLs remain;
- if the assertion is bypassed, the runner can load the wrong FFmpeg runtime next to the extension;
- the stale CMake cache will keep using 6.1 headers/libs until `--fresh`/`-Clean`, silently building the undocumented FFmpeg 6.1 configuration rather than the documented FFmpeg 8 one.

Fix: glob `av*`/`sw*` DLLs for cleanup with an explicit allowlist, verify `LIBAVCODEC_VERSION_MAJOR` at compile time, and make `FFMPEG_ROOT`/version a single source of truth (CMake cache + script + docs).

### B-02 — High — Generated ABI/wrappers are not reproducible from a clean clone

`.gitignore:4-8` ignores `code_gen/`, `project/scripts/IVideo_Wrappers/IVideo_Wrappers.gml`, `project/scripts/GMExtCore/GMExtCore.gml`, and injectors. The GameMaker project references the wrapper scripts (`project/IVideo.yyp:32-33`) and the native build requires `code_gen/native/IVideoInternal_native.cpp`/headers. The build script regenerates only when `-RegenerateBindings` is passed (`tools/build_windows_single_dll.ps1:90-100`). `README.md:87` tells humans to run `extgen`, but CMake/CI does not enforce it.

Failure modes: a fresh clone’s GM project cannot load its scripts; a stale local `code_gen` can silently pair an old wrapper with a new DLL (exactly the C-03 hazard); generated `IVideo.yy` is tracked in patch mode, so API changes require an explicit regeneration to avoid a half-patched extension.

### B-03 — Medium — No CI, and local scripts are workstation-specific

`.github/` contains only `PULL_REQUEST_TEMPLATE.md` and two issue templates; there are no workflows. The Windows pipeline hard-codes `Visual Studio 18 2026`/`v145` (`tools/build_windows_single_dll.ps1:8-9`), requires `vswhere` and an MSYS2/Git Bash at fixed candidate paths (`:49-88`), uses `dumpbin`, and optionally `ffmpeg`/`gm-cli` (`:160-170`, `:174-206`). Android requires MSYS2, NDK heuristics, Ninja at fixed VS paths (`tools/build_android_single_so.ps1:87-128`). None of this is exercised on a clean machine or per-change.

### B-04 — Medium — Presets/doc drift

`CMakePresets.json` sets C++17 (`:16`, `:32`, `:100`) while `CMakeLists.txt:44` and `README.md:53` require C++20; it uses VS 2022/v143 (`:24`, `:36`) while the build script uses VS 2026/v145 (`tools/build_windows_single_dll.ps1:8-9`). The README’s `win-vs18-x64-release` preset (`README.md:64-68`) is not in `CMakePresets.json`; the user-preset template contains only PS4/PS5/Switch presets (`templates/CMakeUserPresets.json.template:9-122`). The actual build path is therefore the script, not the documented preset.

### B-05 — Medium — Missing console platform hooks

`CMakeLists.txt` includes `cmake/switch/extgen_pre_project.cmake`, `cmake/ps4/...`, `cmake/ps5/...`, `cmake/xbox_one/...`, and `cmake/xbox_scarlett/...` at lines 20-34, 150-172, and 244-263, but only `android`, `apple_mobile`, `ios`, `linux`, `macos`, `tvos`, and `windows` exist under `cmake/`. The corresponding options and presets are present, so enabling any console target fails at configure time.

### B-06 — Medium — Apple path is force-overwritten

`src/CMakeLists.txt:6-7` does:

```cmake
set(EXT_GM_XCODEPROJ_OVERRIDE "/ABS/PATH/TO/GAME.xcodeproj" CACHE STRING "" FORCE)
set(EXT_GM_APP_TARGET_OVERRIDE "" CACHE STRING "" FORCE)
```

This overwrites any user-supplied Xcode project/target on every configure. If the Apple integration uses `EXT_GM_XCODEPROJ_OVERRIDE`, it is broken by construction; the placeholder must be a template default, not a forced cache value.

### B-07 — Medium — Apple codegen/source layout is incomplete

`config.json:30-39` enables only Windows and Android targets. The iOS/tvOS hooks expect `src/ios`, `src/tvos`, `code_gen/ios`, `code_gen/tvos`, and public headers (`src/CMakeLists.txt:14-20`; `cmake/ios/extgen_post_project.cmake:13-18`, `:36-44`), but those directories/files are absent; the iOS “standard” flavour excludes `SRC_NATIVE` (`cmake/ios/extgen_post_project.cmake:36-44`), so it would have no implementation sources. macOS uses `code_gen/native` (`cmake/macos/extgen_post_project.cmake:11-16`), but there is no macOS target in `config.json`. `README.md:12-13` describes macOS/iOS as “build integration ready; requires macOS/Xcode validation”. From this tree, the Apple targets cannot be produced as documented; the README should say “unimplemented/unvalidated” or the missing generated sources/targets must be added.

### B-08 — Medium — Static LGPL compliance is acknowledged but not operationalized

`third_party/CMakeLists.txt:80-121` links static FFmpeg archives into `IVideo.dll` under the recommended Windows path; Android static is the default (`:8-15`, `:170-183`). `THIRD_PARTY_NOTICES.md:7-11` correctly notes the LGPL relinking obligation, but the repo provides no object-file/source offer artifact or release step that satisfies it. This is not a code bug, but it is a shipping risk for the recommended binary and should be a release checklist item.

### B-09 — Medium — Test coverage is a happy path

`tests/smoke.ps1` covers open, three handles, external clocks, one frame copy, seek on a non-zero start, and runtime output reconfiguration (`:80-198`). Its default video is `tests/smoke.mp4` (`:3`), which is git-ignored (`:29-30`), not the shipped `project/datafiles/smoke.mp4` (`project/IVideo.yyp:19`); if absent it shells out to `ffmpeg` (`:14-19`), adding an undeclared tool dependency. It never tests:

- internal `play()`/`pause()` clock;
- invalid handles, missing/corrupt files, decoder errors;
- seek while the clock keeps running, loop points, or end-of-stream restart;
- resolution/pixel-format change mid-stream;
- multi-threaded API use or close-while-copying;
- memory/fd leaks (no ASAN/TSAN/leak checks);
- Android runtime or Apple at all.

The GM runner test (`project/objects/obj_ivideo_test/Step_0.gml:16-114`) is also single-shot: it waits for `ready()`, checks metadata and one frame’s four color samples, verifies a serial is stable across two immediate calls (`:97-100`), then passes. It never verifies serial advancement over time, pause, the second player’s pixels, or error recovery. `layout_checked` is set but never read (`:6`, `:110`). Error messages use `test_first.handle` even when the second player failed (`:3`, `:19`).

### B-10 — Low — Docs/version/generation drift

`CMakeLists.txt:1` requires CMake 3.18, `CMakePresets.json:5-7` requires 3.21, and `README.md:53` says 3.25. `config.json:41-47` says docs go to `./docs`, but `api.md` sits at the repo root; it is generated as 24 empty `@function_partial` stubs (`api.md:1-205`) with no descriptions. None of this affects runtime, but it makes the baseline harder to consume and maintain.

### B-11 — Low — Dirty baseline and line-ending noise

`git status` reports 21 modified paths; `git diff` shows substantive changes only in `api.md`, `cmake/apple_mobile/extgen_xcode_integrate.cmake`, and `src/native/IVideo_ffmpeg_decoder.cpp`. The decoder diff (`AV_TIME_BASE_Q` → `av_make_q(1, AV_TIME_BASE)`) is an uncommitted portability/build fix. The other paths differ only by CRLF normalization, making `git status` noisy and obscuring what actually changed. All line numbers in this report are for the current working tree.

---

## 7. Top 10 Highest-ROI Performance Opportunities

Ranked by expected CPU/GPU savings and effort. Estimates use the assumptions in §1.3.

| Rank | Opportunity | Expected impact | Effort/risk | Evidence |
|---|---|---|---|---|
| 1 | **GPU-native presentation / conversion.** Decode with D3D11VA (or upload NV12/I420) and sample/convert on the GPU; present through a GM-texture bridge or a new runner display interface, bypassing RGBA CPU conversion and the GM surface upload. Long-term: zero-copy D3D11 texture from FFmpeg. | Eliminate ~2-4 ms `sws` + ~0.5-1.5 ms upload + ~0.4-0.8 ms memcpy per 1080p frame: **~3-6 ms/frame** CPU and most PCIe traffic; also removes the full-frame RGBA buffer. Windows-first; Android needs an equivalent (MediaCodec/EGL). | High effort, new API/runner contract + shader/color-space handling; largest payoff. | `src/native/IVideo_ffmpeg_decoder.cpp:93-105`, `:160-167`; `project/scripts/IVideoPlayer/IVideoPlayer.gml:214`; `[runner] Graphics_DisplayM.cpp:231`, `YoYo_FunctionsM.cpp:519-538`, `Function_Graphics.cpp:5267-5270`, `Shader_Main.cpp:1087-1119` |
| 2 | **Reusable frame pool + convert directly into a persistent GM/upload buffer.** Preallocate 3-4 buffers at negotiated size; `sws_scale` into the destination, or into a pooled buffer then copy once; never `resize()` a fresh vector per frame. | Remove per-frame allocation/zero-fill and one full-frame copy: **~1-1.5 ms/frame at 1080p**; removes allocator/free jitter (P-01/P-07). Cross-platform, low API impact. | Medium; requires lifetime/pool ownership and thread-safe buffer handoff. | `src/native/IVideo_ffmpeg_decoder.cpp:141-142`, `:146-172`; `src/native/IVideo_native.cpp:200-208` |
| 3 | **Drop before convert.** Compare frame PTS against an atomic clock snapshot in the worker; skip `sws_scale`/allocation for frames that will be late (especially all frames before a seek target). | Seek CPU drops from ~120-240 ms to roughly target-frame cost (2 s GOP assumption); each late frame saves 2-4 ms and 8.3 MB of churn. Directly improves seek/loop responsiveness. | Medium; needs native clock state in the worker and careful seek/format-change ordering. | `src/native/IVideo_native.cpp:254-275`, `:410-423`; `src/native/IVideo_ffmpeg_decoder.cpp:329-348` |
| 4 | **One native per-frame call returning a snapshot.** Replace 14 scalar getters + separate serial/copy/timestamp with `ivideo_update(handle, clock, paused)` returning state, dimensions, bytes, serial, timestamp, and copying the frame in one lock scope. | 16 native calls → 1-2; removes 14 registry locks/map lookups/shared_ptr ops and ~9 GML metadata queries per frame; makes serial/pixels atomic. Expected **0.02-0.1 ms/frame** plus lower contention; biggest architectural unblock. | Medium; generated ABI change, GML wrapper rewrite. | `project/scripts/IVideoPlayer/IVideoPlayer.gml:133-148`, `:212-226`; `src/native/IVideo_native.cpp:482-487`, `:625-695` |
| 5 | **Remove the synchronous full-surface upload.** At minimum use a dynamic/staging texture with `Map`/`DISCARD` or a persistent texture updated in the draw phase; ideally fold into #1. | **0.5-1.5 ms/frame** at 1080p plus removal of `Graphics::Flush` batching disruption; reduces PCIe traffic. | Medium; runner-facing graphics work; GPU path high. | `project/scripts/IVideoPlayer/IVideoPlayer.gml:214`; `[runner] Graphics_FunctionsM.cpp:378`, `:414-418` |
| 6 | **Pool/queue budget and frame lifetime.** Preallocate the queue ring, avoid freeing on GML thread, expose capacity/time budget; keep memory bounded for 4K. | Removes **0.3-0.8 ms/frame** allocator/free overhead; caps 33 MB/player (1080p) or 133 MB/player (4K); reduces hitches. | Low-medium; mostly internal. | `src/native/IVideo_native.cpp:28`, `:254-275`, `:438-439`; `src/native/IVideo_ffmpeg_decoder.cpp:141-142` |
| 7 | **Decoder tuning.** Explicit `thread_type`/`thread_count`, low-delay/skip-loop flags, bounded `probesize`/`analyzeduration`; avoid the redundant initial seek; consider hardware decode. | Lower start/seek latency and memory; avoids frame-thread buffering surprises. CPU effect codec-dependent (potentially large with hwaccel). | Low-medium; benchmark-driven matrix. | `src/native/IVideo_ffmpeg_decoder.cpp:216-220`, `:242`; `src/native/IVideo_native.cpp:137-140` |
| 8 | **Copy outside the player mutex.** Swap the `presentedFrame_` `shared_ptr` under the lock, release, then `memcpy`; double-buffer the presented frame so a concurrent promotion cannot clobber the source. | Removes **0.4-0.8 ms** of player-wide lock hold at 1080p and unblocks the decoder worker during copy (P-06). | Low; careful lifetime/double-buffer design. | `src/native/IVideo_native.cpp:200-209` |
| 9 | **Delete the GML fallback scaling path / single-source dimensions.** Native reports output dimensions; GML draws the native surface directly; if dimensions disagree, error rather than allocate a second surface and blit every frame. | Eliminates an extra render-target switch + full-surface stretch when active; removes duplicated formula and a class of silent perf regressions. | Low-medium; behavior change for edge cases. | `project/scripts/IVideoPlayer/IVideoPlayer.gml:178-222`; `src/native/IVideo_ffmpeg_decoder.cpp:77-85` |
| 10 | **Cache GML metadata and reduce polls.** Query dimensions/bytes/source/duration only when `format_generation` changes; fetch state once per update; remove the duplicate generation check. | ~7-9 fewer builtins/extension calls per frame; small CPU but simplifies the hot loop and prepares #4. | Low; pure GML change. | `project/scripts/IVideoPlayer/IVideoPlayer.gml:133-148`, `:160-172`, `:226` |

**Not in the top 10 but worth doing:** `SWS_FAST_BILINEAR`/point when output == source size (10-20% of `sws` at best; quality tradeoff); `condition_.notify_all` reduction (`:148`, `:273`, `:424`); generated-wrapper removal of `extension_exists()` and args buffer (`IVideo_Wrappers.gml:121-136`); a native “frame ready” event instead of polling.

---

## 8. Test Coverage Matrix

| Capability / risk | Native smoke (`tests/smoke.ps1`) | GM runner test (`obj_ivideo_test`) | Notes |
|---|---|---|---|
| Open / valid file | Yes (`:80-83`) | Yes (`Create_0.gml:34-35`) | Both happy path only. |
| Async open failure / corrupt file | No | No | C-01/C-02 untested. |
| Invalid handle / close twice | No | No | `ivideo_get_*` invalid paths untested. |
| External clock update | Yes (`:100-105`) | Yes (`Step_0.gml:24-28`) | Paused-clock seek only in smoke (`:157-181`); no continuously advancing clock. |
| Internal play/pause clock | No | No | `play()`/`pause()` are exposed but never exercised. |
| Seek accuracy / seek storm | Partial, paused clock (`:157-181`) | No (keyboard only) | No loop-point or advancing-clock seek test. |
| Runtime output limit | Yes (`:183-196`) | No | Mid-stream reconfiguration; GML fallback untested. Source resolution/pixel-format change untested. |
| Frame identity (serial/timestamp/pixels) | Partial: first 4096 bytes + alpha (`:135-155`) | Four color samples, one frame (`Step_0.gml:51-109`) | No multi-frame progression or timestamp/pixel cross-check over time. |
| Two/three simultaneous players | Yes | Yes | Call count doubles but no concurrent-thread access. |
| Pause / end-of-stream / restart | No | No | `Ended`/`atEnd_` paths untested. |
| Error recovery | No | No | No retry/close behavior. |
| Memory/fd leak | No | No | No ASAN/TSAN/leak run. |
| Android runtime | No | No | Build only, per README. |
| macOS/iOS | No | No | Build integration claimed but unvalidated/absent. |
| GML wrapper / hidden ABI | No | Partial (`ivideo_copy_frame` via wrapper) | C-03 hidden queue path untested. |

---

## 9. Recommended Refactor Order (Dependency-Aware)

1. **Stabilize the baseline (B-01, B-02, B-11):** pin one FFmpeg version and verify `LIBAV*_VERSION_MAJOR`; clean runtime DLLs by glob; regenerate bindings in the build (not opt-in); commit or vendor a known generated state for CI; remove line-ending noise.
2. **Make the hot path safe and single-call (C-03, A-02, A-03, P-05):** replace the generated buffer-queue copy with a validated `ivideo_frame_update()` API; return a snapshot; delete hidden queue functions or guard them. This is the enabler for everything below.
3. **Introduce a reusable frame pool and convert-before-drop (P-01, P-04, P-07, A-01):** move presentation policy (clock + drop) into the native worker or a small, testable `FrameQueue`; pass a clock snapshot atomically; preallocate 3-4 buffers.
4. **Fix clock/seek semantics (C-04, C-05, C-06):** pause/rebased clock during seek, explicit discontinuity policy, atomic serial+timestamp+copy.
5. **Remove the GML fallback and cache metadata (P-11, P-10, A-04).**
6. **Optimize upload (P-03, P-06):** copy outside the lock first; then staging/dynamic texture; then the GPU-native path (P-02, #1 opportunity).
7. **Tune decoder/FFmpeg and add benchmarks (P-08, B-09):** explicit thread/low-delay settings; measure open/seek/frame latency and CPU; add ASAN/TSAN and error-path tests before touching the concurrency-heavy code.

---

## Appendix A — Evidence Index

**Native/lifecycle**
- `src/native/IVideo_native.cpp:28` queue capacity; `:31-467` Player; `:50-65` close; `:104-124` seek; `:126-151` external clock; `:153-174` output limit; `:184-209` serial/timestamp/copy; `:218-239` clock; `:241-275` seek/promote; `:297-431` worker; `:433-467` fields; `:469-516` registry/open; `:520-549` init/shutdown; `:575-589` close; `:625-695` getters.
- `src/native/IVideo_ffmpeg_decoder.cpp:60-125` scaling; `:127-182` convert; `:198-283` open; `:285-317` close; `:319-327` reconfigure; `:329-348` seek; `:350-397` read.
- `src/native/IVideo_core.h:10-15` Frame; `src/native/IVideo_core.cpp:26-47` dimension/time validation.

**GML/ABI**
- `project/scripts/IVideoPlayer/IVideoPlayer.gml:27-32` state sync; `:51-69` limit; `:71-91` open; `:126-228` update; `:268` constructor.
- `project/scripts/IVideo_Wrappers/IVideo_Wrappers.gml:119-137` copy wrapper; `:143-153` availability.
- `project/scripts/GMExtCore/GMExtCore.gml:189-196` args buffer.
- `code_gen/native/IVideoInternal_native.cpp:9-18` queue; `:152-165` copy.
- `code_gen/core/GMExtWire.h:940-1038` tagged value decode; `:1040-1058` scalar read (copy path is scalar-only).
- `api.gmidl:32-102` API; `project/extensions/IVideo/IVideo.yy:404-455` hidden functions.

**Build/tests/docs**
- `tools/build_windows_single_dll.ps1:2`, `:8-9`, `:49-100`, `:117-171`, `:174-206`.
- `tools/build_android_single_so.ps1:1-38`, `:142-170`, `:221-262`.
- `third_party/CMakeLists.txt:8-15`, `:17-22`, `:41-49`, `:70-127`, `:152-160`, `:162-242`.
- `CMakeLists.txt:1`, `:20-34`, `:44`, `:144-172`, `:231-264`; `src/CMakeLists.txt:6-7`, `:14-42`.
- `CMakePresets.json:16`, `:24`, `:32`, `:36`, `:53-59`.
- `tests/smoke.ps1:2-20`, `:80-198`; `project/objects/obj_ivideo_test/Step_0.gml:16-114`.
- `README.md:12-13`, `:23`, `:30-32`, `:46`, `:53`, `:64-68`, `:79-87`, `:111-152`; `THIRD_PARTY_NOTICES.md:7-11`.
- `.gitignore:4-8`, `:14`, `:29-30`; `config.json:9-25`, `:30-39`, `:41-47`.

**Runner references (outside repo)**
- `D:\Users\User\Documents\GitHub\OpenGM\runtime\GMS2-Runner-Main\VC_Runner\Files\Buffer\Buffer_Manager.cpp:2243` — `buffer_set_surface` registration.
- `...\Buffer\IBuffer.cpp:2033-2058` — surface lookup + `Surface_SetRect`.
- `...\Graphics_API\DirectX11\Graphics_FunctionsM.cpp:375-431` — `Graphics::Flush` (`:378`) + full `UpdateSubresource` (`:414-418`).
- `...\Graphics_API\DirectX11\Graphics_DisplayM.cpp:231` — device flags `BGRA_SUPPORT|VIDEO_SUPPORT`.
- `...\Function\Win32\YoYo_FunctionsM.cpp:519-538` — `video_d3d11_device/context/swapchain` pointers.
- `...\Function\Function_Graphics.cpp:5267-5270` — `surface_get_texture`.
- `...\Shader\Shader_Main.cpp:1080-1119` — `texture_set_stage` accepts texture pointer.

## Appendix B — GPU Path Feasibility (Current Code Context)

The current pipeline is CPU-bound by construction:

1. FFmpeg decodes to a software `AVFrame` (`src/native/IVideo_ffmpeg_decoder.cpp:361-363`).
2. `sws_scale` produces RGBA in a new heap vector (`:141-167`).
3. native `memcpy` into a GM buffer (`src/native/IVideo_native.cpp:207`).
4. GML `buffer_set_surface` triggers `Graphics::Flush` + full `UpdateSubresource` (`project/scripts/IVideoPlayer/IVideoPlayer.gml:214`; `[runner] Graphics_FunctionsM.cpp:378`, `:418`).

A GPU path could take one of three levels:

- **Upload YUV, shader-convert:** keep software decode, upload I420/NV12 (3.1 MB at 1080p vs 8.29 MB RGBA), convert in a fragment shader sampling three planes. Removes CPU `sws` and reduces upload by ~62%. Requires a shader/quad draw in GML plus a bridge so the YUV texture is available to the GM graphics layer (the current `texture_set_stage` path resolves GM texture ids/TPEs only — `[runner] Shader_Main.cpp:1087-1119`).
- **Hardware decode → GPU texture:** create a D3D11VA decoder using the runner’s `ID3D11Device` (obtainable through `os_get_info().video_d3d11_device`; device has `VIDEO_SUPPORT` per `[runner] Graphics_DisplayM.cpp:231`). FFmpeg `AV_PIX_FMT_D3D11` frames reference `ID3D11Texture2D`; using that texture in a GM draw still requires a runner-level bridge or a copy into a GM texture, because `texture_set_stage` does not accept arbitrary D3D11 texture pointers (`[runner] Shader_Main.cpp:1087-1119`). This is true zero-copy only with such a bridge; otherwise it is a GPU-side copy without CPU conversion.
- **Native video processor:** `ID3D11VideoDevice`/`VideoProcessorBlt` (available because of `VIDEO_SUPPORT`) can convert/deinterlace/scale to a render target; presenting it still needs the GM-texture bridge described above. This is the most Windows-specific option.

All three require bypassing the current GML-owned `surface`/`buffer_set_surface` path; the current API exposes only scalar handles and a GM buffer, so the first refactor step is a new “present frame” contract (see opportunity #4), not a local change inside `convertFrame`.

---

*End of evidence baseline. No existing source file was modified; this file is the only new artifact.*
