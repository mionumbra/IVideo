function IVideoPlayer(_path = "", _limit_mode = IVideoOutputLimitMode.None, _limit_width = 0, _limit_height = 0) constructor {
	handle = -1;
	path = "";
	supported = ivideo_is_supported();
	backend = ivideo_get_backend();
	buffer = -1;
	frame_surface = -1;
	output_surface = -1;
	surface = -1;
	width = 0;
	height = 0;
	source_width = 0;
	source_height = 0;
	duration = 0;
	state = IVideoState.Closed;
	limit_mode = IVideoOutputLimitMode.None;
	limit_width = 0;
	limit_height = 0;
	format_generation = 0;
	serial = -1;
	timestamp = -1;
	last_clock = 0;
	last_paused = false;
	last_error = "";
	error_reported = false;

	static __syncState = function() {
		state = (handle > 0) ? ivideo_get_state(handle) : IVideoState.Closed;
		duration = (handle > 0) ? ivideo_get_duration(handle) : 0;
		if (state != IVideoState.Error) last_error = "";
		return(state);
	};

	static __releaseFrameResources = function() {
		if (surface_exists(frame_surface)) surface_free(frame_surface);
		if (surface_exists(output_surface)) surface_free(output_surface);
		if (buffer_exists(buffer)) buffer_delete(buffer);
		buffer = -1;
		frame_surface = -1;
		output_surface = -1;
		surface = -1;
		width = 0;
		height = 0;
		source_width = 0;
		source_height = 0;
		format_generation = 0;
		serial = -1;
		timestamp = -1;
	};

	static setOutputLimit = function(_mode = IVideoOutputLimitMode.None, _width = 0, _height = 0) {
		if ((_mode != IVideoOutputLimitMode.None) && (_mode != IVideoOutputLimitMode.Contain) && (_mode != IVideoOutputLimitMode.Cover)) {
			return(false);
		};
		if ((_mode != IVideoOutputLimitMode.None) && ((_width <= 0) || (_height <= 0))) {
			return(false);
		};

		var _normal_width = max(0, round(_width));
		var _normal_height = max(0, round(_height));
		if ((handle > 0) && !ivideo_set_output_limit(handle, _mode, _normal_width, _normal_height)) {
			return(false);
		};
		limit_mode = _mode;
		limit_width = _normal_width;
		limit_height = _normal_height;
		__releaseFrameResources();
		return(true);
	};

	static open = function(_path) {
		close();
		if (!supported) {
			last_error = "IVideo backend is not supported on this target";
			return(false);
		};
		if (!file_exists(_path)) {
			last_error = "Video file does not exist: " + string(_path);
			return(false);
		};
		handle = ivideo_open_ex(_path, limit_mode, limit_width, limit_height);
		if (handle <= 0) {
			last_error = ivideo_get_error(handle);
			return(false);
		};
		path = _path;
		last_error = "";
		error_reported = false;
		__syncState();
		return(true);
	};

	static reopen = function() {
		if (path == "") return(false);
		var _path = path;
		return(open(_path));
	};

	static play = function() {
		if (handle <= 0) return(false);
		var _ok = ivideo_play(handle);
		__syncState();
		return(_ok);
	};

	static pause = function() {
		if (handle <= 0) return(false);
		var _ok = ivideo_pause(handle);
		__syncState();
		return(_ok);
	};

	static seek = function(_seconds) {
		if (handle <= 0) return(false);
		var _target = max(0, _seconds);
		var _ok = ivideo_seek(handle, _target);
		if (_ok) {
			last_clock = _target;
			serial = -1;
			timestamp = -1;
		};
		__syncState();
		return(_ok);
	};

	static update = function(_seconds, _paused = false) {
		if (handle <= 0) {
			__syncState();
			return(false);
		};
		last_clock = max(0, _seconds);
		last_paused = _paused;
		var _state = __syncState();
		if (_state == IVideoState.Error) {
			if (!error_reported) {
				last_error = ivideo_get_error(handle);
				show_debug_message("[IVideo] " + last_error);
				error_reported = true;
			};
			return(false);
		};

		if (!ivideo_set_external_clock(handle, last_clock, _paused)) then return(false);
		var _generation = ivideo_get_format_generation(handle);
		var _width = ivideo_get_width(handle);
		var _height = ivideo_get_height(handle);
		var _bytes = ivideo_get_frame_bytes(handle);
		if (_generation != ivideo_get_format_generation(handle)) then return(false);
		if ((_width <= 0) || (_height <= 0) || (_bytes <= 0)) then return(false);
		if (format_generation != _generation) {
			format_generation = _generation;
			serial = -1;
		};

		if ((surface >= 0) && !surface_exists(surface)) {
			__releaseFrameResources();
			format_generation = _generation;
		};

		if (!buffer_exists(buffer) || (buffer_get_size(buffer) != _bytes)) {
			if (buffer_exists(buffer)) buffer_delete(buffer);
			buffer = buffer_create(_bytes, buffer_fixed, 1);
			serial = -1;
		};
		if (!surface_exists(frame_surface) || (surface_get_width(frame_surface) != _width) || (surface_get_height(frame_surface) != _height)) {
			if (surface_exists(frame_surface)) surface_free(frame_surface);
			frame_surface = surface_create(_width, _height, surface_rgba8unorm);
			serial = -1;
		};
		if (!buffer_exists(buffer) || !surface_exists(frame_surface)) then return(false);
		source_width = ivideo_get_source_width(handle);
		source_height = ivideo_get_source_height(handle);
		if ((source_width <= 0) || (source_height <= 0)) {
			source_width = _width;
			source_height = _height;
		};

		var _scale = 1;
		var _output_width = source_width;
		var _output_height = source_height;
		switch(limit_mode) {
			case IVideoOutputLimitMode.None:
				break;
			case IVideoOutputLimitMode.Contain:
				_scale = min(1, limit_width / source_width, limit_height / source_height);
				break;
			case IVideoOutputLimitMode.Cover:
				_scale = min(1, max(limit_width / source_width, limit_height / source_height));
				break;
		};
		_output_width = max(1, round(source_width * _scale));
		_output_height = max(1, round(source_height * _scale));
		var _fallback = (_width != _output_width) || (_height != _output_height);
		if (_fallback) {
			if (!surface_exists(output_surface) || (width != _output_width) || (height != _output_height)) {
				if (surface_exists(output_surface)) surface_free(output_surface);
				output_surface = surface_create(_output_width, _output_height, surface_rgba8unorm);
				serial = -1;
			};
			surface = output_surface;
			width = _output_width;
			height = _output_height;
		} else {
			if (surface_exists(output_surface)) surface_free(output_surface);
			output_surface = -1;
			surface = frame_surface;
			width = _width;
			height = _height;
		};
		if (!surface_exists(surface)) then return(false);

		var _serial = ivideo_get_frame_serial(handle);
		if ((_serial > 0) && (_serial != serial) && ivideo_copy_frame(handle, buffer)) {
			buffer_set_surface(buffer, frame_surface, 0);
			if (_fallback) {
				var _previous_target = surface_get_target();
				surface_set_target(output_surface);
				draw_clear_alpha(c_black, 0);
				draw_surface_stretched(frame_surface, 0, 0, width, height);
				if (surface_exists(_previous_target)) surface_set_target(_previous_target);
				else surface_reset_target();
			};
			serial = _serial;
			timestamp = ivideo_get_frame_timestamp(handle);
		};
		__syncState();
		return(surface_exists(surface) && (serial > 0));
	};

	static ready = function() {
		var _state = __syncState();
		return((handle > 0) && (_state != IVideoState.Closed) && (_state != IVideoState.Error)
			&& surface_exists(surface) && (serial > 0));
	};

	static getState = function() {
		return(__syncState());
	};

	static getTimestamp = function() {
		if (handle <= 0) return(-1);
		timestamp = ivideo_get_frame_timestamp(handle);
		return(timestamp);
	};

	static getDuration = function() {
		__syncState();
		return(duration);
	};

	static getError = function() {
		if (handle > 0) last_error = ivideo_get_error(handle);
		return(last_error);
	};

	static close = function() {
		if (handle > 0) ivideo_close(handle);
		__releaseFrameResources();
		handle = -1;
		path = "";
		duration = 0;
		state = IVideoState.Closed;
		last_clock = 0;
		last_paused = false;
		error_reported = false;
	};

	if (setOutputLimit(_limit_mode, _limit_width, _limit_height) && (_path != "")) open(_path);
}
