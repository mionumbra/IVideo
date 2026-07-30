#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

#include "IVideo_core.h"

class FFmpegDecoder final {
public:
    FFmpegDecoder();
    ~FFmpegDecoder();

    FFmpegDecoder(const FFmpegDecoder&) = delete;
    FFmpegDecoder& operator=(const FFmpegDecoder&) = delete;

    void setInterruptFlag(const std::atomic_bool* interruptFlag) noexcept;
    bool open(const std::string& path, const OutputLimit& outputLimit, std::string& error);
    void close();
    bool reconfigureOutput(const OutputLimit& outputLimit, std::string& error);
    bool seek(double seconds, std::string& error);
    bool readFrame(std::shared_ptr<Frame>& outputFrame, bool& ended, bool& formatChanged, std::string& error);

    std::uint32_t sourceWidth() const noexcept;
    std::uint32_t sourceHeight() const noexcept;
    std::uint32_t outputWidth() const noexcept;
    std::uint32_t outputHeight() const noexcept;
    std::int32_t frameBytes() const noexcept;
    double duration() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
