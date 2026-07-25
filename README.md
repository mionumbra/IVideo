# IVideo

Platform-independent video playback API for GameMaker. The native layer now uses a single FFmpeg backend across supported targets instead of maintaining separate platform decoder implementations.

## Platform Status

| Target | Status |
| --- | --- |
| Windows x64 | Built and smoke-tested |
| Android arm64-v8a | Built |
| Android x86_64 | Built |
| macOS | Build integration ready; requires macOS/Xcode validation |
| iOS | Build integration ready; requires macOS/Xcode validation |

The public GML API is platform-independent. Decode, seek, format conversion, and output scaling now run through the same FFmpeg pipeline on every supported target, while GameMaker integration remains the same synchronous buffer upload boundary.

Use `ivideo_is_supported()` and `ivideo_get_backend()` before opening media when the game supports multiple targets. The current backend values are `IVideoBackend.None` and `IVideoBackend.FFmpeg`.

## Architecture

```text
GML API
  -> generation-checked player registry
  -> FFmpeg decoder worker
  -> bounded timestamped frame queue
  -> external or internal media clock
  -> GameMaker buffer/surface presenter
```

The decoder never retains a GameMaker buffer pointer and never calls GameMaker graphics APIs from a worker thread. Frame copies occur synchronously when `ivideo_copy_frame` is called.

Windows frames are exported in the exact byte layout used by a Windows GameMaker `surface_rgba8unorm` buffer. The current Windows Runner uses tightly packed, top-down RGBA8. The Runner test derives this layout with `buffer_get_surface` and compares decoded frame samples against it before calling `buffer_set_surface`.

## Initial Scope

- Multiple simultaneous player handles
- Asynchronous open and decode
- External clock mode for rhythm games
- Play, pause and seek
- Bounded frame buffering and late-frame dropping
- GameMaker-compatible RGBA8 frame output on Windows
- Persistent GameMaker buffer and surface integration
- Optional aspect-preserving GML output limits
- Backend capability discovery for staged cross-platform support

Audio output and native GPU presentation are later backends. They are intentionally excluded from the first ABI so the core timing and ownership model can be validated first.

## Build

### Requirements

- CMake 3.25 or newer
- A C++20 compiler for the target platform
- YoYoGames Extension Generator (`extgen`)
- An FFmpeg 8-compatible SDK for the target platform
- GameMaker for compiling the included test project

Generate bindings with the installed Extension Generator:

```powershell
extgen --config config.json
```

The generated preset targets Visual Studio 2022. This workstation uses Visual Studio 2026, so its ignored `CMakeUserPresets.json` provides `win-vs18-x64-release`:

```powershell
cmake --preset win-vs18-x64-release --fresh
cmake --build --preset win-vs18-x64-release
```

The resulting DLL is copied to `project/extensions/IVideo/IVideo.dll`.

This repository now prefers vendored FFmpeg SDKs under `vendor/ffmpeg/<platform>`. You can still override the path with the `FFMPEG_ROOT` environment variable or CMake cache variables when needed.

FFmpeg SDK payloads are intentionally not committed. Populate the documented `vendor/ffmpeg` layout locally or set `FFMPEG_ROOT` before configuring. See `vendor/ffmpeg/README.md`.

Generated native bindings and GML wrappers are also not committed. Run `extgen --config config.json` after cloning and before compiling the GameMaker test project.

For Android, the expected layout is `vendor/ffmpeg/android/<abi>/{include,lib}`. The current local presets target `arm64-v8a` and `x86_64`.

For Apple targets, the expected layouts are `vendor/ffmpeg/macos/{include,lib}` and `vendor/ffmpeg/ios/{include,lib}`.

Android arm64 builds use `D:\android\sdk\ndk\27.0.12077973` and copy `libIVideo.so` to `project/extensions/IVideo/AndroidSource/libs/arm64-v8a`:

```powershell
$env:PATH = 'D:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;' + $env:PATH
cmake --preset android-arm64-release --fresh
cmake --build --preset android-arm64-release
```

## Smoke Test

The Windows smoke test creates two simultaneous players, advances independent external clocks, copies a decoded frame through the generated wire ABI, validates timestamps, seeks and closes both handles:

```powershell
pwsh -File tests/smoke.ps1
```

## GameMaker Integration

Add these generated sources to the extension package:

- `project/scripts/IVideo_Wrappers/IVideo_Wrappers.gml`
- `project/scripts/GMExtCore/GMExtCore.gml`
- `project/extensions/IVideo/IVideo.dll`

`project/scripts/IVideoPlayer/IVideoPlayer.gml` is the supported GameMaker owner. It keeps one persistent Buffer and one volatile Surface at the native negotiated output size. Call `update(chart_time, paused)` from Step, draw `player.surface` with ordinary `draw_surface` functions, and call `close()` from Clean Up.

The optional constructor arguments configure an aspect-preserving output limit:

```gml
video = new IVideoPlayer(
	working_directory + "video.mp4",
	IVideoOutputLimitMode.Contain,
	1280,
	720
);
```

Output limit modes:

- `IVideoOutputLimitMode.None`: preserve the source dimensions. This is the default.
- `IVideoOutputLimitMode.Contain`: fit within both limits without upscaling. This is the appropriate mode for a maximum 720p output.
- `IVideoOutputLimitMode.Cover`: cover the limit rectangle without upscaling. One output dimension can exceed its corresponding limit.

Call `player.setOutputLimit(mode, width, height)` to change the mode at runtime. `player.width` and `player.height` describe the public output Surface; `player.source_width` and `player.source_height` describe the decoded source frame.

Output limiting is requested directly on the FFmpeg conversion stage before frames enter the native RGBA queue. This reduces the native frame queue, RGBA conversion output, extension frame copy, GameMaker Buffer, Surface upload, and subsequent rendering costs. If the backend rejects the requested output size, `IVideoPlayer` retains a GML scaling fallback for correct output dimensions.

`IVideoPlayer.update()` must be called from the GameMaker main thread. It may create or update GameMaker buffers and surfaces. The normal native path only uploads one negotiated output surface; the GML fallback path temporarily targets its private fallback surface and restores the previous target afterward.

## GameMaker Test Project

The `project` directory contains a deterministic GameMaker Runner test. It opens two simultaneous players, derives the platform's native Surface buffer layout, checks decoded RGBA channels and orientation against it, uploads directly into one public Surface per player, draws both with ordinary `draw_surface`, prints `IVIDEO_TEST_PASS`, and optionally exits automatically when `IVIDEO_TEST_AUTO_EXIT=1`.

```powershell
gm-cli compile "IVideo.yyp" --target=windows --runtime=vm
gm-cli run "IVideo.yyp" --target=windows --runtime=vm
```

Run these commands with `project` as the working directory.

## License

IVideo source code is available under the MIT License. FFmpeg is a separate project with its own LGPL/GPL licensing terms. Review the configuration and license of the FFmpeg build you distribute with your game.

See `THIRD_PARTY_NOTICES.md` for additional details.
