# IVideo benchmark comparison

- before: `baseline-pre-refactor.json` (10/24/2026 22:54:26)
- after:  `v2-gpu-provisional.json` (10/24/2026 22:56:34)
- before assets: baseline / DLL `9B21362C0428E94FA7BC67B121B182A57A62DEE960BA9E0FBA9DEE175BA02CD6`
- after assets:  live / DLL `6DBFB449AB71639B6E84624753745C58C2CA602EA5D4C95EAB2E3B5DB2A8691F`
- host: AMD Ryzen 5 3500U with Radeon Vega Mobile Gfx (4C/8T)

## Playback modes

| mode | update avg before | update avg after | update speed-up | update p95 before | update p95 after | presented fps before | presented fps after | game fps before | game fps after | CPU before (1 core) | CPU after (1 core) |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1080p60-single | 5.31 ms | 659.1 us | 8.06x faster | 7.71 ms | 1.19 ms | 54.37 | 56.80 | 60.19 | 60.21 | 176.7% | 46.5% |
| 1080p60-2way | 10.36 ms | 866.3 us | 11.96x faster | 18.02 ms | 1.52 ms | 39.79 | 60.19 | 59.39 | 60.19 | 260.5% | 92.6% |
| 1080p60-4way | 50.32 ms | 2.75 ms | 18.30x faster | 62.73 ms | 4.46 ms | 18.80 | 58.85 | 18.80 | 60.36 | 438.8% | 105.5% |
| 4k60-single | 4.65 ms | 924.4 us | 5.03x faster | 24.10 ms | 1.41 ms | 12.04 | 60.48 | 57.79 | 60.48 | 121.0% | 54.4% |

## Latency modes

| mode | before avg | after avg | speed-up | before p95 | after p95 | before failures | after failures |
| --- | --- | --- | --- | --- | --- | --- | --- |
| open | - | - | - | - | - | - | - |
| seek | 519.52 ms | 1,529.40 ms | 0.34x faster | 386.66 ms | 1,612.48 ms | 3 | 1 |

_update avg = total per-frame main-thread cost of all players (sum of `update()` call times). presented fps = presented video frames / measured wall time. CPU% is Runner.exe CPU / wall on one core._

