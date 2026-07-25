#include "IVideo_core.h"

#include <cmath>
#include <cstdint>

bool makeOutputLimit(std::int32_t mode, std::int32_t width, std::int32_t height, OutputLimit& output)
{
    if (mode < static_cast<std::int32_t>(IVideoOutputLimitMode::None)
        || mode > static_cast<std::int32_t>(IVideoOutputLimitMode::Cover)) {
        return false;
    }
    output.mode = static_cast<IVideoOutputLimitMode>(mode);
    if (output.mode == IVideoOutputLimitMode::None) {
        output.width = 0;
        output.height = 0;
        return true;
    }
    if (width <= 0 || height <= 0 || width > kMaximumLimitDimension || height > kMaximumLimitDimension) {
        return false;
    }
    output.width = width;
    output.height = height;
    return true;
}

bool validateFrameDimensions(std::uint32_t width, std::uint32_t height, std::int32_t& frameBytes)
{
    if (width == 0 || height == 0 || width > kMaximumFrameDimension || height > kMaximumFrameDimension) {
        return false;
    }
    const auto rowBytes = static_cast<std::uint64_t>(width) * 4;
    const auto bytes = rowBytes * height;
    if (bytes == 0 || bytes > static_cast<std::uint64_t>(INT32_MAX)) {
        return false;
    }
    frameBytes = static_cast<std::int32_t>(bytes);
    return true;
}

bool secondsTo100ns(double seconds, std::int64_t& result)
{
    if (!std::isfinite(seconds) || seconds < 0.0 || seconds > kMaximumTimestampSeconds) {
        return false;
    }
    result = static_cast<std::int64_t>(seconds * 10'000'000.0);
    return true;
}

std::uint64_t packDimensions(std::uint32_t width, std::uint32_t height) noexcept
{
    return (static_cast<std::uint64_t>(width) << 32) | height;
}
