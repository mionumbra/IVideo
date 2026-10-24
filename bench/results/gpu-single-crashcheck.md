# IVideo benchmark: gpu-single-crashcheck

- generated: 2026-10-24T23:08:53.0228530+08:00
- assets: **live** (extension DLL sha256 `E2185B0304B5B65E1BA64CB93F41F62B26FCB7910CAA85B1BC6998B3CC0AD764`, size 105984 B, built 2026-10-24T23:06:20.0761636+08:00)
- git: `main` @ `e208d54a0b43e9e738478861fd62280f4cd38af4`
- host: AMD Ryzen 5 3500U with Radeon Vega Mobile Gfx / 4C8T / Todesk Virtual Dispaly Adapter, GameViewer Virtual Display Adapter, MuMu Virtual Display Adapter, AMD Radeon(TM) Vega 8 Graphics / Microsoft Windows 11 家庭版 中文版 10.0.26300
- runner: `C:\Users\User\AppData\Local\GameMakerCLI\cache\runtimes-gms2\runtime-2026.0.0.23\windows\x64\Runner.exe`

## Playback throughput

| mode | streams | game fps | presented fps | measured frames | update avg | update p95 | update p99 | update max | new frames/stream | decode/present | CPU total | CPU % (1 core) | CPU % (machine) | wall |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1080p60-single | 1 | 60.18 | 60.18 | 300 | 586.5 us | 935.0 us | 1.21 ms | 1.77 ms | 300 | 2/1 | 3,140.6 ms | 37.1% | 4.6% | 8,458 ms |

_update avg/p95/p99/max and `new frames/stream` are per measured frame; `update avg` is the sum over all players in that frame. `presented fps` = presented video frames / measured wall time (per stream, averaged) - the video decode throughput, distinct from the game-loop fps. `CPU % (1 core)` is Runner.exe CPU time / wall time; `CPU % (machine)` divides that by the logical processor count (`8`)._

## Latency modes

| mode | ops | failures | avg | p50 | p95 | max | CPU total | wall |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |

_open/seek latency CPU includes the polling spin (this runtime has no `sleep()`); compare CPU in those rows only against other runs of the same mode._

