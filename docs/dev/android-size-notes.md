# Android size / FFmpeg configure notes (IVideo, FFmpeg n8.0.3)

Owner: `ffmpeg-size` (analysis + final Android profile script/docs; Lead applies CMake and runs
canonical SDK builds).
Target: Android, FFmpeg **n8.0.3**, NDK **30.0.15729638**, API 21.
**Final canonical state (see §9):** `mobile` profile at `-O2`, both ABIs — x86_64 5.53 MiB,
arm64-v8a 3.83 MiB stripped `libIVideo.so`, vs 4.71 MiB for the old size-first x86_64
baseline (`--enable-small`/`-Oz`/`CONFIG_SMALL=1`). Sections 1-8 are the analysis history
(including the corrected size/performance estimates); §9 is the final measured matrix.
Measured FFmpeg SDKs: `vendor/ffmpeg/android-static/{x86_64,arm64-v8a}/lib/*.a`
(size-first reference kept at `.../x86_64-baseline-oz`).

Scratch evidence: `out/ffmpeg-size/` (`size-report.md`, `analyze.py`, copied baseline archives +
baseline `.so`, app-only control link). Nothing in this doc was produced by editing build files.

## 0. TL;DR — ranked levers

| # | Lever | Measured / estimated effect | Evidence |
|---|---|---|---|
| 1 | **Lean profile** (drop vp9+vp8, mpeg4+mjpeg, avi+image2, annexb bsfs) | −3.24 MB of FFmpeg static archives (−31%); est. **−1.4…−1.6 MB** on final `.so` | §2.2/§3.1; `build_android_minimal.ps1:165-182` |
| 2 | **Remove `--enable-small`** (restore clang `-O3`, `CONFIG_SMALL=0`) | +0.25…0.45 MB size **but removes the slow H.264 path** — primary Android software-decode speed lever | §4; `configure:5113-5114`; `h264_mb.c:804` |
| 3 | **`-fno-asynchronous-unwind-tables -fno-unwind-tables`** in FFmpeg CFLAGS | est. **−0.3…−0.45 MB** (`FFmpeg` `.eh_frame` in `.so` ≈ 456 KB of 526 KB) | §2.4, §4.3 |
| 4 | Keep asm + current link flags | already correct: asm on (nasm 3.01 found), `--gc-sections` active from NDK, `--exclude-libs,ALL`, `--strip-all` | §4.2-4.3 |
| 5 | Windows: D3D11VA was missing in the committed baseline (GPU path silent CPU fallback); Lead's working-tree edit now enables + verifies it — verify runtime, trim `d3d11va2`/`vp9_*` hwaccels if size matters | keep §5.1 args; add `d3d11/dxgi` only if link unresolved | §5.1; `build_windows_minimal.ps1:269-302,354-365` |

**Update 2026-10-25:** this recommendation was superseded by measurement — see **§9**. The final Android default is the mobile profile at -O2: **5.53 MiB** stripped .so (+17.4 % vs the 4.71 MiB baseline) with the CONFIG_SMALL slow paths removed. -O3 measured 6.35 MiB (+34.8 %); my earlier +0.25-0.45 MB growth estimate was too optimistic.

## 1. (a) FFmpeg API usage → what must stay

Grep basis: `src/native/**`, `code_gen/**` (`av_*`, `sws_*`, `AV*`); `code_gen/**` contains **no**
direct FFmpeg use (only `GMExtWire.h:905` comment false-positive). Code is codec/container agnostic —
it never hard-codes `AVCodecID` (only `AV_CODEC_ID_NONE` at `IVideo_ffmpeg_decoder.cpp:82`);
format/codec coverage is therefore a pure configure-profile choice, no source changes needed.

| FFmpeg piece | Needed? | Evidence |
|---|---|---|
| libavcodec | **YES** | `IVideo_ffmpeg_decoder.cpp:734` `avcodec_find_decoder`, `:741` `avcodec_alloc_context3`, `:746` `avcodec_parameters_to_context`, `:827` `avcodec_open2`, `:348`/`:376` send/receive packet/frame, `:1017` `avcodec_flush_buffers` |
| libavformat | **YES** | `:687` `avformat_alloc_context`, `:706` `avformat_open_input`, `:714`/`:725` `av_find_best_stream`, `:718` `avformat_find_stream_info`, `:1002` `av_seek_frame`, `:1009` `avformat_flush`, `:631` `avformat_close_input` |
| libavutil | **YES** | frame alloc/free/ref/unref (`:836`, `:613`, `IVideo_core.cpp:207-214,830-831,1170-1183`), packets (`:834`), buffers `:622`/`:761`, `av_strerror` `:35`, `av_rescale_q` `:482`/`:999`, `av_make_q` `:845`, hwcontext (Windows) `:386`/`:398`, `imgutils` include only (`:19`, no API call) |
| libswscale | **YES (for now)** | `sws_getContext` `:311`, `sws_scale` `:1110`, `sws_freeContext` `:603`; called from CPU path `IVideo_core.cpp:1228`. Android GLES backend presents CPU-decoded YUV directly (`src/native/gpu/IVideo_gles.cpp:192,592-597`, gate `IVideo_core.cpp:481`) but returns false for 10-bit/HDR/other formats → CPU fallback still needs swscale; Windows CPU fallback needs it too |
| libavdevice / libavfilter / libswresample | **NO** | no includes/symbols in `src`/`code_gen` (grep); audio is parsed but never decoded (`README.md:190-192`) |
| network protocols (http/tcp/…) | **NO** | decoder only opens local paths (`avformat_open_input` at `:706`); scripts already `--disable-network` (`build_android_minimal.ps1:150`) |
| encoders / muxers / filters | **NO** | no `avcodec_*_encode*`, `avformat_write_*`, `avfilter_*` call sites (grep) |
| protocol `file` | **YES** | local file path in `avformat_open_input` (`:706`) |
| demuxer `mov` | **YES** | repo media are MP4/MOV: `tests/smoke.mp4`, `project/datafiles/smoke.mp4` (`ffprobe`: `format_name=mov,mp4,m4a,3gp,3g2,mj2`, h264 320x180) |
| demuxer `matroska` | **YES** (product requirement) | contains mkv **and** webm; only mkv with h264/hevc works in lean (see §2.5) |
| demuxer `avi`, `image2` | **NO in repo** | no `.avi`/image-sequence asset, test or doc requirement; only prose in `vendor/ffmpeg/MINIMAL_PROFILES.md:34`. `image2` is near-useless without mjpeg/png decoders anyway |
| decoder `h264` | **YES** | `tests/smoke.mp4`, `project/datafiles/smoke.mp4`; `bench/make_media.ps1:24-56` (x264 1080p60/1080p24) |
| decoder `hevc` | **YES** | `bench/make_media.ps1:36-44` (`2160p60_hevc.mp4`, libx265); `docs/PERFORMANCE.md:14-15` |
| decoders `vp8`/`vp9` | **NO in repo** | no `.webm` asset; only enables webm/vp9 playback. Largest single size item (§2.2) |
| decoders `mpeg4`/`mjpeg` | **NO in repo** | only for avi/DivX/Xvid and image sequences |
| parsers `h264`,`hevc` | **YES (cheap)** | used by `avformat_find_stream_info` for streams without complete extradata; keep (~60 KB class) |
| parsers vp8/vp9/mpeg4/mjpeg | only with their decoders | — |
| bsfs `h264_mp4toannexb`, `hevc_mp4toannexb` | **NO API use** | no `av_bsf_*` call sites; H.264/HEVC decoders parse avcC/hvcC extradata themselves. Small (~13 KB member bytes); keep in compat for safety, drop in lean and validate |
| D3D11VA hwcontext + h264/hevc hwaccels | **YES on Windows** | `src/native/gpu/IVideo_d3d11.cpp:386` `av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA)`, `:398` init, `AV_PIX_FMT_D3D11` `:175`/`:736`, NV12 `:758`; decoder hw path `IVideo_ffmpeg_decoder.cpp:757-824` |
| zlib/bzlib/lzma/iconv | **NO** | no compressed-container/image decoding required; scripts already disable the first three (`:154-156`) |

## 2. (b) Measured size attribution

### 2.1 Baseline FFmpeg archives (x86_64, baseline profile)

| archive | file bytes | MiB | members | code | rodata | data | eh_frame |
|---|---:|---:|---:|---:|---:|---:|---:|
| libavcodec.a | 6,602,580 | 6.30 | 217 | 2,829,601 | 192,314 | 63,392 | 413,664 |
| libavformat.a | 894,688 | 0.85 | 46 | 238,698 | 71,004 | 26,808 | 49,448 |
| libavutil.a | 1,356,608 | 1.29 | 109 | 418,321 | 57,439 | 79,540 | 62,808 |
| libswscale.a | 1,183,344 | 1.13 | 32 | 557,960 | 29,558 | 4,280 | 55,240 |
| **total** | **10,037,220** | **9.57** | **404** | **4,044,580** | **350,315** | **174,020** | **581,160** |

Note: archive `bss` is 17.1 MB total but irrelevant — it is almost all lazily-initialised
`libavutil/tx_*.o` tables (`ff_tx_tab_2097152_*` etc.) which are **not linked** (no `av_tx` caller;
final `.so` `.bss` is only 352 KB).

### 2.2 Archive bytes by family (member bytes; grouped via `libav*/Makefile` object maps)

| family | members | member bytes | share | code | rodata |
|---|---:|---:|---:|---:|---:|
| core/other (libavcodec/format/util/swscale core, dsp) | 225 | 3,444,864 | 34.9 % | 1,178,967 | 164,000 |
| **vp9** | 27 | **2,107,832** | **21.3 %** | 1,105,522 | 48,405 |
| h264 (+asm) | 41 | 1,412,784 | 14.3 % | 590,349 | 38,115 |
| shared/ambiguous (duplicate basenames, mostly dsp init) | 16 | 961,960 | 9.7 % | 344,081 | 13,512 |
| hevc (+asm, h2656dsp) | 8 | 516,808 | 5.2 % | 291,779 | 6,788 |
| dsp/core helper objects | 27 | 392,832 | 4.0 % | 145,007 | 6,019 |
| mov/isom | 9 | 283,728 | 2.9 % | 86,953 | 26,820 |
| mpeg4/h263 (decoder+asm) | 25 | 268,392 | 2.7 % | 100,729 | 13,578 |
| vp8/vpx_rac | 8 | 192,368 | 1.9 % | 106,193 | 6,580 |
| matroska (+flac_picture/vorbis deps) | 7 | 107,440 | 1.1 % | 29,187 | 8,764 |
| mjpeg/jpeg | 4 | 71,656 | 0.7 % | 29,607 | 5,528 |
| h2645/cbs shared | 2 | 47,824 | 0.5 % | 15,717 | 2,837 |
| avi | 1 | 38,432 | 0.4 % | 14,904 | 2,079 |
| image2 | 2 | 17,104 | 0.2 % | 3,414 | 2,211 |
| riff (mov/matroska/avi shared) | 2 | 16,024 | 0.2 % | 2,171 | 5,079 |

**The VP9 software decoder alone is 21 % of the FFmpeg payload** (bigger than H.264, 2.6x HEVC).

### 2.3 Top 20 objects by archive bytes

| # | lib | object | family | member bytes | code+ro+data |
|---:|---|---|---|---:|---:|
| 1 | avcodec | `dsp_init.o` | shared x86 dsp init | 545,064 | 131,070 |
| 2 | avcodec | `vp9itxfm.o` | vp9 | 471,640 | 241,593 |
| 3 | avcodec | `h264qpel.o` | h264 | 412,072 | 119,663 |
| 4 | avformat | `mov.o` | mov | 242,464 | 102,876 |
| 5 | avcodec | `vp9recon.o` | vp9 | 238,368 | 202,569 |
| 6 | swscale | `output.o` | swscale core | 235,984 | 136,143 |
| 7 | avcodec | `h264pred.o` | h264 | 202,648 | 104,588 |
| 8 | avutil | `tx_float.o` | avutil tx (not linked) | 186,752 | 158,229 |
| 9 | avcodec | `dsp.o` | avcodec core dsp | 159,480 | 82,119 |
| 10 | avcodec | `vp9dsp_10bpp.o` | vp9 | 149,408 | 62,689 |
| 11 | avcodec | `vp9dsp_init.o` | vp9 | 147,848 | 37,003 |
| 12 | swscale | `swscale_unscaled.o` | swscale core | 145,440 | 77,598 |
| 13 | avcodec | `vp9dsp_8bpp.o` | vp9 | 145,296 | 59,356 |
| 14 | avcodec | `vp9itxfm_16bpp.o` | vp9 | 128,264 | 70,654 |
| 15 | avcodec | `h2656dsp.o` | hevc asm | 121,872 | 26,232 |
| 16 | swscale | `input.o` | swscale core | 119,832 | 40,896 |
| 17 | avcodec | `pred.o` | hevc | 114,664 | 89,375 |
| 18 | avutil | `tx_int32.o` | avutil tx (not linked) | 114,376 | 51,543 |
| 19 | avcodec | `vp9lpf.o` | vp9 | 111,600 | 90,728 |
| 20 | avcodec | `vp9dsp_init_10bpp.o` | vp9 | 110,160 | 30,086 |

Full top-20 by `code+rodata+data`, per-archive class totals and the generated family table:
`out/ffmpeg-size/size-report.md`.

### 2.4 Measured final `.so` attribution (x86_64 baseline)

| item | bytes | share of `.so` |
|---|---:|---:|
| `libIVideo.so` (stripped) | 4,941,472 (4.71 MiB) | 100 % |
| — `.text` | 3,853,862 | 78.0 % |
| — `.rodata` | 292,148 | 5.9 % |
| — `.eh_frame` + `.eh_frame_hdr` | 525,872 + 64,868 | 12.0 % |
| — `.data.rel.ro` + `.data` | 140,512 + 2,000 | 2.9 % |
| — `.bss` (file-less) | 351,664 | — |
| app + libc++_static control link (same objects, no FFmpeg) | 876,536 (17.7 %) | 17.7 % |
| **FFmpeg contribution (difference)** | **≈ 4,064,900** | **≈ 82 %** |

Method: re-linked the 10 existing app `.o` (+`-static-libstdc++`, same `-Wl,--gc-sections
--strip-all`, unresolved FFmpeg imports ignored) in `out/ffmpeg-size/app-only/`; FFmpeg share is the
file-size difference. Per-section deltas: FFmpeg ≈ 3.41 MB code, 0.26 MB rodata, **0.46 MB
`.eh_frame`** (all C code is compiled with async unwind tables today), ≈0.12 MB data.

### 2.5 What the lean profile removes — user-facing coverage cost

| profile | MP4/MOV (h264/hevc) | MKV (h264/hevc) | WebM (vp8/vp9) | AVI (Xvid/mpeg4) | image sequences | DivX/MJPEG |
|---|---|---|---|---|---|---|
| lean (recommended mobile) | ✔ | ✔ | ✘ "No decoder available" | ✘ | ✘ | ✘ |
| compat (current set) | ✔ | ✔ | ✔ | ✔ | ✔ (mjpeg) | ✔ |

In-repo media is 100 % MP4/H.264 (+HEVC in bench media). Video is software-decoded on Android;
VP9 software decode is also the slowest of the set, so dropping it helps both size and frame pacing.

## 3. (c) Recommended configure profiles

Shared "common" block (Android; `# ←` marks added flags):

```
--target-os=android --arch=$arch --enable-cross-compile --host-cc=$HOSTCC
--cc=$NDK/clang --cxx=$NDK/clang++ --ar=$NDK/llvm-ar --nm=$NDK/llvm-nm --ranlib=$NDK/llvm-ranlib
--strip=$NDK/llvm-strip --sysroot=$NDK/sysroot
--extra-cflags="--target=$TARGET -fPIC -ffunction-sections -fdata-sections
                -fno-asynchronous-unwind-tables -fno-unwind-tables"   # ← add last two
--extra-ldflags="--target=$TARGET"
--enable-pic --disable-shared --enable-static
--disable-programs --disable-doc --disable-debug --disable-autodetect
--disable-everything --disable-gpl --disable-version3 --disable-nonfree
--disable-network --disable-avdevice --disable-avfilter --disable-swresample
--disable-zlib --disable-bzlib --disable-lzma --disable-iconv                 # iconv explicit
--enable-avcodec --enable-avformat --enable-avutil --enable-swscale
--enable-protocol=file
# REMOVED: --enable-small   (restores -O3 / CONFIG_SMALL=0)
```

`lean` (mobile; recommended):

```
--enable-demuxer=mov,matroska
--enable-decoder=h264,hevc
--enable-parser=h264,hevc
# no annexb bsfs (validate smoke; see §1)
```

`compat` (Android fallback / Windows); component set = today's baseline:

```
--enable-demuxer=mov,matroska,avi,image2
--enable-decoder=h264,hevc,vp8,vp9,mpeg4,mjpeg
--enable-parser=h264,hevc,vp8,vp9,mpeg4,mjpeg
--enable-bsf=h264_mp4toannexb,hevc_mp4toannexb
```

`lean+webm` optional middle tier: lean + `--enable-decoder=vp9 --enable-parser=vp9` (keeps webm;
costs ~+0.9-1.1 MB `.so`).

### 3.1 Predicted sizes

| build | FFmpeg archives | predicted stripped `.so` | vs baseline |
|---|---:|---:|---:|
| baseline measured (`-Oz`, `CONFIG_SMALL`) | 9.57 MiB | **4.71 MiB** (measured 4,941,472 B) | — |
| lean, keep `-Oz` | 6.49 MiB (−3.09 MiB) | 3.3-3.5 MiB | −25…−30 % |
| **lean + `-O3` + no-unwind** | ≈6.7-7.0 MiB | **3.2-3.6 MiB** | **−24…−32 %** |
| lean+webm + `-O3` + no-unwind | ≈8.9-9.1 MiB | 4.1-4.6 MiB | −2…−13 % |
| compat + `-O3` + no-unwind | ≈9.9-10.2 MiB | 4.8-5.0 MiB | +2…+6 % |

Model: lean removes 3,236,592 member bytes = 1,548,364 code + 98,407 rodata + 6,472 data + 162,824
eh_frame; scaled by the measured archive→`.so` link ratios (code 0.843, rodata 0.748, data 0.70,
eh_frame 0.784) → ≈1.51 MB `.so` delta. `-O3` cost estimated at +8-12 % of linked FFmpeg code
(+0.25…0.45 MB); no-unwind-tables saves most of the measured 456 KB FFmpeg `.eh_frame`.
These are analytic; the Lead's next baseline/lean `.so` measurement is authoritative.

## 4. (d) Performance vs size

### 4.1 `-Oz` / `CONFIG_SMALL` are actively harmful to H.264 decode

| Effect | Evidence | Consequence |
|---|---|---|
| `--enable-small` selects clang `-Oz` (not `-Os`) | `configure:5113-5114`, built `ffbuild/config.mak` `CFLAGS=… -Oz …`, `config.h: CONFIG_SMALL 1` | All C (decoders, swscale) size-optimised instead of `-O3` |
| **Forces every H.264 macroblock through the slow path**: `is_complex = CONFIG_SMALL \|\| sl->is_complex \|\| …` | `libavcodec/h264_mb.c:804` → `hl_decode_mb_complex()` instead of `hl_decode_mb_simple_8()` | Constant per-MB cost on the primary Android codec |
| Loop filter loses compile-time 8-bit specialisation: runtime `h->pixel_shift` arg; two direct calls become a 2-iteration loop | `libavcodec/h264_loopfilter.c:427`, `:834` | extra branches/calls per MB edge |
| Swscale gamma/XYZ tables not built (irrelevant to YUV→RGBA), but converter selection/table paths reduced | `libswscale/utils.c:704,748`, `output.c:1675,1976,2314,3367…` | small size gain, not a perf win |
| Codec long-name/profile strings removed | `libavcodec/codec_desc.c:40…` (`NULL_IF_CONFIG_SMALL`) | negligible |

Recommendation: **drop `--enable-small` for both Android and Windows**. Size cost is ~0.25-0.45 MB
on the `.so`; performance priority (software decode on Android, CPU fallback + swscale on Windows)
dominates that. Keep `--disable-debug` (it only removes `-g`; `av_assert0` is unaffected by it).

### 4.2 Assembly — keep it on

* x86_64: nasm 3.01 is present and was used by the baseline build (`ffbuild/config.log` `NASM version 3.01`, `check_x86asm` OK). Do **not** add `--disable-asm` / `--disable-x86asm`.
* arm64: FFmpeg uses clang's integrated assembler for NEON (no nasm); same flag set works.
* The per-object top list (§2.3) shows asm-derived objects (`h264qpel.o`, `h264pred.o`, `h2656dsp.o`, `vp9itxfm.o`) are the hot DSP code — these are exactly what should stay.

### 4.3 Other flags

| Flag | Recommend | Why |
|---|---|---|
| `-fno-asynchronous-unwind-tables -fno-unwind-tables` (in `--extra-cflags`) | **yes** (release builds) | FFmpeg is C; no exception unwinds through it (our callbacks are `noexcept`); removes ≈456 KB `.eh_frame` from the `.so`. Crash backtraces through FFmpeg frames will truncate (debug-only impact) — validate smoke. |
| `-Wl,--gc-sections` | already active | NDK 30 default (`$NDK/build/cmake/flags.cmake:88`); confirmed in `out/build/android-x86_64-single-so/build.ninja` link line |
| `-Wl,--exclude-libs,ALL`, `-Wl,--strip-all` | keep | `third_party/CMakeLists.txt:180-183`; avoids exporting `av_*`/`sws_*` and strips symtab |
| `-Wl,--icf=all` | optional | lld identical-code folding, typically 1-3 % of `.text`; low risk |
| `--enable-lto` | optional experiment | FFmpeg requires same compiler+linker; NDK clang+lld qualifies, but mixing LTO archives with the CMake link adds risk — treat as a separate measured experiment, not baseline |
| `--disable-swscale-alpha` | optional | our output alpha is always 255 (`IVideo_ffmpeg_decoder.cpp:107-129`); removes some swscale RGBA/alpha converters (small) |
| `--disable-logging` | optional | removes `av_log` plumbing; our diagnostics use `av_strerror` only. Small gain, loses FFmpeg internal diagnostics |
| thread config | leave FFmpeg defaults | `thread_count=0`/`thread_type=FRAME+SLICE` (`IVideo_ffmpeg_decoder.cpp:680-682,751-752`), env-overridable; hardware path pins 1 decode thread (`:819-821`) |
| `--disable-stripping` | not needed | only affects installed static/shared libs; strip happens at the final `.so` link |

## 5. (e) Windows single-DLL delta

### 5.1 D3D11VA: missing in committed baseline — already fixed in the working tree (verify + trim)

The committed `build_windows_minimal.ps1` (HEAD) had no hwaccel args. With `--disable-everything`
(hwaccels are a component list: `configure:1801-1806`) **and** `--disable-autodetect`
(`configure:4557` weak-disables `HWACCEL_AUTODETECT_LIBRARY_LIST`, which contains `d3d11va` at
`configure:2018`), that build produced:

* no `CONFIG_D3D11VA` → no `libavutil/hwcontext_d3d11va.o` (`libavutil/Makefile:207`),
* no `CONFIG_H264_D3D11VA_HWACCEL` / `HEVC_…` (`libavcodec/Makefile:1039,1048`),
* no `HWACCEL_D3D11VA` entries in decoder hw_configs (`libavcodec/h264dec.c:1125-1129`).

`av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA)` (`src/native/gpu/IVideo_d3d11.cpp:386`) would
then return `NULL`, `initialize()` would fail, `available()==false`, and every Windows player would
silently run software decode.

**Lead's in-progress working-tree edit already fixes this**: `build_windows_minimal.ps1:269-302`
adds `--enable-d3d11va` + `--enable-hwaccel=h264_d3d11va,h264_d3d11va2,hevc_…,vp9_…` (opt-out
`-DisableHardwareDecode`), and `:354-365` verifies the `CONFIG_*` defines post-build. Keep it.
Remaining items for this section are verify/trim only:

* `vp9_d3d11va*` hwaccels are only meaningful when the vp9 decoder is enabled (baseline profile ok;
  smoke profile has no vp9 decoder → harmless dead config).
* `d3d11va2` entries are normally never selected: decoder `hw_configs` registers `d3d11va` first
  (`h264dec.c:1125-1129`), so the first matching `AV_PIX_FMT_D3D11` config wins. Keep only if you
  want an A/B on newer drivers; otherwise a few KB of dead code.
* Runtime proof: Windows GPU log must show `D3D11VA hardware device ready` and
  `decode=D3D11VA` / `present=SurfaceGPU` (see §5 of `docs/dev/gpu-notes.md`).

### 5.2 Remaining Windows deltas (MSVC, static single DLL)

`build_windows_minimal.ps1:217-243` common args: **remove `--enable-small`** (`:238`; it uses `/Os`
for MSVC and `CONFIG_SMALL` — same slow H.264/swscale paths as Android, affects CPU fallback and
non-h264/hevc content). Keep `--x86asmexe`/nasm discovery added in the working tree; keep the
`-Gy/-Gw` size flags. Keep the D3D11VA args from §5.1.

CMake / link items (`third_party/CMakeLists.txt:113-121` Windows static branch):

* `d3d11`/`dxgi`: FFmpeg's configure declares `d3d11va_extralibs="-ldxgi -ld3d11"`
  (`configure:7432`), but `hwcontext_d3d11va.c:25-26,43,62-70` uses `#include <initguid.h>` (GUIDs
  defined locally) and `dlopen("d3d11.dll"/"dxgi.dll")` + `GetProcAddress`, so the static link may
  need neither. Add them defensively (no size cost if unreferenced after `/OPT:REF`) and confirm
  `dumpbin /dependents` shows no `d3d11.dll`/`dxgi.dll` import (dynamic load is intentional).
* `ws2_32` is unnecessary with `--disable-network`; `bcrypt/secur32/strmiids/user32/advapi32/ole32`
  stay (FFmpeg win32 extras). `/OPT:REF /OPT:ICF` + `/Gy /Gw` already set (`:83-90`) — correct.
* MSVC note: `--toolchain=msvc` sets `ar_default="lib.exe"` (`configure:4706-4717`) but static libs
  are still named `libavutil.a` (`configure:4248-4249` `LIBPREF=lib`, `LIBSUF=.a`), so the existing
  CMake `.a` paths are correct.
* License: D3D11VA/H.264/HEVC decoders are LGPL-compatible; no external/GPL libs added. Keep
  `--disable-gpl/--disable-version3/--disable-nonfree`. Because FFmpeg is **statically** linked into
  the shipped DLL, LGPL §4 obligations (source + relinkable object code/equivalent) still apply —
  document in `THIRD_PARTY_NOTICES.md`.

Windows profile: keep **compat** component set (desktop users expect avi/vp9/mjpeg coverage); the GPU
path covers h264/hevc and CPU covers the rest. Windows size is currently unmeasured (no static Win
SDK was present); expect the same rank order as Android archives, MSVC code ~10-20 % larger.

## 6. (f) Risks / unknowns

| Risk | Detail | Mitigation |
|---|---|---|
| Unmeasured predictions | `.so` deltas are analytic from x86_64 archives + a control link; arm64 SDK not built yet | Lead builds lean x86_64 + arm64; compare actual `.so`/archive numbers |
| `-O3` size growth | +8-12 % of FFmpeg code assumed | measure; `-O2` is a fallback compromise, not recommended |
| no-unwind-tables | backtraces through FFmpeg truncate; nothing throws through FFmpeg (callbacks `noexcept`) | smoke + seek matrix; keep flag only in Release |
| lean drops WebM/VP8/VP9, AVI, image sequences, DivX/MJPEG | user-visible; `.webm` opens but errors "No decoder available" | publish support matrix; offer `lean+webm` tier |
| bsfs removed in lean | if any container path relies on annexb conversion it will break | keep bsfs in compat; smoke-test mp4/mkv h264+hevc before removing |
| Windows d3d11va enable | already added in working tree; needs runtime + link verification; d3d11va2/vp9 hwaccels mostly dead config | verify `dumpbin /dependents`, GPU log (`docs/dev/gpu-notes.md`), then trim optional hwaccels if size matters |
| arm64 differs | NEON asm larger than x86 asm; eh_frame savings may differ (aarch64 asm has no `.cfi`) | measure arm64 before final size claims |
| 16 KB page size (Android 15+/Play) | NDK 30 defaults; check `llvm-readelf -l` LOAD align 0x4000 | verify on final `.so`; not a size lever |
| x86_64 ABI is emulator-only | shipping both ABIs doubles package payload (not per-ABI size) | device-only builds can ship arm64 only |
| New GLES backend (uncommitted) | Android now presents YUV via shader; swscale only for CPU fallback | if GLES becomes mandatory, revisit `--disable-swscale` later (≈0.45-0.55 MB, CPU fallback would need a replacement) |
| Baseline `.so` moved during analysis | relink changed it by 16 B; numbers use 4.94 MB order | Lead reports final measured baseline |

## 7. Findings in the current scripts (Lead owns edits)

| ID | Sev | Script | Issue | Evidence |
|---|---|---|---|---|
| A1 | **High** | `build_android_minimal.ps1` | `--enable-small` selects `-Oz` + `CONFIG_SMALL`; forces slow H.264 MB path and no `-O3` | `:139`; `configure:5113-5114`; `h264_mb.c:804`; built `config.mak` `-Oz`, `config.h CONFIG_SMALL 1` |
| A2 | High | `build_android_minimal.ps1` | baseline profile ships 6 components with zero repo/consumer evidence (vp9, vp8, mpeg4, mjpeg, avi, image2) = 3.24 MB archives | `:165-182`; §1/§2.2 |
| A3 | Low | `build_android_minimal.ps1` | no explicit `--disable-iconv`; configure still probes libc iconv even with `--disable-autodetect` | `configure:4553-4554`; current build ended `CONFIG_ICONV 0` so no size effect today, add for determinism |
| A4 | Low | `build_android_minimal.ps1` | annexb bsfs enabled but unused by the decode path | no `av_bsf_*` in `src/`; `:171` |
| A5 | Info | `build_android_minimal.ps1` | `--enable-pic` duplicates `-fPIC`, configure adds `-fPIE` too | `:136,138`; harmless for static |
| A6 | Info | `build_android_minimal.ps1` | `--disable-avdevice/avfilter/swresample/network/zlib/bzlib/lzma/autodetect` are **all present** (contrary to initial suspicion) | `:145-156` |
| A7 | Info | all | static names `lib*.a` match CMake expectations; `-Wl,--gc-sections` now also explicit in CMake (was already active from NDK) | `configure:4248-4249`; `third_party/CMakeLists.txt:181-183` |
| W1 | **Fixed in working tree** | `build_windows_minimal.ps1` | committed baseline had D3D11VA disabled (silent CPU fallback); working tree adds `--enable-d3d11va` + hwaccels + post-build `CONFIG_*` verification — verify runtime and trim optional extras | `HEAD:88-127` vs working tree `:269-302,354-365`; `configure:2018,4557`; `libavutil/Makefile:207`; `libavcodec/Makefile:1039,1048`; `h264dec.c:1125-1129`; `IVideo_d3d11.cpp:386` |
| W2 | High | `build_windows_minimal.ps1` | `--enable-small` still present → `/Os` + `CONFIG_SMALL` slows CPU fallback + swscale on the desktop path | `:238` |
| W3 | Medium | CMake | no `d3d11/dxgi` (or confirmed-none-needed) link decision for d3d11va extras | `configure:7432`; CMake `:113-121` |
| W4 | Low | CMake/script | `ws2_32` unnecessary with `--disable-network`; `d3d11va2` + `vp9_d3d11va*` mostly never-selected/decoder-gated dead config | `third_party/CMakeLists.txt:120`; `build_windows_minimal.ps1:276-301`; `h264dec.c:1125-1129` |
| W5 | Medium | packaging | LGPL static-link obligations for the single DLL/`.so` need documenting | `README.md:242-249`; `THIRD_PARTY_NOTICES.md` |
| W6 | Info | `build_windows_minimal.ps1` | working tree added explicit `make`/`nasm` discovery + `--x86asmexe` (correct: MSVC builds still need nasm for x86 asm) | `:24-27,93-215,239` |

## 8. Suggested next builds (Lead)

1. **lean, x86_64**: common block above (no `--enable-small`, `-O3`, no-unwind CFLAGS) + lean component
   set; record archive bytes and link `libIVideo.so`; compare `.so` vs 4.94 MB.
2. **arm64-v8a lean** with the same flags (NEON asm on).
3. **compat** build only if a format-support tier is required for Android; Windows uses compat +
   D3D11VA fix.
4. Re-run `bench`/`smoke` + seek matrix on the lean `.so` (mp4 h264, mp4 hevc, mkv h264, mkv hevc,
   plus negative tests for webm/avi).

## 9. Final measured matrix (2026-10-25) — canonical arm64 + x86_64

Canonical SDKs, built by the Lead with the final script (mobile profile = `-O2`,
`--optflags=-O2`, no `--enable-small`, no unwind tables):

- `vendor/ffmpeg/android-static/x86_64` — mobile, `-O2`
- `vendor/ffmpeg/android-static/arm64-v8a` — mobile, `-O2` (built after the
  Windows-host `.S` / `ASFLAGS += -x assembler-with-cpp` fix)
- `vendor/ffmpeg/android-static/x86_64-baseline-oz` — retained size-first reference

| build | FFmpeg archives | stripped `libIVideo.so` | vs baseline |
|---|---:|---:|---:|
| baseline `--enable-small` (`-Oz`, `CONFIG_SMALL=1`), x86_64 reference | 9.57 MiB | 4.71 MiB (4,940,128 B) | — |
| mobile `-O3`, x86_64 (measured, rejected) | 11.52 MiB | 6.35 MiB (6,660,688 B) | +34.8 % |
| **mobile `-O2`, x86_64 (canonical)** | **10.51 MiB** | **5.53 MiB (5,801,176 B)** | **+17.4 %** |
| **mobile `-O2`, arm64-v8a (canonical)** | **7.16 MiB** | **3.83 MiB (4,013,464 B)** | see archive note |

Verification of both canonical SDKs (independent read-only check):
CFLAGS has `-O2` (no `-Oz`), `CONFIG_SMALL 0`, `CONFIG_ICONV 0`; h264/hevc/vp8/vp9
decoders and mov/matroska demuxers `1`; mpeg4/mjpeg/avi/image2 `0`; annexb bsfs `0`;
no hwaccels; `ff_h264_decoder`/`ff_hevc_decoder`/`ff_vp8_decoder`/`ff_vp9_decoder`/
`ff_mov_demuxer`/`ff_matroska_demuxer` present in the archives while
`ff_mpeg4_decoder`/`ff_mjpeg_decoder`/`ff_avi_demuxer`/`ff_image2_demuxer` are absent.
The arm64 `config.mak` carries `ASFLAGS += -x assembler-with-cpp` (Windows-host fix);
the x86_64 canonical SDK predates that line, which is harmless because x86_64
assembly goes through nasm/`X86ASMFLAGS` — a script rebuild adds it unconditionally.
Both final `.so` files: SONAME `libIVideo.so`, `NEEDED` only
`liblog/libandroid/libGLESv2/libEGL/libm/libdl/libc` (no `libav*`/`libsw*`), all
`LOAD` segments `p_align = 0x4000` (16 KB-page ready).

Why arm64 archives are 3.3 MiB smaller than x86_64: aarch64 has one NEON
implementation set, while x86_64 carries the multi-generation SIMD dispatch
(MMX/SSE2/SSSE3/AVX/AVX2/AVX-512 assembly plus their C init/fallback tables).
Measured in `libavcodec.a`: x86_64 = 175 members, 14 `*init*` objects ≈ 999 KB
(`dsp_init.o` alone 605 KB); arm64 = 156 members, 13 init objects ≈ 170 KB.

**Final decision (Lead):** mobile uses **`-O2`**, exposed as `-OptFlags` in
`vendor/ffmpeg/build_android_minimal.ps1` (mobile default `--optflags=-O2`; empty =
FFmpeg default `-O3`). `--enable-small` is out (measured `CONFIG_SMALL` degradation
of the H.264 C path); `-O3` was rejected because its extra size buys mostly cold C
DSP fallback code that asm overrides at runtime. The earlier §3.1 estimate
(~+0.25-0.45 MB for dropping `--enable-small`) is **corrected by measurement**:
archive code 4.04 → 5.67 MB (`-O2`) / 6.61 MB (`-O3`); `.so` `.text` 3.85 → 5.65 /
6.13 MB; `.eh_frame` 526 KB → 34 KB (≈ −0.49 MB); dropped components ≈ 0.4 MB linked.
Worst C objects (text): `h264qpel.o` 111 → 364 KB (`-O2`) / 651 KB (`-O3`),
swscale `output.o` 136 → 364 KB, `dsp.o` 82 → 309 KB, `hevc/pred.o` 89 → 158/184 KB.

Reproducible canonical builds (run **arm64 first**, then x86_64; same command, only
`-Abi` differs; full multi-line form in `vendor/ffmpeg/MINIMAL_PROFILES.md`):

```powershell
pwsh -File vendor/ffmpeg/build_android_minimal.ps1 -SourceDir .deps/ffmpeg-n8.0.3 `
  -NdkDir D:\Android\Sdk\ndk\30.0.15729638 -Abi arm64-v8a -Profile mobile -Clean `
  -BashExe "D:\Program Files\Git\bin\bash.exe" `
  -HostCC C:\Users\User\AppData\Local\Microsoft\WinGet\Packages\BrechtSanders.WinLibs.POSIX.UCRT_Microsoft.Winget.Source_8wekyb3d8bbwe\mingw64\bin\gcc.exe `
  -Jobs 4
# then the same with -Abi x86_64 (nasm asm instead of NEON)
```

Both SDKs are gitignored build artifacts: `.deps/`, `out/`, and
`vendor/ffmpeg/**/lib|include|bin|share` are in `.gitignore`, so only the script and
these docs are committed. Remaining size options if ever needed: keep
`--enable-small` (est. ≈4.1 MiB, slow H.264 path) or drop `vp8`/`vp9` (webm,
≈ −1.2 MB linked). Also verified: exactly one auto-selected bsf
(`vp9_superframe_split`, required by the vp9 decoder) — the "no bsfs" goal is
otherwise met.
