# IVideo benchmark: baseline-pre-refactor

- generated: 2026-10-24T22:54:26.7646056+08:00
- assets: **baseline** (extension DLL sha256 `9B21362C0428E94FA7BC67B121B182A57A62DEE960BA9E0FBA9DEE175BA02CD6`, size 57856 B, built 2026-10-24T22:12:33.8116607+08:00)
- git: `main` @ `e208d54a0b43e9e738478861fd62280f4cd38af4`
- host: AMD Ryzen 5 3500U with Radeon Vega Mobile Gfx / 4C8T / Todesk Virtual Dispaly Adapter, GameViewer Virtual Display Adapter, MuMu Virtual Display Adapter, AMD Radeon(TM) Vega 8 Graphics / Microsoft Windows 11 家庭版 中文版 10.0.26300
- runner: `C:\Users\User\AppData\Local\GameMakerCLI\cache\runtimes-gms2\runtime-2026.0.0.23\windows\x64\Runner.exe`

## Playback throughput

| mode | streams | game fps | presented fps | measured frames | update avg | update p95 | update p99 | update max | new frames/stream | decode/present | CPU total | CPU % (1 core) | CPU % (machine) | wall |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1080p60-single | 1 | 60.19 | 54.37 | 300 | 5.31 ms | 7.71 ms | 8.73 ms | 9.65 ms | 271 | -/- | 11,984.4 ms | 176.7% | 22.1% | 6,784 ms |
| 1080p60-2way | 2 | 59.39 | 39.78 | 300 | 10.36 ms | 18.02 ms | 20.69 ms | 21.84 ms | 219/183 | -/-/-/- | 19,359.4 ms | 260.5% | 32.6% | 7,431 ms |
| 1080p60-4way | 4 | 18.80 | 18.80 | 150 | 50.32 ms | 62.73 ms | 63.96 ms | 68.33 ms | 150/150/150/150 | -/-/-/-/-/-/-/- | 56,734.4 ms | 438.8% | 54.9% | 12,929 ms |
| 4k60-single | 1 | 57.79 | 12.04 | 120 | 4.65 ms | 24.10 ms | 26.82 ms | 32.34 ms | 25 | -/- | 5,531.2 ms | 121.0% | 15.1% | 4,571 ms |

_update avg/p95/p99/max and `new frames/stream` are per measured frame; `update avg` is the sum over all players in that frame. `presented fps` = presented video frames / measured wall time (per stream, averaged) - the video decode throughput, distinct from the game-loop fps. `CPU % (1 core)` is Runner.exe CPU time / wall time; `CPU % (machine)` divides that by the logical processor count (`8`)._

## Latency modes

| mode | ops | failures | avg | p50 | p95 | max | CPU total | wall |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| open | 20 | 0 | 113.02 ms | 101.42 ms | 144.18 ms | 187.98 ms | 5,500.0 ms | 4,088 ms |
| seek | 5 | 3 | 519.52 ms | 386.66 ms | 386.66 ms | 652.38 ms | 14,406.2 ms | 8,560 ms |

_open/seek latency CPU includes the polling spin (this runtime has no `sleep()`); compare CPU in those rows only against other runs of the same mode._

