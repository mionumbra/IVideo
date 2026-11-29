// #############################################################################
// # IVideoPlayer (v2, performance-first)
// #
// # Public usage (unchanged):
// #   var video = new IVideoPlayer(path[, output_limit_mode, limit_w, limit_h]);
// #   video.update(chart_time_seconds, paused);   // one native call per frame
// #   if (video.ready()) draw_surface(video.surface, x, y);  // or video.draw(x, y)
// #   video.close();
// #
// # v2 presentation model (docs/ARCHITECTURE-v2.md, docs/ABI-v2.md):
// #   SurfaceGPU : the native video processor converts/scales the decoded frame
// #                straight into the bound GameMaker surface; the main thread
// #                never touches pixels and update() is the only native call
// #                per frame.
// #   BufferCPU  : the native worker writes RGBA straight into a registered
// #                upload buffer (slots negotiated once); GML uploads it with
// #                buffer_set_surface() only on frames the native side reports
// #                as newly presented.
// # Everything else (geometry, duration, frame rate, decode/present backend) is
// # read from the 64-byte native status buffer with buffer_peek() and only when
// # the format generation changes - never with per-frame scalar getters.
// #############################################################################

// 64-byte status buffer layout, see docs/ABI-v2.md "Status buffer".
#macro IV_STATUS_TIMESTAMP       0   // f64 presented frame timestamp (s)
#macro IV_STATUS_DURATION        8   // f64 duration (s)
#macro IV_STATUS_SOURCE_WIDTH   16   // i32
#macro IV_STATUS_SOURCE_HEIGHT  20   // i32
#macro IV_STATUS_OUTPUT_WIDTH   24   // i32
#macro IV_STATUS_OUTPUT_HEIGHT  28   // i32
#macro IV_STATUS_FRAME_BYTES    32   // i32
#macro IV_STATUS_SERIAL         36   // i32
#macro IV_STATUS_GENERATION     40   // i32
#macro IV_STATUS_DECODE         44   // i32 IVideoDecodeBackend
#macro IV_STATUS_FPS            48   // f64 source frame rate
#macro IV_STATUS_PRESENT        56   // i32 IVideoPresentMode
#macro IV_STATUS_SLOT           60   // i32 last presented CPU slot

// Packed ivideo_update() return value, see docs/ABI-v2.md "Packed return value".
#macro IV_PACK_SERIAL_MASK      int64(0xFFFFFFFF)
#macro IV_PACK_NEW_FRAME        (int64(1) << int64(46))
#macro IV_PACK_PLAYING          (int64(1) << int64(47))
#macro IV_PACK_ENDED            (int64(1) << int64(48))
#macro IV_PACK_ERROR            (int64(1) << int64(49))
#macro IV_PACK_GPU              (int64(1) << int64(50))
#macro IV_PACK_SEEKING          (int64(1) << int64(51))
#macro IV_PACK_REBIND           (int64(1) << int64(52))

/// @desc Initialise the process-wide GPU presentation context once, before the
///       first player is opened. The raw DX11 device/context/swapchain pointers
///       come from os_get_info(); targets without them (or with a null pointer)
///       simply keep the portable CPU path.
/// @returns {Bool} true when the native GPU backend is initialised.
/// @ignore
function __ivideo_ensure_gpu() {
	static __available = false;
	// Retryable: an early call can run before a GPU context exists (for example
	// when open() is reached from a non-draw context). Each open retries cheaply
	// until the native layer reports a backend.
	if (__available) return(true);

	// Runner/benchmark hook: force the portable CPU presentation path even when
	// a GPU backend exists, so CPU vs GPU A/B runs use identical game code and
	// ivideo_set_gpu_context() is never called.
	if (environment_get_variable("IVIDEO_TEST_FORCE_CPU") == "1") return(false);

	// Android (GLES) has no platform pointers to hand over: the native layer
	// binds its GPU backend to the runner's current EGL context as soon as this
	// status query runs on the game/GL thread. This call is a cheap no-op on
	// Windows before ivideo_set_gpu_context() (it returns 0).
	if (ivideo_get_gpu_status() == 1) {
		__available = true;
		show_debug_message("[IVideo] ensure_gpu: native GPU backend available");
		return(true);
	}
	show_debug_message("[IVideo] ensure_gpu: no native GPU backend (status=" + string(ivideo_get_gpu_status()) + "), trying platform context");

	var _info = os_get_info();
	// os_get_info() returns a DS Map reference (typeof "ref"), NOT a real.
	if (typeof(_info) != "ref") return(false);
	if (!ds_map_exists(_info, "video_d3d11_device")
		|| !ds_map_exists(_info, "video_d3d11_context")
		|| !ds_map_exists(_info, "video_d3d11_swapchain")) {
		ds_map_destroy(_info);
		return(false);
	};
	// The ds_map accessor preserves the value kind (pointer for the DX11
	// device/context/swapchain entries), so is_ptr() is the correct test.
	var _device = _info[? "video_d3d11_device"];
	var _context = _info[? "video_d3d11_context"];
	var _swapchain = _info[? "video_d3d11_swapchain"];
	var _device_is_ptr = is_ptr(_device);
	var _context_is_ptr = is_ptr(_context);
	var _swapchain_is_ptr = is_ptr(_swapchain);
	var _debug = (environment_get_variable("IVIDEO_TEST_DEBUG") == "1");
	if (_debug) {
		show_debug_message("[IVideo] gpu ptrs "
			+ string(typeof(_device)) + "/" + string(typeof(_context)) + "/" + string(typeof(_swapchain))
			+ " is_ptr=" + string(_device_is_ptr) + "," + string(_context_is_ptr) + "," + string(_swapchain_is_ptr));
	};
	if (_device_is_ptr && _context_is_ptr && _swapchain_is_ptr) {
		var _result = ivideo_set_gpu_context(_device, _context, _swapchain);
		__available = (!is_undefined(_result) && _result);
		if (_debug) {
			show_debug_message("[IVideo] ivideo_set_gpu_context -> " + string(_result)
				+ " gpu_status=" + string(ivideo_get_gpu_status()));
		};
	} else {
		if (_debug) {
			show_debug_message("[IVideo] os_get_info() GPU pointers are not pointer values; using the CPU path");
		};
	};
	ds_map_destroy(_info);
	return(__available);
}

function IVideoPlayer(_path = "", _limit_mode = IVideoOutputLimitMode.None, _limit_width = 0, _limit_height = 0) constructor {
	// ---------------------------------------------------------------------
	// Public state
	// ---------------------------------------------------------------------
	handle = -1;                                  // native player handle (0/-1 = closed)
	path = "";                                    // last opened path
	supported = ivideo_is_supported();            // backend availability for this target
	backend = ivideo_get_backend();               // IVideoBackend (library family)
	decode_backend = IVideoDecodeBackend.None;    // IVideoDecodeBackend
	present_mode = IVideoPresentMode.None;        // IVideoPresentMode
	surface = -1;                                 // public output surface (surface_rgba8unorm)
	buffer = -1;                                  // CPU upload buffer (BufferCPU mode only)
	width = 0;                                    // current output surface width
	height = 0;                                   // current output surface height
	source_width = 0;                             // decoded source width
	source_height = 0;                            // decoded source height
	duration = 0;                                 // media duration in seconds
	frame_rate = 0;                                      // source frame rate (0 = unknown)
	state = IVideoState.Closed;                   // IVideoState, refreshed by update()
	timestamp = -1;                               // presented frame timestamp in seconds
	serial = 0;                                   // presented frame serial (0 = no frame yet)
	format_generation = -1;                       // last synced format generation
	limit_mode = IVideoOutputLimitMode.None;      // requested output limit
	limit_width = 0;
	limit_height = 0;
	last_clock = 0;                               // last clock passed to update()
	last_paused = false;                          // last paused flag passed to update()
	last_error = "";                              // last native error message

	// ---------------------------------------------------------------------
	// Private state
	// ---------------------------------------------------------------------
	_status = -1;                                 // 64-byte native status buffer
	_status_bound = false;
	_frame_bytes = 0;                             // RGBA bytes of one output frame
	_slot_count = 0;                              // negotiated CPU upload slots
	_buffer_replaced = false;                    // latest sync bound a new CPU buffer
	_error_reported = false;

	// ---------------------------------------------------------------------
	// Private methods
	// ---------------------------------------------------------------------

	/// @desc Release the GameMaker-side presentation resources (surface/buffer).
	static __releaseOutput = function() {
		if (surface_exists(surface)) surface_free(surface);
		if (buffer_exists(buffer)) buffer_delete(buffer);
		surface = -1;
		buffer = -1;
		_frame_bytes = 0;
		_slot_count = 0;
	};

	/// @desc Make sure the 64-byte status buffer exists and is registered once.
	/// @returns {Bool}
	static __ensureStatus = function() {
		if (!buffer_exists(_status) || (buffer_get_size(_status) < 64)) {
			if (buffer_exists(_status)) buffer_delete(_status);
			_status = buffer_create(64, buffer_fixed, 4);
			_status_bound = false;
		};
		if (!buffer_exists(_status)) return(false);
		if (_status_bound) return(true);
		var _bound = ivideo_bind_status_buffer(handle, _status);
		_status_bound = (!is_undefined(_bound) && _bound);
		return(_status_bound);
	};

	/// @desc Create (or recreate) the output surface and bind the native
	///       presentation target for the current format generation. Called only
	///       on open / generation change / surface loss / output-limit change.
	/// @param {Real} _generation Format generation reported by ivideo_update().
	/// @returns {Bool}
	static __syncFormat = function(_generation) {
		_buffer_replaced = false;
		if (handle <= 0) return(false);
		if (!__ensureStatus()) return(false);

		// Everything below is metadata peeked from the status buffer: no
		// scalar extension getters run on this path either.
		var _mode = buffer_peek(_status, IV_STATUS_PRESENT, buffer_s32);
		// NOTE: buffer_peek() returns int64, and int64/int64 is integer division
		// (e.g. 1280 / 720 == 1), so every size that callers may use for
		// aspect/scale math is cast to real right here.
		var _out_width = real(buffer_peek(_status, IV_STATUS_OUTPUT_WIDTH, buffer_s32));
		var _out_height = real(buffer_peek(_status, IV_STATUS_OUTPUT_HEIGHT, buffer_s32));
		var _out_bytes = real(buffer_peek(_status, IV_STATUS_FRAME_BYTES, buffer_s32));
		if ((_mode != IVideoPresentMode.SurfaceGPU) && (_mode != IVideoPresentMode.BufferCPU)) return(false);
		if ((_out_width <= 0) || (_out_height <= 0) || (_out_bytes <= 0)) return(false);

		source_width = real(buffer_peek(_status, IV_STATUS_SOURCE_WIDTH, buffer_s32));
		source_height = real(buffer_peek(_status, IV_STATUS_SOURCE_HEIGHT, buffer_s32));
		duration = buffer_peek(_status, IV_STATUS_DURATION, buffer_f64);
		frame_rate = buffer_peek(_status, IV_STATUS_FPS, buffer_f64);
		decode_backend = buffer_peek(_status, IV_STATUS_DECODE, buffer_s32);

		// Keep the upload allocation alive until native has replaced its pointer.
		var _old_buffer = buffer;
		var _reuse_buffer = ((buffer_exists(_old_buffer)) && ((buffer_get_size(_old_buffer)) >= _frame_bytes * 3) && (_frame_bytes == _out_bytes) && (_slot_count > 0));
		var _reuse_surface = ((surface_exists(surface)) && ((surface_get_width(surface)) == _out_width) && ((surface_get_height(surface)) == _out_height));
		if (!_reuse_surface) {
			if (surface_exists(surface)) then surface_free(surface);
			surface = (surface_create(_out_width, _out_height, surface_rgba8unorm));
		};
		width = (real(_out_width));
		height = (real(_out_height));
		if (!surface_exists(surface)) {
			last_error = "IVideo: could not create the output surface";
			return(false);
		};

		if (_mode == IVideoPresentMode.SurfaceGPU) {
			// Bind the freshly created surface as the native GPU output. The
			// draw_flush() guarantees the runner has really set the render
			// target before the native side queries it.
			surface_set_target(surface);
			draw_flush();
			var _bound = ivideo_bind_surface(handle);
			surface_reset_target();
			if (_bound != 1) {
				// The native side may have downgraded this player to the CPU
				// path (e.g. the hardware decoder rejected the stream). Ask the
				// one-time capability query instead of guessing from stale data.
				_mode = buffer_peek(_status, IV_STATUS_PRESENT, buffer_s32);
				if (_mode != IVideoPresentMode.BufferCPU) {
					var _native_mode = ivideo_get_present_mode(handle);
					if (!is_undefined(_native_mode) && (_native_mode == IVideoPresentMode.BufferCPU)) {
						_mode = IVideoPresentMode.BufferCPU;
					};
				};
				if ((_bound < 0) || (_mode != IVideoPresentMode.BufferCPU)) {
					return(false);
				};
			};
		};

		if (_mode == IVideoPresentMode.BufferCPU) {
			// A surface-only loss keeps the existing slots and their pending frame.
			if (!_reuse_buffer) {
				var _capacity = 3;
				var _new_buffer = (buffer_create(_out_bytes * _capacity, buffer_fixed, 4));
				if (!buffer_exists(_new_buffer)) {
					last_error = "IVideo: could not create the upload buffer";
					return(false);
				};
				var _slots = (ivideo_bind_upload_buffer(handle, _new_buffer));
				if ((is_undefined(_slots)) || (_slots <= 0)) {
					// A rejected bind leaves the old allocation registered. Retry later.
					buffer_delete(_new_buffer);
					return(false);
				};
				buffer = _new_buffer;
				_slot_count = _slots;
				_buffer_replaced = true;
				if ((buffer_exists(_old_buffer)) && (_old_buffer != buffer)) then buffer_delete(_old_buffer);
			};
		} else {
			// Successful GPU binding synchronously detaches the CPU upload target.
			buffer = -1;
			_slot_count = 0;
			if (buffer_exists(_old_buffer)) then buffer_delete(_old_buffer);
		};
		_frame_bytes = _out_bytes;

		present_mode = _mode;
		format_generation = _generation;
		serial = 0;
		timestamp = -1;
		return(true);
	};

	// ---------------------------------------------------------------------
	// Public methods
	// ---------------------------------------------------------------------

	/// @desc Open a video file, replacing any previously opened media.
	/// @param {String} _path Video file path.
	/// @returns {Bool}
	static open = function(_path) {
		close();
		if (!supported) {
			last_error = "IVideo backend is not supported on this target";
			return(false);
		};
		if (!is_string(_path) || (_path == "")) {
			last_error = "Invalid video path";
			return(false);
		};
		if (!file_exists(_path)) {
			last_error = "Video file does not exist: " + string(_path);
			return(false);
		};

		// One-time, process-wide GPU context setup (no-op after the first call).
		__ivideo_ensure_gpu();

		// The status buffer must exist before the first update() so the native
		// side can publish geometry as soon as the decoder reports the format.
		_status = buffer_create(64, buffer_fixed, 4);
		_status_bound = false;

		handle = ivideo_open_ex(_path, limit_mode, limit_width, limit_height);
		if (is_undefined(handle) || (handle <= 0)) {
			if (buffer_exists(_status)) then buffer_delete(_status);
			_status = -1;
			handle = -1;
			last_error = "Could not open video: " + string(_path);
			return(false);
		};
		var _status_ok = ivideo_bind_status_buffer(handle, _status);
		_status_bound = (!is_undefined(_status_ok) && _status_ok);

		path = _path;
		state = IVideoState.Opening;
		format_generation = -1;
		serial = 0;
		timestamp = -1;
		last_error = "";
		_error_reported = false;
		return(true);
	};

	/// @desc Reopen the last successfully opened path.
	/// @returns {Bool}
	static reopen = function() {
		if (path == "") return(false);
		var _path = path;
		return(open(_path));
	};

	/// @desc Start playback using the internal clock (legacy play/pause mode).
	///       Games that drive an external clock should keep calling update().
	/// @returns {Bool}
	static play = function() {
		if (handle <= 0) return(false);
		var _ok = ivideo_play(handle);
		if (_ok) state = IVideoState.Playing;
		return(!is_undefined(_ok) && _ok);
	};

	/// @desc Pause playback using the internal clock (legacy play/pause mode).
	/// @returns {Bool}
	static pause = function() {
		if (handle <= 0) return(false);
		var _ok = ivideo_pause(handle);
		if (_ok) state = IVideoState.Paused;
		return(!is_undefined(_ok) && _ok);
	};

	/// @desc Seek to a timestamp. The next presented frame lands on or after it.
	/// @param {Real} _seconds Target timestamp in seconds.
	/// @returns {Bool}
	static seek = function(_seconds) {
		if (handle <= 0) return(false);
		var _target = max(0, _seconds);
		var _ok = ivideo_seek(handle, _target);
		if (!is_undefined(_ok) && _ok) {
			last_clock = _target;
			state = IVideoState.Seeking;
		};
		return(!is_undefined(_ok) && _ok);
	};

	/// @desc Change the aspect-preserving output limit. The output surface is
	///       rebuilt on the next update() when the native format generation
	///       changes.
	/// @param {Real} _mode IVideoOutputLimitMode.
	/// @param {Real} _width Maximum output width.
	/// @param {Real} _height Maximum output height.
	/// @returns {Bool}
	static setOutputLimit = function(_mode = IVideoOutputLimitMode.None, _width = 0, _height = 0) {
		if ((_mode != IVideoOutputLimitMode.None)
			&& (_mode != IVideoOutputLimitMode.Contain)
			&& (_mode != IVideoOutputLimitMode.Cover)) {
			return(false);
		};
		var _normal_width = max(0, round(_width));
		var _normal_height = max(0, round(_height));
		if ((_mode != IVideoOutputLimitMode.None) && ((_normal_width <= 0) || (_normal_height <= 0))) {
			return(false);
		};
		if (handle > 0) {
			var _ok = ivideo_set_output_limit(handle, _mode, _normal_width, _normal_height);
			if (is_undefined(_ok) || !_ok) return(false);
		};
		limit_mode = _mode;
		limit_width = _normal_width;
		limit_height = _normal_height;
		// Force a target rebuild even if the native side keeps the generation.
		format_generation = -1;
		return(true);
	};

	/// @desc Hot path: advance the media clock by one frame and present the
	///       newest due video frame. Exactly one native extension call per
	///       frame is made here (plus one buffer_set_surface on frames the CPU
	///       fallback reports as newly presented).
	/// @param {Real} _seconds External media clock in seconds.
	/// @param {Bool} _paused Whether the external clock is paused.
	/// @returns {Bool} true when a frame is displayed and drawable.
	static update = function(_seconds, _paused = false) {
		if (handle <= 0) {
			state = IVideoState.Closed;
			return(false);
		};

		var _clock = max(0, _seconds);
		last_clock = _clock;
		last_paused = _paused;

		// ---- the one native call of the hot path -------------------------
		var _packed = ivideo_update(handle, _clock, _paused);
		if (_packed < 0) {
			// -1.0: invalid/closed handle on the native side.
			state = IVideoState.Closed;
			return(false);
		};

		var _bits = (int64(_packed));
		var _serial = (_bits & IV_PACK_SERIAL_MASK);
		var _generation = ((_bits >> int64(32)) & int64(0xFFF));
		var _slot = ((_bits >> int64(44)) & int64(3));
		var _new_frame = ((_bits & IV_PACK_NEW_FRAME) != 0);
		var _playing = ((_bits & IV_PACK_PLAYING) != 0);
		var _ended = ((_bits & IV_PACK_ENDED) != 0);
		var _error = ((_bits & IV_PACK_ERROR) != 0);
		var _seeking = ((_bits & IV_PACK_SEEKING) != 0);
		var _rebind = ((_bits & IV_PACK_REBIND) != 0);

		if (_error) {
			state = IVideoState.Error;
			if (!_error_reported) {
				_error_reported = true;
				var _message = ivideo_get_error(handle);
				if (!is_undefined(_message) && (_message != "")) {
					last_error = _message;
					show_debug_message("[IVideo] " + _message);
				};
			};
			return(false);
		};
		_error_reported = false;

		// State is reconstructed from the packed flags: no extra native call.
		if (_ended) state = IVideoState.Ended;
		else if (_seeking) state = IVideoState.Seeking;
		else if (_playing) state = IVideoState.Playing;
		else if (_serial == 0) state = IVideoState.Opening;
		else state = IVideoState.Paused;

		// Format change, GPU re-bind request or surface loss: rebuild once.
		var _surface_ok = surface_exists(surface);
		if ((_generation != format_generation) || _rebind || !_surface_ok) {
			if (!__syncFormat(_generation)) then return(false);
			// The packed slot predates this bind and cannot describe the new bytes.
			if (_buffer_replaced && (present_mode == IVideoPresentMode.BufferCPU)) then _new_frame = false;
			_surface_ok = true;
		};

		// Present: on the GPU path the native call already wrote the frame into
		// the bound surface. The CPU path uploads the new slot exactly once per
		// presented frame.
		if (_new_frame) {
			if (present_mode == IVideoPresentMode.BufferCPU) {
				buffer_set_surface(buffer, surface, _slot * _frame_bytes);
			};
			serial = _serial;
			timestamp = buffer_peek(_status, IV_STATUS_TIMESTAMP, buffer_f64);
		};

		return(_surface_ok && (serial > 0));
	};

	/// @desc Whether a drawable frame is currently available. Does not call the
	///       native API; state is refreshed by update().
	/// @returns {Bool}
	static ready = function() {
		return((handle > 0)
			&& (state != IVideoState.Closed)
			&& (state != IVideoState.Error)
			&& surface_exists(surface)
			&& (serial > 0));
	};

	/// @desc Draw the current frame. Convenience wrapper around draw_surface_ext
	///       for game code that does not need the public surface.
	/// @param {Real} _x
	/// @param {Real} _y
	/// @param {Real} _xscale
	/// @param {Real} _yscale
	/// @param {Real} _angle
	/// @param {Real} _alpha
	/// @returns {Bool}
	static draw = function(_x = 0, _y = 0, _xscale = 1, _yscale = 1, _angle = 0, _alpha = 1) {
		if (!surface_exists(surface)) return(false);
		draw_surface_ext(surface, _x, _y, _xscale, _yscale, _angle, c_white, _alpha);
		return(true);
	};

	/// @desc Query the current native state (one native call; not a hot path).
	/// @returns {Real} IVideoState.
	static getState = function() {
		if (handle <= 0) return(IVideoState.Closed);
		var _native_state = ivideo_get_state(handle);
		if (!is_undefined(_native_state)) state = _native_state;
		return(state);
	};

	/// @desc Media duration in seconds. Cached from the status buffer; falls
	///       back to a native getter only while the media is still opening.
	/// @returns {Real}
	static getDuration = function() {
		if (handle <= 0) return(0);
		if (buffer_exists(_status)) {
			var _duration = buffer_peek(_status, IV_STATUS_DURATION, buffer_f64);
			if (_duration > 0) {
				duration = _duration;
				return(duration);
			};
		};
		var _native_duration = ivideo_get_duration(handle);
		if (!is_undefined(_native_duration)) duration = _native_duration;
		return(duration);
	};

	/// @desc Timestamp of the currently presented frame in seconds (-1 = none).
	/// @returns {Real}
	static getTimestamp = function() {
		if (handle <= 0) return(-1);
		if (buffer_exists(_status)) {
			var _timestamp = buffer_peek(_status, IV_STATUS_TIMESTAMP, buffer_f64);
			if (_timestamp >= 0) {
				timestamp = _timestamp;
				return(timestamp);
			};
		};
		var _native_timestamp = ivideo_get_frame_timestamp(handle);
		if (!is_undefined(_native_timestamp)) timestamp = _native_timestamp;
		return(timestamp);
	};

	/// @desc Last native error message for this player.
	/// @returns {String}
	static getError = function() {
		if (handle > 0) {
			var _message = ivideo_get_error(handle);
			if (!is_undefined(_message)) last_error = _message;
		};
		return(last_error);
	};

	/// @desc Release the native player and every GameMaker-side resource.
	static close = function() {
		if (handle > 0) ivideo_close(handle);
		__releaseOutput();
		if (buffer_exists(_status)) buffer_delete(_status);
		_status = -1;
		_status_bound = false;
		handle = -1;
		path = "";
		width = 0;
		height = 0;
		source_width = 0;
		source_height = 0;
		duration = 0;
		frame_rate = 0;
		state = IVideoState.Closed;
		timestamp = -1;
		serial = 0;
		format_generation = -1;
		decode_backend = IVideoDecodeBackend.None;
		present_mode = IVideoPresentMode.None;
		last_clock = 0;
		last_paused = false;
		_error_reported = false;
	};

	// ---------------------------------------------------------------------
	// Construction
	// ---------------------------------------------------------------------

	// Normalise the optional output limit instead of silently refusing to open
	// when the arguments are invalid (previous behaviour).
	limit_mode = _limit_mode;
	limit_width = max(0, round(_limit_width));
	limit_height = max(0, round(_limit_height));
	if ((limit_mode != IVideoOutputLimitMode.None)
		&& (limit_mode != IVideoOutputLimitMode.Contain)
		&& (limit_mode != IVideoOutputLimitMode.Cover)) {
		last_error = "Invalid output limit mode; using IVideoOutputLimitMode.None";
		limit_mode = IVideoOutputLimitMode.None;
		limit_width = 0;
		limit_height = 0;
	}
	else if ((limit_mode != IVideoOutputLimitMode.None)
		&& ((limit_width <= 0) || (limit_height <= 0))) {
		last_error = "Invalid output limit size; using IVideoOutputLimitMode.None";
		limit_mode = IVideoOutputLimitMode.None;
		limit_width = 0;
		limit_height = 0;
	};

	if (_path != "") open(_path);
}
