/// @description IVideoBench draw: tile the player output surfaces and show live stats.

draw_clear_alpha(c_black, 1);

var _room_w = room_width;
var _room_h = room_height;
var _count = array_length(bench_players);
var _cols = 1;
var _rows = 1;
if (_count > 1) {
    _cols = min(_count, 2);
    _rows = ceil(_count / _cols);
};
var _cell_w = _room_w / _cols;
var _cell_h = _room_h / _rows;

for (var _i = 0; _i < _count; _i++) {
    var _player = bench_players[_i];
    if (is_undefined(_player) || (_player == -1)) continue;
    if (!surface_exists(_player.surface)) continue;
    if ((_player.width <= 0) || (_player.height <= 0)) continue;
    var _col = _i mod _cols;
    var _row = _i div _cols;
    var _scale = min(_cell_w / _player.width, _cell_h / _player.height);
    var _w = _player.width * _scale;
    var _h = _player.height * _scale;
    var _x = _col * _cell_w + (_cell_w - _w) / 2;
    var _y = _row * _cell_h + (_cell_h - _h) / 2;
    draw_surface_stretched(_player.surface, _x, _y, _w, _h);
};

// Overlay status text.
draw_set_font(-1);
draw_set_halign(fa_left);
draw_set_valign(fa_top);
draw_set_colour(c_white);
var _status = "tag=" + bench_tag + " mode=" + bench_mode + " clock=" + string_format(bench_clock, 1, 2);
if ((bench_phase == "measuring") || (bench_phase == "failed")) {
    _status += " frames=" + string(bench_measured) + "/" + string(bench_frames);
};
draw_text(8, 8, _status);
if (bench_progress_text != "") {
    draw_text(8, room_height - 24, bench_progress_text);
};
for (var _i = 0; _i < _count; _i++) {
    var _player = bench_players[_i];
    if (is_undefined(_player) || (_player == -1)) continue;
    draw_text(8, 24 + _i * 16, "s" + string(_i) + " " + string(_player.width) + "x" + string(_player.height)
        + " ser=" + string(_player.serial) + " ts=" + string_format(_player.timestamp, 1, 3)
        + " new=" + string(bench_stream_new_frames[_i]));
};

draw_flush();
