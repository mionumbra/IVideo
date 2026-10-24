# Seek A/B matrix (single-player seek mode, IVIDEO_DEBUG_LOG=1)

DLL: 108544 B, built 23:16:03, sha256 `7EDF64E9A02B8D17379B061B5DC137F74BD6E2EBCD2557FDBA662AAF645A7FAE`. Per native-core this is the LAST build and it already contains the `IVIDEO_SEEK_NO_FLUSH=1` / `IVIDEO_SEEK_FLUSH=0` knob (the 23:16 rebuild added it); there is no newer DLL (the follow-up hw-only safety guard was cancelled on wrap-up, so the no-flush path has no safety net in this binary). The no-flush variant was not measured here (matrix completed before Lead's no-flush request and work was frozen after).

Each run: 1 player, media 1080p24_60s.mp4, 5 measured seeks (targets 1/3.5/6/8.5/11 s), GPU path (D3D11VA/SurfaceGPU), 0 failures in every variant.

| variant | seek avg ms | p50 ms | p95 ms | max ms | max firstSend ms | max codecFlush ms | open first= ms | persistentPool |
| --- | --- | --- | --- | --- | --- | --- | --- | --- |
| mtprotect0 | 849.8 | 860.3 | 910.8 | 1112.3 | 707.3 | 1.88 | 624.8 | 0 |
| extra8 | 865.2 | 827.6 | 892.7 | 1131.3 | 780.1 | 1.99 | 646.2 | 0 |
| pool16 | 874.3 | 865.7 | 967.5 | 1099 | 706.4 | 1.97 | 643.2 | 0 |
| queue3 | 953.1 | 950.3 | 1057.2 | 1309.6 | 670.2 | 2.08 | 635 | 0 |
| pool24 | 981.4 | 917.1 | 1114.4 | 1306.5 | 761.2 | 2.37 | 645.1 | 0 |
| drain1 | 986.8 | 968.4 | 1043.3 | 1392.4 | 690 | 2.2 | 603.4 | 0 |
| extra16 | 1141.1 | 1173.9 | 1182 | 1650.6 | 868.6 | 2.47 | 760.7 | 0 |
| default | 1171 | 1177.8 | 1201 | 1617.3 | 881.2 | 2 | 793.8 | 0 |

Notes:

* avcodec `flush` itself measures 1.3-2.5 ms (`avformatFlush`/`codecFlush` split); the 0.6-0.9 s stall is attributed by the new instrumentation to the FIRST `avcodec_send_packet` after the flush (`firstSend` == `maxSend` in every catch-up line), not to the flush call.
* `persistentPool` logged 0 for every run including `IVIDEO_HW_FRAMES_POOL=16/24`. Per native-core this is a real bug in that diagnostic variant, not env plumbing: the pool24/pool16 logs contain `decoder: hw frames pool init failed result=-1313558101` (= AVERROR_UNKNOWN 0x4E4B4E55) from `av_hwframe_ctx_init`; the D3D11VA `sw_format` was set from `pix_fmt` (yuv420p) instead of a DXGI-mappable NV12 mapping, so the persistent pool never activated. Consequence: the pool16/pool24 rows are effectively identical to the lazy-pool path, so "pool size doesn't matter" is unproven for a correctly-initialised persistent pool (revisit with yuv420p->NV12 / yuv420p10->P010 mapping if ever re-tested).
* The open path shows the same first-IDR stall (`decoder open ok ... first=624.8-793.8 ms`), so the cost is not seek-specific but the first hardware `send_packet`/session after a flush; variants stay within laptop noise and none removes it.
* Spread between variants (~850 ms best vs ~1170 ms default) is within the run-to-run noise seen on this laptop for seek (baseline v1 measured 519 ms / 113-187 ms open earlier; different code paths). None of these variants removes the ~0.6-0.9 s hw send_packet stall. gpu-backend's standalone reproduction and native-core agree: the only thing that removes it is skipping `avcodec_flush_buffers` entirely (~1.5 ms, correct PTS), kept as an explicit opt-in known-limitation knob (`IVIDEO_SEEK_NO_FLUSH=1`) rather than default.
* Teardown check on the same DLL: 1080p60-single 300/300 frames, exit 0, no crash; open mode 20/20 ops avg 574.73 ms, exit 0, no crash (the earlier 0xC0000005 access violations did not reproduce).

