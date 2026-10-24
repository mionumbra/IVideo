// #############################################################################
// # IVideoPlayer v2 - GameMaker integration example
// #
// # The public usage is unchanged: construct once, call update() from Step with
// # your media clock, draw player.surface (or player.draw()) while ready, and
// # close() from Clean Up. update() performs exactly one native extension call
// # per frame; the native side presents on the GPU when available and falls
// # back to a direct-to-buffer CPU upload otherwise.
// #############################################################################

// Keep the public output at or below 720p without changing its aspect ratio.
video = new IVideoPlayer(
	working_directory + "video.mp4",
	IVideoOutputLimitMode.Contain,
	1280,
	720
);

// Step: drive the decoder from your own media clock (one native call).
video.update(chart_time_seconds, paused);

// Draw: the public surface follows normal GameMaker drawing semantics ...
if (video.ready()) draw_surface(video.surface, x, y);

// ... or use the convenience wrapper (position/scale/rotation/alpha):
if (video.ready()) video.draw(x, y, 1, 1, 0, 1);

// Optional: report the active backends (GPU vs CPU fallback) once.
show_debug_message(
	$"IVideo decode={video.decode_backend} present={video.present_mode}"
	+ $" size={video.width}x{video.height} frame_rate={video.frame_rate}");

// The limit can be changed at runtime. None restores source-sized output; the
// output surface is rebuilt on the next update().
video.setOutputLimit(IVideoOutputLimitMode.None);

// Clean Up: release native and GameMaker resources.
video.close();
