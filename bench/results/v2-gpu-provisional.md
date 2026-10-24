# IVideo benchmark: v2-cpu

- generated: 2026-10-24T22:56:34.2656089+08:00
- assets: **live** (extension DLL sha256 `6DBFB449AB71639B6E84624753745C58C2CA602EA5D4C95EAB2E3B5DB2A8691F`, size 94720 B, built 2026-10-24T22:55:39.5734096+08:00)
- git: `main` @ `e208d54a0b43e9e738478861fd62280f4cd38af4`
- host: AMD Ryzen 5 3500U with Radeon Vega Mobile Gfx / 4C8T / Todesk Virtual Dispaly Adapter, GameViewer Virtual Display Adapter, MuMu Virtual Display Adapter, AMD Radeon(TM) Vega 8 Graphics / Microsoft Windows 11 家庭版 中文版 10.0.26300
- runner: `C:\Users\User\AppData\Local\GameMakerCLI\cache\runtimes-gms2\runtime-2026.0.0.23\windows\x64\Runner.exe`

## Playback throughput

| mode | streams | game fps | presented fps | measured frames | update avg | update p95 | update p99 | update max | new frames/stream | decode/present | CPU total | CPU % (1 core) | CPU % (machine) | wall |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1080p60-single | 1 | 60.21 | 56.80 | 300 | 659.1 us | 1.19 ms | 1.49 ms | 2.15 ms | 283 | 2/1 | 3,921.9 ms | 46.5% | 5.8% | 8,436 ms |
| 1080p60-2way | 2 | 60.19 | 60.19 | 300 | 866.3 us | 1.52 ms | 1.81 ms | 2.26 ms | 300/300 | 2/1/2/1 | 10,156.2 ms | 92.6% | 11.6% | 10,969 ms |
| 1080p60-4way | 4 | 60.36 | 58.86 | 150 | 2.75 ms | 4.46 ms | 4.82 ms | 5.70 ms | 147/147/146/145 | 2/1/2/1/2/1/2/1 | 11,921.9 ms | 105.5% | 13.2% | 11,297 ms |
| 4k60-single | 1 | 60.48 | 60.48 | 120 | 924.4 us | 1.41 ms | 1.74 ms | 2.24 ms | 120 | 2/1 | 4,031.2 ms | 54.4% | 6.8% | 7,415 ms |

_update avg/p95/p99/max and `new frames/stream` are per measured frame; `update avg` is the sum over all players in that frame. `presented fps` = presented video frames / measured wall time (per stream, averaged) - the video decode throughput, distinct from the game-loop fps. `CPU % (1 core)` is Runner.exe CPU time / wall time; `CPU % (machine)` divides that by the logical processor count (`8`)._

## Latency modes

| mode | ops | failures | avg | p50 | p95 | max | CPU total | wall |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| open | - | FAILED | - | - | - | - | - | - |
| seek | 5 | 1 | 1,529.40 ms | 1,524.73 ms | 1,612.48 ms | 1,934.99 ms | 17,296.9 ms | 10,288 ms |

_open/seek latency CPU includes the polling spin (this runtime has no `sleep()`); compare CPU in those rows only against other runs of the same mode._

