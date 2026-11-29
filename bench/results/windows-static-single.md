# IVideo benchmark: windows-static-single

- generated: 2026-10-25T01:12:54.6326813+08:00
- assets: **live** (extension DLL sha256 `ACA1583A2B8F5ADA40AF281A001DC9C82E1BC1AF8B705EC2678AA4E1098C7AF1`, size 4898304 B, built 2026-10-25T01:07:41.7345219+08:00)
- git: `main` @ `c098fddfa0f4c8ff9077b2e2024cddb674c20ac6`
- host: AMD Ryzen 5 3500U with Radeon Vega Mobile Gfx / 4C8T / Todesk Virtual Dispaly Adapter, GameViewer Virtual Display Adapter, MuMu Virtual Display Adapter, AMD Radeon(TM) Vega 8 Graphics / Microsoft Windows 11 家庭版 中文版 10.0.26300
- runner: `C:\Users\User\AppData\Local\GameMakerCLI\cache\runtimes-gms2\runtime-2026.0.0.23\windows\x64\Runner.exe`

## Playback throughput

| mode | streams | game fps | presented fps | measured frames | update avg | update p95 | update p99 | update max | new frames/stream | decode/present | CPU total | CPU % (1 core) | CPU % (machine) | wall |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1080p60-single | 1 | 60.19 | 56.58 | 300 | 520.5 us | 813.0 us | 1.02 ms | 1.23 ms | 282 | 2/1 | 2,890.6 ms | 34.2% | 4.3% | 8,449 ms |
| 1080p60-2way | 2 | 60.19 | 49.55 | 300 | 1.06 ms | 2.08 ms | 2.52 ms | 2.87 ms | 247/247 | 2/1/2/1 | 5,546.9 ms | 62.3% | 7.8% | 8,909 ms |
| 1080p60-4way | 4 | 60.41 | 58.00 | 150 | 2.00 ms | 3.58 ms | 4.49 ms | 5.52 ms | 144/144/144/144 | 2/1/2/1/2/1/2/1 | 11,437.5 ms | 99.8% | 12.5% | 11,458 ms |
| 4k60-single | 1 | 60.50 | 54.95 | 120 | 868.0 us | 1.41 ms | 1.99 ms | 2.42 ms | 109 | 2/1 | 5,156.2 ms | 41.7% | 5.2% | 12,373 ms |

_update avg/p95/p99/max and `new frames/stream` are per measured frame; `update avg` is the sum over all players in that frame. `presented fps` = presented video frames / measured wall time (per stream, averaged) - the video decode throughput, distinct from the game-loop fps. `CPU % (1 core)` is Runner.exe CPU time / wall time; `CPU % (machine)` divides that by the logical processor count (`8`)._

## Latency modes

| mode | ops | failures | avg | p50 | p95 | max | CPU total | wall |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| open | 20 | 0 | 1,017.76 ms | 938.09 ms | 1,323.33 ms | 1,396.82 ms | 26,296.9 ms | 15,613 ms |
| seek | 5 | 0 | 1,137.75 ms | 1,082.58 ms | 1,204.84 ms | 1,411.70 ms | 12,093.8 ms | 7,774 ms |

_open/seek latency CPU includes the polling spin (this runtime has no `sleep()`); compare CPU in those rows only against other runs of the same mode._

