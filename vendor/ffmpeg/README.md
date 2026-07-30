# Vendored FFmpeg Layout

IVideo expects vendored FFmpeg SDKs under `vendor/ffmpeg` before it falls back to any machine-local installation.

Expected layout:

```text
vendor/ffmpeg/
  windows-x64/
    include/
    lib/
    bin/
  windows-x64-static/
    include/
    lib/
  linux-x86_64/
    include/
    lib/
  macos/
    include/
    lib/
  ios/
    include/
    lib/
  android/
    arm64-v8a/
      include/
      lib/
    x86_64/
      include/
      lib/
  android-static/
    arm64-v8a/
      include/
      lib/
    x86_64/
      include/
      lib/
```

The Android presets in this repo currently target `arm64-v8a` and `x86_64`.

The active target resolves `FFMPEG_ROOT` in this order:

1. `FFMPEG_ROOT` environment variable
2. Platform-specific directory under `vendor/ffmpeg`

Library naming currently expected by `third_party/CMakeLists.txt`:

- Windows: `bin/*.dll`, `lib/*.lib`
- Android Release static: `lib/libavutil.a`, `lib/libavcodec.a`, `lib/libavformat.a`, `lib/libswscale.a`
- Android development shared: `lib/libavutil.so`, `lib/libavcodec.so`, `lib/libavformat.so`, `lib/libswscale.so`, `lib/libswresample.so`
- macOS/iOS: `lib/libavutil.dylib`, `lib/libavcodec.dylib`, `lib/libavformat.dylib`, `lib/libswscale.dylib`, `lib/libswresample.dylib`
- Linux: `lib/libavutil.so`, `lib/libavcodec.so`, `lib/libavformat.so`, `lib/libswscale.so`, `lib/libswresample.so`

In shared mode, `libswresample` is bundled even though IVideo does not call it directly because dynamically linked `libavcodec` builds may declare it as a runtime dependency. The repo's static minimal profile disables audio and `swresample` entirely.

Android defaults to static FFmpeg and a single `libIVideo.so` per ABI. Shared runtime bundling is only active when `IVIDEO_LINK_FFMPEG_STATIC=OFF` and `IVIDEO_BUNDLE_FFMPEG_RUNTIME=ON`.

For a single Windows extension DLL with no external FFmpeg runtime DLLs, build a static FFmpeg SDK and configure CMake with `-DIVIDEO_LINK_FFMPEG_STATIC=ON`.

For trimmed SDK builds instead of full upstream binary sets, see `vendor/ffmpeg/MINIMAL_PROFILES.md`, `vendor/ffmpeg/build_windows_minimal.ps1`, and `vendor/ffmpeg/build_android_minimal.ps1`.

Current Apple preset expectations:

- `vendor/ffmpeg/macos/include` and `vendor/ffmpeg/macos/lib`
- `vendor/ffmpeg/ios/include` and `vendor/ffmpeg/ios/lib`
