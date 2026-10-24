# GPU seek stall analysis (GPU window 2026-10-24 23:08, single player)

DLL under test: sha256 `E2185B0304B5B65E1BA64CB93F41F62B26FCB7910CAA85B1BC6998B3CC0AD764`
(105984 B, built 23:06:20). Media: `bench/media/1080p24_60s.mp4` (h264 1080p24).
Mode: `tests/bench.ps1 -Tag gpu-seek-isolation -Modes seek -EnvVars "IVIDEO_DEBUG_LOG=1"`
(GPU path: decode=D3D11VA, present=SurfaceGPU, hardware=1).

## Measured seek latency (GML side)

5/5 ops succeeded, 0 failures:

| metric | value |
| --- | --- |
| avg | 1117.20 ms |
| p50 | 940.13 ms |
| p95 | 1258.63 ms |
| max | 1628.62 ms |

## Native log evidence (%TEMP%\ivideo-abi.log)

Six catch-up events = 1 initial `update(2.0, true)` after open + 5 measured seeks
(targets 1.0, 3.5, 6.0, 8.5, 11.0 s).

| target pts | dropped frames | catch-up total | demuxSeek | flush | sendCalls | maxSend |
| --- | --- | --- | --- | --- | --- | --- |
| 2.000 (initial) | 48 | 776.0 ms | 0.04 ms | 6.15 ms | 59 | 681.73 ms |
| 1.000 | 24 | 856.0 ms | 0.02 ms | 9.51 ms | 35 | 794.05 ms |
| 3.500 | 84 | 886.0 ms | 0.02 ms | 6.63 ms | 95 | 708.05 ms |
| 6.000 | 144 | 931.0 ms | 0.06 ms | 8.55 ms | 155 | 635.83 ms |
| 8.500 | 204 | 1250.0 ms | 0.03 ms | 7.68 ms | 215 | 822.58 ms |
| 11.000 | 14 | 855.0 ms | 0.03 ms | 8.22 ms | 25 | 812.84 ms |

* `receiveCalls` 65-635, every receive instant (maxReceive <= 0.06 ms).
* Every catch-up contains exactly one blocking `avcodec_send_packet` of
  635.83-822.58 ms (`slow send_packet during seek catch-up: <ms> result=0`).
* `demuxSeek` 0.02-0.06 ms and `flush` 6.15-9.51 ms are negligible.

## Conclusion

The seek latency is **not** demux/seek math and **not** GML polling: it is one
blocking hardware-decoder `send_packet` per flush during catch-up. It reproduces
with a single player (no contention with a second decoder), so it is per-decoder.

Most likely cause: D3D11VA output-pool starvation — decoded NV12 textures are
still referenced/held (last presented frame + player queue) while catch-up drops
frames, so `avcodec_send_packet`/the decoder blocks waiting for a free output
surface until GPU submission/consumer progress. Suggested probes for
native-core/gpu-backend:

1. Larger D3D11VA decoder surface pool (extra_hw_frames) / release dropped
   frames immediately (unref before next send).
2. Check whether the player retains references to dropped frames' textures
   during catch-up, and whether `avcodec_flush_buffers` + D3D11VA leaves
   textures pending.
3. Compare with decode_backend=Software (forced CPU) seek latency on the same
   media/mode via `IVIDEO_TEST_FORCE_CPU=1` — if the ~0.7 s stall vanishes,
   it is hardware-pool specific.
