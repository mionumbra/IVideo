#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

#include "IVideo_core.h"

using gm_enums::IVideoDecodeBackend;

// Forward declarations: the FFmpeg headers are only pulled into the .cpp so
// the player core and the native micro-benchmark can include this header
// without the full SDK surface.
struct AVBufferRef;
struct AVFrame;

// Borrowed handle to an FFmpeg hardware device context supplied by the GPU
// backend (see IVideoGpuPresenter::acquireHwDevice).
struct HwDecodeDevice {
    AVBufferRef* device = nullptr; // decoder takes its own reference
    std::int32_t pixelFormat = -1; // AVPixelFormat value the decoder must select
};

using HwDeviceAcquireFn = bool (*)(void* opaque, HwDecodeDevice& device);

struct DecoderOpenTimings {
    double demuxMs = 0.0;
    double streamInfoMs = 0.0;
    double codecMs = 0.0;
    double firstFrameMs = 0.0;
    double totalMs = 0.0;
    bool skippedStreamInfo = false;
    bool hardwareTried = false;
    bool hardwareAccepted = false;
};

class FFmpegDecoder final {
public:
    enum class ReadStatus {
        Frame,
        EndOfStream,
        Error,
    };

    enum class ConvertStatus {
        Ok,
        Error,
    };

    FFmpegDecoder();
    ~FFmpegDecoder();

    FFmpegDecoder(const FFmpegDecoder&) = delete;
    FFmpegDecoder& operator=(const FFmpegDecoder&) = delete;

    void setInterruptFlag(const std::atomic_bool* interruptFlag) noexcept;
    void setHwDeviceProvider(HwDeviceAcquireFn acquire, void* opaque) noexcept;

    bool open(const std::string& path, const OutputLimit& outputLimit, std::string& error);
    void close();

    // Recomputes the RGBA output size from the current source dimensions and
    // the requested output limit. Does not touch the decode pipeline.
    bool reconfigureOutput(const OutputLimit& outputLimit, std::string& error);

    // Seeks to `seconds` (keyframe + decode-and-drop to the target, without
    // converting skipped frames). Returns false on failure.
    bool seek(double seconds, std::string& error);

    // Returns the next decoded frame as a borrowed pointer valid until the next
    // readFrame()/seek()/close(). Frames before an in-flight seek target are
    // decoded and discarded internally (never converted).
    ReadStatus readFrame(AVFrame*& frame, std::string& error);

    // Converts `frame` into tightly packed RGBA (stride = outputWidth * 4) at
    // `destination`, which must hold at least frameBytes() bytes. Uses a cached
    // sws context and direct row copies for RGBA/BGRA sources.
    ConvertStatus convertInto(AVFrame* frame, std::uint8_t* destination, std::string& error);

    // True when the last converted/read frame changed the source pixel format
    // or dimensions; the caller must republish output metadata.
    bool formatChanged() const noexcept;
    void clearFormatChanged() noexcept;

    std::uint32_t sourceWidth() const noexcept;
    std::uint32_t sourceHeight() const noexcept;
    std::uint32_t outputWidth() const noexcept;
    std::uint32_t outputHeight() const noexcept;
    std::int32_t frameBytes() const noexcept;
    double duration() const noexcept;
    double frameDurationSeconds() const noexcept;
    IVideoDecodeBackend backend() const noexcept;
    const DecoderOpenTimings& openTimings() const noexcept;

    // Normalized (100ns, relative to stream start) PTS of the frame returned by
    // the last successful readFrame().
    std::int64_t lastFramePts100ns() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
