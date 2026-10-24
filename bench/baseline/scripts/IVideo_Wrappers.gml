// ##### extgen :: Auto-generated file do not edit!! #####

// #####################################################################
// # Macros
// #####################################################################

// #####################################################################
// # Enums
// #####################################################################

enum IVideoState
{
    Closed = 0,
    Opening = 1,
    Ready = 2,
    Playing = 3,
    Paused = 4,
    Seeking = 5,
    Ended = 6,
    Error = 7
}

enum IVideoOutputLimitMode
{
    None = 0,
    Contain = 1,
    Cover = 2
}

enum IVideoBackend
{
    None = 0,
    FFmpeg = 1
}

// #####################################################################
// # Constructors
// #####################################################################

// #####################################################################
// # Codecs
// #####################################################################

// #####################################################################
// # Functions
// #####################################################################

// Skipping function ivideo_init (no wrapper is required)


// Skipping function ivideo_shutdown (no wrapper is required)


// Skipping function ivideo_is_supported (no wrapper is required)


// Skipping function ivideo_get_backend (no wrapper is required)


// Skipping function ivideo_open (no wrapper is required)


// Skipping function ivideo_open_ex (no wrapper is required)


// Skipping function ivideo_close (no wrapper is required)


// Skipping function ivideo_play (no wrapper is required)


// Skipping function ivideo_pause (no wrapper is required)


// Skipping function ivideo_seek (no wrapper is required)


// Skipping function ivideo_set_external_clock (no wrapper is required)


// Skipping function ivideo_set_output_limit (no wrapper is required)


// Skipping function ivideo_get_state (no wrapper is required)


// Skipping function ivideo_get_width (no wrapper is required)


// Skipping function ivideo_get_height (no wrapper is required)


// Skipping function ivideo_get_source_width (no wrapper is required)


// Skipping function ivideo_get_source_height (no wrapper is required)


// Skipping function ivideo_get_format_generation (no wrapper is required)


// Skipping function ivideo_get_duration (no wrapper is required)


// Skipping function ivideo_get_frame_serial (no wrapper is required)


// Skipping function ivideo_get_frame_timestamp (no wrapper is required)


// Skipping function ivideo_get_frame_bytes (no wrapper is required)


/**
 * @param {Real} _handle
 * @param {Id.Buffer} _destination
 * @returns {Bool}
 */
function ivideo_copy_frame(_handle, _destination)
{
    var __available__ = __IVideo_is_available();
    if (!__available__) return;

    var __args_buffer__ = __ext_core_get_args_buffer();

    // param: _handle, type: Int32
    if (!is_numeric(_handle)) show_error($"{_GMFUNCTION_} :: _handle expected number", true);
    buffer_write(__args_buffer__, buffer_s32, _handle);

    // param: _destination, type: Buffer
    if (!buffer_exists(_destination)) show_error($"{_GMFUNCTION_} :: _destination expected Id.Buffer", true);
    __IVideo_queue_buffer(buffer_get_address(_destination), buffer_get_size(_destination));

    var __return_value__ = __ivideo_copy_frame(buffer_get_address(__args_buffer__), buffer_tell(__args_buffer__));

    return __return_value__;
}

// Skipping function ivideo_get_error (no wrapper is required)


/// @ignore
function __IVideo_get_decoders()
{
    static __decoders__ = [];
    return __decoders__;
}
/// @ignore
function __IVideo_is_available()
{
    static __available__ = extension_exists("IVideo");
    return __available__;
}
