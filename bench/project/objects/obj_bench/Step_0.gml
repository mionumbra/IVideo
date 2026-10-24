/// @description IVideoBench step: drive the mode state machine and record timings.

if (bench_done) exit;

if (bench_error != "") {
    if (bench_phase != "failed") {
        bench_phase = "failed";
        bench_emit();
        bench_done = true;
        if (bench_auto_exit) game_end();
    };
    exit;
};

if (bench_phase == "probe_done") {
    bench_emit();
    bench_done = true;
    if (bench_auto_exit) game_end();
    exit;
};

// ---- open latency mode ---------------------------------------------------
if (bench_mode == "open") {
    if (bench_open_phase == "next") {
        if ((bench_open_index >= bench_open_total) || ((get_timer() - bench_measure_start_timer) > 15000000)) {
            bench_emit();
            bench_done = true;
            if (bench_auto_exit) game_end();
            exit;
        };
        show_debug_message("IVIDEO_BENCH_PROGRESS mode=open op=" + string(bench_open_index + 1) + "/" + string(bench_open_total));
        bench_progress_text = "mode=open op=" + string(bench_open_index + 1) + "/" + string(bench_open_total);
        bench_open_t0 = get_timer();
        bench_open_player = new IVideoPlayer(bench_media);
        if (bench_open_player.handle <= 0) {
            array_push(bench_failures, "open " + string(bench_open_index) + " failed: " + bench_open_player.getError());
            bench_open_failures++;
            bench_open_index++;
        } else {
            bench_open_phase = "wait";
        };
    } else if (bench_open_phase == "wait") {
        // No sleep() in this runtime: spin until the first frame is ready. The
        // open latency measurement is exact; the CPU for this mode includes the
        // polling spin, so compare open-mode CPU only across runs.
        var _deadline = bench_open_t0 + 10000000;
        var _ready = false;
        while (get_timer() < _deadline) {
            if (bench_open_player.ready()) {
                _ready = true;
                break;
            };
            bench_open_player.update(0, true);
        };
        if (_ready) {
            array_push(bench_open_us, get_timer() - bench_open_t0);
        } else {
            array_push(bench_failures, "open " + string(bench_open_index) + " timed out");
            bench_open_failures++;
        };
        bench_open_player.close();
        bench_open_player = -1;
        bench_open_index++;
        bench_open_phase = "next";
    };
    exit;
};

// ---- seek latency mode ---------------------------------------------------
if (bench_mode == "seek") {
    if (bench_seek_phase == "seek_open") {
        var _open_deadline = get_timer() + 30000000;
        var _ready = false;
        while (get_timer() < _open_deadline) {
            if (bench_seek_player.ready()) {
                _ready = true;
                break;
            };
            bench_seek_player.update(0, true);
        };
        if (_ready) {
            bench_seek_player.update(2.0, true);
            bench_measure_start_timer = get_timer();
            bench_seek_index = 0;
            bench_seek_phase = "seek_next";
        } else {
            bench_error = "seek player never became ready";
        };
        exit;
    };
    if (bench_seek_phase == "seek_next") {
        if ((bench_seek_index >= bench_seek_total) || ((get_timer() - bench_measure_start_timer) > 15000000)) {
            show_debug_message("IVIDEO_BENCH_PROGRESS mode=seek finished ops=" + string(bench_seek_index));
            bench_emit();
            bench_done = true;
            if (bench_auto_exit) game_end();
            exit;
        };
        var _target = bench_seek_targets[bench_seek_index];
        show_debug_message("IVIDEO_BENCH_PROGRESS mode=seek op=" + string(bench_seek_index + 1) + "/" + string(bench_seek_total) + " target=" + string(_target));
        bench_progress_text = "mode=seek op=" + string(bench_seek_index + 1) + "/" + string(bench_seek_total) + " target=" + string_format(_target, 1, 2);
        bench_seek_t0 = get_timer();
        if (!bench_seek_player.seek(_target)) {
            array_push(bench_failures, "seek " + string(bench_seek_index) + " to " + string(_target) + " rejected");
            bench_seek_failures++;
            bench_seek_index++;
        } else {
            bench_seek_phase = "seek_wait";
        };
        exit;
    };
    if (bench_seek_phase == "seek_wait") {
        var _target2 = bench_seek_targets[bench_seek_index];
        var _seek_deadline = bench_seek_t0 + 2000000;
        var _hit = false;
        var _last_ts = -1;
        while (get_timer() < _seek_deadline) {
            bench_seek_player.update(_target2, true);
            var _ts = bench_seek_player.getTimestamp();
            _last_ts = _ts;
            if ((_ts >= 0) && (_ts >= _target2 - 0.05)) {
                _hit = true;
                break;
            };
        };
        if (_hit) {
            array_push(bench_seek_us, get_timer() - bench_seek_t0);
            show_debug_message("IVIDEO_BENCH_PROGRESS mode=seek op=" + string(bench_seek_index + 1) + " hit_us=" + string(get_timer() - bench_seek_t0));
        } else {
            array_push(bench_failures, "seek " + string(bench_seek_index) + " timed out (ts=" + string(_last_ts) + ")");
            bench_seek_failures++;
            show_debug_message("IVIDEO_BENCH_PROGRESS mode=seek op=" + string(bench_seek_index + 1) + " TIMEOUT last_ts=" + string(_last_ts));
        };
        bench_seek_index++;
        bench_seek_phase = "seek_next";
        exit;
    };
    exit;
};

// ---- playback throughput modes ------------------------------------------
if ((bench_phase != "warmup") && (bench_phase != "measuring")) exit;

var _now = get_timer();
var _dt_us = _now - bench_last_timer;
bench_last_timer = _now;
bench_clock += _dt_us / 1000000;

var _all_ready = true;
for (var _i = 0; _i < bench_streams; _i++) {
    if (!bench_players[_i].ready()) _all_ready = false;
};

if (bench_phase == "warmup") {
    if (_all_ready) {
        bench_warm_left--;
        if (bench_warm_left <= 0) {
            bench_phase = "measuring";
            bench_measure_start_timer = get_timer();
            bench_last_timer = get_timer();
        };
    };
};

var _frame_total_us = 0;
for (var _i = 0; _i < bench_streams; _i++) {
    var _player = bench_players[_i];
    var _t0 = get_timer();
    _player.update(bench_clock, false);
    var _t1 = get_timer();
    var _elapsed = _t1 - _t0;
    if (bench_phase == "measuring") {
        array_push(bench_stream_update_us[_i], _elapsed);
        _frame_total_us += _elapsed;
        var _serial = _player.serial;
        if (_serial != bench_stream_last_serial[_i]) {
            bench_stream_new_frames[_i]++;
            bench_stream_last_serial[_i] = _serial;
        };
    };
};

if (bench_phase == "measuring") {
    array_push(bench_frame_update_us, _frame_total_us);
    array_push(bench_frame_delta_us, _dt_us);
    bench_measured++;
    bench_progress_text = "mode=" + bench_mode + " frame=" + string(bench_measured) + "/" + string(bench_frames)
        + " fps=" + string_format(bench_measured * 1000000 / max(1, get_timer() - bench_measure_start_timer), 1, 1);
    if ((bench_measured mod 60) == 0) {
        show_debug_message("IVIDEO_BENCH_PROGRESS mode=" + bench_mode + " frame=" + string(bench_measured) + "/" + string(bench_frames));
    };
    if (bench_measured >= bench_frames) {
        bench_emit();
        bench_done = true;
        if (bench_auto_exit) game_end();
    };
};
