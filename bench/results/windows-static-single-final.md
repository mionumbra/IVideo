# IVideo benchmark: windows-static-single-final

- generated: 2026-10-25T02:54:31.0126443+08:00
- assets: **live** (extension DLL sha256 `2AF01790BC3A932415F96633CE2573D4208BE233908CD68EC45590CE8C5339AE`, size 4898304 B, built 2026-10-25T02:50:58.2544512+08:00)
- git: `main` @ `c098fddfa0f4c8ff9077b2e2024cddb674c20ac6`
- host: AMD Ryzen 5 3500U with Radeon Vega Mobile Gfx / 4C8T / Todesk Virtual Dispaly Adapter, GameViewer Virtual Display Adapter, MuMu Virtual Display Adapter, AMD Radeon(TM) Vega 8 Graphics / Microsoft Windows 11 家庭版 中文版 10.0.26300
- runner: `C:\Users\User\AppData\Local\GameMakerCLI\cache\runtimes-gms2\runtime-2026.0.0.23\windows\x64\Runner.exe`

## Playback throughput

| mode | streams | game fps | presented fps | measured frames | update avg | update p95 | update p99 | update max | new frames/stream | decode/present | CPU total | CPU % (1 core) | CPU % (machine) | wall |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1080p60-single | 1 | 59.63 | 59.43 | 300 | 655.8 us | 1.12 ms | 1.51 ms | 1.91 ms | 299 | 2/1 | 3,312.5 ms | 41.3% | 5.2% | 8,018 ms |
| 4k60-single | 1 | 60.51 | 60.51 | 120 | 763.4 us | 1.11 ms | 1.20 ms | 2.01 ms | 120 | 2/1 | 2,515.6 ms | 47.8% | 6.0% | 5,265 ms |

_update avg/p95/p99/max and `new frames/stream` are per measured frame; `update avg` is the sum over all players in that frame. `presented fps` = presented video frames / measured wall time (per stream, averaged) - the video decode throughput, distinct from the game-loop fps. `CPU % (1 core)` is Runner.exe CPU time / wall time; `CPU % (machine)` divides that by the logical processor count (`8`)._

## Latency modes

| mode | ops | failures | avg | p50 | p95 | max | CPU total | wall |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |

_open/seek latency CPU includes the polling spin (this runtime has no `sleep()`); compare CPU in those rows only against other runs of the same mode._

