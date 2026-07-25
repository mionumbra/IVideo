# Contributing

Contributions are welcome through GitHub issues and pull requests.

## Development Setup

1. Install GameMaker, CMake 3.25 or newer, a C++20 toolchain, and YoYoGames Extension Generator.
2. Provide an FFmpeg SDK through `FFMPEG_ROOT` or the layout documented in `vendor/ffmpeg/README.md`.
3. Generate bindings with `extgen --config config.json`.
4. Configure and build the native target with a matching CMake preset.
5. Run `pwsh -File tests/smoke.ps1` for Windows changes.

Do not commit generated build output, local SDK payloads, GameMaker caches, or credentials.

Keep public API changes in `api.gmidl`. Generated code under `code_gen` and generated GML wrappers are not source-of-truth files.

## Pull Requests

- Keep changes focused and explain behavioral or ABI effects.
- Add or update tests for observable behavior changes.
- Verify every platform you claim to support.
- Preserve the synchronous GameMaker buffer boundary and do not retain borrowed GameMaker buffers after a native call returns.
