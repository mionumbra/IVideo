#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "native/IVideoInternal_native.h"
#include "native/IVideo_gpu.h"

using gm_enums::IVideoOutputLimitMode;

// ---------------------------------------------------------------------------
// Format / limit helpers (ABI-independent, used by decoder + player).
// ---------------------------------------------------------------------------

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

// ---------------------------------------------------------------------------
// v2 ivideo_update() packed return value (see docs/ABI-v2.md).
//
// bits  0..31 : frame serial (uint32, 0 = no frame presented yet)
// bits 32..43 : format generation (12 bits, wraps)
// bits 44..45 : CPU upload slot index (0..3; 0 on the GPU path)
// bit  46     : this call presented a new frame
// bit  47     : playing
// bit  48     : ended
// bit  49     : error
// bit  50     : GPU presentation path active for this player
// bit  51     : seeking
// bit  52     : GPU output surface needs (re)binding
//
// Every produced value is an exact integer <= 2^53; -1.0 means invalid handle.
// ---------------------------------------------------------------------------

inline constexpr double kUpdateInvalidValue = -1.0;
inline constexpr std::uint64_t kUpdateSerialMask = 0xFFFFFFFFull;
inline constexpr std::uint64_t kUpdateGenerationShift = 32;
inline constexpr std::uint64_t kUpdateGenerationMask = 0xFFFull;
inline constexpr std::uint64_t kUpdateSlotShift = 44;
inline constexpr std::uint64_t kUpdateSlotMask = 0x3ull;
inline constexpr std::uint64_t kUpdateFlagNewFrame = 1ull << 46;
inline constexpr std::uint64_t kUpdateFlagPlaying = 1ull << 47;
inline constexpr std::uint64_t kUpdateFlagEnded = 1ull << 48;
inline constexpr std::uint64_t kUpdateFlagError = 1ull << 49;
inline constexpr std::uint64_t kUpdateFlagGpu = 1ull << 50;
inline constexpr std::uint64_t kUpdateFlagSeeking = 1ull << 51;
inline constexpr std::uint64_t kUpdateFlagNeedRebind = 1ull << 52;

inline constexpr std::int32_t kUpdateSerialBits = 32;
inline constexpr std::uint32_t kMaximumUploadSlots = 3;
inline constexpr std::uint32_t kGpuFramePoolCapacity = 4;
inline constexpr std::uint32_t kMaximumGpuFramePoolCapacity = 6;
inline constexpr std::uint32_t kCompatPoolCapacity = 3;
inline constexpr std::uint32_t kRingCapacity = 4;

// ivideo_bind_status_buffer layout, 64 bytes little endian.
#pragma pack(push, 1)
struct PlayerStatusBuffer {
    double timestampSeconds = -1.0;
    double durationSeconds = 0.0;
    std::int32_t sourceWidth = 0;
    std::int32_t sourceHeight = 0;
    std::int32_t outputWidth = 0;
    std::int32_t outputHeight = 0;
    std::int32_t frameBytes = 0;
    std::int32_t frameSerial = 0;
    std::int32_t formatGeneration = 0;
    std::int32_t decodeBackend = 0;
    double sourceFrameRate = 0.0;
    std::int32_t presentMode = 0;
    std::int32_t uploadSlot = 0;
};
#pragma pack(pop)

static_assert(sizeof(PlayerStatusBuffer) == 64, "status buffer layout must be exactly 64 bytes");

// ---------------------------------------------------------------------------
// Player core: decoder worker + clock + presentation policy + CPU fallback.
// Deliberately free of generated-ABI plumbing so it can be linked into native
// micro-benchmarks and unit tests. Only main-thread methods touch presentation
// state; the worker thread owns the FFmpegDecoder exclusively.
// ---------------------------------------------------------------------------

class VideoPlayerCore final {
public:
    enum class State : std::int32_t {
        Closed = 0,
        Opening = 1,
        Ready = 2,
        Playing = 3,
        Paused = 4,
        Seeking = 5,
        Ended = 6,
        Error = 7,
    };

    struct UpdateResult {
        double packed = 0.0;
        std::uint32_t frameSerial = 0;
        std::uint32_t formatGeneration = 0;
        std::uint8_t uploadSlot = 0;
        bool newFrame = false;
        bool playing = false;
        bool gpu = false;
        bool ended = false;
        bool error = false;
        bool seeking = false;
    };

    VideoPlayerCore(std::string path, OutputLimit outputLimit);
    ~VideoPlayerCore();

    VideoPlayerCore(const VideoPlayerCore&) = delete;
    VideoPlayerCore& operator=(const VideoPlayerCore&) = delete;

    // Installs the process-wide GPU backend (nullptr disables the GPU path).
    // Must be called before players are opened; not owned by the player.
    static void setGpuBackend(ivideo::IVideoGpuBackend* backend) noexcept;

    void start();
    void close();

    // Legacy control surface.
    bool play();
    bool pause();
    bool seek(double seconds);
    bool setExternalClock(double seconds, bool paused);
    bool setOutputLimit(OutputLimit outputLimit);

    // Hot path: one call per frame. `seconds` is the GameMaker-side clock and
    // `paused` freezes frame advancement. Presents the newest due frame and
    // returns a packed snapshot (see the kUpdate* constants).
    UpdateResult update(double seconds, bool paused);

    // v2 bindings.
    // Returns the number of CPU upload slots (1..kMaximumUploadSlots) or 0 when
    // the player cannot accept the buffer yet (no frame geometry known).
    std::int32_t bindUploadBuffer(void* data, std::size_t bytes);
    // Returns 0 on success, negative when no GPU path is available.
    std::int32_t bindSurface();
    bool bindStatusBuffer(void* data, std::size_t bytes);
    // True when the current presentation path presents through the GPU.
    bool gpuActive() const noexcept;
    std::int32_t presentMode() const noexcept;

    // Legacy getters (each may run the presentation tick with the internal
    // clock when no external clock/update is driving the player).
    State state() const noexcept;
    std::int32_t width() const noexcept;
    std::int32_t height() const noexcept;
    std::int32_t sourceWidth() const noexcept;
    std::int32_t sourceHeight() const noexcept;
    std::int32_t formatGeneration() const noexcept;
    double duration() const noexcept;
    std::int32_t frameSerial();
    double frameTimestamp();
    std::int32_t frameBytes() const noexcept;
    bool copyFrame(void* destination, std::size_t destinationBytes);
    std::string error() const;
    std::int32_t decodeBackend() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
