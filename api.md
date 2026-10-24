/**
 * @function_partial ivideo_init
 * @function_end
 */

/**
 * @function_partial ivideo_shutdown
 * @function_end
 */

/**
 * @function_partial ivideo_is_supported
 * @returns {Bool}
 * @function_end
 */

/**
 * @function_partial ivideo_get_backend
 * @returns {Real}
 * @function_end
 */

/**
 * @function_partial ivideo_set_gpu_context
 * @param {Pointer} device
 * @param {Pointer} context
 * @param {Pointer} swapchain
 * @returns {Bool}
 * @function_end
 */

/**
 * @function_partial ivideo_get_gpu_status
 * @returns {Real}
 * @function_end
 */

/**
 * @function_partial ivideo_open
 * @param {String} path
 * @returns {Real}
 * @function_end
 */

/**
 * @function_partial ivideo_open_ex
 * @param {String} path
 * @param {Real} mode
 * @param {Real} width
 * @param {Real} height
 * @returns {Real}
 * @function_end
 */

/**
 * @function_partial ivideo_close
 * @param {Real} handle
 * @returns {Bool}
 * @function_end
 */

/**
 * @function_partial ivideo_play
 * @param {Real} handle
 * @returns {Bool}
 * @function_end
 */

/**
 * @function_partial ivideo_pause
 * @param {Real} handle
 * @returns {Bool}
 * @function_end
 */

/**
 * @function_partial ivideo_seek
 * @param {Real} handle
 * @param {Real} seconds
 * @returns {Bool}
 * @function_end
 */

/**
 * @function_partial ivideo_set_external_clock
 * @param {Real} handle
 * @param {Real} seconds
 * @param {Bool} paused
 * @returns {Bool}
 * @function_end
 */

/**
 * @function_partial ivideo_update
 * @param {Real} handle
 * @param {Real} seconds
 * @param {Bool} paused
 * @returns {Real}
 * @function_end
 */

/**
 * @function_partial ivideo_bind_surface
 * @param {Real} handle
 * @returns {Real}
 * @function_end
 */

/**
 * @function_partial ivideo_bind_upload_buffer
 * @param {Real} handle
 * @param {Buffer} buffer
 * @returns {Real}
 * @function_end
 */

/**
 * @function_partial ivideo_bind_status_buffer
 * @param {Real} handle
 * @param {Buffer} buffer
 * @returns {Bool}
 * @function_end
 */

/**
 * @function_partial ivideo_get_decode_backend
 * @param {Real} handle
 * @returns {Real}
 * @function_end
 */

/**
 * @function_partial ivideo_get_present_mode
 * @param {Real} handle
 * @returns {Real}
 * @function_end
 */

/**
 * @function_partial ivideo_set_output_limit
 * @param {Real} handle
 * @param {Real} mode
 * @param {Real} width
 * @param {Real} height
 * @returns {Bool}
 * @function_end
 */

/**
 * @function_partial ivideo_get_state
 * @param {Real} handle
 * @returns {Real}
 * @function_end
 */

/**
 * @function_partial ivideo_get_width
 * @param {Real} handle
 * @returns {Real}
 * @function_end
 */

/**
 * @function_partial ivideo_get_height
 * @param {Real} handle
 * @returns {Real}
 * @function_end
 */

/**
 * @function_partial ivideo_get_source_width
 * @param {Real} handle
 * @returns {Real}
 * @function_end
 */

/**
 * @function_partial ivideo_get_source_height
 * @param {Real} handle
 * @returns {Real}
 * @function_end
 */

/**
 * @function_partial ivideo_get_format_generation
 * @param {Real} handle
 * @returns {Real}
 * @function_end
 */

/**
 * @function_partial ivideo_get_duration
 * @param {Real} handle
 * @returns {Real}
 * @function_end
 */

/**
 * @function_partial ivideo_get_frame_serial
 * @param {Real} handle
 * @returns {Real}
 * @function_end
 */

/**
 * @function_partial ivideo_get_frame_timestamp
 * @param {Real} handle
 * @returns {Real}
 * @function_end
 */

/**
 * @function_partial ivideo_get_frame_bytes
 * @param {Real} handle
 * @returns {Real}
 * @function_end
 */

/**
 * @function_partial ivideo_copy_frame
 * @param {Real} handle
 * @param {Buffer} destination
 * @returns {Bool}
 * @function_end
 */

/**
 * @function_partial ivideo_get_error
 * @param {Real} handle
 * @returns {String}
 * @function_end
 */

/**
 * @enum_partial IVideoState
 * @member Closed
 * @member Opening
 * @member Ready
 * @member Playing
 * @member Paused
 * @member Seeking
 * @member Ended
 * @member Error
 * @enum_end
 */

/**
 * @enum_partial IVideoOutputLimitMode
 * @member None
 * @member Contain
 * @member Cover
 * @enum_end
 */

/**
 * @enum_partial IVideoBackend
 * @member None
 * @member FFmpeg
 * @enum_end
 */

/**
 * @enum_partial IVideoDecodeBackend
 * @member None
 * @member Software
 * @member D3D11VA
 * @member VideoToolbox
 * @member MediaCodec
 * @enum_end
 */

/**
 * @enum_partial IVideoPresentMode
 * @member None
 * @member SurfaceGPU
 * @member BufferCPU
 * @enum_end
 */

/**
 * @const_partial macros
 * @const_end
 */

