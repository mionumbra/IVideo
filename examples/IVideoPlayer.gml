// Keep the public output at or below 720p without changing its aspect ratio.
video = new IVideoPlayer(
	working_directory + "video.mp4",
	IVideoOutputLimitMode.Contain,
	1280,
	720
);

// Step: drive the decoder from your media clock.
video.update(chart_time_seconds, paused);

// Draw: the public surface follows normal GameMaker drawing semantics.
if (video.ready()) draw_surface(video.surface, x, y);

// The limit can be changed at runtime. None restores source-sized output.
video.setOutputLimit(IVideoOutputLimitMode.None);

// Clean Up: release native and GameMaker resources.
video.close();
