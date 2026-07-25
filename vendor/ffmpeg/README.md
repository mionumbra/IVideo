# Vendored FFmpeg Layout

IVideo expects vendored FFmpeg SDKs under `vendor/ffmpeg` before it falls back to any machine-local installation.

Expected layout:

```text
vendor/ffmpeg/
  windows-x64/
    include/
    lib/
    bin/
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
```

The Android presets in this repo currently target `arm64-v8a` and `x86_64`.

The active target resolves `FFMPEG_ROOT` in this order:

1. `FFMPEG_ROOT` environment variable
2. Platform-specific directory under `vendor/ffmpeg`

Library naming currently expected by `third_party/CMakeLists.txt`:

- Windows: `bin/*.dll`, `lib/*.lib`
- Android: `lib/libavutil.so`, `lib/libavcodec.so`, `lib/libavformat.so`, `lib/libswscale.so`, `lib/libswresample.so`
- macOS/iOS: `lib/libavutil.dylib`, `lib/libavcodec.dylib`, `lib/libavformat.dylib`, `lib/libswscale.dylib`, `lib/libswresample.dylib`
- Linux: `lib/libavutil.so`, `lib/libavcodec.so`, `lib/libavformat.so`, `lib/libswscale.so`, `lib/libswresample.so`

Current Apple preset expectations:

- `vendor/ffmpeg/macos/include` and `vendor/ffmpeg/macos/lib`
- `vendor/ffmpeg/ios/include` and `vendor/ffmpeg/ios/lib`
