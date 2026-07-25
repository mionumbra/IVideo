if (!test_passed) test_timeout++;
if (!test_passed && (test_timeout > 600)) {
	show_debug_message("IVIDEO_TEST_FAIL timeout: " + ivideo_get_error(test_first.handle));
	game_end();
	exit;
}

if (keyboard_check_pressed(vk_escape)) {
	game_end();
	exit;
}
if (keyboard_check_pressed(vk_space)) test_paused = !test_paused;
if (keyboard_check_pressed(vk_left)) test_clock = max(0, test_clock - 1);
if (keyboard_check_pressed(vk_right)) test_clock += 1;

var _first_state = ivideo_get_state(test_first.handle);
var _second_state = ivideo_get_state(test_second.handle);
if ((_first_state == IVideoState.Error) || (_second_state == IVideoState.Error)) {
	show_debug_message("IVIDEO_TEST_FAIL decoder: " + ivideo_get_error(test_first.handle) + " / " + ivideo_get_error(test_second.handle));
	game_end();
	exit;
}

var _duration = ivideo_get_duration(test_first.handle);
if (!test_paused) test_clock += (delta_time / 1000000);
if (_duration > 0) test_clock = test_clock mod _duration;
test_first.update(test_clock, test_paused);
test_second.update((_duration > 0) ? ((test_clock + 0.25) mod _duration) : test_clock, test_paused);

var _width = test_first.width;
var _height = test_first.height;
var _bytes = ivideo_get_frame_bytes(test_first.handle);
if ((_width <= 0) || (_height <= 0) || (_bytes <= 0)) then exit;
if ((_width != 320) || (_height != 180) || (_bytes != 230400)) {
	show_debug_message($"IVIDEO_TEST_FAIL metadata {_width}x{_height}, {_bytes} bytes");
	game_end();
	exit;
}

if (!test_passed && test_first.ready() && test_second.ready()) {
	var _limited_native_width = ivideo_get_width(test_second.handle);
	var _limited_native_height = ivideo_get_height(test_second.handle);
	var _limited_native_bytes = ivideo_get_frame_bytes(test_second.handle);
	if ((_limited_native_width != 160) || (_limited_native_height != 90) || (_limited_native_bytes != 57600)
		|| (test_second.width != 160) || (test_second.height != 90)
		|| (test_second.source_width != 320) || (test_second.source_height != 180)) {
		show_debug_message($"IVIDEO_TEST_FAIL output limit {test_second.width}x{test_second.height} from {test_second.source_width}x{test_second.source_height}");
		game_end();
		exit;
	};
	if (!ivideo_copy_frame(test_first.handle, native_buffer)) {
		show_debug_message("IVIDEO_TEST_FAIL native frame copy");
		game_end();
		exit;
	};

	var _read_rgba = function(_buffer, _offset) {
		return([
			buffer_peek(_buffer, _offset + 0, buffer_u8),
			buffer_peek(_buffer, _offset + 1, buffer_u8),
			buffer_peek(_buffer, _offset + 2, buffer_u8),
			buffer_peek(_buffer, _offset + 3, buffer_u8)
		]);
	};
	var _row_bytes = _width * 4;
	var _top_left = (40 * _row_bytes) + (40 * 4);
	var _top_right = (40 * _row_bytes) + (280 * 4);
	var _bottom_left = (140 * _row_bytes) + (40 * 4);
	var _bottom_right = (140 * _row_bytes) + (280 * 4);
	var _layout_offsets = [ _top_left, _top_right, _bottom_left, _bottom_right ];
	show_debug_message({
		gameMaker: {
			topLeft: _read_rgba(layout_buffer, _top_left),
			topRight: _read_rgba(layout_buffer, _top_right),
			bottomLeft: _read_rgba(layout_buffer, _bottom_left),
			bottomRight: _read_rgba(layout_buffer, _bottom_right)
		},
		native: {
			topLeft: _read_rgba(native_buffer, _top_left),
			topRight: _read_rgba(native_buffer, _top_right),
			bottomLeft: _read_rgba(native_buffer, _bottom_left),
			bottomRight: _read_rgba(native_buffer, _bottom_right)
		}
	});
	for (var _layout_index = 0; _layout_index < array_length(_layout_offsets); _layout_index++) {
		var _layout_offset = _layout_offsets[_layout_index];
		for (var _channel = 0; _channel < 4; _channel++) {
			var _expected = buffer_peek(layout_buffer, _layout_offset + _channel, buffer_u8);
			var _actual = buffer_peek(native_buffer, _layout_offset + _channel, buffer_u8);
			if (abs(_expected - _actual) > 24) {
				show_debug_message($"IVIDEO_TEST_FAIL frame layout sample={_layout_index} channel={_channel} expected={_expected} actual={_actual}");
				game_end();
				exit;
			};
		};
	};
	var _serial_before = ivideo_get_frame_serial(test_first.handle);
	var _serial_after = ivideo_get_frame_serial(test_first.handle);
	if (_serial_before != _serial_after) {
		show_debug_message($"IVIDEO_TEST_FAIL unstable frame serial before={_serial_before} after={_serial_after}");
		game_end();
		exit;
	};
	var _timestamp = test_first.getTimestamp();
	if (_timestamp < 0) {
		show_debug_message($"IVIDEO_TEST_FAIL invalid frame timestamp {_timestamp}");
		game_end();
		exit;
	};
	layout_checked = true;
	test_passed = true;
	show_debug_message($"IVIDEO_TEST_PASS handles={test_first.handle},{test_second.handle} size={_width}x{_height} serial={test_first.serial} timestamp={_timestamp}");
	if (test_auto_exit) game_end();
}
