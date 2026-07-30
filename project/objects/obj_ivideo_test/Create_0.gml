test_timeout = 0;
test_clock = 0;
test_passed = false;
test_paused = false;
test_auto_exit = (environment_get_variable("IVIDEO_TEST_AUTO_EXIT") == "1");
layout_checked = false;
layout_surface = surface_create(320, 180, surface_rgba8unorm);
layout_buffer = buffer_create(320 * 180 * 4, buffer_fixed, 1);
native_buffer = buffer_create(320 * 180 * 4, buffer_fixed, 1);

surface_set_target(layout_surface);
draw_clear_alpha(c_black, 1);
draw_rectangle_colour(0, 0, 159, 89, c_red, c_red, c_red, c_red, false);
draw_rectangle_colour(160, 0, 319, 89, c_lime, c_lime, c_lime, c_lime, false);
draw_rectangle_colour(0, 90, 159, 179, c_blue, c_blue, c_blue, c_blue, false);
draw_rectangle_colour(160, 90, 319, 179, c_yellow, c_yellow, c_yellow, c_yellow, false);
draw_flush();
surface_reset_target();
buffer_get_surface(layout_buffer, layout_surface, 0);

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
test_second = new IVideoPlayer(_path, IVideoOutputLimitMode.Contain, 160, 120);

if ((test_first.handle <= 0) || (test_second.handle <= 0) || (test_first.handle == test_second.handle)) {
	show_debug_message("IVIDEO_TEST_FAIL invalid handles");
	game_end();
}
