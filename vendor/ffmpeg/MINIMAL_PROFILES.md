# Minimal FFmpeg Profiles For IVideo

`IVideo` uses FFmpeg only for file-based video demux, software decode, timestamp
handling, and RGBA conversion (plus D3D11VA setup on Windows).

The native code depends on these libraries:

- `avcodec`
- `avformat`
- `avutil`
- `swscale`

It does not use: `swresample`, `avfilter`, `avdevice`, network protocols, encoders,
muxers, or the FFmpeg CLI programs.

## Measured Results (Android, final canonical builds)

FFmpeg `n8.0.3`, NDK `30.0.15729638`, API 21, all four static archives linked into
one stripped `libIVideo.so` per ABI (same app sources, `-Wl,--gc-sections`,
`--strip-all`, `--exclude-libs,ALL`):

| build | optimization | FFmpeg archives | stripped `libIVideo.so` | vs baseline |
|---|---|---:|---:|---:|
| `baseline` x86_64 (reference, kept at `android-static/x86_64-baseline-oz`) | `--enable-small` (`-Oz`, `CONFIG_SMALL=1`) | 9.57 MiB | **4.71 MiB** | — |
| `mobile` + `-O3` x86_64 (measured, rejected) | no `--enable-small`, clang `-O3` | 11.52 MiB | 6.35 MiB | +34.8 % |
| **`mobile` x86_64 (canonical)** | no `--enable-small`, **`--optflags=-O2`**, no unwind tables | **10.51 MiB** | **5.53 MiB** (5,801,176 B) | **+17.4 %** |
| **`mobile` arm64-v8a (canonical)** | same flags, NEON assembly | **7.16 MiB** | **3.83 MiB** (4,013,464 B) | n/a — different ABI; 0.88 MiB smaller than the x86_64 `-Oz` reference (no arm64 `-Oz` baseline was built) |

Both final `.so` files: SONAME `libIVideo.so`, `NEEDED` = only `liblog`, `libandroid`,
`libGLESv2`, `libEGL`, `libm`, `libdl`, `libc` (no `libav*`/`libsw*`), all `LOAD`
segments `p_align = 0x4000` (16 KB-page ready).

Why arm64 archives are 3.3 MiB smaller: aarch64 ships one NEON implementation set,
while x86_64 ships the whole multi-generation SIMD dispatch (MMX/SSE2/SSSE3/AVX/AVX2/
AVX-512 per-ISA assembly plus their C init tables). Measured in `libavcodec.a`:
x86_64 = 175 members, 14 `*init*` objects totalling ~999 KB (`dsp_init.o` alone
605 KB); arm64 = 156 members, 13 init objects totalling ~170 KB. At `-O2` the x86_64
C DSP dispatch/fallback code is also instantiated for every ISA, which is the bulk
of the ABI gap.

Decision: the `mobile` profile defaults to **`-O2`**. `-O3` was measured first but its
extra size buys mostly cold C DSP fallback code (nasm/NEON assembly covers the hot
paths), so `-O2` is the size/performance compromise: it keeps the CONFIG_SMALL fast
paths and only costs +17 % over the old size-first x86_64 baseline. An earlier
analysis estimate of ~+0.3-0.45 MB for dropping `--enable-small` was too optimistic;
the measured deltas above supersede it.

What the numbers mean:

- Removing `--enable-small` is what makes mobile **faster**: with clang, `--enable-small`
  selects `-Oz` **and** `CONFIG_SMALL=1`, which forces every H.264 macroblock through
  `hl_decode_mb_complex()` (`libavcodec/h264_mb.c:804`) and removes loop-filter 8-bit
  specialisation. It is also what kept the baseline SDK small.
- `-fno-asynchronous-unwind-tables -fno-unwind-tables` removes all C unwind info:
  `.so` `.eh_frame` drops 526 KB → 34 KB (app/libc++ only), i.e. ≈ −0.49 MB.
- Dropping `mpeg4`/`mjpeg`/`avi`/`image2` only saves ≈ 0.56 MB of the archives;
  the speed-optimization code growth (mostly C DSP fallback code: `h264qpel.o`
  text 111 KB → 651 KB at `-O3` / 364 KB at `-O2`, swscale `output.o` 136 → 364 KB)
  is much larger.
- Perf-critical assembly is identical at `-O2` and `-O3` (asm is never disabled).

The size goal ("much smaller than today") and the performance goal still pull in
opposite directions. Keep `--enable-small` when size must win, accept +17 % for the
`-O2` mobile default (x86_64), or drop VP8/VP9 (webm) if format coverage can be
reduced — VP9 alone is ~2.1 MB of baseline archives / ~1.2 MB of the linked `.so`.

## Profiles

### `mobile` — recommended Android default

Enabled pieces:

- protocol: `file`
- demuxers: `mov`, `matroska` (`matroska` also demuxes `.webm`)
- decoders: `h264`, `hevc`, `vp8`, `vp9`
- parsers: `h264`, `hevc`, `vp8`, `vp9`
- bitstream filters: none explicitly. The vp9 decoder auto-selects
  `vp9_superframe_split` (required for vp9 superframes); `h264_mp4toannexb` /
  `hevc_mp4toannexb` are **not** needed for decode and are not enabled.

Covers local `.mp4`/`.mov`/`.mkv` and `.webm` video (H.264, HEVC, VP8, VP9).
Does not cover `.avi`/DivX/Xvid (`mpeg4`), JPEG image sequences, or MJPEG streams.

Common build flags for this profile (Android script): no `--enable-small`;
`--optflags=-O2` (default for `mobile`); `--extra-cflags` includes
`-fno-asynchronous-unwind-tables -fno-unwind-tables`; `--disable-iconv` for determinism.
All other trimming stays as before (`--disable-everything --disable-autodetect
--disable-network --disable-avdevice --disable-avfilter --disable-swresample
--disable-zlib --disable-bzlib --disable-lzma`, LGPL only).

### `baseline` — compatibility tier (and Windows default)

Enabled pieces:

- protocol: `file`
- demuxers: `mov`, `matroska`, `avi`, `image2`
- decoders: `h264`, `hevc`, `vp8`, `vp9`, `mpeg4`, `mjpeg`
- parsers: `h264`, `hevc`, `vp8`, `vp9`, `mpeg4`, `mjpeg`
- bitstream filters: `h264_mp4toannexb`, `hevc_mp4toannexb`

Reasonable starting point for `.mp4`, `.mov`, `.mkv`, `.webm`, `.avi`, and
image-sequence inputs stored as local files. Keep this profile for the Windows
single-DLL build (desktop format coverage) and as the Android fallback tier.

### `smoke`

Use this only for the repo smoke asset and the narrowest possible validation build.
Unchanged: `file` + `mov` + `h264` + `h264` parser + `h264_mp4toannexb`.

## Android Build Script

`build_android_minimal.ps1` builds a PIC static FFmpeg SDK for one ABI with the
`mobile`, `baseline`, or `smoke` feature profile. `mobile` is the default and uses
`-O2`; pass `-OptFlags` to override the optimization level for any profile
(empty = FFmpeg default `-O3` for `baseline`/`smoke`, or the profile's own default).
Only headers and static archives are installed under the `-InstallDir` (default
`vendor/ffmpeg/android-static/<abi>`); use `-InstallDir` to keep variants side by side.

Canonical dual-ABI SDK build (mobile is implicit; one command per ABI):

Exactly reproducible canonical dual-ABI build (run arm64 first, then x86_64; both
install to `vendor/ffmpeg/android-static/<abi>`, which is what the final
`tools/build_android_single_so.ps1` consumes):

```powershell
# arm64-v8a (NEON asm; the script applies the ASFLAGS fix needed on a Windows host)
pwsh -File vendor/ffmpeg/build_android_minimal.ps1 `
  -SourceDir .deps/ffmpeg-n8.0.3 `
  -NdkDir D:\Android\Sdk\ndk\30.0.15729638 `
  -Abi arm64-v8a `
  -Profile mobile `
  -Clean `
  -BashExe "D:\Program Files\Git\bin\bash.exe" `
  -HostCC C:\Users\User\AppData\Local\Microsoft\WinGet\Packages\BrechtSanders.WinLibs.POSIX.UCRT_Microsoft.Winget.Source_8wekyb3d8bbwe\mingw64\bin\gcc.exe `
  -Jobs 4

# x86_64 (nasm asm) — same flags/profile
pwsh -File vendor/ffmpeg/build_android_minimal.ps1 `
  -SourceDir .deps/ffmpeg-n8.0.3 `
  -NdkDir D:\Android\Sdk\ndk\30.0.15729638 `
  -Abi x86_64 `
  -Profile mobile `
  -Clean `
  -BashExe "D:\Program Files\Git\bin\bash.exe" `
  -HostCC C:\Users\User\AppData\Local\Microsoft\WinGet\Packages\BrechtSanders.WinLibs.POSIX.UCRT_Microsoft.Winget.Source_8wekyb3d8bbwe\mingw64\bin\gcc.exe `
  -Jobs 4
```

The generated configure line ends with
`--optflags=-O2 --enable-demuxer=mov,matroska --enable-decoder=h264,hevc,vp8,vp9
--enable-parser=h264,hevc,vp8,vp9` and installs to
`vendor/ffmpeg/android-static/<abi>` for the final `tools/build_android_single_so.ps1`
run.

Both SDKs are **build artifacts and are gitignored** (`.deps/` and
`vendor/ffmpeg/**/lib|include|bin|share` are ignored), so only this script and this
document are committed — never the archives or headers. The retained size-first
x86_64 reference SDK lives at `vendor/ffmpeg/android-static/x86_64-baseline-oz`.

### Windows host notes

Building the **arm64-v8a** SDK on a Windows host needs one extra fix (the script
applies it automatically after `configure`): NTFS is case-insensitive, so GNU make
can match its built-in `%.o: %.s` rule for FFmpeg's `.S` (preprocessed assembly)
sources. That rule runs `$(AS)` without the C preprocessor, so `#include ".../asm.S"`,
`function`/`endfunc` and NEON constants are never expanded and every aarch64 NEON
object fails (`unexpected token in argument list`, `endfunc unrecognized`). The
script appends `ASFLAGS += -x assembler-with-cpp` to `ffbuild/config.mak` so `.S`
files are assembled through the preprocessor. It is a no-op for x86_64 (asm goes
through nasm / `X86ASMFLAGS`) and for normal case-sensitive hosts.

For the complete dual-ABI extension pipeline see `tools/build_android_single_so.ps1`.
The CMake side expects `lib/libavutil.a`, `lib/libavcodec.a`, `lib/libavformat.a`,
`lib/libswscale.a` (FFmpeg names static libs `lib*.a` even with the MSVC toolchain).

## Windows Build Script

`build_windows_minimal.ps1` builds the MSVC static SDK for the single `IVideo.dll`
path. It must enable D3D11VA hardware decode (`--enable-d3d11va` +
`--enable-hwaccel=h264_d3d11va,hevc_d3d11va,vp9_d3d11va`, plus the `*2` variants)
and verifies the resulting `CONFIG_*` defines after the build — without them the
Windows GPU path silently falls back to software decode. Keep `--disable-gpl`,
`--disable-version3`, and `--disable-nonfree`: the build stays LGPL.

## Practical Notes

- The decoder ignores audio payloads after FFmpeg parses the container, so no audio
  decoders are enabled.
- `swscale` is kept on purpose: it is the CPU fallback for the Android GLES upload
  path (10-bit/HDR, unusual pixel formats, no-GL environments) and the Windows CPU
  path, even though the GLES/D3D11 presentation paths convert YUV on the GPU.
- If the product support matrix changes, shrink around that exact matrix: `vp9`
  (webm), `hevc`, and `matroska` are the remaining large optional items.
- To build a single Windows extension DLL, configure CMake with
  `-DIVIDEO_LINK_FFMPEG_STATIC=ON`; it selects `vendor/ffmpeg/windows-x64-static`.
- Android static SDKs are the default CMake mode for Android.
