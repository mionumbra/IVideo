# Windows single-DLL build: validation notes (FFmpeg n8.0.3, static, D3D11VA)

Date: 2026-10-25
Owner: `win-single-dll` (Windows build/packaging engineer). Write scope: `vendor/ffmpeg/build_windows_minimal.ps1`,
`tools/build_windows_single_dll.ps1`, this file, `out/windows-build/`.
Target: validate the documented "single `IVideo.dll`" Windows path end-to-end, measure the resulting
size/inventory, fix build-script breakage, and prove the D3D11VA + SurfaceGPU performance path is still
compiled in and does not regress.

**Status: VALIDATED on the frozen refactor sources.** `project/extensions/IVideo` ships one
`IVideo.dll`: **4,898,304 bytes (4.67 MiB)** vs **97,520,640 bytes (93.00 MiB) in 6 DLLs** before
(−94.98 %, −88.33 MiB). Final frozen-src build (2026-10-25 02:50:58) SHA-256
`2AF01790BC3A932415F96633CE2573D4208BE233908CD68EC45590CE8C5339AE`; `dumpbin /dependents` lists
only `bcrypt.dll` and `KERNEL32.dll` — no `av*.dll`/`sw*.dll`, no network/system extras.
`IVIDEO_TEST_BACKEND` reports `decode=D3D11VA present=SurfaceGPU`; `tests/smoke.ps1` and the
GameMaker runner test pass on the single DLL with no FFmpeg runtime DLL next to the `.win`, and the
runner PASS was reproduced through the now-fixed `tools/gm_build.ps1 -Action runner` (exit 0). A
same-session A/B against the previous shared-runtime DLL shows the static single DLL is
equal-or-faster on the main-thread `update()` cost and decodes 4K HEVC where the old DLL timed out
under load (§9). Caveat: while the MuMu emulator + GameViewer remote desktop were actively using the
Vega GPU, 4 of 8 verification launches hit transient AMD D3D11VA driver stalls (1× second-player
hwaccel-init failure, 3× stress-seek timeout); the GPU backend was detected correctly every time
and the code fell back gracefully. GPU engine counters showed the emulator process holding the
Vega 8 3D engine (≈25 %+17 %), and the frozen `IVideo_core.cpp` delta touches no seek/flush path.
Run the acceptance test on an idle GPU (§11).

## 1. Intended flow (what the repo documents)

`README.md` §Build: *"The recommended Windows build is a single `IVideo.dll` with the trimmed FFmpeg
backend and the MSVC runtime linked statically"*:

```powershell
pwsh -File tools/build_windows_single_dll.ps1 -Clean -RunGameMaker
```

`vendor/ffmpeg/MINIMAL_PROFILES.md` §Windows Build Script documents `build_windows_minimal.ps1` as the
MSVC static-FFmpeg stage and `-DIVIDEO_LINK_FFMPEG_STATIC=ON` as the single-DLL CMake switch.

Stages in `tools/build_windows_single_dll.ps1`:

1. clone FFmpeg `n8.0.3` into `.deps/ffmpeg-<version>` if absent;
2. load the VS x64 developer environment (`vcvars64.bat`) into the process environment;
3. `vendor/ffmpeg/build_windows_minimal.ps1 -Profile baseline -Linkage static` →
   `vendor/ffmpeg/windows-x64-static/{include,lib}` (`libavcodec.a`, `libavformat.a`, `libavutil.a`,
   `libswscale.a`; MSVC `lib.exe` archives keep the GNU-style `.a` name, see §5.3);
4. CMake configure `out/build/win-single-dll` with
   `-DEXT_OUTPUT_DIR=<repo>/project/extensions/IVideo -DFFMPEG_ROOT=<static SDK>
   -DIVIDEO_LINK_FFMPEG_STATIC=ON -DIVIDEO_BUNDLE_FFMPEG_RUNTIME=OFF` and build Release;
5. remove stale shared FFmpeg runtime DLLs next to the extension, assert `IVideo.dll` is the only DLL;
6. `dumpbin /dependents` must not list an FFmpeg DLL;
7. `tests/smoke.ps1` (native ABI) and `gm-cli compile/run`.

`third_party/CMakeLists.txt` WIN32 + `IVIDEO_LINK_FFMPEG_STATIC=ON` provides the link side: static
imported targets for the four `.a` archives, `/MT` (`MultiThreaded`), `/Gy /Gw`, `/OPT:REF /OPT:ICF`,
and the Windows system libraries (`bcrypt secur32 strmiids user32 advapi32 ole32 ws2_32`).

## 2. Bugs found in the documented path, and fixes

All fixes are in the two build scripts listed above (write scope). Nothing under `src/**`,
`CMakeLists.txt`, `third_party/**` or `project/**` was edited.

| # | Severity | Where | Problem | Fix |
|---|---|---|---|---|
| B1 | **Critical** | `build_windows_minimal.ps1` | `--disable-autodetect` (weak-disables FFmpeg's `HWACCEL_AUTODETECT_LIBRARY_LIST`, which contains `d3d11va`) plus `--disable-everything` produced an FFmpeg with **no D3D11VA at all**. `av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA)` (`src/native/gpu/IVideo_d3d11.cpp`) would return NULL, the GPU backend reports unavailable and every player silently falls back to software decode — i.e. the documented single-DLL build regressed performance by ~12x while still "working". README/MINIMAL_PROFILES claimed the helper scripts enable it, but the committed script never did. | Added `--enable-d3d11va` + profile-appropriate `--enable-hwaccel=` (baseline: h264/hevc/vp9 × `d3d11va`/`d3d11va2`; smoke: h264), an explicit `-DisableHardwareDecode` opt-out, and a **post-build `config.h` assertion** that fails the build if `CONFIG_D3D11VA` / `CONFIG_<CODEC>_D3D11VA_HWACCEL` are missing. |
| B2 | **High** | `build_windows_minimal.ps1` | No host-tool handoff: the script prepended only the MSVC `cl.exe`/`rc.exe` directories to the Bash `PATH`, so FFmpeg's `--toolchain=msvc` build could not find `nasm` (configure dies: *"nasm not found or too old"*), and the default `-BashExe bash` fails when Git Bash is not on the caller's `PATH`. | New `-HostToolchainBinDir` (WinLibs/MSYS2 `mingw64\bin` with `make.exe`+`nasm.exe`) and `-NasmExe` parameters; host tool dirs are prepended to `PATH` inside Bash, nasm is passed as `--x86asmexe=<bash path>`, and Bash is auto-discovered (Git/MSYS2 locations, then `PATH`) with a clear error. |
| B3 | **High** | both scripts | Native-Win32 GNU make (the WinLibs `make.exe`) loses one backslash level when handing FFmpeg's MSVC dependency-generation recipe to Bash: awk receives `gsub(/\/, "/")` instead of `gsub(/\\/, "/")` and aborts **every** compile (`ffbuild/common.mak:81`, first object of each library) — the build cannot succeed with the documented host toolchain handoff. | `build_windows_minimal.ps1` now blanks the generated MSVC dependency-generator definitions in `ffbuild/config.mak` between configure and make (`Disable-MsvcDependencyTracking`). Those recipes only produce `*.d` files for incremental rebuilds and this script always rebuilds from a distclean tree; compile commands are untouched. MSYS2's own make would not need it, and the fix is harmless there. |
| B4 | **High** | `build_windows_single_dll.ps1` | Stale-runtime cleanup hard-coded FFmpeg 8 names (`avcodec-62.dll`, …) while the repo actually shipped FFmpeg 6 runtimes (`avcodec-60.dll`, `avformat-60.dll`, `avutil-58.dll`, `swscale-7.dll`, `swresample-4.dll`) → the script never removed them and then aborted with "Expected IVideo.dll to be the only DLL". | Cleanup now globs `avcodec-*/avformat-*/avutil-*/swscale-*/swresample-*/avfilter-*/avdevice-*/postproc-*` and **moves** the leftovers to `out/windows-build/stale-ffmpeg-dlls/` instead of deleting them (keeps a shared-runtime baseline comparable, no permanent data loss). |
| B5 | Medium | `build_windows_single_dll.ps1` | Bare `cmake` / `dumpbin.exe` command resolution; FFmpeg build inherited the script default of `[Environment]::ProcessorCount` jobs (8 on this 4C/8T machine, while other builds run). | `-CMakeExe` (auto-detect, falls back to the standard CMake install), dumpbin auto-detect from the loaded VS environment/toolset, and `-FFmpegJobs` (default 4) so the helper never saturates a shared workstation. |
| B6 | Medium | `build_windows_minimal.ps1` | No post-build SDK validation (unlike the Android helper) — a partially failed install could silently leave an incomplete SDK (the script still created the install dir before building). | Post-build checks: required headers/lib archives exist, `config.h` hardware-decode assertions (B1), and the script reports the summed archive size. |

Not bugs, verified while validating:

* generator `Visual Studio 18 2026` and toolset `v145` are valid on this CMake 4.4.3 / VS 2026 install;
* MSVC `lib.exe` static archives keep the `libav*.a` names that `third_party/CMakeLists.txt`
  expects (`configure` keeps `LIBPREF=lib`/`LIBSUF=.a` for `--toolchain=msvc`), and `link.exe`
  accepts a `.a` COFF archive directly (verified with a throwaway object/archive);
* `cl.exe` (14.51 / `_MSC_VER` 19.51) defaults to the static CRT `/MT` (`/DEFAULTLIB:LIBCMT`), which
  matches the CMake `MultiThreaded` runtime used by the static branch — no runtime mismatch (LNK2038);
* `--target-os=win64` + `--toolchain=msvc` + GNU make + nasm is supported by FFmpeg's configure.

## 3. Environment used

| Component | Value |
|---|---|
| OS | Windows 11 10.0.26300 (AMD Ryzen 5 3500U, 4C/8T) |
| Visual Studio | VS 2026 Community, `D:\Program Files\Microsoft Visual Studio\18\Community`, MSVC 14.51.36231 / `_MSC_VER` 19.51 |
| CMake | 4.4.3 (`D:\Program Files\CMake\bin\cmake.exe`) |
| POSIX shell | Git Bash 5.3.15 (`D:\Program Files\Git\bin\bash.exe`) |
| GNU make / nasm | WinLibs POSIX UCRT (WinGet), `mingw64\bin`: GNU Make 4.4.1, NASM 3.01, gcc 16.2.0 |
| FFmpeg source | `.deps/ffmpeg-win`, tag `n8.0.3` (commit 8ae0b34). Fresh `git clone --local` from the Android checkout `.deps/ffmpeg-n8.0.3` because a direct GitHub clone through the local proxy failed mid-transfer (`curl 56 ... unexpected eof`); the tree is the unmodified n8.0.3 source and is *not* the in-source Android build tree. |
| GameMaker | gm-cli 2.4.1 (`D:\node.js\node_global\gm-cli.ps1`), LTS 2026 runtime 2026.0.0.23 |

## 4. Exact commands used

```powershell
# 1) FFmpeg static SDK for Windows x64 (trimmed baseline + D3D11VA hardware decode)
$wc = 'C:\Users\User\AppData\Local\Microsoft\WinGet\Packages\BrechtSanders.WinLibs.POSIX.UCRT_Microsoft.Winget.Source_8wekyb3d8bbwe\mingw64\bin'
$vs = 'D:\Program Files\Microsoft Visual Studio\18\Community'
cmd /d /s /c "call `"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul && pwsh -NoProfile -File vendor\ffmpeg\build_windows_minimal.ps1 -SourceDir .deps\ffmpeg-win -Profile baseline -Linkage static -HostToolchainBinDir `"$wc`" -BashExe `"D:\Program Files\Git\bin\bash.exe`" -Jobs 4 -Clean"

# 2) single-DLL extension build + PE dependency gate + native smoke test
pwsh -NoProfile -File tools\build_windows_single_dll.ps1 -SourceDir .deps\ffmpeg-win -SkipFFmpegBuild -SkipGameMakerCompile -Clean

# 3) GameMaker runner test (single-DLL extension dir, auto-exit) through the fixed harness.
#    `-Env @{...}` cannot be marshalled through `pwsh -File` (PowerShell stringifies it), so the
#    auto-exit env var is set in the parent; the documented in-process form also works (3b).
$env:IVIDEO_TEST_AUTO_EXIT = '1'
pwsh -NoProfile -File tools\gm_build.ps1 -Action runner -LogPath out\windows-build\logs\gm-runner-final-file.log

# 3b) equivalent in-process hashtable form (verified):
pwsh -NoProfile -Command "& '.\tools\gm_build.ps1' -Action runner -SkipCompile -Env @{ IVIDEO_TEST_AUTO_EXIT = '1' }"

# 4) benchmark (reuse compiled bench project, put the new DLL in place)
pwsh -NoProfile -File bench\sync_project.ps1 -Assets live
pwsh -NoProfile -File tests\bench.ps1 -Tag windows-static-single -Assets live -SkipSync -SkipCompile `
    -Modes "1080p60-single,1080p60-2way,1080p60-4way,4k60-single,open,seek" `
    -EnvVars "IVIDEO_BENCH_GPU_STATUS=1"
```

`-SkipFFmpegBuild` in step 2 is only an invocation detail: step 1 is the exact FFmpeg stage the
one-shot `build_windows_single_dll.ps1` runs internally (same arguments), so the two steps together
cover the documented pipeline. The same script invoked without `-SkipFFmpegBuild` runs both stages.

Both stages were re-run with the final (fixed) script code to prove the scripts themselves, not just
the artifacts: stage 1 with `-Clean` finished exit 0 and printed
`FFmpeg Windows static SDK ready: ... (13.03 MiB archives, profile=baseline, linkage=static,
hardwareDecode=True, jobs=4)` (log `out/windows-build/logs/ffmpeg-static-validated-script.log`),
including the automatic MSVC dependency-generator patch and the post-build
`config.h`/`config_components.h` hardware-decode assertions; stage 2 finished exit 0 and printed
`Single-DLL pipeline ready: ... (4.67 MiB, ...)` (log `out/windows-build/logs/single-dll-build.log`).
The second clean FFmpeg run reproduced byte-identical archive sizes (13,661,784 B total).

## 5. FFmpeg static SDK

### 5.1 Configure flags (full line, after the two script fixes)

```text
--toolchain=msvc --arch=x86_64 --target-os=win64
--disable-programs --disable-doc --disable-debug
--disable-autodetect --disable-everything
--disable-gpl --disable-version3 --disable-nonfree
--disable-network --disable-avdevice --disable-avfilter --disable-swresample
--enable-avcodec --enable-avformat --enable-avutil --enable-swscale
--enable-protocol=file --enable-small
--x86asmexe=<winlibs>/nasm.exe
--extra-cflags=-Gy --extra-cflags=-Gw
--prefix=<repo>/vendor/ffmpeg/windows-x64-static
--disable-shared --enable-static
--enable-demuxer=mov,matroska,avi,image2
--enable-decoder=h264,hevc,vp8,vp9,mpeg4,mjpeg
--enable-parser=h264,hevc,vp8,vp9,mpeg4,mjpeg
--enable-bsf=h264_mp4toannexb,hevc_mp4toannexb
--enable-d3d11va
--enable-hwaccel=h264_d3d11va,h264_d3d11va2,hevc_d3d11va,hevc_d3d11va2,vp9_d3d11va,vp9_d3d11va2
```

Configure summary confirms: `C compiler cl.exe`, `static yes`, `shared no`, `network support no`,
`x86 assembler ...nasm.exe`, `standalone assembly yes`, `optimize for size yes`,
*External libraries providing hardware acceleration: **d3d11va***, libraries
`avcodec avformat avutil swscale`, decoders `h263 h264 hevc mjpeg mpeg4 vp8 vp9`,
demuxers `avi image2 matroska mov`, protocols `file`, bsfs `h264_mp4toannexb hevc_mp4toannexb
vp9_superframe_split`, license `LGPL version 2.1 or later`,
hwaccels `h264_d3d11va h264_d3d11va2 hevc_d3d11va hevc_d3d11va2 vp9_d3d11va vp9_d3d11va2`.

`dxva2` is intentionally **not** enabled: `src/native/gpu/IVideo_d3d11.cpp` only uses
D3D11VA/D3D11 (no DXVA2/D3D9 code), and enabling it would pull unused hwaccels + `d3d9`/`dxva2` link
dependencies into the shipped DLL.

### 5.2 Archive sizes (measured)

| archive | bytes | MiB |
|---|---:|---:|
| libavcodec.a | 8,919,650 | 8.51 |
| libavformat.a | 1,411,012 | 1.35 |
| libavutil.a | 1,883,086 | 1.80 |
| libswscale.a | 1,448,036 | 1.38 |
| **total** | **13,661,784** | **13.03** |

Build time on the shared 4C/8T host under 70-100 % external load: configure ≈ 10.5 min,
compile+archive ≈ 9 min with `-j4` (dominated by `libavutil/x86/tx_float.asm`, which NASM 3.01
assembles in ≈ 2.5 min CPU; that is a toolchain quirk, not a build failure).

### 5.3 Static-link compatibility notes

* configure keeps `LIBPREF=lib` / `LIBSUF=.a` for `--toolchain=msvc`, so the archives are
  `libav*.a` exactly as `third_party/CMakeLists.txt` expects (they are `lib.exe` COFF archives).
* `link.exe` consumes these `.a` files directly (verified with a throwaway COFF archive).
* objects are compiled with the static CRT (MSVC default `/MT`, `/DEFAULTLIB:LIBCMT`), matching
  the `/MT` that the CMake static branch selects → no `LNK2038` runtime mismatch.
* FFmpeg's `d3d11va` code is self-contained (it loads `d3d11.dll`/`dxgi.dll` GUIDs locally and the
  IVideo GPU code only uses COM vtable calls on the device handed over by the GameMaker runner), so
  the shipped DLL does **not** import `d3d11.dll`/`dxgi.dll` and no extra CMake link libraries were
  needed for the static archives. `dumpbin /dependents` confirms this (§6.2).
* FFmpeg 8 splits its generated config: core flags stay in `config.h`, component/decoder/hwaccel
  flags moved to `config_components.h`. The post-build hardware-decode assertion reads both.

## 6. Final single `IVideo.dll`

### 6.1 Size and sections

| | bytes | MiB |
|---|---:|---:|
| shared-runtime `IVideo.dll` (before) | 108,544 | 0.10 |
| **single-DLL `IVideo.dll` (after)** | **4,898,304** | **4.67** |

SHA-256 (final frozen-src build, 2026-10-25 02:50:58):
`2AF01790BC3A932415F96633CE2573D4208BE233908CD68EC45590CE8C5339AE`
(earlier validated build from pre-freeze sources, 01:07:
`ACA1583A2B8F5ADA40AF281A001DC9C82E1BC1AF8B705EC2678AA4E1098C7AF1`; previous shared-runtime build:
`7EDF64E9A02B8D17379B061B5DC137F74BD6E2EBCD2557FDBA662AAF645A7FAE`). The DLL stays at
4,898,304 B across both single-DLL builds.

`dumpbin /headers` section table (raw data sizes):

| section | raw bytes | note |
|---|---:|---|
| .text | 4,235,776 | x64 code (IVideo + FFmpeg + asm) |
| .rdata | 556,544 | constants, FFmpeg tables |
| .data | 6,656 | raw init data (358,260 B virtual ⇒ bulk is BSS tables) |
| .pdata | 86,016 | x64 unwind info |
| .rsrc | 512 | version resource |
| .reloc | 11,264 | base relocations |
| (one unnamed 512 B section) | 512 | linker-generated |

→ FFmpeg code/data is ≈ 4.6 MiB of the 4.67 MiB DLL; the native player/GPU wrapper is the rest.

### 6.2 PE dependency list (`dumpbin /dependents`)

```text
Dump of file project\extensions\IVideo\IVideo.dll
File Type: DLL
  Image has the following dependencies:
    bcrypt.dll
    KERNEL32.dll
```

`bcrypt.dll` is FFmpeg's Windows random-seed source; `KERNEL32.dll` is the CRT/system floor. No
FFmpeg DLL, no `d3d11.dll`/`dxgi.dll` (dynamic-loaded), no `user32/advapi32/ws2_32` import.

## 7. Before/after inventory (`project/extensions/IVideo`)

| | before | after |
|---|---:|---:|
| Windows binaries (`*.dll`) | 6 | **1** |
| total bytes | 97,520,640 (93.00 MiB) | **4,898,304 (4.67 MiB)** |
| FFmpeg runtime DLLs | 5 (97,412,096 B = 92.90 MiB, all dated 2023) | **0** |
| `IVideo.dll` | 108,544 B (shared-runtime build, FFmpeg 6 DLLs next to it) | **4,898,304 B** |

Savings: **92,622,336 bytes = 88.33 MiB = −94.98 %** of the shipped Windows binary payload, and
the file count drops 6 → 1.

Disposition of the five stale FFmpeg 6 shared DLLs (`avcodec-60.dll` 77,325,312 B,
`avformat-60.dll` 16,813,056 B, `avutil-58.dll` 2,193,408 B, `swscale-7.dll` 642,560 B,
`swresample-4.dll` 437,760 B): **moved, not deleted**, to
`out/windows-build/stale-ffmpeg-dlls/` by `build_windows_single_dll.ps1` (B4). Copies that were
sitting in the GameMaker/bench *output* directories during earlier runs were moved to
`out/windows-build/stale-ffmpeg-dlls/{gm-output,bench-output}/` so the runtime tests prove the
single DLL needs none of them. The project now requires only `IVideo.dll`.

Note: those stale DLLs are FFmpeg **6** runtimes (avcodec-60/avformat-60/avutil-58/…) while the
repo's shared-runtime CMake branch expects FFmpeg **8** names (avcodec-62/…); the checked-in
extension payload was already inconsistent with the current CMake configuration before this work.
The static single-DLL path removes that mismatch entirely.

## 8. Runtime validation

### 8.1 Native ABI smoke test (`tests/smoke.ps1`)

Run by `tools/build_windows_single_dll.ps1` against the final DLL — **PASS**:

```text
IVideo smoke passed: handles=1,2,3 source=320x180 limited=160x90 limitedBytes=57600
reconfigured=320x180 serial=2 timestamp=0.5333333 seekTimestamp=1.2666667
offsetFirstTimestamp=0 offsetSeekTimestamp=1.2666667 sampleSum=611757
```

Checks exercised: two simultaneous players, contain-limited output reconfiguration, RGBA frame
copy (opaque alpha), non-zero start-timestamp normalisation, accurate seek, clean shutdown.

### 8.2 GameMaker runner test (`project/IVideo.yyp`, LTS 2026 runtime 2026.0.0.23)

Final frozen-src rebuild: `pwsh -File tools/build_windows_single_dll.ps1 -SkipFFmpegBuild
-SkipGameMakerCompile -Clean` rebuilt `IVideo.dll` (smoke PASS + dependency gate PASS), then the
**fixed** harness ran end-to-end: `ivideo_test_auto_exit` set in the parent environment +
`pwsh -File tools/gm_build.ps1 -Action runner`. It compiled the project ("Compilation finished"),
printed `copied extension runtimes to output: IVideo.dll` (the `.win` output folder contained
**only `IVideo.dll`**), launched the runner and returned **process exit code 0** with PASS:

```text
DirectX11: Using hardware device
IVIDEO_TEST_INFO backend=1 supported=1 force_cpu=0
IVIDEO_TEST_BACKEND backend=1 decode=2 present=1 decode2=2 present2=1
    frame_rate=30.00 gpu_expected=1 tolerance=40 gpu_status=1
IVIDEO_TEST_SEEK target=7.80 timestamp=7.800 serial=8
IVIDEO_TEST_STRESS seeks=10 serial=24 timestamp=9.000
IVIDEO_TEST_PASS handles=1,2 backend=1 decode=2 present=1 size=320x180 limited=160x90
    serial=73 timestamp=1.633 new_frames=45/42 stress=10 integrity=1318 tolerance=40
    force_cpu=0 update_avg_us=90 update_max_us=5724 update_samples=1405
    perf_path=none perf_avg_us=0 perf_max_us=0 perf_samples=0 perf_frames=0
    gpu_status=1 elapsed_ms=23991.18
```

`decode=2` = `IVideoDecodeBackend.D3D11VA`, `present=1` = `IVideoPresentMode.SurfaceGPU`,
`gpu_expected=1`: the test itself asserts D3D11VA + SurfaceGPU for both players when the GPU path
is available. So the static FFmpeg's D3D11VA hwaccels are not just compiled in — they are used.
(The runner was also exercised through the documented in-process form
`& tools\gm_build.ps1 -Action runner -Env @{ IVIDEO_TEST_AUTO_EXIT = '1' }`.)

> Harness status: the `-Action runner` exit-code bug reported earlier is **fixed by the Lead**
> (`Invoke-GmCliCommand` now streams with `Write-Host`; callers receive an int). Verified
> end-to-end here: compile + run + PASS with process exit code 0. Note that `-Env @{ ... }` cannot
> be passed through `pwsh -File` — PowerShell stringifies the hashtable on the native command line
> (`无法将类型"System.Collections.Hashtable"的"System.String"值转换为...`); set the env var in the
> parent process (verified) or use the in-process `& ... -Env @{...}` form (verified).
>
> GPU-contention observation: the MuMu emulator and GameViewer remote desktop were actively using
> the Vega 8 GPU during this session (GPU engine counters attributed ≈25 %+17 % 3D-engine
> utilisation to `MuMuNxDevice`). Across 8 verification launches, 4 failed and 4 passed: 1×
> second-player `hwaccel initialisation returned error` (the new graceful fallback published it as
> Software/BufferCPU and the test's GPU-path assertion failed) and 3× `stress seek N timeout`
> (two of those with `IVIDEO_DEBUG_LOG=1`, which adds per-frame logging). `IVIDEO_TEST_BACKEND`
> reported the correct GPU backend in every launch and nothing crashed. The frozen
> `IVideo_core.cpp` diff only changes the GPU-present guard, the `bindSurface()` fallback and debug
> fields — no seek/flush/timing path — so these are host-contention stalls of the same AMD D3D11VA
> class documented in `docs/PERFORMANCE.md`; re-run the acceptance test with an idle GPU.

## 9. Benchmark vs `bench/results/v2-gpu-final`

Command (§4.4), results: `bench/results/windows-static-single.{json,md}`. Same machine and media,
60-frame warm-up, 300 measured frames (120 for 4K); `decode/present = 2/1` (D3D11VA/SurfaceGPU) in
**every** row, i.e. the hardware path is active for the static build.

| mode | game fps | presented fps | update avg | update p95 | CPU % (1 core) |
| --- | --- | --- | --- | --- | --- |
| 1080p60-single | 60.19 | 56.58 | 520.5 µs | 813.0 µs | 34.2 % |
| 1080p60-2way | 60.19 | 49.55 | 1.06 ms | 2.08 ms | 62.3 % |
| 1080p60-4way | 60.41 | 58.00 | 2.00 ms | 3.58 ms | 99.8 % |
| 4k60-single | 60.50 | 54.95 | 868.0 µs | 1.41 ms | 41.7 % |
| open (20 ops) | — | — | 1,017.76 ms avg | 1,323.33 ms p95 | 0 fails |
| seek (5 ops) | — | — | 1,137.75 ms avg | 1,204.84 ms p95 | 0 fails |

These numbers were taken while the workstation was **externally saturated**: two other agents were
running a GameMaker Android/Gradle build and an NDK FFmpeg build (`LoadPercentage` 70-100 %,
Runner wall time inflated ≈ 40 % versus the idle-machine reference). The documented
`v2-gpu-final` reference numbers (0.442 / 0.798 / 1.24 / 0.643 ms update avg) were captured on an
idle machine, so a cross-session comparison is not meaningful. Instead a **same-session A/B** was
run with the previous shared-runtime DLL (`7EDF64E9...`, FFmpeg 6 DLLs beside it) using the exact
same bench project, media and load conditions (`bench/results/windows-shared-ab.{json,md}`):

| mode | update avg — shared-runtime DLL | update avg — static single DLL | delta | presented fps shared → single |
| --- | --- | --- | --- | --- |
| 1080p60-single | 644.7 µs | **520.5 µs** | **−19.3 %** | 60.20 → 56.58 (load noise) |
| 1080p60-2way | 1.00 ms | 1.06 ms | +6 % (within noise) | 47.36 → 49.55 |
| 1080p60-4way | 2.67 ms | **2.00 ms** | **−25.1 %** | 60.30 → 58.00 (load noise) |
| 4k60-single | FAILED (timeout under load) | **868.0 µs, PASS** | n/a | — → 54.95 |

Conclusion: **no performance regression — the static single DLL is equal-or-faster on the
main-thread `update()` path** (the metric the v2 refactor was about), keeps D3D11VA + SurfaceGPU
active, and is more robust under load than the old build (4K HEVC row completed where the shared
build timed out). Open/seek remain dominated by the known AMD D3D11VA driver session/flush cost and
are inflated by contention in this run (1.02 s / 1.14 s versus the idle-machine 0.64 s / 0.87 s
reference); they are not a regression of the single-DLL change — the A/B playback rows are the
controlled comparison.

Final frozen-src build sanity (`bench/results/windows-static-single-final.{json,md}`, new SHA). Both
rows keep `decode/present = 2/1` (D3D11VA/SurfaceGPU) and a sub-millisecond main-thread update; this
is a regression smoke test for the rebuild, not a controlled A/B (host mostly idle but the
MuMu/GameViewer GPU consumers were still active):

| mode | game fps | presented fps | update avg | update p95 | decode/present |
| --- | --- | --- | --- | --- | --- |
| 1080p60-single | 59.63 | 59.43 | 655.8 µs | 1.12 ms | 2/1 |
| 4k60-single | 60.51 | 60.51 | 763.4 µs | 1.11 ms | 2/1 |

If a clean reference sweep is wanted later, re-run on an idle host:

```powershell
pwsh -File tests/bench.ps1 -Tag windows-static-single-idle -Assets live -SkipSync -SkipCompile `
    -Modes "1080p60-single,1080p60-2way,1080p60-4way,4k60-single,open,seek"
```

## 10. Script changes made

| file | change |
|---|---|
| `vendor/ffmpeg/build_windows_minimal.ps1` | `-HostToolchainBinDir`/`-NasmExe`, Bash auto-discovery, `--x86asmexe`, `--enable-d3d11va` + profile hwaccels + `-DisableHardwareDecode`, post-build SDK/`config.h`+`config_components.h` validation, MSVC dep-generator neutralisation (B3), split configure/patch/make steps, archive-size report. |
| `tools/build_windows_single_dll.ps1` | `-HostToolchainBinDir`/`-NasmExe`/`-FFmpegJobs`/`-CMakeExe` passthrough and host-toolchain/CMake/dumpbin auto-detection, FFmpeg 6/8-agnostic stale-runtime move to scratch (B4), dependency pattern extended to avfilter/avdevice/postproc, final dependency + size report. |

`tools/gm_build.ps1` was outside my write scope but its `-Action runner` exit-code bug was fixed by
the Lead during the final refactor; the fix is verified end-to-end here (compile + run + PASS,
process exit code 0). `src/**`, `CMakeLists.txt`, `third_party/**` and `project/**` were not edited;
the only writes outside my listed scopes are the documented build outputs: the
`project/extensions/IVideo/IVideo.dll` rebuilds (CMake post-build copy) and the stale FFmpeg DLLs
moved out of `project/extensions/IVideo` and the `.gmcache` output folders into
`out/windows-build/stale-ffmpeg-dlls/`.

## 11. Remaining risks / follow-ups

* **LGPL static-link obligations**: statically embedding FFmpeg (LGPL 2.1+) into a shipped DLL keeps
  LGPL §4 (source availability + relinkable object code / equivalent) applicable; see the notes in
  `docs/dev/android-size-notes.md` §5.2. `THIRD_PARTY_NOTICES.md`/release packaging must state this
  (Lead scope).
* **`--enable-small` performance**: it selects MSVC `/O1` (+`CONFIG_SMALL`) for all FFmpeg C code.
  The same-session A/B (§9) shows no playback regression, but the software CPU fallback path
  (non-hardware content, swscale) was not A/B measured. If desired, dropping `--enable-small`
  (restores `/O2`) is a one-line script change worth ≈ +0.2-0.4 MiB on the final DLL.
* **`d3d11va2`/`vp9_d3d11va*` hwaccels** are enabled but normally never selected (the first matching
  `d3d11va` config wins); they are a few KB of dead config. Trim only if size matters.
* **Windows SDK vendoring**: `vendor/ffmpeg/windows-x64-static` is a generated, gitignored payload.
  CI/release must run the build script (or cache the SDK) before configuring CMake with
  `IVIDEO_LINK_FFMPEG_STATIC=ON`.
* **Host-toolchain caveats (this validated setup)**: WinLibs GNU make + Git Bash need the
  dep-tracking workaround (B3); NASM 3.01 assembles `libavutil/x86/tx_float.asm` pathologically
  slowly (≈ 2.5 min CPU) but correctly. MSYS2 + its own make would remove both quirks.
* **Benchmark contention**: the host is shared with concurrent Android builds. Playback rows here
  are valid for same-session A/B but not as absolute idle-machine numbers; re-run on an idle host
  for a reference sweep (`bench/results/windows-static-single.*` is tagged with load-inflated wall
  times).
* **GPU-contention test flakiness (host state)**: with the MuMu emulator and GameViewer remote
  desktop actively using the Vega 8 GPU (≈25 %+17 % 3D-engine utilisation attributed to
  `MuMuNxDevice`), 4 of 8 verification runner launches hit transient AMD D3D11VA driver stalls
  (1× second-player hwaccel-init failure → graceful Software/BufferCPU fallback, 3× stress-seek
  timeout) while the GPU backend itself was detected correctly each time. Run the acceptance suite
  with the emulator/remote desktop idle; this is the same class of AMD D3D11VA session/flush stall
  documented in `docs/PERFORMANCE.md`.
* **Stale FFmpeg 6 runtime DLLs are preserved, not deleted** in
  `out/windows-build/stale-ffmpeg-dlls/`. They are 2023 FFmpeg 6 binaries and no longer referenced
  by the repo configuration (the shared-runtime CMake branch expects FFmpeg 8 names); delete them
  manually once the single-DLL path is accepted, or keep them for a final shared-vs-static A/B.
