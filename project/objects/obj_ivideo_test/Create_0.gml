// IVideo v2 GameMaker runner test.
//
// Deterministic correctness + stability test for the v2 presentation model:
//  * two simultaneous players (source size + Contain-limited 160x90),
//  * colour/layout check reading back the PUBLIC surfaces (works for both the
//    SurfaceGPU and BufferCPU presentation paths),
//  * alpha coverage check on corners + centre of the public surfaces,
//  * duplicate-presentation (serial stability) check,
//  * single-seek accuracy + 10x rapid seek stress (forward/backward),
//  * long-run frame stability (serial monotonic, new-frame pacing, stable
//    surface identity, no backend churn),
//  * GameMaker pipeline integrity after native blits: a known rectangle is
//    drawn after the video surfaces every frame and read back,
//  * decode/present backend reporting (GPU vs CPU fallback). On a GPU path the
//    test asserts D3D11VA decode + SurfaceGPU present for both players; on the
//    CPU path it asserts the BufferCPU fallback. IVIDEO_TEST_FORCE_CPU=1 forces
//    the CPU path (used for A/B runner runs).

// #############################################################################
// # Shared helpers (declared once, callable from Step/Draw)
// #############################################################################

/// @desc Report a test failure and stop the game.
function __ivideo_test_fail(_message) {
	show_debug_message("IVIDEO_TEST_FAIL " + string(_message));
	game_end();
}

/// @desc Read a public output surface back and compare colour samples against
///       the quadrant reference layout. Validates the complete presentation
///       path (GPU present or CPU upload) rather than a separate native copy.
/// @param {Struct.IVideoPlayer} _player
/// @param {Id.Buffer} _readback Buffer sized for the output surface.
/// @param {Real} _width Output surface width.
/// @param {Real} _height Output surface height.
/// @param {Array} _samples Array of [x, y] sample points in output pixels.
/// @param {Real} _scale Output->reference scale factor (1 or 2).
/// @param {Real} _tolerance Per-channel tolerance.
/// @returns {Array} [ok, sampleIndex, channel, expected, actual]
function __ivideo_test_check_surface(_player, _readback, _width, _height, _samples, _scale, _tolerance) {
	buffer_get_surface(_readback, _player.surface, 0);
	for (var _i = 0; _i < array_length(_samples); _i++) {
		var _sample_x = _samples[_i][0];
		var _sample_y = _samples[_i][1];
		var _actual_offset = ((_sample_y * _width) + _sample_x) * 4;
		var _reference_offset = (((_sample_y * _scale) * 320) + (_sample_x * _scale)) * 4;
		for (var _channel = 0; _channel < 4; _channel++) {
			var _expected = buffer_peek(layout_buffer, _reference_offset + _channel, buffer_u8);
			var _actual = buffer_peek(_readback, _actual_offset + _channel, buffer_u8);
			if (abs(_expected - _actual) > _tolerance) {
				return([false, _i, _channel, _expected, _actual]);
			};
		};
	};
	return([true, 0, 0, 0, 0]);
}

/// @desc Verify that the presented frame covers the whole output surface with a
///       non-transparent alpha (corners + centre). Detects a GPU path that
///       writes alpha=0 (an invisible video) or a partially presented surface.
/// @param {Struct.IVideoPlayer} _player
/// @param {Id.Buffer} _readback Buffer sized for the output surface.
/// @param {Real} _width
/// @param {Real} _height
/// @returns {Array} [ok, pointIndex, alpha]
function __ivideo_test_check_alpha(_player, _readback, _width, _height) {
	buffer_get_surface(_readback, _player.surface, 0);
	var _points = [[2, 2], [_width - 3, 2], [2, _height - 3], [_width - 3, _height - 3], [_width div 2, _height div 2]];
	for (var _i = 0; _i < array_length(_points); _i++) {
		var _offset = (((_points[_i][1] * _width) + _points[_i][0]) * 4) + 3;
		var _alpha = buffer_peek(_readback, _offset, buffer_u8);
		if (_alpha < 250) {
			return([false, _i, _alpha]);
		};
	};
	return([true, 0, 255]);
}

// #############################################################################
// # Test state
// #############################################################################

test_timeout = 0;
test_clock = 0;
test_paused = false;
test_auto_exit = (environment_get_variable("IVIDEO_TEST_AUTO_EXIT") == "1");
test_force_cpu = (environment_get_variable("IVIDEO_TEST_FORCE_CPU") == "1");
test_start_ms = get_timer();

// 0 = wait for first frames, 1 = validate format/layout/serial, 2 = wait for the
// single seek result, 3 = rapid seek stress, 4 = long-run stability, 5 = passed.
test_stage = 0;
test_expect_gpu = false;
test_tolerance = 24;
test_seek_target = 0;
test_serial_before_seek = 0;
test_last_serial = 0;
test_last_serial_second = 0;
test_last_serial_global = 0;
test_last_serial_global_second = 0;
test_new_frames = 0;
test_new_frames_second = 0;
test_stable_steps = 0;
test_stable_required = 180;
test_ready_dips = 0;
test_surface_first = -1;
test_surface_second = -1;
test_surface_changes = 0;
test_stress_index = 0;
test_stress_completed = 0;
test_stress_wait = 0;
test_stress_target = 0;
test_stress_serial = 0;
// Steps allowed for one stress seek to land. Default is 120 (~2s at 60 fps);
// slow debug builds / slow hw-seek drivers can raise it via env without
// weakening the default acceptance run.
test_stress_wait_limit = 120;
var _stress_wait_override = environment_get_variable("IVIDEO_TEST_STRESS_WAIT");
if (_stress_wait_override != "") test_stress_wait_limit = max(30, round(real(_stress_wait_override)));
layout_checked = false;
integrity_checks = 0;
integrity_failures = 0;

// Reference layout: the smoke video is four colour quadrants (R|G / B|Y) at
// 320x180 with a moving white box near its centre, so the colour samples below
// stay well away from the centre.
layout_surface = surface_create(320, 180, surface_rgba8unorm);
layout_buffer = buffer_create(320 * 180 * 4, buffer_fixed, 1);
surface_set_target(layout_surface);
draw_clear_alpha(c_black, 1);
draw_rectangle_colour(0, 0, 159, 89, c_red, c_red, c_red, c_red, false);
draw_rectangle_colour(160, 0, 319, 89, c_lime, c_lime, c_lime, c_lime, false);
draw_rectangle_colour(0, 90, 159, 179, c_blue, c_blue, c_blue, c_blue, false);
draw_rectangle_colour(160, 90, 319, 179, c_yellow, c_yellow, c_yellow, c_yellow, false);
draw_flush();
surface_reset_target();
buffer_get_surface(layout_buffer, layout_surface, 0);

// Readback buffers for the two public output surfaces.
readback_first = buffer_create(320 * 180 * 4, buffer_fixed, 1);
readback_second = buffer_create(160 * 90 * 4, buffer_fixed, 1);
readback_full = buffer_create(320 * 180 * 4, buffer_fixed, 1);

// Offscreen surface used by the Draw-event pipeline integrity check.
integrity_surface = surface_create(64, 64, surface_rgba8unorm);
integrity_buffer = buffer_create(64 * 64 * 4, buffer_fixed, 1);

// --- synchronous error-path checks -------------------------------------------
var _missing = new IVideoPlayer(working_directory + "ivideo-missing-file.mp4");
if (_missing.handle > 0) {
	show_debug_message("IVIDEO_TEST_FAIL missing file opened");
	game_end();
	exit;
};
if (_missing.getError() == "") {
	show_debug_message("IVIDEO_TEST_FAIL missing file produced no error message");
	game_end();
	exit;
};
_missing.close();

// --- open the two test players ----------------------------------------------
var _path = working_directory + "smoke.mp4";
test_staged_path = "";
if (os_type == os_android) {
	test_staged_path = save_directory + "ivideo-smoke.mp4";
	if (file_exists(test_staged_path)) file_delete(test_staged_path);
	file_copy(_path, test_staged_path);
	if (!file_exists(test_staged_path)) {
		show_debug_message("IVIDEO_TEST_FAIL could not stage Android smoke asset");
		game_end();
		exit;
	};
	_path = test_staged_path;
};

test_first = new IVideoPlayer(_path);
test_second = new IVideoPlayer(_path, IVideoOutputLimitMode.Contain, 160, 90);

if (!test_first.supported) {
	show_debug_message("IVIDEO_TEST_FAIL backend not supported");
	game_end();
	exit;
};
if ((test_first.handle <= 0) || (test_second.handle <= 0) || (test_first.handle == test_second.handle)) {
	show_debug_message("IVIDEO_TEST_FAIL invalid handles");
	game_end();
	exit;
};

show_debug_message($"IVIDEO_TEST_INFO backend={test_first.backend} supported={test_first.supported} force_cpu={test_force_cpu}");
