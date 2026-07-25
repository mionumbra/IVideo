#include "IVideo_ffmpeg_decoder.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixfmt.h>
#include <libavutil/rational.h>
#include <libswscale/swscale.h>
}

namespace {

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
    std::uint8_t* rgbaBuffer = nullptr;
    std::uint8_t* rgbaData[4]{};
    int rgbaLinesize[4]{};
    int streamIndex = -1;
    bool eof = false;
    std::uint32_t sourceWidth = 0;
    std::uint32_t sourceHeight = 0;
    std::uint32_t outputWidth = 0;
    std::uint32_t outputHeight = 0;
    std::int32_t decodedFrameBytes = 0;
    double durationSeconds = 0.0;

    bool configureScaling(const OutputLimit& outputLimit, std::string& error)
    {
        std::uint32_t targetWidth = sourceWidth;
        std::uint32_t targetHeight = sourceHeight;

        if (outputLimit.mode != IVideoOutputLimitMode::None) {
            const double widthScale = static_cast<double>(outputLimit.width) / static_cast<double>(sourceWidth);
            const double heightScale = static_cast<double>(outputLimit.height) / static_cast<double>(sourceHeight);
            const double scale = std::min(1.0, outputLimit.mode == IVideoOutputLimitMode::Contain
                ? std::min(widthScale, heightScale)
                : std::max(widthScale, heightScale));
            targetWidth = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::lround(sourceWidth * scale)));
            targetHeight = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(std::lround(sourceHeight * scale)));
        }

        std::int32_t frameBytes = 0;
        if (!validateFrameDimensions(targetWidth, targetHeight, frameBytes)) {
            error = "Requested output dimensions are invalid";
            return false;
        }

        SwsContext* newSwsContext = sws_getContext(
            static_cast<int>(sourceWidth),
            static_cast<int>(sourceHeight),
            codecContext->pix_fmt,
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

        auto* newBuffer = static_cast<std::uint8_t*>(av_malloc(static_cast<std::size_t>(frameBytes)));
        if (!newBuffer) {
            sws_freeContext(newSwsContext);
            error = "Could not allocate RGBA conversion buffer";
            return false;
        }

        std::uint8_t* newData[4]{};
        int newLinesize[4]{};
        const int fillResult = av_image_fill_arrays(
            newData,
            newLinesize,
            newBuffer,
            AV_PIX_FMT_RGBA,
            static_cast<int>(targetWidth),
            static_cast<int>(targetHeight),
            1);
        if (fillResult < 0) {
            av_free(newBuffer);
            sws_freeContext(newSwsContext);
            error = "av_image_fill_arrays failed: " + ffmpegErrorString(fillResult);
            return false;
        }

        if (rgbaBuffer) {
            av_free(rgbaBuffer);
        }
        if (swsContext) {
            sws_freeContext(swsContext);
        }

        swsContext = newSwsContext;
        rgbaBuffer = newBuffer;
        std::memcpy(rgbaData, newData, sizeof(rgbaData));
        std::memcpy(rgbaLinesize, newLinesize, sizeof(rgbaLinesize));
        outputWidth = targetWidth;
        outputHeight = targetHeight;
        decodedFrameBytes = frameBytes;
        return true;
    }

    bool convertFrame(std::shared_ptr<Frame>& outputFrame, std::string& error)
    {
        const int scaledHeight = sws_scale(
            swsContext,
            frame->data,
            frame->linesize,
            0,
            frame->height,
            rgbaData,
            rgbaLinesize);
        if (scaledHeight <= 0) {
            error = "sws_scale failed";
            return false;
        }

        auto converted = std::make_shared<Frame>();
        const std::int64_t pts = frame->best_effort_timestamp == AV_NOPTS_VALUE ? 0 : frame->best_effort_timestamp;
        converted->pts100ns = static_cast<std::int64_t>(av_q2d(stream->time_base) * static_cast<double>(pts) * 10'000'000.0);
        converted->width = outputWidth;
        converted->height = outputHeight;
        converted->rgba.assign(rgbaBuffer, rgbaBuffer + decodedFrameBytes);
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

bool FFmpegDecoder::open(const std::string& path, const OutputLimit& outputLimit, std::string& error)
{
    close();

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

    impl_->sourceWidth = static_cast<std::uint32_t>(impl_->codecContext->width);
    impl_->sourceHeight = static_cast<std::uint32_t>(impl_->codecContext->height);
    if (impl_->sourceWidth == 0 || impl_->sourceHeight == 0) {
        error = "Video reports invalid source dimensions";
        return false;
    }

    if (!impl_->configureScaling(outputLimit, error)) {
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
    if (impl_->rgbaBuffer) {
        av_free(impl_->rgbaBuffer);
        impl_->rgbaBuffer = nullptr;
    }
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
    impl_->sourceWidth = 0;
    impl_->sourceHeight = 0;
    impl_->outputWidth = 0;
    impl_->outputHeight = 0;
    impl_->decodedFrameBytes = 0;
    impl_->durationSeconds = 0.0;
    std::memset(impl_->rgbaData, 0, sizeof(impl_->rgbaData));
    std::memset(impl_->rgbaLinesize, 0, sizeof(impl_->rgbaLinesize));
}

bool FFmpegDecoder::reconfigureOutput(const OutputLimit& outputLimit, std::string& error)
{
    return impl_->configureScaling(outputLimit, error);
}

bool FFmpegDecoder::seek(double seconds, std::string& error)
{
    if (!impl_->formatContext || !impl_->stream) {
        error = "Decoder is not open";
        return false;
    }
    const auto timestamp = static_cast<std::int64_t>(seconds / av_q2d(impl_->stream->time_base));
    const int result = av_seek_frame(impl_->formatContext, impl_->streamIndex, timestamp, AVSEEK_FLAG_BACKWARD);
    if (result < 0) {
        error = "av_seek_frame failed: " + ffmpegErrorString(result);
        return false;
    }
    avcodec_flush_buffers(impl_->codecContext);
    impl_->eof = false;
    return true;
}

bool FFmpegDecoder::readFrame(std::shared_ptr<Frame>& outputFrame, bool& ended, std::string& error)
{
    outputFrame.reset();
    ended = false;

    while (true) {
        int result = avcodec_receive_frame(impl_->codecContext, impl_->frame);
        if (result == 0) {
            return impl_->convertFrame(outputFrame, error);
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
