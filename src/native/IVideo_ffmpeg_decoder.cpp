#include "IVideo_ffmpeg_decoder.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/mathematics.h>
#include <libavutil/pixfmt.h>
#include <libavutil/rational.h>
#include <libswscale/swscale.h>
}

namespace {

constexpr AVRational kHundredNanosecondTimeBase{1, 10'000'000};

std::string ffmpegErrorString(int error)
{
    char buffer[AV_ERROR_MAX_STRING_SIZE]{};
    av_strerror(error, buffer, sizeof(buffer));
    return std::string(buffer);
}

} // namespace

struct FFmpegDecoder::Impl {
    AVFormatContext* formatContext = nullptr;
    AVCodecContext* codecContext = nullptr;
    const AVCodec* codec = nullptr;
    AVStream* stream = nullptr;
    AVPacket* packet = nullptr;
    AVFrame* frame = nullptr;
    SwsContext* swsContext = nullptr;
    const std::atomic_bool* interruptFlag = nullptr;
    int streamIndex = -1;
    bool eof = false;
    AVPixelFormat sourcePixelFormat = AV_PIX_FMT_NONE;
    std::uint32_t sourceWidth = 0;
    std::uint32_t sourceHeight = 0;
    std::uint32_t outputWidth = 0;
    std::uint32_t outputHeight = 0;
    std::int32_t decodedFrameBytes = 0;
    std::int64_t startTimestamp = 0;
    double durationSeconds = 0.0;
    OutputLimit outputLimit;

    static int interruptCallback(void* opaque) noexcept
    {
        const auto* impl = static_cast<const Impl*>(opaque);
        return impl->interruptFlag && impl->interruptFlag->load(std::memory_order_relaxed) ? 1 : 0;
    }

    bool configureScaling(
        const OutputLimit& requestedOutputLimit,
        int inputWidth,
        int inputHeight,
        AVPixelFormat inputPixelFormat,
        std::string& error)
    {
        if (inputWidth <= 0 || inputHeight <= 0) {
            error = "Video reports invalid source dimensions";
            return false;
        }

        const auto newSourceWidth = static_cast<std::uint32_t>(inputWidth);
        const auto newSourceHeight = static_cast<std::uint32_t>(inputHeight);
        std::uint32_t targetWidth = newSourceWidth;
        std::uint32_t targetHeight = newSourceHeight;

        if (requestedOutputLimit.mode != IVideoOutputLimitMode::None) {
            const double widthScale = static_cast<double>(requestedOutputLimit.width) / static_cast<double>(newSourceWidth);
            const double heightScale = static_cast<double>(requestedOutputLimit.height) / static_cast<double>(newSourceHeight);
            const double scale = std::min(1.0, requestedOutputLimit.mode == IVideoOutputLimitMode::Contain
                ? std::min(widthScale, heightScale)
                : std::max(widthScale, heightScale));
            targetWidth = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::lround(newSourceWidth * scale)));
            targetHeight = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::lround(newSourceHeight * scale)));
        }

        std::int32_t frameBytes = 0;
        if (!validateFrameDimensions(targetWidth, targetHeight, frameBytes)) {
            error = "Requested output dimensions are invalid";
            return false;
        }

        SwsContext* newSwsContext = nullptr;
        if (inputPixelFormat != AV_PIX_FMT_NONE) {
            newSwsContext = sws_getContext(
                inputWidth,
                inputHeight,
                inputPixelFormat,
                static_cast<int>(targetWidth),
                static_cast<int>(targetHeight),
                AV_PIX_FMT_RGBA,
                SWS_BILINEAR,
                nullptr,
                nullptr,
                nullptr);
            if (!newSwsContext) {
                error = "sws_getContext failed";
                return false;
            }
        }

        if (swsContext) {
            sws_freeContext(swsContext);
        }

        swsContext = newSwsContext;
        sourcePixelFormat = inputPixelFormat;
        sourceWidth = newSourceWidth;
        sourceHeight = newSourceHeight;
        outputWidth = targetWidth;
        outputHeight = targetHeight;
        decodedFrameBytes = frameBytes;
        outputLimit = requestedOutputLimit;
        return true;
    }

    bool convertFrame(std::shared_ptr<Frame>& outputFrame, bool& formatChanged, std::string& error)
    {
        const auto framePixelFormat = static_cast<AVPixelFormat>(frame->format);
        if (!swsContext
            || frame->width != static_cast<int>(sourceWidth)
            || frame->height != static_cast<int>(sourceHeight)
            || framePixelFormat != sourcePixelFormat) {
            if (!configureScaling(outputLimit, frame->width, frame->height, framePixelFormat, error)) {
                av_frame_unref(frame);
                return false;
            }
            formatChanged = true;
        }

        auto converted = std::make_shared<Frame>();
        converted->rgba.resize(static_cast<std::size_t>(decodedFrameBytes));

        std::uint8_t* rgbaData[4]{};
        int rgbaLinesize[4]{};
        const int fillResult = av_image_fill_arrays(
            rgbaData,
            rgbaLinesize,
            converted->rgba.data(),
            AV_PIX_FMT_RGBA,
            static_cast<int>(outputWidth),
            static_cast<int>(outputHeight),
            1);
        if (fillResult < 0) {
            av_frame_unref(frame);
            error = "av_image_fill_arrays failed: " + ffmpegErrorString(fillResult);
            return false;
        }

        const int scaledHeight = sws_scale(
            swsContext,
            frame->data,
            frame->linesize,
            0,
            frame->height,
            rgbaData,
            rgbaLinesize);
        if (scaledHeight <= 0) {
            av_frame_unref(frame);
            error = "sws_scale failed";
            return false;
        }

        const std::int64_t pts = frame->best_effort_timestamp == AV_NOPTS_VALUE ? 0 : frame->best_effort_timestamp;
        const std::int64_t relativePts = std::max<std::int64_t>(0, pts - startTimestamp);
        converted->pts100ns = av_rescale_q(relativePts, stream->time_base, kHundredNanosecondTimeBase);
        converted->width = outputWidth;
        converted->height = outputHeight;
        outputFrame = std::move(converted);
        av_frame_unref(frame);
        return true;
    }
};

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

bool FFmpegDecoder::open(const std::string& path, const OutputLimit& outputLimit, std::string& error)
{
    close();

    impl_->formatContext = avformat_alloc_context();
    if (!impl_->formatContext) {
        error = "avformat_alloc_context failed";
        return false;
    }
    impl_->formatContext->interrupt_callback.callback = &Impl::interruptCallback;
    impl_->formatContext->interrupt_callback.opaque = impl_.get();

    int result = avformat_open_input(&impl_->formatContext, path.c_str(), nullptr, nullptr);
    if (result < 0) {
        error = "avformat_open_input failed: " + ffmpegErrorString(result);
        return false;
    }

    result = avformat_find_stream_info(impl_->formatContext, nullptr);
    if (result < 0) {
        error = "avformat_find_stream_info failed: " + ffmpegErrorString(result);
        return false;
    }

    result = av_find_best_stream(impl_->formatContext, AVMEDIA_TYPE_VIDEO, -1, -1, &impl_->codec, 0);
    if (result < 0) {
        error = "No video stream found: " + ffmpegErrorString(result);
        return false;
    }
    impl_->streamIndex = result;

    impl_->stream = impl_->formatContext->streams[impl_->streamIndex];
    impl_->codecContext = avcodec_alloc_context3(impl_->codec);
    if (!impl_->codecContext) {
        error = "avcodec_alloc_context3 failed";
        return false;
    }

    result = avcodec_parameters_to_context(impl_->codecContext, impl_->stream->codecpar);
    if (result < 0) {
        error = "avcodec_parameters_to_context failed: " + ffmpegErrorString(result);
        return false;
    }

    result = avcodec_open2(impl_->codecContext, impl_->codec, nullptr);
    if (result < 0) {
        error = "avcodec_open2 failed: " + ffmpegErrorString(result);
        return false;
    }

    impl_->packet = av_packet_alloc();
    impl_->frame = av_frame_alloc();
    if (!impl_->packet || !impl_->frame) {
        error = "Could not allocate FFmpeg packet/frame";
        return false;
    }

    if (impl_->stream->start_time != AV_NOPTS_VALUE) {
        impl_->startTimestamp = impl_->stream->start_time;
    } else if (impl_->formatContext->start_time != AV_NOPTS_VALUE) {
        impl_->startTimestamp = av_rescale_q(
            impl_->formatContext->start_time,
            AV_TIME_BASE_Q,
            impl_->stream->time_base);
    }

    if (!impl_->configureScaling(
            outputLimit,
            impl_->codecContext->width,
            impl_->codecContext->height,
            impl_->codecContext->pix_fmt,
            error)) {
        return false;
    }

    if (impl_->stream->duration > 0) {
        impl_->durationSeconds = av_q2d(impl_->stream->time_base) * static_cast<double>(impl_->stream->duration);
    } else if (impl_->formatContext->duration > 0) {
        impl_->durationSeconds = static_cast<double>(impl_->formatContext->duration) / AV_TIME_BASE;
    } else {
        impl_->durationSeconds = 0.0;
    }

    impl_->eof = false;
    return true;
}

void FFmpegDecoder::close()
{
    if (impl_->swsContext) {
        sws_freeContext(impl_->swsContext);
        impl_->swsContext = nullptr;
    }
    if (impl_->packet) {
        av_packet_free(&impl_->packet);
    }
    if (impl_->frame) {
        av_frame_free(&impl_->frame);
    }
    if (impl_->codecContext) {
        avcodec_free_context(&impl_->codecContext);
    }
    if (impl_->formatContext) {
        avformat_close_input(&impl_->formatContext);
    }

    impl_->stream = nullptr;
    impl_->codec = nullptr;
    impl_->streamIndex = -1;
    impl_->eof = false;
    impl_->sourcePixelFormat = AV_PIX_FMT_NONE;
    impl_->sourceWidth = 0;
    impl_->sourceHeight = 0;
    impl_->outputWidth = 0;
    impl_->outputHeight = 0;
    impl_->decodedFrameBytes = 0;
    impl_->startTimestamp = 0;
    impl_->durationSeconds = 0.0;
    impl_->outputLimit = {};
}

bool FFmpegDecoder::reconfigureOutput(const OutputLimit& outputLimit, std::string& error)
{
    return impl_->configureScaling(
        outputLimit,
        static_cast<int>(impl_->sourceWidth),
        static_cast<int>(impl_->sourceHeight),
        impl_->sourcePixelFormat,
        error);
}

bool FFmpegDecoder::seek(double seconds, std::string& error)
{
    if (!impl_->formatContext || !impl_->stream) {
        error = "Decoder is not open";
        return false;
    }
    const auto relativeTimestamp = av_rescale_q(
        static_cast<std::int64_t>(std::llround(seconds * AV_TIME_BASE)),
        AV_TIME_BASE_Q,
        impl_->stream->time_base);
    const auto timestamp = impl_->startTimestamp + relativeTimestamp;
    const int result = av_seek_frame(impl_->formatContext, impl_->streamIndex, timestamp, AVSEEK_FLAG_BACKWARD);
    if (result < 0) {
        error = "av_seek_frame failed: " + ffmpegErrorString(result);
        return false;
    }
    avcodec_flush_buffers(impl_->codecContext);
    impl_->eof = false;
    return true;
}

bool FFmpegDecoder::readFrame(
    std::shared_ptr<Frame>& outputFrame,
    bool& ended,
    bool& formatChanged,
    std::string& error)
{
    outputFrame.reset();
    ended = false;
    formatChanged = false;

    while (true) {
        int result = avcodec_receive_frame(impl_->codecContext, impl_->frame);
        if (result == 0) {
            return impl_->convertFrame(outputFrame, formatChanged, error);
        }
        if (result != AVERROR(EAGAIN) && result != AVERROR_EOF) {
            error = "avcodec_receive_frame failed: " + ffmpegErrorString(result);
            return false;
        }

        if (impl_->eof) {
            ended = true;
            return true;
        }

        result = av_read_frame(impl_->formatContext, impl_->packet);
        if (result == AVERROR_EOF) {
            impl_->eof = true;
            avcodec_send_packet(impl_->codecContext, nullptr);
            continue;
        }
        if (result < 0) {
            error = "av_read_frame failed: " + ffmpegErrorString(result);
            return false;
        }

        if (impl_->packet->stream_index == impl_->streamIndex) {
            result = avcodec_send_packet(impl_->codecContext, impl_->packet);
            av_packet_unref(impl_->packet);
            if (result < 0) {
                error = "avcodec_send_packet failed: " + ffmpegErrorString(result);
                return false;
            }
        } else {
            av_packet_unref(impl_->packet);
        }
    }
}

std::uint32_t FFmpegDecoder::sourceWidth() const noexcept { return impl_->sourceWidth; }
std::uint32_t FFmpegDecoder::sourceHeight() const noexcept { return impl_->sourceHeight; }
std::uint32_t FFmpegDecoder::outputWidth() const noexcept { return impl_->outputWidth; }
std::uint32_t FFmpegDecoder::outputHeight() const noexcept { return impl_->outputHeight; }
std::int32_t FFmpegDecoder::frameBytes() const noexcept { return impl_->decodedFrameBytes; }
double FFmpegDecoder::duration() const noexcept { return impl_->durationSeconds; }
