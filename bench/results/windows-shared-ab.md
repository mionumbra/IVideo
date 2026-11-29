# IVideo benchmark: windows-shared-ab

- generated: 2026-10-25T01:14:51.2211525+08:00
- assets: **live** (extension DLL sha256 `7EDF64E9A02B8D17379B061B5DC137F74BD6E2EBCD2557FDBA662AAF645A7FAE`, size 108544 B, built 2026-10-24T23:16:03.0190372+08:00)
- git: `main` @ `c098fddfa0f4c8ff9077b2e2024cddb674c20ac6`
- host: AMD Ryzen 5 3500U with Radeon Vega Mobile Gfx / 4C8T / Todesk Virtual Dispaly Adapter, GameViewer Virtual Display Adapter, MuMu Virtual Display Adapter, AMD Radeon(TM) Vega 8 Graphics / Microsoft Windows 11 家庭版 中文版 10.0.26300
- runner: `C:\Users\User\AppData\Local\GameMakerCLI\cache\runtimes-gms2\runtime-2026.0.0.23\windows\x64\Runner.exe`

## Playback throughput

| mode | streams | game fps | presented fps | measured frames | update avg | update p95 | update p99 | update max | new frames/stream | decode/present | CPU total | CPU % (1 core) | CPU % (machine) | wall |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1080p60-single | 1 | 60.20 | 60.20 | 300 | 644.7 us | 985.0 us | 1.22 ms | 1.56 ms | 300 | 2/1 | 3,468.8 ms | 40.5% | 5.1% | 8,564 ms |
| 1080p60-2way | 2 | 60.20 | 47.36 | 300 | 1.00 ms | 1.97 ms | 2.31 ms | 2.97 ms | 236/236 | 2/1/2/1 | 5,328.1 ms | 60.9% | 7.6% | 8,745 ms |
| 1080p60-4way | 4 | 60.30 | 60.30 | 150 | 2.67 ms | 4.36 ms | 4.82 ms | 5.38 ms | 150/150/150/150 | 2/1/2/1/2/1/2/1 | 11,843.8 ms | 108.7% | 13.6% | 10,900 ms |
| 4k60-single | 1 | FAILED | - | - | - | - | - | - | - | - | - | - | - | - |

_update avg/p95/p99/max and `new frames/stream` are per measured frame; `update avg` is the sum over all players in that frame. `presented fps` = presented video frames / measured wall time (per stream, averaged) - the video decode throughput, distinct from the game-loop fps. `CPU % (1 core)` is Runner.exe CPU time / wall time; `CPU % (machine)` divides that by the logical processor count (`8`)._

## Latency modes

| mode | ops | failures | avg | p50 | p95 | max | CPU total | wall |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |

_open/seek latency CPU includes the polling spin (this runtime has no `sleep()`); compare CPU in those rows only against other runs of the same mode._

