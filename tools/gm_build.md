# GameMaker build + run on this machine (Windows, GameMaker LTS 2026, gm-cli 2.4.1)

Status: verified working 2026-10-24 on `project/IVideo.yyp`:
`gm-cli compile` exits 0, and a run prints `IVIDEO_TEST_PASS handles=1,2
size=320x180 serial=1 timestamp=0.03` followed by `Game exited`.

Use the wrapper — it encodes every machine-specific workaround below:

```powershell
# compile only
powershell -File tools/gm_build.ps1 -Action compile -Project project\IVideo.yyp -Verbose

# compile + run through Igor (game debug output is streamed to stdout)
powershell -File tools/gm_build.ps1 -Action run -Project project\IVideo.yyp `
    -Env @{ IVIDEO_TEST_AUTO_EXIT = "1" }

# compile once, then launch the built .win with Runner.exe directly (fast path:
# ~1 s per run, no Igor recompile; used by the benchmark harness)
powershell -File tools/gm_build.ps1 -Action runner -Project project\IVideo.yyp `
    -Env @{ IVIDEO_TEST_AUTO_EXIT = "1" }
```

The script exits with the build/run exit code and echoes all captured output.
Add `-LogPath out\gm_build.log` to persist it. `-CacheDir` and `-Env` are passed
through (extra env vars reach the game process).

## Exact commands (no wrapper)

```powershell
$env:HTTP_PROXY                   = 'http://127.0.0.1:7897'
$env:HTTPS_PROXY                  = 'http://127.0.0.1:7897'
$env:NO_PROXY                     = 'localhost,127.0.0.1'
$env:GAMEMAKER_CLI_LICENSE        = 'C:\Users\User\AppData\Roaming\GameMakerStudio2-LTS2026\mionumbra_5040708\licence.plist'
$env:IVIDEO_TEST_AUTO_EXIT        = '1'

Set-Location project
gm-cli compile "IVideo.yyp" --target=windows --runtime=vm --verbose
gm-cli run     "IVideo.yyp" --target=windows --runtime=vm --verbose
```

Output data appears in `project\.gmcache\build-gms2-windows-VM\output\`:
`IVideo.win`, `IVideo.dll`, `smoke.mp4`, `options.ini`.

Fast repeat runs without Igor:

```powershell
$runner = "$env:LOCALAPPDATA\GameMakerCLI\cache\runtimes-gms2\runtime-2026.0.0.23\Windows\x64\Runner.exe"
$output = "D:\Users\User\Documents\gml_ext\IVideo\project\.gmcache\build-gms2-windows-VM\output"
Push-Location $output
& $runner -jsonErrors -game "$output\IVideo.win"
Pop-Location
```

`show_debug_message()` text (including `IVIDEO_TEST_PASS`) arrives on stdout.

## Why each piece is needed

1. **Proxy for gm-cli's npm/gmpm traffic.** gm-cli 2.4.1 installs
   `@gm-tools/project-tool-win-x64` and friends from `https://gmpm.gamemaker.io`.
   Without `HTTP(S)_PROXY` the npm fetch for the Opera-hosted fallback returns
   HTTP 451. The machine's system proxy is `http://127.0.0.1:7897`, so set
   `HTTP_PROXY`/`HTTPS_PROXY`/`NO_PROXY` for the process. Once the caches are
   seeded no network access is strictly required.
2. **License.** gm-cli needs a `.plist` licence. The machine's is at
   `%APPDATA%\GameMakerStudio2-LTS2026\mionumbra_5040708\licence.plist`; pass it
   with `--license`, `GAMEMAKER_CLI_LICENSE`, or let `gm_build.ps1` find it.
3. **Igor cache.** gm-cli downloads Igor from `gms.yoyogames.com`, which answers
   HTTP 451 from this network. Copy the Igor that ships with the installed
   runtime instead:
   `C:\ProgramData\GameMakerStudio2-LTS2026\Cache\runtimes\runtime-2026.0.0.23\bin\igor\windows\x64\`
   (`Igor.exe`, `Igor.dll`, `Igor.dll.config`) into
   - `%LOCALAPPDATA%\GameMakerCLI\cache\igor\windows\x64\` (shared cache), and
   - `<project>\.gmcache\igor\windows\x64\` (gm-cli uses a per-project local cache).
   `gm_build.ps1` seeds both automatically.
4. **Runtime cache.** gm-cli uses
   `%LOCALAPPDATA%\GameMakerCLI\cache\runtimes-gms2\runtime-2026.0.0.23`
   (already present; `receipt.json` lists `windows`, so "Install runtime" is a no-op).
5. **ProjectTool shim (self-healing).** The real 42 MB
   `<project>\.gmcache\project-tool\node_modules\@gm-tools\project-tool-win-x64\ProjectTool.exe`
   fails in this environment inside `IProjectFormatExtensions.LoadEx` with a
   `System.IO.Path.GetTempFileName`-related exception, which aborts
   `ProjectTool PREFABS RESTORE` and the whole gm-cli build. This repo uses no
   prefabs, so `gm_build.ps1` keeps the real binary as `ProjectTool.real.exe`,
   compiles a tiny Roslyn C# `ProjectTool.exe` shim (returns success and prints
   "ProjectTool shim: prefab restore skipped (no prefabs in this project)") and
   retries gm-cli once if a fresh tool download ever overwrites it. This makes a
   clean `%LOCALAPPDATA%\GameMakerCLI\cache` + fresh `<project>\.gmcache` work
   without manual steps. The shim does not affect asset compilation: Igor still
   receives `-projectool <shim>` and GMAssetCompiler loads the `.yyp` itself.
6. **FFmpeg runtime DLLs (dev-only!).** `project\extensions\IVideo\IVideo.yy` only
   lists `IVideo.dll` as a ProxyFile, so Igor does not copy the extension's
   shared FFmpeg DLLs (`avcodec-60.dll`, `avformat-60.dll`, `avutil-58.dll`,
   `swscale-7.dll`, `swresample-4.dll`) next to the `.win`. Without them the
   Runner logs
   `LoadLibraryW("...\IVideo.dll") failed with error code 87 ("The parameter is incorrect.")`
   and every `IVideoPlayer` open fails (`IVIDEO_TEST_FAIL invalid handles`).
   The wrapper copies those DLLs into the output folder after compiling. Release
   builds link FFmpeg statically, so this disappears for shipped builds — do not
   edit the generated `IVideo.yy` just to work around it.

## Known-good tool versions

* gm-cli 2.4.1 (`D:\node.js\node_global\node_modules\@gamemaker\gm-cli`)
* GameMaker runtime 2026.0.0.23 (LTS)
* Igor / ProjectTool 2026.0.176
* Node.js 24.x (gm-cli requirement)
* Build: CMake VS 18 2026 generator, toolset v145, `out/build/base` (Release)

## Troubleshooting

| Symptom | Cause / fix |
| --- | --- |
| `Failed to restore project ... Path.GetTempFileName` | real ProjectTool broken here; keep the 4 KB prefab-skip shim in `.gmcache\project-tool\...` |
| `Downloading Igor ... 451` | seed the Igor cache (step 3) |
| `npm ... 451 opera.com` | proxy env vars missing (step 1) |
| `IVIDEO_TEST_FAIL invalid handles` + `LoadLibraryW ... error code 87` | FFmpeg runtime DLLs missing next to the `.win` (step 6) |
| `game exited` but pass line missing | `IVIDEO_TEST_AUTO_EXIT=1` not set, or the game window is hidden behind other windows; check stdout log |

Benchmarks use the same route: `tests/bench.ps1` compiles
`bench/project/IVideoBench.yyp` with this script's recipe and then reuses the
built `.win` with `Runner.exe` directly for every mode.
