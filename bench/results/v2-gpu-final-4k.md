# IVideo benchmark: v2-gpu-final-4k

- generated: 2026-10-24T23:37:13.9693911+08:00
- assets: **live** (extension DLL sha256 `7EDF64E9A02B8D17379B061B5DC137F74BD6E2EBCD2557FDBA662AAF645A7FAE`, size 108544 B, built 2026-10-24T23:16:03.0190372+08:00)
- git: `main` @ `e208d54a0b43e9e738478861fd62280f4cd38af4`
- host: AMD Ryzen 5 3500U with Radeon Vega Mobile Gfx / 4C8T / Todesk Virtual Dispaly Adapter, GameViewer Virtual Display Adapter, MuMu Virtual Display Adapter, AMD Radeon(TM) Vega 8 Graphics / Microsoft Windows 11 家庭版 中文版 10.0.26300
- runner: `C:\Users\User\AppData\Local\GameMakerCLI\cache\runtimes-gms2\runtime-2026.0.0.23\windows\x64\Runner.exe`

## Playback throughput

| mode | streams | game fps | presented fps | measured frames | update avg | update p95 | update p99 | update max | new frames/stream | decode/present | CPU total | CPU % (1 core) | CPU % (machine) | wall |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 4k60-single | 1 | 60.45 | 57.94 | 120 | 643.0 us | 964.0 us | 1.09 ms | 1.15 ms | 115 | 2/1 | 2,250.0 ms | 45.2% | 5.7% | 4,976 ms |

_update avg/p95/p99/max and `new frames/stream` are per measured frame; `update avg` is the sum over all players in that frame. `presented fps` = presented video frames / measured wall time (per stream, averaged) - the video decode throughput, distinct from the game-loop fps. `CPU % (1 core)` is Runner.exe CPU time / wall time; `CPU % (machine)` divides that by the logical processor count (`8`)._

## Latency modes

| mode | ops | failures | avg | p50 | p95 | max | CPU total | wall |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |

_open/seek latency CPU includes the polling spin (this runtime has no `sleep()`); compare CPU in those rows only against other runs of the same mode._

