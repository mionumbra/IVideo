// IVideo v2 runner test driver. See Create_0.gml for the test description.

// --- watchdog / interactive input -----------------------------------------
if (test_stage < 5) test_timeout++;
if ((test_stage < 5) && (test_timeout > 1800)) {
	__ivideo_test_fail("timeout");
	exit;
}
if (keyboard_check_pressed(vk_escape)) {
	game_end();
	exit;
}
if (keyboard_check_pressed(vk_space)) test_paused = !test_paused;
if (keyboard_check_pressed(vk_left)) test_clock = max(0, test_clock - 1);
if (keyboard_check_pressed(vk_right)) test_clock += 1;

// --- drive the external media clock and both players ----------------------
// Clamp the per-step delta so an OS focus pause / scheduler hitch (e.g. while a
// benchmark or another runner shares the machine) cannot make the test clock
// jump by seconds; the test stays deterministic without hiding slow frames.
var _duration = test_first.getDuration();
if (!test_paused) test_clock += (min(delta_time, 50000) / 1000000);
if (_duration > 0) test_clock = test_clock mod _duration;

var _update_start_us = get_timer();
test_first.update(test_clock, test_paused);
test_second.update((_duration > 0) ? ((test_clock + 0.25) mod _duration) : test_clock, test_paused);
var _update_elapsed_us = get_timer() - _update_start_us;
if (test_stage < 5) {
	test_update_total_us += _update_elapsed_us;
	test_update_samples++;
	if (_update_elapsed_us > test_update_max_us) test_update_max_us = _update_elapsed_us;
};

// --- optional 1080p60 performance stage -----------------------------------
// Measured in its own window so the small smoke players do not dilute the
// number: one update() call for a 1920x1080@60 clip, which is the actual
// main-thread cost a game pays at 1080p.
if ((test_stage == 5) && (test_perf != -1)) {
	var _perf_start_us = get_timer();
	test_perf.update(test_clock, test_paused);
	var _perf_elapsed_us = get_timer() - _perf_start_us;
	test_perf_total_us += _perf_elapsed_us;
	test_perf_samples++;
	if (_perf_elapsed_us > test_perf_max_us) test_perf_max_us = _perf_elapsed_us;
	if (test_perf.serial != test_perf_last_serial) {
		test_perf_last_serial = test_perf.serial;
		test_perf_frames++;
	};
};

if ((test_first.state == IVideoState.Error) || (test_second.state == IVideoState.Error)) {
	__ivideo_test_fail("decoder " + test_first.getError() + " / " + test_second.getError());
	exit;
};

// --- serial monotonicity (whole run, both players) ------------------------
// A status serial of 0 means "no presented frame since the status buffer was
// (re)bound", which legitimately happens after a GL surface/context change
// (app switch, screen rotation, fold/unfold). Treat 0 as "not yet presented"
// instead of a regression, and only advance the high-water mark on real serials.
if ((test_first.serial > 0) && (test_first.serial < test_last_serial_global)) {
	__ivideo_test_fail($"serial regression {test_last_serial_global}->{test_first.serial}");
	exit;
};
if ((test_second.serial > 0) && (test_second.serial < test_last_serial_global_second)) {
	__ivideo_test_fail($"second serial regression {test_last_serial_global_second}->{test_second.serial}");
	exit;
};
if (test_first.serial > 0) test_last_serial_global = test_first.serial;
if (test_second.serial > 0) test_last_serial_global_second = test_second.serial;

switch (test_stage) {
	case 0:
	{
		// Wait until both players present their first frame.
		if (test_first.ready() && test_second.ready()) {
			// Conditional backend assertion: a GPU run must report D3D11VA +
			// SurfaceGPU for BOTH players; otherwise the BufferCPU fallback is
			// the expected path.
			test_expect_gpu = (test_first.present_mode == IVideoPresentMode.SurfaceGPU)
				|| (test_first.decode_backend == IVideoDecodeBackend.D3D11VA);
			if (test_expect_gpu) {
				test_tolerance = 40;
				// Both players must present through the GPU. The decode backend is
				// D3D11VA on Windows and Software (CPU decode + GPU YUV upload /
				// shader conversion) or MediaCodec on Android GLES; a GPU present
				// mode with a None decode backend is still a failure.
				var _gpu_present_ok = (test_first.present_mode == IVideoPresentMode.SurfaceGPU)
					&& (test_second.present_mode == IVideoPresentMode.SurfaceGPU);
				var _gpu_decode_ok = (test_first.decode_backend != IVideoDecodeBackend.None)
					&& (test_second.decode_backend != IVideoDecodeBackend.None);
				if (!_gpu_present_ok || !_gpu_decode_ok) {
					__ivideo_test_fail(
						$"GPU path mismatch first decode={test_first.decode_backend} present={test_first.present_mode}"
						+ $" second decode={test_second.decode_backend} present={test_second.present_mode}");
					exit;
				};
			} else {
				test_tolerance = 24;
				if ((test_first.present_mode != IVideoPresentMode.BufferCPU)
					|| (test_second.present_mode != IVideoPresentMode.BufferCPU)) {
					__ivideo_test_fail($"CPU fallback mismatch present={test_first.present_mode}/{test_second.present_mode}");
					exit;
				};
				if ((test_first.decode_backend == IVideoDecodeBackend.None)
					|| (test_second.decode_backend == IVideoDecodeBackend.None)) {
					__ivideo_test_fail("CPU fallback reported no decode backend");
					exit;
				};
			};

			show_debug_message(
				$"IVIDEO_TEST_BACKEND backend={test_first.backend} decode={test_first.decode_backend}"
				+ $" present={test_first.present_mode} decode2={test_second.decode_backend}"
				+ $" present2={test_second.present_mode} frame_rate={string_format(test_first.frame_rate, 0, 2)}"
				+ $" gpu_expected={test_expect_gpu} tolerance={test_tolerance}"
				+ $" gpu_status={ivideo_get_gpu_status()}");

			test_last_serial = test_first.serial;
			test_last_serial_second = test_second.serial;
			test_surface_first = test_first.surface;
			test_surface_second = test_second.surface;
			test_stage = 1;
		};
		break;
	}

	case 1:
	{
		// --- one-time format metadata ------------------------------------
		if ((test_first.width != 320) || (test_first.height != 180)
			|| (test_first.source_width != 320) || (test_first.source_height != 180)) {
			__ivideo_test_fail($"first size {test_first.width}x{test_first.height} source {test_first.source_width}x{test_first.source_height}");
			exit;
		};
		if ((test_second.width != 160) || (test_second.height != 90)
			|| (test_second.source_width != 320) || (test_second.source_height != 180)) {
			__ivideo_test_fail($"limited size {test_second.width}x{test_second.height} source {test_second.source_width}x{test_second.source_height}");
			exit;
		};

		// --- regression: int64 integer division -------------------------
		// buffer_peek() returns int64 and int64/int64 is integer division
		// (1280 / 720 == 1). If the player ever publishes raw int64 sizes
		// again, aspect math collapses to 1 and videos render as squares.
		var _first_aspect = (test_first.width / test_first.height);
		var _second_aspect = (test_second.width / test_second.height);
		if ((abs((_first_aspect - (320 / 180))) > 0.0001)
			|| (abs((_second_aspect - (160 / 90))) > 0.0001)) {
			__ivideo_test_fail($"integer division: aspect {_first_aspect}/{_second_aspect} expected {320 / 180}/{160 / 90}");
			exit;
		};

		// --- colour/layout + alpha coverage on the public surfaces --------
		var _samples_320 = [[40, 40], [280, 40], [40, 140], [280, 140]];
		var _samples_160 = [[20, 20], [140, 20], [20, 70], [140, 70]];

		var _first_result = __ivideo_test_check_surface(test_first, readback_first, 320, 180, _samples_320, 1, test_tolerance);
		if (!_first_result[0]) {
			__ivideo_test_fail($"first layout sample={_first_result[1]} ch={_first_result[2]} expected={_first_result[3]} actual={_first_result[4]} tolerance={test_tolerance} actual_rgba={_first_result[5]} expected_rgba={_first_result[6]}");
			exit;
		};
		var _second_result = __ivideo_test_check_surface(test_second, readback_second, 160, 90, _samples_160, 2, test_tolerance);
		if (!_second_result[0]) {
			__ivideo_test_fail($"limited layout sample={_second_result[1]} ch={_second_result[2]} expected={_second_result[3]} actual={_second_result[4]} tolerance={test_tolerance} actual_rgba={_second_result[5]} expected_rgba={_second_result[6]}");
			exit;
		};
		var _first_alpha = __ivideo_test_check_alpha(test_first, readback_first, 320, 180);
		if (!_first_alpha[0]) {
			__ivideo_test_fail($"first alpha point={_first_alpha[1]} value={_first_alpha[2]}");
			exit;
		};
		var _second_alpha = __ivideo_test_check_alpha(test_second, readback_second, 160, 90);
		if (!_second_alpha[0]) {
			__ivideo_test_fail($"limited alpha point={_second_alpha[1]} value={_second_alpha[2]}");
			exit;
		};
		layout_checked = true;

		// --- duplicate-presentation (serial stability) check -------------
		// Updating again with the same external clock must not present a new
		// frame for either player.
		var _serial_first = test_first.serial;
		var _serial_second = test_second.serial;
		test_first.update(test_clock, test_paused);
		test_second.update((_duration > 0) ? ((test_clock + 0.25) mod _duration) : test_clock, test_paused);
		if ((test_first.serial != _serial_first) || (test_second.serial != _serial_second)) {
			__ivideo_test_fail($"unstable serial first {_serial_first}->{test_first.serial} second {_serial_second}->{test_second.serial}");
			exit;
		};

		// --- single seek --------------------------------------------------
		test_seek_target = (_duration > 0) ? (_duration * 0.65) : 4;
		test_serial_before_seek = test_first.serial;
		if (!test_first.seek(test_seek_target)) {
			__ivideo_test_fail("seek rejected");
			exit;
		};
		test_clock = test_seek_target;
		test_stage = 2;
		break;
	}

	case 2:
	{
		// --- wait for the frame presented after the single seek ----------
		if (test_timeout > 900) {
			__ivideo_test_fail("seek timeout");
			exit;
		};
		if (test_first.serial != test_serial_before_seek) {
			var _seek_timestamp = test_first.timestamp;
			if ((_seek_timestamp < (test_seek_target - 0.5)) || (_seek_timestamp > (test_seek_target + 1.0))) {
				__ivideo_test_fail(
					$"seek timestamp {_seek_timestamp} target {test_seek_target} clock {test_clock}"
					+ $" serial {test_serial_before_seek}->{test_first.serial} state {test_first.state}"
					+ $" decode={test_first.decode_backend} present={test_first.present_mode}"
					+ $" gpu_status={ivideo_get_gpu_status()}");
				exit;
			};
			show_debug_message(
				$"IVIDEO_TEST_SEEK target={string_format(test_seek_target, 0, 2)}"
				+ $" timestamp={string_format(_seek_timestamp, 0, 3)} serial={test_first.serial}");
			test_stress_index = 0;
			test_stress_completed = 0;
			test_stress_serial = test_first.serial;
			test_stage = 3;
		};
		break;
	}

	case 3:
	{
		// --- rapid seek stress: 10 alternating forward/backward seeks -----
		if (test_stress_index > 0) {
			if (test_first.serial != test_stress_serial) {
				// Previous seek landed: verify it is at (or just after) target.
				var _stress_timestamp = test_first.timestamp;
				if ((_stress_timestamp < (test_stress_target - 0.5)) || (_stress_timestamp > (test_stress_target + 1.0))) {
					__ivideo_test_fail(
						$"stress seek {test_stress_index} timestamp {_stress_timestamp} target {test_stress_target}"
						+ $" clock {test_clock} state {test_first.state} decode={test_first.decode_backend}"
						+ $" present={test_first.present_mode} gpu_status={ivideo_get_gpu_status()}");
					exit;
				};
				test_stress_completed++;
				test_stress_serial = test_first.serial;
			} else {
				test_stress_wait++;
				if (test_stress_wait > test_stress_wait_limit) {
					__ivideo_test_fail($"stress seek {test_stress_index} timeout");
					exit;
				};
				break;
			};
		};

		if (test_stress_index >= 10) {
			if (test_stress_completed != 10) {
				__ivideo_test_fail($"stress seeks completed {test_stress_completed}/10");
				exit;
			};
			show_debug_message(
				$"IVIDEO_TEST_STRESS seeks={test_stress_completed}"
				+ $" serial={test_first.serial} timestamp={string_format(test_first.timestamp, 0, 3)}");
			test_last_serial = test_first.serial;
			test_last_serial_second = test_second.serial;
			test_surface_first = test_first.surface;
			test_surface_second = test_second.surface;
			test_new_frames = 0;
			test_new_frames_second = 0;
			test_stable_steps = 0;
			test_ready_dips = 0;
			test_stage = 4;
			break;
		};

		var _stress_base = (_duration > 0) ? _duration : 4;
		test_stress_target = _stress_base * (((test_stress_index mod 2) == 0) ? 0.25 : 0.75);
		test_stress_serial = test_first.serial;
		test_stress_wait = 0;
		if (!test_first.seek(test_stress_target)) {
			__ivideo_test_fail($"stress seek {test_stress_index + 1} rejected");
			exit;
		};
		test_clock = test_stress_target;
		test_stress_index++;
		break;
	}

	case 4:
	{
		// --- long-run frame stability + GM pipeline integrity ------------
		if (test_first.serial != test_last_serial) {
			test_new_frames++;
			test_last_serial = test_first.serial;
		};
		if (test_second.serial != test_last_serial_second) {
			test_new_frames_second++;
			test_last_serial_second = test_second.serial;
		};

		// The public surface identity must stay stable (a recreate is only
		// legitimate on format change, surface loss or output-limit change).
		if (test_first.surface != test_surface_first) {
			test_surface_first = test_first.surface;
			test_surface_changes++;
		};
		if (test_second.surface != test_surface_second) {
			test_surface_second = test_second.surface;
			test_surface_changes++;
		};
		if (test_surface_changes > 3) {
			__ivideo_test_fail($"surface churn: {test_surface_changes} recreations");
			exit;
		};
		if (!test_first.ready() || !test_second.ready()) {
			test_ready_dips++;
			if (test_ready_dips > 8) {
				__ivideo_test_fail($"readiness dips: {test_ready_dips}");
				exit;
			};
		};
		if (integrity_failures > 0) {
			__ivideo_test_fail($"GM pipeline integrity failures: {integrity_failures}/{integrity_checks}");
			exit;
		};

		test_stable_steps++;
		if (test_stable_steps >= test_stable_required) {
			if (!test_paused && (test_new_frames < 30)) {
				__ivideo_test_fail($"long-run stability: only {test_new_frames} new frames");
				exit;
			};
			if (!test_paused && (test_new_frames_second < 15)) {
				__ivideo_test_fail($"long-run stability: only {test_new_frames_second} new frames on the limited player");
				exit;
			};
			if (integrity_checks < 100) {
				__ivideo_test_fail($"GM pipeline integrity checks not executed: {integrity_checks}");
				exit;
			};
			if ((test_first.width != 320) || (test_first.height != 180)) {
				__ivideo_test_fail($"first size changed to {test_first.width}x{test_first.height}");
				exit;
			};
			if ((test_second.width != 160) || (test_second.height != 90)) {
				__ivideo_test_fail($"limited size changed to {test_second.width}x{test_second.height}");
				exit;
			};
			// Correctness checks passed: move to the optional performance stage,
			// which emits the single IVIDEO_TEST_PASS line (see case 5).
			test_stage = 5;
		};
		break;
	}

	case 5:
	{
		// Optional 1920x1080@60 performance window, then the final PASS line.
		if (test_perf == -1) {
			__ivideo_test_pass_report();
			test_stage = 6;
			if (test_auto_exit) game_end();
			break;
		};

		test_perf_steps++;
		if (test_perf_steps >= test_perf_max_steps) {
			__ivideo_test_pass_report();
			test_stage = 6;
			test_perf.close();
			test_perf = -1;
			if (test_auto_exit) game_end();
		};
		break;
	}

	default:
		break;
}
