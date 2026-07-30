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

If you want a smaller FFmpeg SDK than the stock upstream builds, use the repo's minimal profile guidance in `vendor/ffmpeg/MINIMAL_PROFILES.md`. A Windows helper script is available at `vendor/ffmpeg/build_windows_minimal.ps1`.

The recommended Windows build is a single `IVideo.dll` with the trimmed FFmpeg backend and MSVC runtime linked statically. Build it from a Visual Studio developer environment with:

```powershell
pwsh -File tools/build_windows_single_dll.ps1 -Clean -RunGameMaker
```

The script runs the Windows Release pipeline in order: static FFmpeg SDK preparation under the ignored `.deps` and `vendor/ffmpeg/windows-x64-static` directories, native extension build, stale runtime cleanup, PE dependency validation, `tests/smoke.ps1`, `gm-cli compile`, and optional `gm-cli run` with `IVIDEO_TEST_AUTO_EXIT=1`. Pass `-RegenerateBindings` only when `api.gmidl` or generator configuration changed; it runs `extgen --config config.json` before building. Use `-SkipFFmpegBuild` to relink against an already prepared static SDK. If cloning fails because a configured local Git proxy is unavailable, use `-IgnoreGitProxy`. The resulting `project/extensions/IVideo/IVideo.dll` is the only Windows extension binary required by the GameMaker project.

Generated native bindings and GML wrappers are also not committed. Run `extgen --config config.json` after cloning and before compiling the GameMaker test project.

The recommended Android Release build also embeds a trimmed static FFmpeg backend. Build both enabled ABIs with:

```powershell
pwsh -File tools/build_android_single_so.ps1 -Clean
```

The script prepares `vendor/ffmpeg/android-static/<abi>`, links with section garbage collection, hides archive symbols, strips the Release ELF, removes stale FFmpeg `.so` files, and verifies that each ABI directory contains only `libIVideo.so` with no shared `libav*` or `libsw*` dependency. Android requires one ELF per ABI, so `arm64-v8a` and `x86_64` each receive their own single `libIVideo.so`. Pass `-RegenerateBindings` only when the GMIDL or generator configuration changed. If cloning FFmpeg fails because a configured local Git proxy is unavailable, rerun with `-IgnoreGitProxy`; the override applies only to that clone process.

Dynamic Android SDKs under `vendor/ffmpeg/android/<abi>` remain available for development by configuring `IVIDEO_LINK_FFMPEG_STATIC=OFF` and `IVIDEO_BUNDLE_FFMPEG_RUNTIME=ON`.

For Apple targets, the expected layouts are `vendor/ffmpeg/macos/{include,lib}` and `vendor/ffmpeg/ios/{include,lib}`.

For a manual local ARM64 build against a prepared static SDK:

```powershell
cmake --preset android-arm64-release --fresh `
  -DFFMPEG_ROOT=vendor/ffmpeg/android-static/arm64-v8a `
  -DIVIDEO_LINK_FFMPEG_STATIC=ON `
  -DIVIDEO_BUNDLE_FFMPEG_RUNTIME=OFF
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

The player also exposes `open()`, `reopen()`, `play()`, `pause()`, `seek()`, `getState()`, `getDuration()`, `getTimestamp()`, and `getError()`. Its public `state`, `duration`, `timestamp`, `supported`, and `backend` fields are kept in sync with the native extension. Volatile Surfaces are recreated automatically after device or window events invalidate them.

The recommended Windows and Android Release packages embed FFmpeg in the extension binary, so no external FFmpeg DLLs or `.so` files are required. Dynamic FFmpeg linkage remains available for development with `IVIDEO_LINK_FFMPEG_STATIC=OFF`; its runtime files can be staged with `IVIDEO_BUNDLE_FFMPEG_RUNTIME=ON`.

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
