# Minimal FFmpeg Profiles For IVideo

`IVideo` currently uses FFmpeg only for file-based video demux, software decode, timestamp handling, and RGBA conversion.

The native code currently depends on these libraries:

- `avcodec`
- `avformat`
- `avutil`
- `swscale`

It does not currently use:

- `swresample`
- `avfilter`
- `avdevice`
- network protocols
- FFmpeg CLI programs

## Recommended Profiles

### `baseline`

Use this for normal game integration work. It keeps common file containers and common video codecs while still stripping most of FFmpeg.

Enabled pieces:

- protocol: `file`
- demuxers: `mov`, `matroska`, `avi`, `image2`
- decoders: `h264`, `hevc`, `vp8`, `vp9`, `mpeg4`, `mjpeg`
- parsers: `h264`, `hevc`, `vp8`, `vp9`, `mpeg4`, `mjpeg`
- bitstream filters: `h264_mp4toannexb`, `hevc_mp4toannexb`

This profile is a reasonable starting point for `.mp4`, `.mov`, `.mkv`, `.webm`, `.avi`, and image-sequence inputs stored as local files.

### `smoke`

Use this only for the repo smoke asset and the narrowest possible validation build.

Enabled pieces:

- protocol: `file`
- demuxer: `mov`
- decoder: `h264`
- parser: `h264`
- bitstream filter: `h264_mp4toannexb`

This profile is intentionally too narrow for general use.

## Windows Build Script

The repo now includes [build_windows_minimal.ps1](D:/Users/Mionumbra/Documents/gmlext_projects/IVideo/vendor/ffmpeg/build_windows_minimal.ps1), which wraps `./configure`, `make`, and `make install` for MSVC static or shared builds.

Its default `-Linkage static` mode is the path for a single `IVideo.dll` build on Windows. In that setup, FFmpeg code is linked into `IVideo.dll` and no FFmpeg runtime DLLs are shipped beside it.

Requirements:

- FFmpeg source checkout
- `bash` from MSYS2 or a similar environment
- `make`
- Visual Studio C++ toolchain available in the environment
- assembler tools expected by FFmpeg, typically `nasm`

Example:

```powershell
pwsh -File vendor/ffmpeg/build_windows_minimal.ps1 \
  -SourceDir D:\src\ffmpeg \
  -Profile baseline \
  -Linkage static \
  -Clean
```

If you only want to inspect the generated command:

```powershell
pwsh -File vendor/ffmpeg/build_windows_minimal.ps1 \
  -SourceDir D:\src\ffmpeg \
  -Profile baseline \
  -PrintOnly
```

## Android Build Scripts

Both helper scripts explicitly disable GPL, version-3-only, and nonfree components. They enable FFmpeg's size-oriented build; Windows also emits function/data-level COMDATs for MSVC Release dead-code elimination, while Android emits function/data sections for ELF garbage collection.

`build_android_minimal.ps1` builds a PIC static FFmpeg SDK for one ABI with the same `baseline` or `smoke` feature profile. It uses the NDK LLVM toolchain and installs only headers and static archives under `vendor/ffmpeg/android-static/<abi>` by default.

```powershell
pwsh -File vendor/ffmpeg/build_android_minimal.ps1 \
  -SourceDir D:\src\ffmpeg \
  -NdkDir D:\Android\Sdk\ndk\27.0.12077973 \
  -Abi arm64-v8a \
  -Profile baseline \
  -Clean
```

For the complete dual-ABI extension pipeline, use:

```powershell
pwsh -File tools/build_android_single_so.ps1 -Clean
```

That command clones the pinned FFmpeg tag when needed, builds both enabled ABIs, links the static archives into `libIVideo.so`, applies section GC and Release stripping, deletes stale shared FFmpeg runtimes, and rejects any result that still has a `libav*` or `libsw*` ELF dependency.

## Practical Notes

- The current decoder ignores audio payloads after FFmpeg parses the container, so neither profile includes audio decoders.
- If the product support matrix becomes explicit later, shrink the `baseline` profile again around that exact matrix instead of treating FFmpeg as a universal media stack.
- Android uses the same feature profile through the NDK-specific static build script. macOS and iOS should follow it with their platform toolchains when those targets are enabled.
- Static builds install to `vendor/ffmpeg/windows-x64-static` by default, keeping the dynamic SDK separate.
- To build a single Windows extension DLL, configure CMake with `-DIVIDEO_LINK_FFMPEG_STATIC=ON`. CMake then selects `vendor/ffmpeg/windows-x64-static` by default.
- Android static builds install to `vendor/ffmpeg/android-static/<abi>` and are the default CMake mode for Android.
