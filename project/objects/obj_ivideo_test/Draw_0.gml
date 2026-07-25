draw_clear(c_black);
if (test_first.ready()) {
	var _gap = 40;
	var _x = ((room_width - ((test_first.width * 2) + _gap)) * 0.5);
	draw_surface(test_first.surface, _x, 120);
	if (test_second.ready()) draw_surface(test_second.surface, _x + test_first.width + _gap, 120);
}

draw_set_colour(c_white);
draw_set_halign(fa_center);
draw_text(room_width * 0.5, room_height - 72, "TOP: RED | GREEN    BOTTOM: BLUE | YELLOW");
draw_text(room_width * 0.5, room_height - 44, $"time {string_format(test_clock, 0, 2)}s  serial {test_first.serial}  {test_paused ? "PAUSED" : "PLAYING"}");
draw_text(room_width * 0.5, room_height - 20, "Space: pause    Left/Right: seek    Esc: exit");
draw_set_halign(fa_left);
