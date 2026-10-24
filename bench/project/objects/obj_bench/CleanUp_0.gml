/// @description IVideoBench cleanup: close every player that is still open.

for (var _i = 0; _i < array_length(bench_players); _i++) {
    var _player = bench_players[_i];
    if (is_undefined(_player) || (_player == -1)) continue;
    if (_player.handle > 0) _player.close();
};

if (!is_undefined(bench_open_player) && (bench_open_player != -1)) {
    if (bench_open_player.handle > 0) bench_open_player.close();
};
if (!is_undefined(bench_seek_player) && (bench_seek_player != -1)) {
    if (bench_seek_player.handle > 0) bench_seek_player.close();
};
