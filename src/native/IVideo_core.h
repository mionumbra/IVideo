#pragma once

#include <cstdint>
#include <vector>

#include "native/IVideoInternal_native.h"

using gm_enums::IVideoOutputLimitMode;

struct Frame {
    std::int64_t pts100ns = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> rgba;
};

struct OutputLimit {
    IVideoOutputLimitMode mode = IVideoOutputLimitMode::None;
    std::int32_t width = 0;
    std::int32_t height = 0;
};

inline constexpr std::int32_t kMaximumLimitDimension = 16'384;
inline constexpr std::uint32_t kMaximumFrameDimension = 16'384;
inline constexpr double kMaximumTimestampSeconds = static_cast<double>(INT64_MAX) / 10'000'000.0;

bool makeOutputLimit(std::int32_t mode, std::int32_t width, std::int32_t height, OutputLimit& output);
bool validateFrameDimensions(std::uint32_t width, std::uint32_t height, std::int32_t& frameBytes);
bool secondsTo100ns(double seconds, std::int64_t& result);
std::uint64_t packDimensions(std::uint32_t width, std::uint32_t height) noexcept;
