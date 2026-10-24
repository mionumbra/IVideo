draw_clear(c_black);
draw_set_alpha(1);
draw_set_colour(c_white);

if (test_first.ready()) {
	var _gap = 40;
	var _total = (test_first.width * 2) + _gap;
	var _x = ((room_width - _total) * 0.5);
	var _y = 240;
	// draw(): convenience path (draw_surface_ext under the hood).
	test_first.draw(_x, _y);
	// public surface path, kept fully supported.
	if (test_second.ready()) {
		draw_surface(test_second.surface, _x + test_first.width + _gap, _y + ((test_first.height - test_second.height) * 0.5));
	};
}

draw_set_halign(fa_center);
draw_text(room_width * 0.5, room_height - 96, "TOP: RED | GREEN    BOTTOM: BLUE | YELLOW");
draw_text(room_width * 0.5, room_height - 68, $"time {string_format(test_clock, 0, 2)}s  serial {test_first.serial}  {test_paused ? "PAUSED" : "PLAYING"}");
draw_text(room_width * 0.5, room_height - 44, $"decode {test_first.decode_backend}  present {test_first.present_mode}  size {test_first.width}x{test_first.height}  frame_rate {string_format(test_first.frame_rate, 0, 1)}");
draw_text(room_width * 0.5, room_height - 20, "Space: pause    Left/Right: seek    Esc: exit");
draw_set_halign(fa_left);

// --- GameMaker pipeline integrity after the native presentations -----------
// Proves the native GPU blits did not corrupt GameMaker's render target,
// blend or colour state: draw a known rectangle afterwards into an offscreen
// surface and read the exact colour back. Runs every drawn frame (100+ per
// test run) and is validated by the Step driver.
if (test_first.ready()) {
	if (!surface_exists(integrity_surface)) integrity_surface = surface_create(64, 64, surface_rgba8unorm);
	if (surface_exists(integrity_surface)) {
		surface_set_target(integrity_surface);
		draw_clear_alpha(c_black, 1);
		draw_set_colour(make_colour_rgb(12, 34, 56));
		draw_set_alpha(1);
		draw_rectangle(8, 8, 55, 55, false);
		draw_flush();
		surface_reset_target();

		buffer_get_surface(integrity_buffer, integrity_surface, 0);
		var _offset = ((32 * 64) + 32) * 4;
		var _red = buffer_peek(integrity_buffer, _offset + 0, buffer_u8);
		var _green = buffer_peek(integrity_buffer, _offset + 1, buffer_u8);
		var _blue = buffer_peek(integrity_buffer, _offset + 2, buffer_u8);
		var _alpha = buffer_peek(integrity_buffer, _offset + 3, buffer_u8);
		integrity_checks++;
		if ((abs(_red - 12) > 2) || (abs(_green - 34) > 2) || (abs(_blue - 56) > 2) || (abs(_alpha - 255) > 2)) {
			integrity_failures++;
		};
	};
	draw_set_colour(c_white);
	draw_set_alpha(1);
};
