#include "IVideo_ffmpeg_decoder.h"

#include "IVideo_platform_debug.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/buffer.h>
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/mathematics.h>
#include <libavutil/pixfmt.h>
#include <libavutil/rational.h>
#include <libswscale/swscale.h>
}

namespace {

constexpr AVRational kHundredNanosecondTimeBase{1, 10'000'000};
constexpr std::int64_t kNoTimestamp = std::numeric_limits<std::int64_t>::min();
constexpr std::int64_t kNoDropTarget = -1;

std::string ffmpegErrorString(int error)
{
    char buffer[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(error, buffer, sizeof(buffer));
    return std::string(buffer);
}

double elapsedMs(std::chrono::steady_clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

int environmentInt(const char* name, int fallback)
{
    const char* raw = std::getenv(name);
    if (raw == nullptr || *raw == '\0') {
        return fallback;
    }
    char* end = nullptr;
    const long parsed = std::strtol(raw, &end, 10);
    if (end == raw || *end != '\0' || parsed < -2'000'000'000L || parsed > 2'000'000'000L) {
        return fallback;
    }
    return static_cast<int>(parsed);
}

int environmentThreadType()
{
    const char* raw = std::getenv("IVIDEO_THREAD_TYPE");
    if (raw == nullptr || *raw == '\0' || std::strcmp(raw, "both") == 0) {
        return FF_THREAD_FRAME | FF_THREAD_SLICE;
    }
    if (std::strcmp(raw, "frame") == 0) {
        return FF_THREAD_FRAME;
    }
    if (std::strcmp(raw, "slice") == 0) {
        return FF_THREAD_SLICE;
    }
    if (std::strcmp(raw, "none") == 0) {
        return 0;
    }
    return FF_THREAD_FRAME | FF_THREAD_SLICE;
}

bool streamHasUsableHeader(const AVStream* stream) noexcept
{
    if (stream == nullptr || stream->codecpar == nullptr) {
        return false;
    }
    const AVCodecParameters* parameters = stream->codecpar;
    return parameters->codec_id != AV_CODEC_ID_NONE && parameters->width > 0 && parameters->height > 0;
}

// Direct row copy for tightly packed RGBA/BGRA sources. `destinationStride` is
// always outputWidth * 4 (GameMaker surface layout).
bool copyRowsRgba(const AVFrame* frame, std::uint8_t* destination, int width, int height, int destinationStride)
{
    const int sourceStride = frame->linesize[0];
    if (sourceStride == 0 || frame->data[0] == nullptr) {
        return false;
    }
    const auto* source = reinterpret_cast<const std::uint8_t*>(frame->data[0]);
    if (sourceStride > 0 && sourceStride == destinationStride) {
        std::memcpy(destination, source, static_cast<std::size_t>(destinationStride) * static_cast<std::size_t>(height));
        return true;
    }
    const std::size_t rowBytes = static_cast<std::size_t>(width) * 4;
    for (int y = 0; y < height; ++y) {
        std::memcpy(destination + static_cast<std::size_t>(y) * static_cast<std::size_t>(destinationStride),
            source + static_cast<std::ptrdiff_t>(y) * sourceStride,
            rowBytes);
    }
    return true;
}

// BGRA -> RGBA with opaque alpha (GameMaker surfaces are RGBA8 textures and the
// legacy smoke test asserts every alpha byte is 255).
bool copyRowsBgraToRgba(const AVFrame* frame, std::uint8_t* destination, int width, int height, int destinationStride)
{
    const int sourceStride = frame->linesize[0];
    if (sourceStride == 0 || frame->data[0] == nullptr) {
        return false;
    }
    const auto* source = reinterpret_cast<const std::uint8_t*>(frame->data[0]);
    for (int y = 0; y < height; ++y) {
        const auto* sourceRow = source + static_cast<std::ptrdiff_t>(y) * sourceStride;
        auto* destinationRow = destination + static_cast<std::size_t>(y) * static_cast<std::size_t>(destinationStride);
        for (int x = 0; x < width; ++x) {
            const std::uint32_t pixel = *reinterpret_cast<const std::uint32_t*>(sourceRow + x * 4);
            const std::uint32_t blue = pixel & 0x000000FFu;
            const std::uint32_t green = pixel & 0x0000FF00u;
            const std::uint32_t red = pixel & 0x00FF0000u;
            *reinterpret_cast<std::uint32_t*>(destinationRow + x * 4) =
                (blue << 16) | green | (red >> 16) | 0xFF000000u;
        }
    }
    return true;
}

} // namespace

struct FFmpegDecoder::Impl {
    AVFormatContext* formatContext = nullptr;
    AVCodecContext* codecContext = nullptr;
    const AVCodec* codec = nullptr;
    AVStream* stream = nullptr;
    AVPacket* packet = nullptr;
    AVPacket* pendingPacket = nullptr;
    AVFrame* frame = nullptr;
    SwsContext* swsContext = nullptr;
    const std::atomic_bool* interruptFlag = nullptr;
    HwDeviceAcquireFn hwAcquire = nullptr;
    void* hwOpaque = nullptr;
    AVBufferRef* hwDeviceRef = nullptr;
    AVBufferRef* hwFramesRef = nullptr;
    bool hwFramesPoolActive = false;
    double hwFramesInitMs = 0.0;
    double lastAvformatFlushMs = 0.0;
    double lastCodecFlushMs = 0.0;

    int streamIndex = -1;
    bool eof = false;
    bool flushSent = false;
    bool hasPendingPacket = false;
    bool prefetchedActive = false;
    bool hardwareRequested = false;
    bool hardwareActive = false;
    bool hardwareFailed = false;
    bool formatChanged = false;
    bool discardEnabledBySeek = false;
    AVPixelFormat sourcePixelFormat = AV_PIX_FMT_NONE;
    AVPixelFormat hwPixelFormat = AV_PIX_FMT_NONE;
    AVPixelFormat outputPixelFormat = AV_PIX_FMT_RGBA;

    std::uint32_t sourceWidth = 0;
    std::uint32_t sourceHeight = 0;
    std::uint32_t outputWidth = 0;
    std::uint32_t outputHeight = 0;
    std::int32_t decodedFrameBytes = 0;
    std::int64_t startTimestamp = 0;
    std::int64_t lastFramePts100ns = 0;
    std::int64_t frameDuration100ns = 0;
    std::int64_t dropUntil100ns = kNoDropTarget;
    std::int64_t dropTolerance100ns = 0;
    std::int64_t seekCatchUpStartMs = 0;
    std::int64_t seekDroppedFrames = 0;
    double lastSeekDemuxMs = 0.0;
    double lastSeekFlushMs = 0.0;
    double seekFirstSendMs = -1.0;
    double seekFirstReceiveMs = -1.0;
    double seekMaxSendMs = 0.0;
    double seekMaxReceiveMs = 0.0;
    int seekSendCalls = 0;
    int seekReceiveCalls = 0;
    double durationSeconds = 0.0;
    OutputLimit outputLimit;
    IVideoDecodeBackend backend = IVideoDecodeBackend::None;
    DecoderOpenTimings timings;
    int threadCount = 0;
    int threadType = FF_THREAD_FRAME | FF_THREAD_SLICE;
    int swsFlags = SWS_FAST_BILINEAR;
    bool swsFlagsConfigured = false;

    static int interruptCallback(void* opaque) noexcept
    {
        const auto* impl = static_cast<const Impl*>(opaque);
        return impl->interruptFlag != nullptr && impl->interruptFlag->load(std::memory_order_relaxed) ? 1 : 0;
    }

    static AVPixelFormat getFormatCallback(AVCodecContext* context, const AVPixelFormat* formats) noexcept
    {
        auto* impl = static_cast<Impl*>(context->opaque);
        if (impl != nullptr && impl->hardwareRequested) {
            for (const AVPixelFormat* format = formats; *format != AV_PIX_FMT_NONE; ++format) {
                if (*format == impl->hwPixelFormat) {
                    return *format;
                }
            }
            impl->hardwareFailed = true;
        }
        return formats[0];
    }

    void resetReadState() noexcept
    {
        eof = false;
        flushSent = false;
        hasPendingPacket = false;
        prefetchedActive = false;
        dropUntil100ns = kNoDropTarget;
        discardEnabledBySeek = false;
        lastFramePts100ns = 0;
        formatChanged = false;
        if (pendingPacket != nullptr) {
            av_packet_unref(pendingPacket);
        }
        if (packet != nullptr) {
            av_packet_unref(packet);
        }
        if (frame != nullptr) {
            av_frame_unref(frame);
        }
        restoreDiscard();
    }

    void restoreDiscard() noexcept
    {
        if (discardEnabledBySeek && stream != nullptr) {
            stream->discard = AVDISCARD_DEFAULT;
        }
        discardEnabledBySeek = false;
    }

    bool configureOutput(std::uint32_t inputWidth, std::uint32_t inputHeight, AVPixelFormat inputPixelFormat, std::string& error)
    {
        if (inputWidth == 0 || inputHeight == 0 || inputWidth > kMaximumFrameDimension || inputHeight > kMaximumFrameDimension) {
            error = "Video reports invalid source dimensions";
            return false;
        }
        std::uint32_t targetWidth = inputWidth;
        std::uint32_t targetHeight = inputHeight;
        if (outputLimit.mode != IVideoOutputLimitMode::None) {
            const double widthScale = static_cast<double>(outputLimit.width) / static_cast<double>(inputWidth);
            const double heightScale = static_cast<double>(outputLimit.height) / static_cast<double>(inputHeight);
            const double scale = std::min(1.0, outputLimit.mode == IVideoOutputLimitMode::Contain
                ? std::min(widthScale, heightScale)
                : std::max(widthScale, heightScale));
            targetWidth = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::lround(static_cast<double>(inputWidth) * scale)));
            targetHeight = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::lround(static_cast<double>(inputHeight) * scale)));
        }
        std::int32_t frameBytes = 0;
        if (!validateFrameDimensions(targetWidth, targetHeight, frameBytes)) {
            error = "Requested output dimensions are invalid";
            return false;
        }
        const bool sourceMatches = inputWidth == sourceWidth && inputHeight == sourceHeight && inputPixelFormat == sourcePixelFormat;
        const bool outputMatches = targetWidth == outputWidth && targetHeight == outputHeight;
        if (!sourceMatches || !outputMatches) {
            formatChanged = true;
        }
        sourceWidth = inputWidth;
        sourceHeight = inputHeight;
        outputWidth = targetWidth;
        outputHeight = targetHeight;
        sourcePixelFormat = inputPixelFormat;
        decodedFrameBytes = frameBytes;
        if (!hardwareActive && !hardwareRequested) {
            if (!recreateSwsContext(inputWidth, inputHeight, inputPixelFormat, targetWidth, targetHeight, error)) {
                return false;
            }
        }
        return true;
    }

    bool recreateSwsContext(
        std::uint32_t inputWidth,
        std::uint32_t inputHeight,
        AVPixelFormat inputPixelFormat,
        std::uint32_t targetWidth,
        std::uint32_t targetHeight,
        std::string& error)
    {
        if (inputPixelFormat == AV_PIX_FMT_NONE) {
            error = "Video reports an unknown pixel format";
            return false;
        }
        int flags = SWS_FAST_BILINEAR;
        if (inputWidth == targetWidth && inputHeight == targetHeight) {
            flags = swsFlags;
        }
        if (swsContext != nullptr && swsSourceWidth == inputWidth && swsSourceHeight == inputHeight
            && swsSourceFormat == inputPixelFormat && swsTargetWidth == targetWidth && swsTargetHeight == targetHeight
            && swsCurrentFlags == flags) {
            return true;
        }
        if (swsContext != nullptr) {
            sws_freeContext(swsContext);
            swsContext = nullptr;
        }
        swsContext = sws_getContext(
            static_cast<int>(inputWidth),
            static_cast<int>(inputHeight),
            inputPixelFormat,
            static_cast<int>(targetWidth),
            static_cast<int>(targetHeight),
            outputPixelFormat,
            flags,
            nullptr,
            nullptr,
            nullptr);
        if (swsContext == nullptr) {
            error = "sws_getContext failed";
            return false;
        }
        swsSourceWidth = inputWidth;
        swsSourceHeight = inputHeight;
        swsSourceFormat = inputPixelFormat;
        swsTargetWidth = targetWidth;
        swsTargetHeight = targetHeight;
        swsCurrentFlags = flags;
        return true;
    }

    std::uint32_t swsSourceWidth = 0;
    std::uint32_t swsSourceHeight = 0;
    AVPixelFormat swsSourceFormat = AV_PIX_FMT_NONE;
    std::uint32_t swsTargetWidth = 0;
    std::uint32_t swsTargetHeight = 0;
    int swsCurrentFlags = 0;

    bool sendPacketLocked(AVPacket* source, std::string& error)
    {
        if (source != nullptr) {
            av_packet_move_ref(pendingPacket, source);
            hasPendingPacket = true;
        }
        const int result = avcodec_send_packet(codecContext, source == nullptr ? nullptr : pendingPacket);
        if (result == 0) {
            if (hasPendingPacket) {
                av_packet_unref(pendingPacket);
                hasPendingPacket = false;
            }
            return true;
        }
        if (result == AVERROR(EAGAIN)) {
            // The decoder still has output to drain; keep the packet pending.
            return true;
        }
        if (result == AVERROR_EOF) {
            if (hasPendingPacket) {
                av_packet_unref(pendingPacket);
                hasPendingPacket = false;
            }
            eof = true;
            return true;
        }
        error = "avcodec_send_packet failed: " + ffmpegErrorString(result);
        return false;
    }

    ReadStatus receiveFrame(AVFrame* destination, std::string& error)
    {
        for (;;) {
            const auto receiveStart = std::chrono::steady_clock::now();
            const int result = avcodec_receive_frame(codecContext, destination);
            const double receiveMs = elapsedMs(receiveStart);
            if (seekCatchUpStartMs > 0) {
                ++seekReceiveCalls;
                if (seekFirstReceiveMs < 0.0) {
                    seekFirstReceiveMs = receiveMs;
                }
                seekMaxReceiveMs = std::max(seekMaxReceiveMs, receiveMs);
                if (receiveMs > 30.0) {
                    ivideo::debug::write("decoder: slow receive_frame during seek catch-up: %.1fms result=%d",
                        receiveMs, result);
                }
            }
            if (result == 0) {
                return ReadStatus::Frame;
            }
            if (result == AVERROR_EOF) {
                return ReadStatus::EndOfStream;
            }
            if (result != AVERROR(EAGAIN)) {
                error = "avcodec_receive_frame failed: " + ffmpegErrorString(result);
                return ReadStatus::Error;
            }
            if (interruptFlag != nullptr && interruptFlag->load(std::memory_order_relaxed)) {
                error = "Decoding interrupted";
                return ReadStatus::Error;
            }

            if (hasPendingPacket) {
                const auto sendStart = std::chrono::steady_clock::now();
                const int sendResult = avcodec_send_packet(codecContext, pendingPacket);
                const double sendMs = elapsedMs(sendStart);
                if (seekCatchUpStartMs > 0) {
                    ++seekSendCalls;
                    if (seekFirstSendMs < 0.0) {
                        seekFirstSendMs = sendMs;
                    }
                    seekMaxSendMs = std::max(seekMaxSendMs, sendMs);
                    if (seekSendCalls <= 3 || sendMs > 30.0) {
                        ivideo::debug::write(
                            "decoder: send_packet during seek catch-up #%d: %.2fms result=%d size=%d key=%d",
                            seekSendCalls, sendMs, sendResult, pendingPacket != nullptr ? pendingPacket->size : -1,
                            (pendingPacket != nullptr && (pendingPacket->flags & AV_PKT_FLAG_KEY) != 0) ? 1 : 0);
                    }
                }
                if (sendResult == 0 || sendResult == AVERROR_EOF) {
                    av_packet_unref(pendingPacket);
                    hasPendingPacket = false;
                    if (sendResult == AVERROR_EOF) {
                        eof = true;
                    }
                } else if (sendResult != AVERROR(EAGAIN)) {
                    error = "avcodec_send_packet failed: " + ffmpegErrorString(sendResult);
                    return ReadStatus::Error;
                }
                continue;
            }

            if (!eof) {
                int readResult = 0;
                do {
                    readResult = av_read_frame(formatContext, packet);
                } while (readResult == AVERROR(EAGAIN));
                if (readResult == AVERROR_EOF) {
                    eof = true;
                    continue;
                }
                if (readResult < 0) {
                    error = "av_read_frame failed: " + ffmpegErrorString(readResult);
                    return ReadStatus::Error;
                }
                if (packet->stream_index == streamIndex) {
                    av_packet_move_ref(pendingPacket, packet);
                    hasPendingPacket = true;
                } else {
                    av_packet_unref(packet);
                }
                continue;
            }

            if (!flushSent) {
                const int sendResult = avcodec_send_packet(codecContext, nullptr);
                if (sendResult == 0 || sendResult == AVERROR_EOF) {
                    flushSent = true;
                } else if (sendResult != AVERROR(EAGAIN)) {
                    error = "avcodec_send_packet(flush) failed: " + ffmpegErrorString(sendResult);
                    return ReadStatus::Error;
                }
                continue;
            }

            // The decoder is drained and flushed; nothing else can be produced.
            return ReadStatus::EndOfStream;
        }
    }

    std::int64_t normalizePts(const AVFrame* source) const noexcept
    {
        std::int64_t timestamp = source->best_effort_timestamp;
        if (timestamp == AV_NOPTS_VALUE) {
            timestamp = source->pts;
        }
        if (timestamp == AV_NOPTS_VALUE) {
            return lastFramePts100ns + (frameDuration100ns > 0 ? frameDuration100ns : 0);
        }
        const std::int64_t relative = std::max<std::int64_t>(0, timestamp - startTimestamp);
        return av_rescale_q(relative, stream->time_base, kHundredNanosecondTimeBase);
    }

    ReadStatus acceptFrame(AVFrame*& output, std::string& error)
    {
        for (;;) {
            if (prefetchedActive) {
                prefetchedActive = false;
                output = frame;
                return ReadStatus::Frame;
            }
            const ReadStatus status = receiveFrame(frame, error);
            if (status != ReadStatus::Frame) {
                return status;
            }

            const std::int64_t pts100ns = normalizePts(frame);
            lastFramePts100ns = pts100ns;

            if (dropUntil100ns != kNoDropTarget) {
                if (pts100ns + dropTolerance100ns < dropUntil100ns) {
                    ++seekDroppedFrames;
                    av_frame_unref(frame);
                    continue;
                }
                dropUntil100ns = kNoDropTarget;
                restoreDiscard();
                const auto now = std::chrono::system_clock::now().time_since_epoch();
                const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
                ivideo::debug::write(
                    "decoder: seek catch-up done: dropped=%lld frames in %.1fms (demuxSeek=%.2fms flush=%.2fms "
                    "avformatFlush=%.2fms codecFlush=%.2fms) sendCalls=%d firstSend=%.2fms maxSend=%.2fms "
                    "receiveCalls=%d firstReceive=%.2fms maxReceive=%.2fms hardware=%d persistentPool=%d "
                    "-> first frame pts=%.3f",
                    static_cast<long long>(seekDroppedFrames),
                    seekCatchUpStartMs > 0 ? static_cast<double>(nowMs - seekCatchUpStartMs) : -1.0,
                    lastSeekDemuxMs, lastSeekFlushMs, lastAvformatFlushMs, lastCodecFlushMs, seekSendCalls,
                    seekFirstSendMs, seekMaxSendMs, seekReceiveCalls, seekFirstReceiveMs, seekMaxReceiveMs,
                    hardwareActive ? 1 : 0, hwFramesPoolActive ? 1 : 0,
                    static_cast<double>(pts100ns) / 10'000'000.0);
                seekCatchUpStartMs = 0;
                seekDroppedFrames = 0;
            }

            const auto frameFormat = static_cast<AVPixelFormat>(frame->format);
            if (hardwareActive && frameFormat != hwPixelFormat) {
                // A decoder fell back to software mid-stream. Report the format
                // change so the player can switch to the CPU presentation path.
                hardwareActive = false;
                hardwareRequested = false;
                hardwareFailed = true;
                backend = IVideoDecodeBackend::Software;
            }
            if (frame->width <= 0 || frame->height <= 0) {
                av_frame_unref(frame);
                error = "Decoder produced a frame with invalid dimensions";
                return ReadStatus::Error;
            }
            if (static_cast<std::uint32_t>(frame->width) != sourceWidth
                || static_cast<std::uint32_t>(frame->height) != sourceHeight
                || (!hardwareActive && frameFormat != sourcePixelFormat)) {
                if (!configureOutput(
                        static_cast<std::uint32_t>(frame->width),
                        static_cast<std::uint32_t>(frame->height),
                        frameFormat,
                        error)) {
                    av_frame_unref(frame);
                    return ReadStatus::Error;
                }
                formatChanged = true;
            }
            output = frame;
            return ReadStatus::Frame;
        }
    }

    bool configureFromContext(const OutputLimit& requestedLimit, std::string& error)
    {
        outputLimit = requestedLimit;
        return configureOutput(
            static_cast<std::uint32_t>(std::max(0, codecContext->width)),
            static_cast<std::uint32_t>(std::max(0, codecContext->height)),
            codecContext->pix_fmt,
            error);
    }

    void computeFrameDuration()
    {
        AVRational rate = stream != nullptr ? stream->avg_frame_rate : AVRational{0, 1};
        if (rate.num <= 0 || rate.den <= 0) {
            rate = stream != nullptr ? stream->r_frame_rate : AVRational{0, 1};
        }
        if (rate.num > 0 && rate.den > 0) {
            frameDuration100ns = static_cast<std::int64_t>(10'000'000.0 * static_cast<double>(rate.den) / static_cast<double>(rate.num));
        } else {
            frameDuration100ns = 0;
        }
        dropTolerance100ns = frameDuration100ns > 0 ? frameDuration100ns / 2 : 0;
    }

    void computeDuration()
    {
        durationSeconds = 0.0;
        if (stream != nullptr && stream->duration > 0) {
            durationSeconds = av_q2d(stream->time_base) * static_cast<double>(stream->duration);
        } else if (formatContext != nullptr && formatContext->duration > 0) {
            durationSeconds = static_cast<double>(formatContext->duration) / AV_TIME_BASE;
        }
        if (durationSeconds < 0.0) {
            durationSeconds = 0.0;
        }
    }

    void freeDecoderObjects() noexcept
    {
        ivideo::debug::write(
            "decoder close: begin (sws=%p packet=%p pendingPacket=%p frame=%p hwDevice=%p codecCtx=%p fmtCtx=%p)",
            static_cast<void*>(swsContext), static_cast<void*>(packet), static_cast<void*>(pendingPacket),
            static_cast<void*>(frame), hwDeviceRef != nullptr ? static_cast<void*>(hwDeviceRef->data) : nullptr,
            static_cast<void*>(codecContext), static_cast<void*>(formatContext));
        if (swsContext != nullptr) {
            sws_freeContext(swsContext);
            swsContext = nullptr;
        }
        swsSourceWidth = 0;
        swsSourceHeight = 0;
        swsSourceFormat = AV_PIX_FMT_NONE;
        swsTargetWidth = 0;
        swsTargetHeight = 0;
        swsCurrentFlags = 0;
        if (frame != nullptr) {
            av_frame_free(&frame);
        }
        if (pendingPacket != nullptr) {
            av_packet_free(&pendingPacket);
        }
        if (packet != nullptr) {
            av_packet_free(&packet);
        }
        if (hwFramesRef != nullptr) {
            av_buffer_unref(&hwFramesRef);
        }
        if (hwDeviceRef != nullptr) {
            av_buffer_unref(&hwDeviceRef);
        }
        if (codecContext != nullptr) {
            avcodec_free_context(&codecContext);
        }
        if (formatContext != nullptr) {
            avformat_close_input(&formatContext);
        }
        codec = nullptr;
        stream = nullptr;
        streamIndex = -1;
        ivideo::debug::write("decoder close: done");
    }

    void resetMetadata() noexcept
    {
        sourcePixelFormat = AV_PIX_FMT_NONE;
        hwPixelFormat = AV_PIX_FMT_NONE;
        sourceWidth = 0;
        sourceHeight = 0;
        outputWidth = 0;
        outputHeight = 0;
        decodedFrameBytes = 0;
        startTimestamp = 0;
        lastFramePts100ns = 0;
        frameDuration100ns = 0;
        dropUntil100ns = kNoDropTarget;
        dropTolerance100ns = 0;
        durationSeconds = 0.0;
        outputLimit = {};
        backend = IVideoDecodeBackend::None;
        hardwareRequested = false;
        hardwareActive = false;
        hardwareFailed = false;
        formatChanged = false;
        eof = false;
        flushSent = false;
        hasPendingPacket = false;
        prefetchedActive = false;
        discardEnabledBySeek = false;
        timings = {};
    }

    bool openAttempt(const std::string& path, const OutputLimit& requestedLimit, bool skipStreamInfo, bool allowHardware, std::string& error);
};

bool FFmpegDecoder::Impl::openAttempt(
    const std::string& path,
    const OutputLimit& requestedLimit,
    bool skipStreamInfo,
    bool allowHardware,
    std::string& error)
{
    const auto attemptStart = std::chrono::steady_clock::now();
    outputLimit = requestedLimit;
    threadCount = environmentInt("IVIDEO_THREADS", 0);
    threadType = environmentThreadType();
    swsFlags = environmentInt("IVIDEO_SWS_FLAGS", SWS_FAST_BILINEAR);

    timings = {};
    timings.skippedStreamInfo = skipStreamInfo;

    formatContext = avformat_alloc_context();
    if (formatContext == nullptr) {
        error = "avformat_alloc_context failed";
        return false;
    }
    formatContext->interrupt_callback.callback = &Impl::interruptCallback;
    formatContext->interrupt_callback.opaque = this;
    // Local-file tuning: bound probing so open() never scans far into the file,
    // and keep the analyze duration short. Both are overridable for benchmarks.
    const int probeSize = environmentInt("IVIDEO_PROBESIZE", 1 << 21);
    if (probeSize > 0) {
        formatContext->probesize = probeSize;
    }
    const int analyzeUs = environmentInt("IVIDEO_ANALYZE_US", 500'000);
    if (analyzeUs > 0) {
        formatContext->max_analyze_duration = analyzeUs;
    }

    const auto demuxStart = std::chrono::steady_clock::now();
    int result = avformat_open_input(&formatContext, path.c_str(), nullptr, nullptr);
    timings.demuxMs = elapsedMs(demuxStart);
    if (result < 0) {
        error = "avformat_open_input failed: " + ffmpegErrorString(result);
        return false;
    }

    codec = nullptr;
    result = av_find_best_stream(formatContext, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
    const bool headerUsable = result >= 0 && streamHasUsableHeader(formatContext->streams[result]);
    if (!skipStreamInfo || !headerUsable) {
        const auto infoStart = std::chrono::steady_clock::now();
        result = avformat_find_stream_info(formatContext, nullptr);
        timings.streamInfoMs = elapsedMs(infoStart);
        timings.skippedStreamInfo = false;
        if (result < 0) {
            error = "avformat_find_stream_info failed: " + ffmpegErrorString(result);
            return false;
        }
        result = av_find_best_stream(formatContext, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
    }
    if (result < 0) {
        error = "No video stream found: " + ffmpegErrorString(result);
        return false;
    }
    streamIndex = result;
    stream = formatContext->streams[streamIndex];
    if (codec == nullptr) {
        codec = avcodec_find_decoder(stream->codecpar->codec_id);
    }
    if (codec == nullptr) {
        error = "No decoder available for the video stream";
        return false;
    }

    codecContext = avcodec_alloc_context3(codec);
    if (codecContext == nullptr) {
        error = "avcodec_alloc_context3 failed";
        return false;
    }
    result = avcodec_parameters_to_context(codecContext, stream->codecpar);
    if (result < 0) {
        error = "avcodec_parameters_to_context failed: " + ffmpegErrorString(result);
        return false;
    }
    codecContext->thread_count = threadCount;
    codecContext->thread_type = threadType;
    codecContext->flags2 |= AV_CODEC_FLAG2_FAST;
    codecContext->pkt_timebase = stream->time_base;
    codecContext->opaque = this;

    HwDecodeDevice hwDevice;
    if (allowHardware && hwAcquire != nullptr && environmentInt("IVIDEO_HWDECODE", 1) != 0) {
        timings.hardwareTried = true;
        if (hwAcquire(hwOpaque, hwDevice) && hwDevice.device != nullptr && hwDevice.pixelFormat >= 0) {
            hwDeviceRef = av_buffer_ref(hwDevice.device);
            if (hwDeviceRef != nullptr) {
                codecContext->hw_device_ctx = av_buffer_ref(hwDeviceRef);
                if (codecContext->hw_device_ctx != nullptr) {
                    codecContext->get_format = &Impl::getFormatCallback;
                    hwPixelFormat = static_cast<AVPixelFormat>(hwDevice.pixelFormat);
                    hardwareRequested = true;
                } else {
                    av_buffer_unref(&hwDeviceRef);
                }
            }
        }
    }

    if (hardwareRequested) {
        // Optional persistent AVHWFramesContext: creating and owning the
        // D3D11VA surface pool ourselves may remove the first-send-after-flush
        // stall observed on some drivers (diagnostic, env-gated for now).
        const int framesPoolSize = environmentInt("IVIDEO_HW_FRAMES_POOL", 0);
        if (framesPoolSize > 0 && codecContext->hw_device_ctx != nullptr) {
            const auto poolStart = std::chrono::steady_clock::now();
            AVBufferRef* framesRef = av_hwframe_ctx_alloc(codecContext->hw_device_ctx);
            if (framesRef != nullptr) {
                auto* frames = reinterpret_cast<AVHWFramesContext*>(framesRef->data);
                AVPixelFormat swFormat = codecContext->sw_pix_fmt;
                if (swFormat == AV_PIX_FMT_NONE) {
                    swFormat = codecContext->pix_fmt;
                }
                if (swFormat == AV_PIX_FMT_NONE) {
                    swFormat = AV_PIX_FMT_NV12;
                }
                frames->format = hwPixelFormat;
                frames->sw_format = swFormat;
                frames->width = codecContext->width;
                frames->height = codecContext->height;
                frames->initial_pool_size = framesPoolSize;
                const int initResult = av_hwframe_ctx_init(framesRef);
                hwFramesInitMs = elapsedMs(poolStart);
                if (initResult >= 0) {
                    codecContext->hw_frames_ctx = av_buffer_ref(framesRef);
                    if (codecContext->hw_frames_ctx == nullptr) {
                        av_buffer_unref(&framesRef);
                        error = "Could not retain the hardware frames context";
                        return false;
                    }
                    hwFramesRef = framesRef;
                    hwFramesPoolActive = true;
                    ivideo::debug::write(
                        "decoder: persistent hw frames pool created size=%d format=%d swFormat=%d %dx%d init=%.2fms",
                        framesPoolSize, static_cast<int>(frames->format), static_cast<int>(swFormat), frames->width,
                        frames->height, hwFramesInitMs);
                } else {
                    av_buffer_unref(&framesRef);
                    ivideo::debug::write("decoder: hw frames pool init failed result=%d (falling back to lazy pool)",
                        initResult);
                }
            }
        }
        // Queue entries, the retained presentation frame and the worker's
        // borrowed frame must fit beside the decoder's reference surfaces.
        constexpr int minimumExtraHwFrames = static_cast<int>(kMaximumGpuFramePoolCapacity) + 3;
        const int extraHwFrames = std::max(minimumExtraHwFrames,
            environmentInt("IVIDEO_EXTRA_HW_FRAMES", minimumExtraHwFrames));
        codecContext->extra_hw_frames = extraHwFrames;
        ivideo::debug::write("decoder: extra_hw_frames=%d", extraHwFrames);
        // Hardware decode shares GameMaker's immediate context; frame threading
        // multiplies the hw surface pool and adds flush/latency stalls without
        // helping (the GPU decoder is already parallel). Default to one decode
        // thread unless the benchmark explicitly overrides it.
        if (std::getenv("IVIDEO_THREADS") == nullptr) {
            codecContext->thread_count = 1;
        }
        ivideo::debug::write("decoder: hardware decode requested (pixelFormat=%d), thread_count=%d",
            static_cast<int>(hwPixelFormat), codecContext->thread_count);
    }

    const auto codecStart = std::chrono::steady_clock::now();
    result = avcodec_open2(codecContext, codec, nullptr);
    timings.codecMs = elapsedMs(codecStart);
    if (result < 0) {
        error = "avcodec_open2 failed: " + ffmpegErrorString(result);
        return false;
    }

    packet = av_packet_alloc();
    pendingPacket = av_packet_alloc();
    frame = av_frame_alloc();
    if (packet == nullptr || pendingPacket == nullptr || frame == nullptr) {
        error = "Could not allocate FFmpeg packet/frame";
        return false;
    }

    if (stream->start_time != AV_NOPTS_VALUE) {
        startTimestamp = stream->start_time;
    } else if (formatContext->start_time != AV_NOPTS_VALUE) {
        startTimestamp = av_rescale_q(formatContext->start_time, av_make_q(1, AV_TIME_BASE), stream->time_base);
    }
    computeFrameDuration();
    computeDuration();

    if (!configureFromContext(requestedLimit, error)) {
        if (codecContext->width <= 0 || codecContext->height <= 0 || codecContext->pix_fmt == AV_PIX_FMT_NONE) {
            // Some decoders only expose dimensions after the first decoded
            // frame; defer output configuration to the first acceptFrame().
            error.clear();
            outputLimit = requestedLimit;
        } else {
            return false;
        }
    }

    // Decode the first frame during open so (a) hardware decode is verified
    // before the player commits to the GPU path, and (b) output dimensions are
    // exact even for streams whose pixel format is only known after decoding.
    const auto firstFrameStart = std::chrono::steady_clock::now();
    AVFrame* firstFrame = nullptr;
    const ReadStatus firstStatus = acceptFrame(firstFrame, error);
    timings.firstFrameMs = elapsedMs(firstFrameStart);
    if (firstStatus != ReadStatus::Frame) {
        if (firstStatus == ReadStatus::EndOfStream) {
            error = "Video stream contains no decodable frames";
            return false;
        }
        return false;
    }
    if (hardwareRequested && static_cast<AVPixelFormat>(firstFrame->format) == hwPixelFormat) {
        hardwareActive = true;
        backend = IVideoDecodeBackend::D3D11VA;
        timings.hardwareAccepted = true;
        if (!configureOutput(
                static_cast<std::uint32_t>(firstFrame->width),
                static_cast<std::uint32_t>(firstFrame->height),
                static_cast<AVPixelFormat>(firstFrame->format),
                error)) {
            return false;
        }
    } else {
        hardwareActive = false;
        hardwareRequested = false;
        if (hwDeviceRef != nullptr) {
            av_buffer_unref(&hwDeviceRef);
            // The codec owns its hw_device_ctx reference until close/free.
            // Overwriting it here would leak that reference on software fallback.
            codecContext->get_format = nullptr;
        }
        backend = IVideoDecodeBackend::Software;
        if (!configureOutput(
                static_cast<std::uint32_t>(firstFrame->width),
                static_cast<std::uint32_t>(firstFrame->height),
                static_cast<AVPixelFormat>(firstFrame->format),
                error)) {
            return false;
        }
    }
    prefetchedActive = true;
    formatChanged = false;
    timings.totalMs = elapsedMs(attemptStart);
    return true;
}

FFmpegDecoder::FFmpegDecoder()
    : impl_(std::make_unique<Impl>()) {}

FFmpegDecoder::~FFmpegDecoder()
{
    close();
}

void FFmpegDecoder::setInterruptFlag(const std::atomic_bool* interruptFlag) noexcept
{
    impl_->interruptFlag = interruptFlag;
}

void FFmpegDecoder::setHwDeviceProvider(HwDeviceAcquireFn acquire, void* opaque) noexcept
{
    impl_->hwAcquire = acquire;
    impl_->hwOpaque = opaque;
}

bool FFmpegDecoder::open(const std::string& path, const OutputLimit& outputLimit, std::string& error)
{
    close();
    error.clear();

    const bool allowHardware = impl_->hwAcquire != nullptr && environmentInt("IVIDEO_HWDECODE", 1) != 0;
    const bool fastOpen = environmentInt("IVIDEO_FAST_OPEN", 1) != 0;

    struct Attempt {
        bool skipStreamInfo;
        bool hardware;
    };
    Attempt attempts[4]{};
    int attemptCount = 0;
    if (fastOpen) {
        attempts[attemptCount++] = {true, allowHardware};
        if (allowHardware) {
            attempts[attemptCount++] = {true, false};
        }
    }
    attempts[attemptCount++] = {false, allowHardware};
    if (allowHardware) {
        attempts[attemptCount++] = {false, false};
    }

    std::string lastError;
    for (int index = 0; index < attemptCount; ++index) {
        if (impl_->openAttempt(path, outputLimit, attempts[index].skipStreamInfo, attempts[index].hardware, lastError)) {
            return true;
        }
        impl_->freeDecoderObjects();
        impl_->resetMetadata();
    }
    error = lastError.empty() ? "Could not open the video stream" : lastError;
    return false;
}

void FFmpegDecoder::close()
{
    if (!impl_) {
        return;
    }
    impl_->freeDecoderObjects();
    impl_->resetMetadata();
}

bool FFmpegDecoder::reconfigureOutput(const OutputLimit& outputLimit, std::string& error)
{
    if (impl_->formatContext == nullptr || impl_->codecContext == nullptr) {
        error = "Decoder is not open";
        return false;
    }
    if (impl_->hardwareActive) {
        // Only the reported output size changes; the GPU backend scales.
        impl_->outputLimit = outputLimit;
        return impl_->configureOutput(impl_->sourceWidth, impl_->sourceHeight, impl_->sourcePixelFormat, error);
    }
    return impl_->configureFromContext(outputLimit, error);
}

bool FFmpegDecoder::seek(double seconds, std::string& error)
{
    if (impl_->formatContext == nullptr || impl_->stream == nullptr || impl_->codecContext == nullptr) {
        error = "Decoder is not open";
        return false;
    }
    std::int64_t target100ns = 0;
    if (!secondsTo100ns(seconds, target100ns)) {
        error = "Invalid seek target";
        return false;
    }
    target100ns = static_cast<std::int64_t>(std::llround(seconds * 10'000'000.0));
    const auto relativeTimestamp = av_rescale_q(target100ns, kHundredNanosecondTimeBase, impl_->stream->time_base);
    if (relativeTimestamp < 0
        || (impl_->startTimestamp > 0 && relativeTimestamp > INT64_MAX - impl_->startTimestamp)) {
        error = "Seek timestamp exceeds the stream time base";
        return false;
    }
    const auto timestamp = impl_->startTimestamp + relativeTimestamp;
    const auto demuxStart = std::chrono::steady_clock::now();
    const int result = av_seek_frame(impl_->formatContext, impl_->streamIndex, timestamp, AVSEEK_FLAG_BACKWARD);
    impl_->lastSeekDemuxMs = elapsedMs(demuxStart);
    if (result < 0) {
        error = "av_seek_frame failed: " + ffmpegErrorString(result);
        return false;
    }
    const auto flushStart = std::chrono::steady_clock::now();
    avformat_flush(impl_->formatContext);
    const auto avformatFlushEnd = std::chrono::steady_clock::now();
    // Diagnostic only: IVIDEO_SEEK_FLUSH=0 skips the decoder flush after a
    // seek that lands on a keyframe (IDR) to measure whether the first-send
    // stall comes from flush-forced decoder/hwaccel state resetting.
    const bool skipFlush = environmentInt("IVIDEO_SEEK_NO_FLUSH", 0) != 0
        || environmentInt("IVIDEO_SEEK_FLUSH", 1) == 0;
    if (!skipFlush) {
        avcodec_flush_buffers(impl_->codecContext);
    } else {
        ivideo::debug::write("decoder: seek diagnostic: avcodec_flush_buffers SKIPPED (IVIDEO_SEEK_NO_FLUSH=1)");
    }
    impl_->lastAvformatFlushMs = elapsedMs(flushStart);
    impl_->lastCodecFlushMs = elapsedMs(avformatFlushEnd);
    if (environmentInt("IVIDEO_SEEK_DRAIN", 0) != 0) {
        AVFrame* drainFrame = av_frame_alloc();
        if (drainFrame != nullptr) {
            while (avcodec_receive_frame(impl_->codecContext, drainFrame) == 0) {
                av_frame_unref(drainFrame);
            }
            av_frame_free(&drainFrame);
        }
    }
    impl_->lastSeekFlushMs = elapsedMs(flushStart);
    impl_->resetReadState();
    impl_->dropUntil100ns = target100ns;
    impl_->dropTolerance100ns = impl_->frameDuration100ns > 0 ? impl_->frameDuration100ns / 2 : 0;
    impl_->seekDroppedFrames = 0;
    impl_->seekFirstSendMs = -1.0;
    impl_->seekFirstReceiveMs = -1.0;
    impl_->seekMaxSendMs = 0.0;
    impl_->seekMaxReceiveMs = 0.0;
    impl_->seekSendCalls = 0;
    impl_->seekReceiveCalls = 0;
    impl_->seekCatchUpStartMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch())
                                    .count();
    ivideo::debug::write(
        "decoder: seek target=%.4fs (demuxSeek=%.2fms flush=%.2fms avformatFlush=%.2fms codecFlush=%.2fms hardware=%d "
        "persistentPool=%d)",
        seconds, impl_->lastSeekDemuxMs, impl_->lastSeekFlushMs, impl_->lastAvformatFlushMs,
        impl_->lastCodecFlushMs, impl_->hardwareActive ? 1 : 0, impl_->hwFramesPoolActive ? 1 : 0);
    if (environmentInt("IVIDEO_SEEK_DISCARD", 1) != 0 && impl_->stream->discard != AVDISCARD_NONREF) {
        impl_->stream->discard = AVDISCARD_NONREF;
        impl_->discardEnabledBySeek = true;
    }
    return true;
}

FFmpegDecoder::ReadStatus FFmpegDecoder::readFrame(AVFrame*& frame, std::string& error)
{
    frame = nullptr;
    if (impl_->formatContext == nullptr || impl_->codecContext == nullptr) {
        error = "Decoder is not open";
        return ReadStatus::Error;
    }
    return impl_->acceptFrame(frame, error);
}

FFmpegDecoder::ConvertStatus FFmpegDecoder::convertInto(AVFrame* frame, std::uint8_t* destination, std::string& error)
{
    if (frame == nullptr || destination == nullptr) {
        error = "Invalid frame conversion arguments";
        return ConvertStatus::Error;
    }
    if (impl_->hardwareActive) {
        error = "Hardware frames cannot be converted on the CPU path";
        return ConvertStatus::Error;
    }
    const auto format = static_cast<AVPixelFormat>(frame->format);
    if (format != impl_->sourcePixelFormat || static_cast<std::uint32_t>(frame->width) != impl_->sourceWidth
        || static_cast<std::uint32_t>(frame->height) != impl_->sourceHeight) {
        if (!impl_->configureOutput(
                static_cast<std::uint32_t>(frame->width),
                static_cast<std::uint32_t>(frame->height),
                format,
                error)) {
            return ConvertStatus::Error;
        }
        impl_->formatChanged = true;
    }
    const int width = static_cast<int>(impl_->outputWidth);
    const int height = static_cast<int>(impl_->outputHeight);
    const int destinationStride = width * 4;
    if (width == frame->width && height == frame->height) {
        if (format == AV_PIX_FMT_RGBA) {
            if (copyRowsRgba(frame, destination, width, height, destinationStride)) {
                return ConvertStatus::Ok;
            }
        } else if (format == AV_PIX_FMT_BGRA || format == AV_PIX_FMT_BGR0) {
            if (copyRowsBgraToRgba(frame, destination, width, height, destinationStride)) {
                return ConvertStatus::Ok;
            }
        }
    }
    if (impl_->swsContext == nullptr) {
        error = "No scaler configured";
        return ConvertStatus::Error;
    }
    std::uint8_t* destinationData[4]{destination, nullptr, nullptr, nullptr};
    int destinationLinesize[4]{destinationStride, 0, 0, 0};
    const int scaledHeight = sws_scale(
        impl_->swsContext,
        frame->data,
        frame->linesize,
        0,
        frame->height,
        destinationData,
        destinationLinesize);
    if (scaledHeight <= 0) {
        error = "sws_scale failed";
        return ConvertStatus::Error;
    }
    return ConvertStatus::Ok;
}

bool FFmpegDecoder::formatChanged() const noexcept
{
    return impl_->formatChanged;
}

void FFmpegDecoder::clearFormatChanged() noexcept
{
    impl_->formatChanged = false;
}

std::uint32_t FFmpegDecoder::sourceWidth() const noexcept { return impl_->sourceWidth; }
std::uint32_t FFmpegDecoder::sourceHeight() const noexcept { return impl_->sourceHeight; }
std::uint32_t FFmpegDecoder::outputWidth() const noexcept { return impl_->outputWidth; }
std::uint32_t FFmpegDecoder::outputHeight() const noexcept { return impl_->outputHeight; }
std::int32_t FFmpegDecoder::frameBytes() const noexcept { return impl_->decodedFrameBytes; }
double FFmpegDecoder::duration() const noexcept { return impl_->durationSeconds; }
double FFmpegDecoder::frameDurationSeconds() const noexcept
{
    return static_cast<double>(impl_->frameDuration100ns) / 10'000'000.0;
}
IVideoDecodeBackend FFmpegDecoder::backend() const noexcept { return impl_->backend; }
const DecoderOpenTimings& FFmpegDecoder::openTimings() const noexcept { return impl_->timings; }
std::int64_t FFmpegDecoder::lastFramePts100ns() const noexcept { return impl_->lastFramePts100ns; }
