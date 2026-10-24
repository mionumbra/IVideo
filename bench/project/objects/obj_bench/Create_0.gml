/// @description IVideoBench setup. All configuration comes from environment variables
/// so the same compiled game can be driven for every benchmark mode.
///   IVIDEO_BENCH_MODE      playback mode: 1080p60-single | 1080p60-2way | 1080p60-4way |
///                          4k60-single | open | seek | probe
///   IVIDEO_BENCH_MEDIA     absolute path to the media file for the mode
///   IVIDEO_BENCH_TAG       result tag (e.g. baseline-pre-refactor)
///   IVIDEO_BENCH_OUT_DIR   absolute directory for the result JSON (optional)
///   IVIDEO_BENCH_FRAMES    measured frame count (default 300; probe/open/seek ignore)
///   IVIDEO_BENCH_WARMUP    warmup frame count (default 60)
///   IVIDEO_BENCH_STREAMS   number of players override (default from mode)
///   IVIDEO_BENCH_AUTO_EXIT "1" to game_end() after the result is emitted
bench_mode = environment_get_variable("IVIDEO_BENCH_MODE");
if (bench_mode == "") bench_mode = "1080p60-single";
bench_media = environment_get_variable("IVIDEO_BENCH_MEDIA");
bench_out_dir = environment_get_variable("IVIDEO_BENCH_OUT_DIR");
bench_tag = environment_get_variable("IVIDEO_BENCH_TAG");
if (bench_tag == "") bench_tag = "unlabeled";
bench_auto_exit = (environment_get_variable("IVIDEO_BENCH_AUTO_EXIT") == "1");

bench_frames = 300;
var _frames_env = environment_get_variable("IVIDEO_BENCH_FRAMES");
if (_frames_env != "") bench_frames = max(1, round(real(_frames_env)));
bench_warmup = 60;
var _warm_env = environment_get_variable("IVIDEO_BENCH_WARMUP");
if (_warm_env != "") bench_warmup = max(0, round(real(_warm_env)));

bench_streams = 1;
switch (bench_mode) {
    case "1080p60-2way": bench_streams = 2; break;
    case "1080p60-4way": bench_streams = 4; break;
};
var _streams_env = environment_get_variable("IVIDEO_BENCH_STREAMS");
if (_streams_env != "") bench_streams = clamp(round(real(_streams_env)), 1, 8);

bench_supported = ivideo_is_supported();
bench_backend = ivideo_get_backend();
// v2 only: explicit opt-in so baseline builds (which lack this function) never
// evaluate the call. Set IVIDEO_BENCH_GPU_STATUS=1 only for v2 live runs.
bench_gpu_status = -1;
if (environment_get_variable("IVIDEO_BENCH_GPU_STATUS") == "1") {
    bench_gpu_status = ivideo_get_gpu_status();
};
bench_error = "";
bench_failures = [];
bench_done = false;
bench_phase = "setup";
bench_result_path = "";

bench_clock = 0;
bench_last_timer = get_timer();
bench_measure_start_timer = 0;
bench_measured = 0;
bench_warm_left = bench_warmup;

bench_players = array_create(bench_streams, -1);
bench_stream_update_us = array_create(bench_streams, 0);
bench_stream_new_frames = array_create(bench_streams, 0);
bench_stream_last_serial = array_create(bench_streams, -1);
for (var _i = 0; _i < bench_streams; _i++) {
    bench_stream_update_us[_i] = [];
};
bench_frame_update_us = [];
bench_frame_delta_us = [];

bench_open_player = -1;
bench_open_total = 20;
bench_open_index = 0;
bench_open_phase = "next";
bench_open_us = [];
bench_open_failures = 0;
bench_open_t0 = 0;

bench_seek_player = -1;
bench_seek_total = 5;
bench_seek_index = 0;
bench_seek_phase = "none";
bench_seek_us = [];
bench_seek_failures = 0;
bench_seek_t0 = 0;
bench_seek_targets = [];
for (var _k = 0; _k < bench_seek_total; _k++) {
    array_push(bench_seek_targets, 1.0 + _k * 2.5);
};

bench_probe = {};
bench_extra = {};
bench_progress_text = "";

// ---- helpers -------------------------------------------------------------

bench_stats = function(_values) {
    var _n = array_length(_values);
    var _out = { count: _n, avg: 0, min: 0, p50: 0, p90: 0, p95: 0, p99: 0, max: 0, sum: 0 };
    if (_n <= 0) return _out;
    var _sorted = array_create(_n, 0);
    array_copy(_sorted, 0, _values, 0, _n);
    array_sort(_sorted, true);
    var _sum = 0;
    for (var _j = 0; _j < _n; _j++) _sum += _sorted[_j];
    _out.sum = _sum;
    _out.avg = _sum / _n;
    _out.min = _sorted[0];
    _out.max = _sorted[_n - 1];
    _out.p50 = _sorted[min(_n - 1, floor((_n - 1) * 0.50))];
    _out.p90 = _sorted[min(_n - 1, floor((_n - 1) * 0.90))];
    _out.p95 = _sorted[min(_n - 1, floor((_n - 1) * 0.95))];
    _out.p99 = _sorted[min(_n - 1, floor((_n - 1) * 0.99))];
    return _out;
};

bench_player_info = function(_player) {
    var _info = { valid: false };
    if (is_undefined(_player) || (_player == -1)) return _info;
    _info.valid = (_player.handle > 0);
    _info.width = _player.width;
    _info.height = _player.height;
    _info.source_width = _player.source_width;
    _info.source_height = _player.source_height;
    _info.duration = _player.getDuration();
    _info.serial = _player.serial;
    _info.timestamp = _player.getTimestamp();
    _info.state = _player.getState();
    return _info;
};

bench_emit = function() {
    var _wall_us = get_timer() - bench_measure_start_timer;
    var _measured = array_length(bench_frame_delta_us);
    var _result = {
        tool: "IVideoBench-v1",
        tag: bench_tag,
        mode: bench_mode,
        media: bench_media,
        backend: bench_backend,
        supported: bench_supported,
        error: bench_error,
        failures: bench_failures,
        result_path: "",
        runner: {
            measured_frames: _measured,
            warmup_frames: bench_warmup,
            measured_wall_ms: _wall_us / 1000,
            fps: (_measured > 0) ? (_measured * 1000000 / max(1, _wall_us)) : 0,
            frame_delta_us: bench_stats(bench_frame_delta_us),
            update_total_us: bench_stats(bench_frame_update_us),
            game_fps: game_get_speed(gamespeed_fps),
            display_refresh: display_get_frequency(),
            gpu_status: bench_gpu_status,
            window: [window_get_width(), window_get_height()],
            display: [display_get_width(), display_get_height()]
        },
        streams: []
    };

    for (var _i = 0; _i < array_length(bench_stream_update_us); _i++) {
        var _entry = {
            index: _i,
            update_us: bench_stats(bench_stream_update_us[_i]),
            new_frames: bench_stream_new_frames[_i],
            info: bench_player_info(bench_players[_i])
        };
        var _player = bench_players[_i];
        if (!is_undefined(_player) && (_player != -1)) {
            // v2 players expose the negotiated decode/present path; v1 players do not.
            if (variable_instance_exists(_player, "decode_backend")) {
                _entry.decode_backend = _player.decode_backend;
            };
            if (variable_instance_exists(_player, "present_mode")) {
                _entry.present_mode = _player.present_mode;
            };
            if (variable_instance_exists(_player, "frame_rate")) {
                _entry.frame_rate = _player.frame_rate;
            };
        };
        array_push(_result.streams, _entry);
    };

    if (bench_mode == "open") {
        _result.open = { total: bench_open_total, failures: bench_open_failures, us: bench_stats(bench_open_us) };
    };
    if (bench_mode == "seek") {
        _result.seek = { total: bench_seek_total, failures: bench_seek_failures, us: bench_stats(bench_seek_us),
                         targets: bench_seek_targets };
    };
    if (bench_mode == "probe") {
        _result.probe = bench_probe;
    };
    _result.extra = bench_extra;

    var _name = "IVideoBench_" + bench_tag + "_" + bench_mode + ".json";
    var _dir = bench_out_dir;
    if (_dir != "") {
        if (!directory_exists(_dir)) directory_create(_dir);
        var _last = string_char_at(_dir, string_length(_dir));
        if ((_last != "\\") && (_last != "/")) _dir += "\\";
    };
    var _path = _dir + _name;
    var _file = file_text_open_write(_path);
    if (_file != -1) {
        file_text_write_string(_file, json_stringify(_result));
        file_text_close(_file);
        _result.result_path = _path;
        bench_result_path = _path;
    };
    show_debug_message("IVIDEO_BENCH_RESULT " + json_stringify(_result));
};

// ---- hardware probe ------------------------------------------------------

bench_probe_build = function() {
    // os_get_info() returns the runtime's DS map (typeof may report "ref" on 2026
    // runtimes): read it through the ds_map API only.
    var _info = os_get_info();
    var _entries = [];
    var _size = ds_map_size(_info);
    var _key = ds_map_find_first(_info);
    var _guard = 0;
    while (!is_undefined(_key) && (_guard < 512)) {
        _guard++;
        var _value = ds_map_find_value(_info, _key);
        var _type = typeof(_value);
        var _entry = { key: _key, type: _type, value: "", is_ptr: false };
        if (_type == "string") {
            _entry.value = _value;
        } else if ((_type == "number") || (_type == "int64")) {
            _entry.value = string(_value);
        } else if (is_ptr(_value)) {
            _entry.is_ptr = true;
            _entry.value = string(_value);
        } else {
            _entry.value = "<" + _type + ">";
        };
        array_push(_entries, _entry);
        _key = ds_map_find_next(_info, _key);
    };
    bench_probe = {
        os_type: os_type,
        os_version: os_version,
        os_get_info_type: typeof(_info),
        is_real: is_real(_info),
        is_ptr: is_ptr(_info),
        is_struct: is_struct(_info),
        ds_map_size: _size,
        key_count: array_length(_entries),
        os_get_info: _entries,
        has_d3d11: {
            device: ds_map_exists(_info, "video_d3d11_device"),
            context: ds_map_exists(_info, "video_d3d11_context"),
            swapchain: ds_map_exists(_info, "video_d3d11_swapchain")
        }
    };
    var _ptr_keys = ["video_d3d11_device", "video_d3d11_context", "video_d3d11_swapchain"];
    bench_probe.d3d11 = [];
    for (var _k = 0; _k < array_length(_ptr_keys); _k++) {
        var _name = _ptr_keys[_k];
        var _rec = { key: _name, exists: ds_map_exists(_info, _name) };
        if (_rec.exists) {
            var _v = ds_map_find_value(_info, _name);
            _rec.type = typeof(_v);
            _rec.is_ptr = is_ptr(_v);
            _rec.value = string(_v);
        };
        array_push(bench_probe.d3d11, _rec);
    };
    ds_map_destroy(_info);

    var _app_exists = surface_exists(application_surface);
    bench_probe.application_surface = {
        id: application_surface,
        exists: _app_exists,
        width: _app_exists ? surface_get_width(application_surface) : 0,
        height: _app_exists ? surface_get_height(application_surface) : 0,
        texture_type: _app_exists ? typeof(surface_get_texture(application_surface)) : "none",
        texture_value: _app_exists ? string(surface_get_texture(application_surface)) : ""
    };

    var _surf = surface_create(64, 64);
    surface_set_target(_surf);
    draw_clear_alpha(c_red, 1);
    draw_flush();
    surface_reset_target();
    var _tex = surface_get_texture(_surf);
    bench_probe.test_surface = {
        width: surface_get_width(_surf),
        height: surface_get_height(_surf),
        texture_type: typeof(_tex),
        texture_value: string(_tex),
        texture_is_real: is_real(_tex),
        texture_is_ptr: is_ptr(_tex)
    };
    surface_free(_surf);
    bench_probe.draw_flush_available = true;
    bench_probe.window = [window_get_width(), window_get_height()];
    bench_probe.display = [display_get_width(), display_get_height(), display_get_frequency()];
    bench_probe.game_fps = game_get_speed(gamespeed_fps);
};

// ---- mode initialisation -------------------------------------------------

if (!bench_supported) {
    bench_error = "IVideo backend is not supported on this target (backend=" + string(bench_backend) + ")";
} else if ((bench_mode != "probe") && (bench_media == "")) {
    bench_error = "IVIDEO_BENCH_MEDIA is empty";
} else if ((bench_mode != "probe") && !file_exists(bench_media)) {
    bench_error = "media file does not exist: " + bench_media;
};

if (bench_error == "") {
    switch (bench_mode) {
        case "probe":
            bench_probe_build();
            bench_phase = "probe_done";
            break;
        case "open":
            bench_phase = "open";
            break;
        case "seek":
            bench_phase = "seek_open";
            bench_seek_phase = "seek_open";
            bench_measure_start_timer = bench_last_timer;
            bench_seek_player = new IVideoPlayer(bench_media);
            if (bench_seek_player.handle <= 0) {
                bench_error = "seek player failed to open: " + bench_seek_player.getError();
            };
            break;
        default:
            for (var _p = 0; _p < bench_streams; _p++) {
                bench_players[_p] = new IVideoPlayer(bench_media);
                if (bench_players[_p].handle <= 0) {
                    array_push(bench_failures, "stream " + string(_p) + " failed to open: " + bench_players[_p].getError());
                };
            };
            if (array_length(bench_failures) > 0) {
                bench_error = "one or more players failed to open";
            } else {
                bench_phase = "warmup";
            };
            break;
    };
};
