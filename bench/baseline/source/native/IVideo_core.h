#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "native/IVideoInternal_native.h"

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

// Decode backend reported by ivideo_get_decode_backend().
enum class IVideoDecodeBackend : std::int32_t {
    None = 0,
    Software = 1,
    D3D11VA = 2,
};

bool makeOutputLimit(std::int32_t mode, std::int32_t width, std::int32_t height, OutputLimit& output);
bool validateFrameDimensions(std::uint32_t width, std::uint32_t height, std::int32_t& frameBytes);
bool secondsTo100ns(double seconds, std::int64_t& result);
std::uint64_t packDimensions(std::uint32_t width, std::uint32_t height) noexcept;

// ---------------------------------------------------------------------------
// v2 ivideo_update() packed return value.
//
// bits  0..31 : frame serial (uint32, 0 = no frame presented yet)
// bits 32..43 : format generation (12 bits, wraps)
// bits 44..45 : CPU upload slot index (0..3; 0 on the GPU path)
// bit  46     : a new frame was presented by this call
// bit  47     : GPU presentation path active (draw the bound surface)
// bit  48     : stream ended
// bit  49     : playback error (query ivideo_get_error)
// bit  50     : seek in progress
// bit  51     : paused
// bits 52+    : reserved / must be zero
//
// Every produced value is an exact integer <= 2^53, so a GameMaker real holds
// it losslessly and GML can decode it with integer bitwise operators.
// ---------------------------------------------------------------------------

inline constexpr std::int32_t kUpdateSerialBits = 32;
inline constexpr std::uint64_t kUpdateSerialMask = 0xFFFFFFFFull;
inline constexpr std::uint64_t kUpdateGenerationShift = 32;
inline constexpr std::uint64_t kUpdateGenerationMask = 0xFFFull;
inline constexpr std::uint64_t kUpdateSlotShift = 44;
inline constexpr std::uint64_t kUpdateSlotMask = 0x3ull;
inline constexpr std::uint64_t kUpdateFlagNewFrame = 1ull << 46;
inline constexpr std::uint64_t kUpdateFlagGpu = 1ull << 47;
inline constexpr std::uint64_t kUpdateFlagEnded = 1ull << 48;
inline constexpr std::uint64_t kUpdateFlagError = 1ull << 49;
inline constexpr std::uint64_t kUpdateFlagSeeking = 1ull << 50;
inline constexpr std::uint64_t kUpdateFlagPaused = 1ull << 51;

// Maximum number of CPU upload slots carved out of one registered GM buffer.
inline constexpr std::int32_t kMaximumUploadSlots = 3;
// Ring capacity for the GPU (decoded AVFrame handoff) path.
inline constexpr std::int32_t kGpuRingCapacity = 3;
// Maximum number of pooled RGBA buffers used by the legacy/compat CPU path.
inline constexpr std::int32_t kCompatPoolCapacity = 3;

// ---------------------------------------------------------------------------
// GPU presentation seam. Implemented by src/native/gpu/... and installed
// process-wide through ivideo_gpu_init(); the player core never touches D3D11
// directly, so the CPU fallback keeps building on targets without a backend.
// All methods are called from the player core while its GPU mutex is held, and
// present()/bindSurface() are main-thread (GameMaker) calls.
// ---------------------------------------------------------------------------

struct IVideoGpuPresenter {
    virtual ~IVideoGpuPresenter() = default;

    // True when the backend accepted device pointers and can present.
    virtual bool isAvailable() const = 0;

    // Stable backend id for reporting (IVideoDecodeBackend value it can drive).
    virtual bool supportsHardwareDecode() const = 0;

    // Provides the FFmpeg D3D11VA device context created against the GameMaker
    // device. The returned AVBufferRef* is borrowed (backend keeps ownership);
    // the decoder adds its own reference. `pixelFormatOut` receives an
    // AVPixelFormat value (AV_PIX_FMT_D3D11). Returns false when unavailable.
    virtual bool acquireHwDevice(void** avBufferRefOut, std::int32_t* pixelFormatOut) = 0;

    // Captures the currently bound render target (call right after
    // surface_set_target). Returns false when the current target is unusable.
    virtual bool bindSurface(std::int32_t width, std::int32_t height) = 0;

    // Presents one decoded FFmpeg frame (AVFrame*) that carries a D3D11
    // texture on the bound surface. Called on the GameMaker main thread.
    // Returns false on any failure; the player will fall back to software
    // decoding and the CPU path.
    virtual bool presentFrame(void* avFrame) = 0;

    // Releases any captured surface/device references (ivideo_shutdown).
    virtual void release() = 0;
};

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
        bool gpu = false;
        bool ended = false;
        bool error = false;
        bool seeking = false;
        bool paused = false;
    };

    VideoPlayerCore(std::string path, OutputLimit outputLimit);
    ~VideoPlayerCore();

    VideoPlayerCore(const VideoPlayerCore&) = delete;
    VideoPlayerCore& operator=(const VideoPlayerCore&) = delete;

    // Installs the process-wide GPU presenter (nullptr disables the GPU path).
    static void setGpuPresenter(IVideoGpuPresenter* presenter) noexcept;

    void start();
    void close();

    // Legacy control surface.
    bool play();
    bool pause();
    bool seek(double seconds);
    bool setExternalClock(double seconds, bool paused);
    bool setOutputLimit(OutputLimit outputLimit);

    // Hot path: one call per frame. `seconds` is the GameMaker-side clock and
    // `paused` freezes frame advancement. Returns a packed snapshot (see the
    // kUpdate* constants) and presents the newest due frame.
    UpdateResult update(double seconds, bool paused);

    // v2 bindings.
    // Returns the number of CPU upload slots (1..kMaximumUploadSlots) or a
    // negative error code when the player cannot accept the buffer yet.
    std::int32_t bindUploadBuffer(void* data, std::size_t bytes);
    void unbindUploadBuffer();
    // Returns 0 on success, negative when no GPU path is available.
    std::int32_t bindSurface();
    // True when the current presentation path presents through the GPU.
    bool gpuActive() const noexcept;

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
