#include "IVideo_core.h"

#include "IVideo_ffmpeg_decoder.h"
#include "IVideo_platform_debug.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

extern "C" {
#include <libavutil/frame.h>
}

using gm_enums::IVideoDecodeBackend;
using gm_enums::IVideoPresentMode;

namespace {

constexpr std::uint32_t kInvalidSlot = 0xFFFFFFFFu;
constexpr std::int64_t kNoPts = -1;
constexpr double kDefaultFrameDurationSeconds = 1.0 / 30.0;
constexpr double kLateDropMinimumSeconds = 0.02;
constexpr double kInitialSeekThresholdSeconds = 0.2;
constexpr double kBackwardSeekMinimumSeconds = 0.06;
constexpr double kForwardSeekMinimumSeconds = 0.5;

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

std::uint32_t bitForSlot(std::uint32_t slot) noexcept
{
    return slot < 32 ? (1u << slot) : 0u;
}

std::uint32_t lowestSlot(std::uint32_t mask) noexcept
{
    return static_cast<std::uint32_t>(std::countr_zero(mask));
}

enum class PresentationMode : std::int32_t {
    None = 0,
    Gpu = 1,
    Upload = 2,
    Compat = 3,
    Waiting = 4,
};

enum class FrameKind : std::uint32_t {
    Cpu = 0,
    Gpu = 1,
};

struct RingEntry {
    std::uint32_t generation = 0;
    std::uint32_t formatGeneration = 0;
    std::uint32_t uploadGeneration = 0;
    std::uint32_t serial = 0;
    std::uint32_t slot = 0;
    FrameKind kind = FrameKind::Cpu;
    std::int64_t pts100ns = 0;
    AVFrame* frame = nullptr;
};

// Single-producer / single-consumer bounded ring. Capacity is a power of two and
// the 32-bit counters are allowed to wrap; size() relies on unsigned wrap math.
class FrameRing final {
public:
    bool push(const RingEntry& entry) noexcept
    {
        const std::uint32_t head = head_.load(std::memory_order_relaxed);
        const std::uint32_t tail = tail_.load(std::memory_order_acquire);
        if (head - tail >= kRingCapacity) {
            return false;
        }
        entries_[head % kRingCapacity] = entry;
        head_.store(head + 1, std::memory_order_release);
        return true;
    }

    bool peek(RingEntry& entry) const noexcept
    {
        const std::uint32_t tail = tail_.load(std::memory_order_relaxed);
        const std::uint32_t head = head_.load(std::memory_order_acquire);
        if (tail == head) {
            return false;
        }
        entry = entries_[tail % kRingCapacity];
        return true;
    }

    bool pop(RingEntry& entry) noexcept
    {
        const std::uint32_t tail = tail_.load(std::memory_order_relaxed);
        const std::uint32_t head = head_.load(std::memory_order_acquire);
        if (tail == head) {
            return false;
        }
        entry = entries_[tail % kRingCapacity];
        tail_.store(tail + 1, std::memory_order_release);
        return true;
    }

    std::uint32_t size() const noexcept
    {
        return head_.load(std::memory_order_acquire) - tail_.load(std::memory_order_acquire);
    }

private:
    RingEntry entries_[kRingCapacity]{};
    std::atomic<std::uint32_t> head_{0};
    std::atomic<std::uint32_t> tail_{0};
};

std::atomic<ivideo::IVideoGpuBackend*> gGpuBackend{nullptr};

} // namespace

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

namespace {

std::uint32_t unpackWidth(std::uint64_t packed) noexcept
{
    return static_cast<std::uint32_t>(packed >> 32);
}

std::uint32_t unpackHeight(std::uint64_t packed) noexcept
{
    return static_cast<std::uint32_t>(packed & 0xFFFFFFFFu);
}

} // namespace

struct VideoPlayerCore::Impl {
    Impl(std::string videoPath, OutputLimit limit)
        : path(std::move(videoPath))
    {
        control.pendingLimit = limit;
        retainedFrame = av_frame_alloc();
    }

    ~Impl()
    {
        close();
        if (retainedFrame != nullptr) {
            av_frame_free(&retainedFrame);
        }
    }

    std::string path;
    ivideo::IVideoGpuBackend* gpuBackend = nullptr;

    // ---- thread / lifecycle ----
    std::thread worker;
    std::atomic_bool stopRequested{false};
    std::atomic_bool stopForClose{false};
    bool started = false;

    // ---- published metadata (worker writes, main reads) ----
    std::atomic<State> state{State::Closed};
    std::atomic<std::uint64_t> packedSourceDims{0};
    std::atomic<std::uint64_t> packedOutputDims{0};
    std::atomic<std::int32_t> publishedFrameBytes{0};
    std::atomic<double> publishedDuration{0.0};
    std::atomic<double> publishedFrameRate{0.0};
    std::atomic<std::int32_t> publishedDecodeBackend{0};
    std::atomic<std::int32_t> publishedPresentMode{0};
    std::atomic<std::uint32_t> formatGeneration{0};
    std::atomic<std::uint32_t> pipelineGeneration{1};
    std::atomic_bool ended{false};
    std::atomic_bool decoderEof{false};
    std::atomic_bool playbackStarted{false};

    // ---- clock (main publishes, worker reads) ----
    std::atomic<std::int64_t> clock100ns{0};
    std::atomic_bool pausedAtomic{true};

    // ---- control channel (main -> worker) ----
    mutable std::mutex controlMutex;
    struct ControlState {
        bool seekPending = false;
        double seekTarget = 0.0;
        std::uint32_t seekPipelineGeneration = 0;
        bool reconfigurePending = false;
        OutputLimit pendingLimit;
    } control;
    std::atomic<std::uint32_t> controlGeneration{0};
    std::atomic_bool softwareFallbackRequested{false};
    // Set by the main thread on every seek request and cleared once the first
    // frame at/after the seek target has been presented. While set, the worker
    // never late-drops (the external clock may already be far ahead) and the
    // tick presents the seek-target frame even though it is older than the
    // clock. This keeps GPU and CPU paths identical after a seek.
    std::atomic_bool postSeekFirstFrame{false};

    // ---- upload buffer binding ----
    mutable std::mutex bindMutex;
    std::uint8_t* uploadData = nullptr;
    std::size_t uploadBytes = 0;
    std::int32_t uploadSlotCount = 0;
    std::int32_t uploadBoundFrameBytes = 0;
    std::uint32_t uploadGeneration = 0;
    std::atomic<std::uint32_t> uploadGenerationAtomic{0};
    std::shared_ptr<std::uint8_t[]> compatPool;
    std::uint32_t compatPoolFrameBytes = 0;

    // ---- status buffer (main-only) ----
    std::uint8_t* statusData = nullptr;
    std::size_t statusBytes = 0;

    // ---- presentation state (main-only, under presentMutex) ----
    mutable std::mutex presentMutex;
    FrameRing ring;
    std::atomic<std::uint32_t> freeSlots{0};
    std::uint32_t presentedSlot = kInvalidSlot;
    bool presentedSlotReleased = false;
    std::uint32_t presentedSerial = 0;
    std::int64_t presentedPts100ns = kNoPts;
    std::uint32_t lastTickGeneration = 0;
    bool everPresented = false;
    std::int32_t gpuBinding = 0;
    bool gpuNeedsRebind = false;
    std::int32_t gpuPresentFailures = 0;
    std::uint32_t gpuUnboundTicks = 0;
    // Keep the latest GPU frame across surface replacement, including while
    // paused or ended. Re-present it only after a failed present or a rebind.
    AVFrame* retainedFrame = nullptr;
    bool retainedValid = false;
    bool retainedNeedsPresent = false;
    std::int64_t retainedPts100ns = kNoPts;
    std::uint32_t retainedSerial = 0;

    // external clock (main)
    bool externalMode = false;
    bool haveExternalClock = false;
    double lastExternalSeconds = 0.0;
    // internal clock (main)
    bool internalPaused = true;
    std::int64_t internalBase100ns = 0;
    std::chrono::steady_clock::time_point internalEpoch = std::chrono::steady_clock::now();

    // ---- worker-owned ----
    std::unique_ptr<FFmpegDecoder> decoder;
    bool softwareMode = false;
    PresentationMode mode = PresentationMode::None;
    std::atomic<std::int32_t> publishedMode{0};
    std::uint32_t workerBindGeneration = 0;
    std::uint32_t workerControlGeneration = 0;
    std::int64_t expectedNextPts100ns = 0;
    std::uint32_t serialCounter = 0;
    std::uint32_t workerPipelineGeneration = 0;
    std::int64_t workerFrameDurationNs = 0;
    bool rewindRequested = false;
    std::chrono::steady_clock::time_point waitingSince = std::chrono::steady_clock::now();
    AVFrame* gpuFrames[kMaximumGpuFramePoolCapacity]{};
    int presentLogCount = 0;
    std::atomic<int> updateLogRemaining{5};
    bool lastPresentResult = true;
    std::atomic<std::uint64_t> deliveredFrames{0};
    std::atomic<std::uint64_t> droppedLateFrames{0};
    std::atomic<std::uint64_t> presentedFrames{0};

    // ---- error ----
    mutable std::mutex errorMutex;
    std::string errorText;

    // ---- worker sleep ----
    std::mutex waitMutex;
    std::condition_variable waitCv;

    // =====================================================================
    // Helpers shared by main thread and worker.
    // =====================================================================

    void setState(State newState) noexcept { state.store(newState, std::memory_order_release); }

    void setError(std::string message)
    {
        {
            std::lock_guard lock(errorMutex);
            errorText = message;
        }
        ivideo::debug::error("player error: %s", message.c_str());
        setState(State::Error);
        waitCv.notify_all();
    }

    std::string error() const
    {
        std::lock_guard lock(errorMutex);
        return errorText;
    }

    double frameDurationSeconds() const noexcept
    {
        const double rate = publishedFrameRate.load(std::memory_order_relaxed);
        if (rate > 0.0 && std::isfinite(rate)) {
            return 1.0 / rate;
        }
        return kDefaultFrameDurationSeconds;
    }

    std::int64_t frameDuration100ns() const noexcept
    {
        const double rate = publishedFrameRate.load(std::memory_order_relaxed);
        if (rate > 0.0 && std::isfinite(rate)) {
            const auto value = static_cast<std::int64_t>(10'000'000.0 / rate);
            return value > 0 ? value : static_cast<std::int64_t>(10'000'000.0 * kDefaultFrameDurationSeconds);
        }
        return static_cast<std::int64_t>(10'000'000.0 * kDefaultFrameDurationSeconds);
    }

    std::int64_t lookahead100ns() const noexcept
    {
        const std::int64_t frameDuration = frameDuration100ns();
        const std::int64_t frames = mode == PresentationMode::Gpu ? 4 : 2;
        const std::int64_t lookahead = frameDuration * frames;
        return std::max<std::int64_t>(lookahead, 20'000'000);
    }

    std::int64_t lateTolerance100ns() const noexcept
    {
        const std::int64_t frameDuration = frameDuration100ns();
        return std::max<std::int64_t>(frameDuration + frameDuration / 2, static_cast<std::int64_t>(kLateDropMinimumSeconds * 10'000'000.0));
    }

    std::int32_t nextSerial() noexcept
    {
        ++serialCounter;
        if (serialCounter == 0) {
            serialCounter = 1;
        }
        return static_cast<std::int32_t>(serialCounter);
    }

    void waitForProgress()
    {
        const std::uint32_t observedControl = controlGeneration.load(std::memory_order_acquire);
        std::unique_lock lock(waitMutex);
        waitCv.wait_for(lock, std::chrono::milliseconds(2), [this, observedControl] {
            return stopForClose.load(std::memory_order_relaxed)
                || controlGeneration.load(std::memory_order_acquire) != observedControl
                || softwareFallbackRequested.load(std::memory_order_relaxed);
        });
    }

    void wakeWorker() noexcept { waitCv.notify_one(); }

    // ---------------------------------------------------------------------
    // Slot ownership. Slots are pool indexes for the GPU/compat paths and
    // upload-slot indexes for the direct CPU path; both live in `freeSlots`.
    // ---------------------------------------------------------------------

    bool acquireSlot(std::uint32_t& slot) noexcept
    {
        for (;;) {
            std::uint32_t mask = freeSlots.load(std::memory_order_acquire);
            if (mask == 0) {
                return false;
            }
            const std::uint32_t bit = mask & (~mask + 1u);
            if (freeSlots.compare_exchange_weak(mask, mask & ~bit, std::memory_order_acq_rel, std::memory_order_acquire)) {
                slot = lowestSlot(bit);
                return true;
            }
        }
    }

    void releaseSlot(std::uint32_t slot) noexcept
    {
        if (slot < 32) {
            freeSlots.fetch_or(bitForSlot(slot), std::memory_order_acq_rel);
        }
    }

    void releaseEntry(const RingEntry& entry) noexcept
    {
        if (entry.kind == FrameKind::Gpu) {
            if (entry.frame != nullptr) {
                av_frame_unref(entry.frame);
            }
        }
        releaseSlot(entry.slot);
    }

    // ---------------------------------------------------------------------
    // Format publication (worker thread).
    // ---------------------------------------------------------------------

    void publishFormat()
    {
        std::lock_guard lock(presentMutex);
        if (!decoder) {
            return;
        }
        const std::uint32_t sourceW = decoder->sourceWidth();
        const std::uint32_t sourceH = decoder->sourceHeight();
        const std::uint32_t outputW = decoder->outputWidth();
        const std::uint32_t outputH = decoder->outputHeight();
        packedSourceDims.store(packDimensions(sourceW, sourceH), std::memory_order_release);
        packedOutputDims.store(packDimensions(outputW, outputH), std::memory_order_release);
        publishedFrameBytes.store(decoder->frameBytes(), std::memory_order_release);
        publishedDuration.store(decoder->duration(), std::memory_order_release);
        const double frameDuration = decoder->frameDurationSeconds();
        publishedFrameRate.store(frameDuration > 0.0 ? 1.0 / frameDuration : 0.0, std::memory_order_release);
        publishedDecodeBackend.store(static_cast<std::int32_t>(decoder->backend()), std::memory_order_release);
        const bool hwDecodeGpuPath = decoder->backend() == IVideoDecodeBackend::D3D11VA
            && gpuBackend != nullptr
            && gpuBackend->available()
            && gpuBackend->hwPixelFormat() > 0;
        // Backends that convert ordinary CPU-decoded YUV frames on the GPU
        // (Android GLES) present through the same "SurfaceGPU" model: the worker
        // keeps the decoded AVFrames and the main thread uploads/renders them.
        const bool cpuFrameGpuPath = gpuBackend != nullptr
            && gpuBackend->available()
            && gpuBackend->supportsCpuFrames();
        const bool gpuPath = !softwareMode && (hwDecodeGpuPath || cpuFrameGpuPath);
        publishedPresentMode.store(static_cast<std::int32_t>(gpuPath ? IVideoPresentMode::SurfaceGPU : IVideoPresentMode::BufferCPU),
            std::memory_order_release);
        workerFrameDurationNs = decoder->frameDurationSeconds() > 0.0
            ? static_cast<std::int64_t>(decoder->frameDurationSeconds() * 1'000'000'000.0)
            : static_cast<std::int64_t>(kDefaultFrameDurationSeconds * 1'000'000'000.0);
        formatGeneration.fetch_add(1, std::memory_order_acq_rel);
        ivideo::debug::write(
            "player \"%s\": publishFormat gen=%u backend=%d presentMode=%d %ux%u -> %ux%u frameBytes=%d fps=%.2f"
            " gpuBackend=%p gpuAvailable=%d supportsCpuFrames=%d softwareMode=%d",
            path.c_str(), formatGeneration.load(std::memory_order_acquire), static_cast<int>(decoder->backend()),
            publishedPresentMode.load(std::memory_order_acquire), decoder->sourceWidth(), decoder->sourceHeight(),
            outputW, outputH, decoder->frameBytes(), publishedFrameRate.load(std::memory_order_acquire),
            static_cast<void*>(gpuBackend),
            (gpuBackend != nullptr && gpuBackend->available()) ? 1 : 0,
            (gpuBackend != nullptr && gpuBackend->supportsCpuFrames()) ? 1 : 0,
            softwareMode ? 1 : 0);
    }

    void setPresentMode(IVideoPresentMode presentMode) noexcept
    {
        publishedPresentMode.store(static_cast<std::int32_t>(presentMode), std::memory_order_release);
    }

    // ---------------------------------------------------------------------
    // Worker mode setup excludes the consumer before retiring old entries and
    // resetting slot ownership. Never acquire presentMutex under bindMutex.
    // ---------------------------------------------------------------------

    std::uint32_t gpuPoolCapacity = kGpuFramePoolCapacity;
    bool gpuFramesAllocated = false;

    void allocateGpuFrames()
    {
        if (gpuFramesAllocated) {
            return;
        }
        const int requestedCapacity = environmentInt("IVIDEO_GPU_QUEUE", static_cast<int>(kGpuFramePoolCapacity));
        gpuPoolCapacity = static_cast<std::uint32_t>(std::clamp(requestedCapacity, 2,
            static_cast<int>(kMaximumGpuFramePoolCapacity)));
        for (auto& frame : gpuFrames) {
            frame = av_frame_alloc();
        }
        gpuFramesAllocated = true;
    }

    void freeGpuFrames()
    {
        for (auto& frame : gpuFrames) {
            if (frame != nullptr) {
                av_frame_free(&frame);
            }
        }
        gpuFramesAllocated = false;
    }

    void ensureCompatPool(std::uint32_t frameBytes)
    {
        std::lock_guard lock(bindMutex);
        if (compatPool != nullptr && compatPoolFrameBytes == frameBytes) {
            return;
        }
        auto pool = std::make_shared<std::uint8_t[]>(static_cast<std::size_t>(frameBytes) * kCompatPoolCapacity);
        std::memset(pool.get(), 0, static_cast<std::size_t>(frameBytes) * kCompatPoolCapacity);
        compatPool = std::move(pool);
        compatPoolFrameBytes = frameBytes;
    }

    void setupMode()
    {
        std::lock_guard presentLock(presentMutex);
        resetPresentationLocked();
        const std::int32_t frameBytes = publishedFrameBytes.load(std::memory_order_acquire);
        const std::int32_t presentMode = publishedPresentMode.load(std::memory_order_acquire);
        if (frameBytes <= 0) {
            mode = PresentationMode::None;
            freeSlots.store(0, std::memory_order_release);
            publishedMode.store(static_cast<std::int32_t>(mode), std::memory_order_release);
            return;
        }
        if (presentMode == static_cast<std::int32_t>(IVideoPresentMode::SurfaceGPU)) {
            allocateGpuFrames();
            mode = PresentationMode::Gpu;
            freeSlots.store((1u << gpuPoolCapacity) - 1u, std::memory_order_release);
            publishedMode.store(static_cast<std::int32_t>(mode), std::memory_order_release);
            ivideo::debug::write("player \"%s\": presentation mode=Gpu (frameBytes=%d queueCapacity=%u)", path.c_str(),
                frameBytes, gpuPoolCapacity);
            return;
        }
        {
            std::lock_guard lock(bindMutex);
            const bool bindingUsable = uploadData != nullptr && uploadSlotCount > 0
                && uploadBoundFrameBytes == frameBytes;
            workerBindGeneration = uploadGeneration;
            if (bindingUsable) {
                mode = PresentationMode::Upload;
                freeSlots.store((1u << static_cast<unsigned>(uploadSlotCount)) - 1u, std::memory_order_release);
                publishedMode.store(static_cast<std::int32_t>(mode), std::memory_order_release);
                ivideo::debug::write("player \"%s\": presentation mode=Upload slots=%d frameBytes=%d", path.c_str(),
                    uploadSlotCount, frameBytes);
                return;
            }
        }
        // No CPU buffer registered yet (GML binds one on the first update).
        // Pause delivery instead of converting into a compatibility pool so the
        // first real frame lands directly in the upload buffer.
        waitingSince = std::chrono::steady_clock::now();
        mode = PresentationMode::Waiting;
        freeSlots.store(0, std::memory_order_release);
        publishedMode.store(static_cast<std::int32_t>(mode), std::memory_order_release);
    }

    void setupCompatMode()
    {
        std::lock_guard lock(presentMutex);
        resetPresentationLocked();
        const std::int32_t frameBytes = publishedFrameBytes.load(std::memory_order_acquire);
        if (frameBytes <= 0) {
            mode = PresentationMode::None;
            freeSlots.store(0, std::memory_order_release);
            publishedMode.store(static_cast<std::int32_t>(mode), std::memory_order_release);
            return;
        }
        ensureCompatPool(static_cast<std::uint32_t>(frameBytes));
        mode = PresentationMode::Compat;
        freeSlots.store((1u << kCompatPoolCapacity) - 1u, std::memory_order_release);
        publishedMode.store(static_cast<std::int32_t>(mode), std::memory_order_release);
        ivideo::debug::write("player \"%s\": presentation mode=Compat frameBytes=%d", path.c_str(), frameBytes);
    }

    bool uploadBindingUsable()
    {
        const std::int32_t frameBytes = publishedFrameBytes.load(std::memory_order_acquire);
        if (frameBytes <= 0) {
            return false;
        }
        std::lock_guard lock(bindMutex);
        return uploadData != nullptr && uploadSlotCount > 0 && uploadBoundFrameBytes == frameBytes;
    }

    // While waiting for the v2 CPU upload buffer, keep the worker parked (no
    // conversion) for a short grace period, then fall back to the legacy compat
    // pool so old GML code that never binds a buffer still plays.
    void processWaitingMode()
    {
        if (uploadBindingUsable()) {
            setupMode();
            return;
        }
        const auto waited = std::chrono::steady_clock::now() - waitingSince;
        if (waited > std::chrono::milliseconds(250)) {
            setupCompatMode();
            return;
        }
        waitForProgress();
    }

    bool waitRingEmpty()
    {
        // The worker is the only producer and is idle here. Taking the consumer
        // lock lets us retire both queued and already-presented slots together.
        std::lock_guard lock(presentMutex);
        resetPresentationLocked();
        return !stopForClose.load(std::memory_order_relaxed);
    }

    bool beginGenerationReset()
    {
        std::lock_guard lock(presentMutex);
        {
            std::lock_guard controlLock(controlMutex);
            // A pending seek owns its published epoch; maintenance must not
            // advance past it or adopt it before the seek has been processed.
            if (!control.seekPending) {
                workerPipelineGeneration = pipelineGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
            }
        }
        resetPresentationLocked();
        return !stopForClose.load(std::memory_order_relaxed);
    }

    // Detects upload-buffer re-binds while running on the CPU path.
    void syncCpuBinding()
    {
        if (mode == PresentationMode::Gpu || mode == PresentationMode::Waiting) {
            return;
        }
        const std::uint32_t generation = uploadGenerationAtomic.load(std::memory_order_acquire);
        if (generation == workerBindGeneration) {
            return;
        }
        if (!beginGenerationReset()) {
            return;
        }
        rewindRequested = true;
        waitingSince = std::chrono::steady_clock::now();
        setupMode();
    }

    // ---------------------------------------------------------------------
    // Main-thread presentation tick.
    // ---------------------------------------------------------------------

    void requestSoftwareFallbackLocked()
    {
        softwareFallbackRequested.store(true, std::memory_order_release);
        wakeWorker();
    }

    void requestSeekLocked(double seconds)
    {
        {
            std::lock_guard lock(controlMutex);
            control.seekPipelineGeneration = pipelineGeneration.fetch_add(1, std::memory_order_acq_rel) + 1;
            control.seekPending = true;
            control.seekTarget = std::max(0.0, seconds);
            postSeekFirstFrame.store(true, std::memory_order_release);
            decoderEof.store(false, std::memory_order_release);
            ended.store(false, std::memory_order_release);
            updateLogRemaining.store(5, std::memory_order_relaxed);
            setState(State::Seeking);
            controlGeneration.fetch_add(1, std::memory_order_release);
        }
        wakeWorker();
    }

    void releasePresentedSlotLocked() noexcept
    {
        if (presentedSlot != kInvalidSlot) {
            if (!presentedSlotReleased) {
                releaseSlot(presentedSlot);
            }
            presentedSlot = kInvalidSlot;
            presentedSlotReleased = false;
        }
    }

    void clearRetainedFrameLocked() noexcept
    {
        retainedValid = false;
        if (retainedFrame != nullptr) {
            av_frame_unref(retainedFrame);
        }
        retainedNeedsPresent = false;
    }

    void resetPresentationLocked() noexcept
    {
        RingEntry entry;
        while (ring.pop(entry)) {
            releaseEntry(entry);
        }
        releasePresentedSlotLocked();
        clearRetainedFrameLocked();
        everPresented = false;
        presentedPts100ns = kNoPts;
        lastTickGeneration = pipelineGeneration.load(std::memory_order_acquire);
    }

    bool presentGpuFrameLocked(const AVFrame* frame)
    {
        const std::uint64_t dims = packedOutputDims.load(std::memory_order_acquire);
        ivideo::PresentRect rect{};
        rect.width = static_cast<std::int32_t>(unpackWidth(dims));
        rect.height = static_cast<std::int32_t>(unpackHeight(dims));
        const auto status = rect.width > 0 && rect.height > 0
            ? gpuBackend->presentFrameEx(gpuBinding, frame, rect)
            : ivideo::PresentStatus::UnsupportedFrame;
        if (presentLogCount < 5) {
            ++presentLogCount;
            ivideo::debug::write("player \"%s\": presentFrame #%d binding=%d status=%d",
                path.c_str(), presentLogCount, gpuBinding, static_cast<int>(status));
        }
        switch (status) {
        case ivideo::PresentStatus::Ok:
            gpuPresentFailures = 0;
            gpuUnboundTicks = 0;
            gpuNeedsRebind = false;
            return true;
        case ivideo::PresentStatus::UnsupportedFrame:
        case ivideo::PresentStatus::DeviceLost:
            requestSoftwareFallbackLocked();
            break;
        case ivideo::PresentStatus::NeedRebind:
            gpuNeedsRebind = true;
            ++gpuPresentFailures;
            if (gpuPresentFailures >= 3) {
                requestSoftwareFallbackLocked();
            }
            break;
        }
        return false;
    }

    // Returns the serial of the newly presented frame (0 when nothing changed).
    void tickLocked(std::int64_t clock, bool paused, UpdateResult& result)
    {
        static_cast<void>(paused);
        const std::uint32_t generation = pipelineGeneration.load(std::memory_order_acquire);
        if (generation != lastTickGeneration) {
            lastTickGeneration = generation;
            everPresented = false;
            presentedPts100ns = kNoPts;
            releasePresentedSlotLocked();
            clearRetainedFrameLocked();
        }

        const std::uint32_t currentFormatGeneration = formatGeneration.load(std::memory_order_acquire);
        const std::uint32_t currentUploadGeneration = uploadGenerationAtomic.load(std::memory_order_acquire);
        const bool uploadMode = publishedMode.load(std::memory_order_acquire) == static_cast<std::int32_t>(PresentationMode::Upload);
        const auto entryCurrent = [=](const RingEntry& entry) {
            return entry.generation == generation && entry.formatGeneration == currentFormatGeneration
                && (entry.kind != FrameKind::Cpu || !uploadMode || entry.uploadGeneration == currentUploadGeneration);
        };
        const bool postSeek = postSeekFirstFrame.load(std::memory_order_acquire);
        RingEntry candidate{};
        bool hasCandidate = false;
        if (postSeek) {
            // While the first post-seek frame is outstanding, present the very
            // next current-generation frame regardless of the external clock.
            for (;;) {
                RingEntry front;
                if (!ring.peek(front)) {
                    break;
                }
                if (!entryCurrent(front)) {
                    ring.pop(front);
                    releaseEntry(front);
                    continue;
                }
                ring.pop(front);
                candidate = front;
                hasCandidate = true;
                break;
            }
        } else {
            for (;;) {
                RingEntry front;
                if (!ring.peek(front)) {
                    break;
                }
                if (!entryCurrent(front)) {
                    ring.pop(front);
                    releaseEntry(front);
                    continue;
                }
                if (front.pts100ns <= clock) {
                    ring.pop(front);
                    if (hasCandidate) {
                        releaseEntry(candidate);
                    }
                    candidate = front;
                    hasCandidate = true;
                    continue;
                }
                break;
            }
            if (!hasCandidate && !everPresented) {
                RingEntry front;
                if (ring.peek(front) && entryCurrent(front)) {
                    ring.pop(front);
                    candidate = front;
                    hasCandidate = true;
                }
            }
        }

        result.newFrame = false;
        result.uploadSlot = 0;
        std::uint32_t newSerial = 0;
        lastPresentResult = true;

        const bool gpuPath = publishedPresentMode.load(std::memory_order_acquire)
            == static_cast<std::int32_t>(IVideoPresentMode::SurfaceGPU);
        if (gpuPath && gpuBinding > 0 && gpuBackend != nullptr && !gpuBackend->isOutputValid(gpuBinding)) {
            gpuNeedsRebind = true;
            retainedNeedsPresent = retainedValid;
        }

        if (hasCandidate) {
            if (candidate.kind == FrameKind::Gpu) {
                bool presented = false;
                if (gpuPath && gpuBinding > 0 && gpuBackend != nullptr && gpuBackend->isOutputValid(gpuBinding)) {
                    presented = presentGpuFrameLocked(candidate.frame);
                } else {
                    gpuNeedsRebind = true;
                    if (!gpuPath || gpuBinding <= 0) {
                        ++gpuUnboundTicks;
                        if (gpuUnboundTicks > 180) {
                            requestSoftwareFallbackLocked();
                        }
                    }
                }
                // A successful frame must survive a later surface loss too.
                clearRetainedFrameLocked();
                if (retainedFrame != nullptr && av_frame_ref(retainedFrame, candidate.frame) >= 0) {
                    retainedValid = true;
                    retainedNeedsPresent = !presented;
                    retainedPts100ns = candidate.pts100ns;
                    retainedSerial = candidate.serial;
                }
                lastPresentResult = presented;
                if (presented) {
                    presentedPts100ns = candidate.pts100ns;
                    presentedSerial = candidate.serial;
                    everPresented = true;
                    result.newFrame = true;
                    newSerial = candidate.serial;
                }
                releaseEntry(candidate);
            } else {
                releasePresentedSlotLocked();
                presentedSlot = candidate.slot;
                presentedPts100ns = candidate.pts100ns;
                presentedSerial = candidate.serial;
                everPresented = true;
                result.newFrame = true;
                newSerial = candidate.serial;
                result.uploadSlot = static_cast<std::uint8_t>(candidate.slot);
                // Legacy single-slot buffers must not pin the only writable
                // slot forever. Track the release to avoid freeing it twice.
                if (uploadMode) {
                    std::lock_guard bindLock(bindMutex);
                    if (uploadSlotCount == 1) {
                        releaseSlot(candidate.slot);
                        presentedSlotReleased = true;
                    }
                }
            }
        }

        // Re-present a retained frame once after a surface rebind, without
        // requiring a new decoded frame or clock advance.
        if (!hasCandidate && gpuPath && retainedValid && retainedNeedsPresent && retainedFrame != nullptr
            && gpuBinding > 0 && gpuBackend != nullptr && gpuBackend->isOutputValid(gpuBinding)) {
            lastPresentResult = presentGpuFrameLocked(retainedFrame);
            if (lastPresentResult) {
                presentedPts100ns = retainedPts100ns;
                presentedSerial = retainedSerial;
                everPresented = true;
                result.newFrame = true;
                newSerial = retainedSerial;
                retainedNeedsPresent = false;
            }
        }

        if (decoderEof.load(std::memory_order_acquire) && ring.size() == 0 && !postSeek
            && state.load(std::memory_order_acquire) != State::Error) {
            ended.store(true, std::memory_order_release);
            setState(State::Ended);
        }

        // v2 GML never consumes compat-pool frames; suppress the new-frame
        // report there so it cannot upload an uninitialised upload buffer.
        if (result.newFrame && publishedMode.load(std::memory_order_acquire) == static_cast<std::int32_t>(PresentationMode::Compat)) {
            result.newFrame = false;
            result.uploadSlot = 0;
            newSerial = 0;
        }

        // The seek-target frame is now on screen; normal clock-based selection
        // resumes on the next update.
        if (result.newFrame && postSeek) {
            postSeekFirstFrame.store(false, std::memory_order_release);
        }
        if (result.newFrame) {
            presentedFrames.fetch_add(1, std::memory_order_relaxed);
        }

        result.frameSerial = newSerial != 0 ? newSerial : presentedSerial;
        result.formatGeneration = formatGeneration.load(std::memory_order_acquire) & static_cast<std::uint32_t>(kUpdateGenerationMask);
        result.ended = ended.load(std::memory_order_acquire);
        result.error = state.load(std::memory_order_acquire) == State::Error;
        result.seeking = state.load(std::memory_order_acquire) == State::Seeking;
        result.playing = !paused && !result.ended && !result.error;
        result.gpu = publishedPresentMode.load(std::memory_order_acquire) == static_cast<std::int32_t>(IVideoPresentMode::SurfaceGPU)
            && gpuBinding > 0;
        wakeWorker();
    }

    void writeStatusLocked(const UpdateResult&)
    {
        if (statusData == nullptr || statusBytes < sizeof(PlayerStatusBuffer)) {
            return;
        }
        const std::uint64_t sourceDims = packedSourceDims.load(std::memory_order_acquire);
        const std::uint64_t outputDims = packedOutputDims.load(std::memory_order_acquire);
        PlayerStatusBuffer status{};
        status.timestampSeconds = presentedPts100ns >= 0 ? static_cast<double>(presentedPts100ns) / 10'000'000.0 : -1.0;
        status.durationSeconds = publishedDuration.load(std::memory_order_acquire);
        status.sourceWidth = static_cast<std::int32_t>(unpackWidth(sourceDims));
        status.sourceHeight = static_cast<std::int32_t>(unpackHeight(sourceDims));
        status.outputWidth = static_cast<std::int32_t>(unpackWidth(outputDims));
        status.outputHeight = static_cast<std::int32_t>(unpackHeight(outputDims));
        status.frameBytes = publishedFrameBytes.load(std::memory_order_acquire);
        status.frameSerial = static_cast<std::int32_t>(presentedSerial);
        status.formatGeneration = static_cast<std::int32_t>(formatGeneration.load(std::memory_order_acquire) & kUpdateGenerationMask);
        status.decodeBackend = publishedDecodeBackend.load(std::memory_order_acquire);
        status.sourceFrameRate = publishedFrameRate.load(std::memory_order_acquire);
        status.presentMode = publishedPresentMode.load(std::memory_order_acquire);
        status.uploadSlot = static_cast<std::int32_t>(presentedSlot == kInvalidSlot ? 0 : presentedSlot);
        std::memcpy(statusData, &status, sizeof(status));
    }

    std::uint64_t packResultLocked(const UpdateResult& result) const noexcept
    {
        std::uint64_t packed = static_cast<std::uint64_t>(result.frameSerial) & kUpdateSerialMask;
        packed |= (static_cast<std::uint64_t>(result.formatGeneration) & kUpdateGenerationMask) << kUpdateGenerationShift;
        packed |= (static_cast<std::uint64_t>(result.uploadSlot) & kUpdateSlotMask) << kUpdateSlotShift;
        if (result.newFrame) {
            packed |= kUpdateFlagNewFrame;
        }
        if (result.playing) {
            packed |= kUpdateFlagPlaying;
        }
        if (result.ended) {
            packed |= kUpdateFlagEnded;
        }
        if (result.error) {
            packed |= kUpdateFlagError;
        }
        if (result.gpu) {
            packed |= kUpdateFlagGpu;
        }
        if (result.seeking) {
            packed |= kUpdateFlagSeeking;
        }
        if (needsRebindLocked()) {
            packed |= kUpdateFlagNeedRebind;
        }
        return packed;
    }

    bool needsRebindLocked() const noexcept
    {
        if (publishedPresentMode.load(std::memory_order_acquire) != static_cast<std::int32_t>(IVideoPresentMode::SurfaceGPU)) {
            return false;
        }
        return gpuBinding <= 0 || gpuNeedsRebind;
    }

    // ---- main-thread clock helpers -------------------------------------

    std::int64_t internalClock100ns() const noexcept
    {
        if (internalPaused) {
            return internalBase100ns;
        }
        const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - internalEpoch);
        return internalBase100ns + static_cast<std::int64_t>(elapsed.count() / 100);
    }

    // Clock used by the legacy getter API: an external clock (set through
    // ivideo_update / ivideo_set_external_clock) wins over the internal one.
    void legacyClock(std::int64_t& clock, bool& paused) noexcept
    {
        if (externalMode) {
            clock = clock100ns.load(std::memory_order_acquire);
            paused = pausedAtomic.load(std::memory_order_acquire);
            return;
        }
        clock = internalClock100ns();
        paused = internalPaused;
        if (!internalPaused) {
            clock100ns.store(clock, std::memory_order_release);
            wakeWorker();
        }
    }

    // ---- worker --------------------------------------------------------

    bool acquireHwDevice(HwDecodeDevice& device)
    {
        if (softwareMode || gpuBackend == nullptr || !gpuBackend->available()) {
            return false;
        }
        AVBufferRef* context = gpuBackend->hwDeviceContext();
        const int pixelFormat = gpuBackend->hwPixelFormat();
        if (context == nullptr || pixelFormat == 0) {
            ivideo::debug::write("player \"%s\": hw device unavailable (context=%p pixelFormat=%d)", path.c_str(),
                static_cast<void*>(context), pixelFormat);
            return false;
        }
        device.device = context;
        device.pixelFormat = static_cast<std::int32_t>(pixelFormat);
        ivideo::debug::write("player \"%s\": hw device acquired (context=%p pixelFormat=%d)", path.c_str(),
            static_cast<void*>(context), pixelFormat);
        return true;
    }

    static bool acquireHwDeviceThunk(void* opaque, HwDecodeDevice& device)
    {
        auto* impl = static_cast<Impl*>(opaque);
        return impl != nullptr && impl->acquireHwDevice(device);
    }

    OutputLimit currentOutputLimit()
    {
        std::lock_guard lock(controlMutex);
        return control.pendingLimit;
    }

    bool openDecoder()
    {
        decoder = std::make_unique<FFmpegDecoder>();
        decoder->setInterruptFlag(&stopRequested);
        const bool wantHw = !softwareMode && gpuBackend != nullptr && gpuBackend->available()
            && gpuBackend->hwDeviceContext() != nullptr && gpuBackend->hwPixelFormat() != 0;
        if (wantHw) {
            decoder->setHwDeviceProvider(&Impl::acquireHwDeviceThunk, this);
        }
        ivideo::debug::write("player \"%s\": opening decoder (softwareMode=%d gpuBackend=%p available=%d hwPixelFormat=%d wantHw=%d)",
            path.c_str(), softwareMode ? 1 : 0, static_cast<void*>(gpuBackend),
            (gpuBackend != nullptr && gpuBackend->available()) ? 1 : 0,
            gpuBackend != nullptr ? gpuBackend->hwPixelFormat() : 0, wantHw ? 1 : 0);
        std::string openError;
        const bool opened = decoder->open(path, currentOutputLimit(), openError);
        if (!opened) {
            decoder->close();
            std::string message = openError.empty() ? "Failed to open video" : std::move(openError);
            ivideo::debug::error("player \"%s\": decoder open failed: %s", path.c_str(), message.c_str());
            setError(std::move(message));
            return false;
        }
        decoder->clearFormatChanged();
        expectedNextPts100ns = decoder->lastFramePts100ns();
        updateLogRemaining = 5;
        const DecoderOpenTimings& timings = decoder->openTimings();
        ivideo::debug::write(
            "player \"%s\": decoder open ok backend=%d %ux%u -> %ux%u (hwTried=%d hwAccepted=%d skipInfo=%d "
            "demux=%.2fms info=%.2fms codec=%.2fms first=%.2fms total=%.2fms)",
            path.c_str(), static_cast<int>(decoder->backend()), decoder->sourceWidth(), decoder->sourceHeight(),
            decoder->outputWidth(), decoder->outputHeight(), timings.hardwareTried ? 1 : 0,
            timings.hardwareAccepted ? 1 : 0, timings.skippedStreamInfo ? 1 : 0, timings.demuxMs,
            timings.streamInfoMs, timings.codecMs, timings.firstFrameMs, timings.totalMs);
        return true;
    }

    void resetWorkerGeneration()
    {
        std::lock_guard lock(controlMutex);
        if (!control.seekPending) {
            workerPipelineGeneration = pipelineGeneration.load(std::memory_order_acquire);
        }
    }

    void applyFormatReset()
    {
        publishFormat();
        if (!beginGenerationReset()) {
            return;
        }
        setupMode();
        resetWorkerGeneration();
        expectedNextPts100ns = decoder ? decoder->lastFramePts100ns() : 0;
    }

    bool reopenSoftwareDecoder()
    {
        const bool resumeAtEof = decoderEof.load(std::memory_order_acquire);
        std::int64_t resumeClock = clock100ns.load(std::memory_order_acquire);
        if (resumeAtEof && decoder) {
            resumeClock = std::min(resumeClock, std::max<std::int64_t>(0, decoder->lastFramePts100ns()));
            postSeekFirstFrame.store(true, std::memory_order_release);
        }
        softwareMode = true;
        if (!beginGenerationReset()) {
            return false;
        }
        decoderEof.store(false, std::memory_order_release);
        if (decoder) {
            decoder->close();
            decoder.reset();
        }
        if (!openDecoder()) {
            return false;
        }
        publishFormat();
        setupMode();
        resetWorkerGeneration();
        if (resumeClock > 200'000) {
            std::string seekError;
            const double target = static_cast<double>(resumeClock) / 10'000'000.0;
            if (decoder->seek(target, seekError)) {
                expectedNextPts100ns = resumeClock;
            }
        }
        setState(pausedAtomic.load(std::memory_order_acquire) ? State::Paused : State::Playing);
        ended.store(false, std::memory_order_release);
        return true;
    }

    bool handleControl()
    {
        ControlState snapshot;
        {
            std::lock_guard lock(controlMutex);
            const std::uint32_t generation = controlGeneration.load(std::memory_order_acquire);
            if (generation == workerControlGeneration) {
                return false;
            }
            snapshot = control;
            control.seekPending = false;
            control.reconfigurePending = false;
            workerControlGeneration = generation;
        }
        decoderEof.store(false, std::memory_order_release);
        if (snapshot.reconfigurePending) {
            std::string reconfigureError;
            if (!decoder->reconfigureOutput(snapshot.pendingLimit, reconfigureError)) {
                setError(reconfigureError.empty() ? "Output reconfiguration failed" : std::move(reconfigureError));
                return true;
            }
            decoder->clearFormatChanged();
            if (snapshot.seekPending) {
                publishFormat();
                if (!waitRingEmpty()) {
                    return true;
                }
                setupMode();
            } else {
                applyFormatReset();
            }
            setState(pausedAtomic.load(std::memory_order_acquire) ? State::Paused : State::Playing);
        }
        if (snapshot.seekPending) {
            std::string seekError;
            if (!decoder->seek(snapshot.seekTarget, seekError)) {
                setError(seekError.empty() ? "Seek failed" : std::move(seekError));
                return true;
            }
            ended.store(false, std::memory_order_release);
            expectedNextPts100ns = static_cast<std::int64_t>(snapshot.seekTarget * 10'000'000.0);
            waitRingEmpty();
            workerPipelineGeneration = snapshot.seekPipelineGeneration;
            setState(pausedAtomic.load(std::memory_order_acquire) ? State::Paused : State::Playing);
        }
        return true;
    }

    bool hasPipelineCapacity() const noexcept
    {
        if (freeSlots.load(std::memory_order_acquire) == 0) {
            return false;
        }
        return ring.size() < kRingCapacity;
    }

    bool deliverFrame(AVFrame* frame, std::int64_t pts)
    {
        const std::uint32_t generation = workerPipelineGeneration;
        if (mode == PresentationMode::Gpu) {
            std::uint32_t slot = 0;
            if (!acquireSlot(slot)) {
                return false;
            }
            AVFrame* destination = gpuFrames[slot];
            if (destination == nullptr) {
                releaseSlot(slot);
                return false;
            }
            av_frame_unref(destination);
            if (av_frame_ref(destination, frame) < 0) {
                releaseSlot(slot);
                return false;
            }
            RingEntry entry;
            entry.generation = generation;
            entry.formatGeneration = formatGeneration.load(std::memory_order_acquire);
            entry.serial = static_cast<std::uint32_t>(nextSerial());
            entry.slot = slot;
            entry.kind = FrameKind::Gpu;
            entry.pts100ns = pts;
            entry.frame = destination;
            if (!ring.push(entry)) {
                av_frame_unref(destination);
                releaseSlot(slot);
                return false;
            }
            deliveredFrames.fetch_add(1, std::memory_order_relaxed);
            return true;
        }

        std::uint32_t slot = 0;
        if (!acquireSlot(slot)) {
            return false;
        }
        std::uint8_t* destination = nullptr;
        std::unique_lock<std::mutex> uploadWriteLock(bindMutex, std::defer_lock);
        std::shared_ptr<std::uint8_t[]> pool;
        if (mode == PresentationMode::Upload) {
            uploadWriteLock.lock();
            const std::int32_t frameBytes = publishedFrameBytes.load(std::memory_order_acquire);
            if (uploadGeneration != workerBindGeneration || uploadData == nullptr || frameBytes <= 0 || uploadBoundFrameBytes != frameBytes
                || slot >= static_cast<std::uint32_t>(uploadSlotCount)) {
                releaseSlot(slot);
                return false;
            }
            destination = uploadData + static_cast<std::size_t>(slot) * static_cast<std::size_t>(frameBytes);
        } else {
            std::uint32_t poolFrameBytes = 0;
            {
                std::lock_guard lock(bindMutex);
                pool = compatPool;
                poolFrameBytes = compatPoolFrameBytes;
            }
            if (pool == nullptr || poolFrameBytes == 0 || slot >= kCompatPoolCapacity) {
                releaseSlot(slot);
                return false;
            }
            destination = pool.get() + static_cast<std::size_t>(slot) * static_cast<std::size_t>(poolFrameBytes);
        }

        std::string convertError;
        if (decoder->convertInto(frame, destination, convertError) != FFmpegDecoder::ConvertStatus::Ok) {
            releaseSlot(slot);
            if (!convertError.empty()) {
                setError(std::move(convertError));
            }
            return false;
        }
        RingEntry entry;
        entry.generation = generation;
        entry.formatGeneration = formatGeneration.load(std::memory_order_acquire);
        entry.uploadGeneration = workerBindGeneration;
        entry.serial = static_cast<std::uint32_t>(nextSerial());
        entry.slot = slot;
        entry.kind = FrameKind::Cpu;
        entry.pts100ns = pts;
        entry.frame = nullptr;
        if (!ring.push(entry)) {
            releaseSlot(slot);
            return false;
        }
        deliveredFrames.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    void onEndOfStream()
    {
        {
            std::lock_guard lock(presentMutex);
            if (workerPipelineGeneration == pipelineGeneration.load(std::memory_order_acquire)) {
                decoderEof.store(true, std::memory_order_release);
            }
        }
        // EOF stops decoding, but presentation drains on the main thread and
        // maintenance must still service late fallback and buffer replacement.
        while (!stopForClose.load(std::memory_order_relaxed)) {
            if (softwareFallbackRequested.exchange(false, std::memory_order_acq_rel)) {
                reopenSoftwareDecoder();
                return;
            }
            if (handleControl()) {
                return;
            }
            syncCpuBinding();
            if (rewindRequested) {
                return;
            }
            if (mode == PresentationMode::Waiting) {
                processWaitingMode();
            } else {
                waitForProgress();
            }
        }
    }

    void workerLoop()
    {
        try {
            setState(State::Opening);
            if (!openDecoder()) {
                return;
            }
            publishFormat();
            setupMode();
            resetWorkerGeneration();
            setState(pausedAtomic.load(std::memory_order_acquire) ? State::Ready : State::Playing);
            ended.store(false, std::memory_order_release);

            while (!stopForClose.load(std::memory_order_relaxed)) {
                if (softwareFallbackRequested.exchange(false, std::memory_order_acq_rel)) {
                    if (!reopenSoftwareDecoder()) {
                        return;
                    }
                    continue;
                }
                if (handleControl()) {
                    continue;
                }
                if (mode == PresentationMode::Waiting) {
                    processWaitingMode();
                    continue;
                }
                if (rewindRequested) {
                    performRewind();
                    continue;
                }
                syncCpuBinding();

                // After a seek the first frame at/after the target must be
                // delivered even when the external clock is already far ahead;
                // hold further decoding until the main thread has presented it.
                if (postSeekFirstFrame.load(std::memory_order_acquire) && ring.size() > 0) {
                    waitForProgress();
                    continue;
                }

                const std::int64_t clock = clock100ns.load(std::memory_order_acquire);
                if (expectedNextPts100ns > clock + lookahead100ns()) {
                    waitForProgress();
                    continue;
                }
                if (!hasPipelineCapacity()) {
                    waitForProgress();
                    continue;
                }

                AVFrame* frame = nullptr;
                std::string readError;
                const FFmpegDecoder::ReadStatus status = decoder->readFrame(frame, readError);
                if (status == FFmpegDecoder::ReadStatus::EndOfStream) {
                    onEndOfStream();
                    if (state.load(std::memory_order_acquire) == State::Error) {
                        return;
                    }
                    continue;
                }
                if (status == FFmpegDecoder::ReadStatus::Error) {
                    if (stopForClose.load(std::memory_order_relaxed) || stopRequested.load(std::memory_order_relaxed)) {
                        break;
                    }
                    if (decoder->backend() == IVideoDecodeBackend::D3D11VA && !softwareMode) {
                        softwareFallbackRequested.store(true, std::memory_order_release);
                        continue;
                    }
                    setError(readError.empty() ? "Decoding failed" : std::move(readError));
                    break;
                }
                const std::int64_t pts = decoder->lastFramePts100ns();
                expectedNextPts100ns = pts + frameDuration100ns();

                if (decoder->formatChanged()) {
                    decoder->clearFormatChanged();
                    applyFormatReset();
                    continue;
                }
                // Windows GPU presentation requires hardware-decoded frames; if the
                // decoder silently fell back to software while the player is in GPU
                // mode, switch to the CPU path. Android's GLES backend instead
                // uploads ordinary software-decoded YUV frames, so software decode is
                // the expected backend there (hwPixelFormat()==0).
                const bool gpuExpectsHardwareFrames = gpuBackend != nullptr && gpuBackend->hwPixelFormat() > 0;
                if (mode == PresentationMode::Gpu && gpuExpectsHardwareFrames
                    && decoder->backend() != IVideoDecodeBackend::D3D11VA) {
                    deviceResetFromHardware();
                    continue;
                }

                const std::int64_t currentClock = clock100ns.load(std::memory_order_acquire);
                if (!postSeekFirstFrame.load(std::memory_order_acquire)
                    && pts + lateTolerance100ns() < currentClock) {
                    droppedLateFrames.fetch_add(1, std::memory_order_relaxed);
                    continue; // late frame: drop before conversion/queue
                }
                if (!deliverFrame(frame, pts)) {
                    waitForProgress();
                }
            }
        } catch (const std::exception& exception) {
            setError(std::string("Decoder worker failed: ") + exception.what());
        } catch (...) {
            setError("Decoder worker failed with an unknown exception");
        }
    }

    void workerMain()
    {
        // workerLoop() may return early on open/fatal errors; the cleanup below
        // must run on every path (and the pooled GPU AVFrames are freed by the
        // main thread in close() after join + ring drain).
        workerLoop();
        ivideo::debug::write("player \"%s\": worker exiting (closing decoder)", path.c_str());
        if (decoder) {
            decoder->close();
            decoder.reset();
        }
        ivideo::debug::write("player \"%s\": worker exited", path.c_str());
    }

    void deviceResetFromHardware()
    {
        softwareFallbackRequested.store(true, std::memory_order_release);
    }

    // After a CPU upload re-bind the decoder is ahead of the clock; seek back to
    // the current presentation time so the next update can present a frame even
    // while the external clock is paused.
    void performRewind()
    {
        rewindRequested = false;
        if (!decoder) {
            return;
        }
        std::int64_t clock = clock100ns.load(std::memory_order_acquire);
        if (decoderEof.load(std::memory_order_acquire)) {
            // At/past duration the clock may be beyond the final frame. Replay
            // that frame into the replacement buffer instead of seeking to EOF.
            clock = std::min(clock, std::max<std::int64_t>(0, decoder->lastFramePts100ns()));
            postSeekFirstFrame.store(true, std::memory_order_release);
        }
        const double target = std::max(0.0, static_cast<double>(clock) / 10'000'000.0 - frameDurationSeconds() * 0.5);
        std::string seekError;
        if (decoder->seek(target, seekError)) {
            expectedNextPts100ns = static_cast<std::int64_t>(target * 10'000'000.0);
            decoderEof.store(false, std::memory_order_release);
            ended.store(false, std::memory_order_release);
            resetWorkerGeneration();
        }
    }

    // ---- lifecycle -----------------------------------------------------

    void start()
    {
        if (started) {
            return;
        }
        started = true;
        stopForClose.store(false, std::memory_order_relaxed);
        stopRequested.store(false, std::memory_order_relaxed);
        state.store(State::Opening, std::memory_order_release);
        worker = std::thread(&Impl::workerMain, this);
    }

    void close()
    {
        ivideo::debug::write("player \"%s\": close begin (started=%d state=%d ring=%u gpuBinding=%d)",
            path.c_str(), started ? 1 : 0, static_cast<int>(state.load(std::memory_order_acquire)), ring.size(), gpuBinding);
        stopRequested.store(true, std::memory_order_relaxed);
        stopForClose.store(true, std::memory_order_relaxed);
        waitCv.notify_all();
        if (worker.joinable()) {
            ivideo::debug::write("player \"%s\": close joining worker", path.c_str());
            worker.join();
            ivideo::debug::write("player \"%s\": close worker joined", path.c_str());
        }
        started = false;
        {
            std::lock_guard lock(presentMutex);
            RingEntry entry;
            int drained = 0;
            while (ring.pop(entry)) {
                releaseEntry(entry);
                ++drained;
            }
            releasePresentedSlotLocked();
            clearRetainedFrameLocked();
            if (gpuBinding > 0 && gpuBackend != nullptr) {
                ivideo::debug::write("player \"%s\": close releasing gpu binding=%d", path.c_str(), gpuBinding);
                gpuBackend->releaseOutput(gpuBinding);
            }
            gpuBinding = 0;
            gpuNeedsRebind = false;
            state.store(State::Closed, std::memory_order_release);
            ivideo::debug::write("player \"%s\": close drained ring entries=%d", path.c_str(), drained);
        }
        {
            std::lock_guard lock(bindMutex);
            compatPool.reset();
            compatPoolFrameBytes = 0;
        }
        // The worker no longer runs and the ring is drained, so the pooled GPU
        // AVFrame objects can be released safely by the owning (main) thread.
        freeGpuFrames();
        ivideo::debug::write(
            "player \"%s\": close done (delivered=%llu presented=%llu droppedLate=%llu droppedPresent=%llu)",
            path.c_str(), static_cast<unsigned long long>(deliveredFrames.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(presentedFrames.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(droppedLateFrames.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(deliveredFrames.load(std::memory_order_relaxed)
                - presentedFrames.load(std::memory_order_relaxed)));
    }
};

VideoPlayerCore::VideoPlayerCore(std::string path, OutputLimit outputLimit)
    : impl_(std::make_unique<Impl>(std::move(path), outputLimit)) {}

VideoPlayerCore::~VideoPlayerCore()
{
    impl_->close();
}

void VideoPlayerCore::setGpuBackend(ivideo::IVideoGpuBackend* backend) noexcept
{
    gGpuBackend.store(backend, std::memory_order_release);
}

void VideoPlayerCore::start()
{
    impl_->gpuBackend = gGpuBackend.load(std::memory_order_acquire);
    impl_->start();
}

void VideoPlayerCore::close()
{
    impl_->close();
}

bool VideoPlayerCore::play()
{
    std::lock_guard lock(impl_->presentMutex);
    const auto currentState = impl_->state.load(std::memory_order_acquire);
    if (currentState == State::Closed || currentState == State::Error) {
        return false;
    }
    impl_->externalMode = false;
    impl_->internalPaused = false;
    impl_->internalEpoch = std::chrono::steady_clock::now();
    if (currentState == State::Ended) {
        impl_->internalBase100ns = 0;
        impl_->requestSeekLocked(0.0);
    } else {
        impl_->internalBase100ns = impl_->presentedPts100ns >= 0 ? impl_->presentedPts100ns : impl_->internalClock100ns();
    }
    impl_->clock100ns.store(impl_->internalBase100ns, std::memory_order_release);
    impl_->pausedAtomic.store(false, std::memory_order_release);
    impl_->playbackStarted.store(true, std::memory_order_release);
    if (currentState != State::Seeking && currentState != State::Opening) {
        impl_->setState(State::Playing);
    }
    impl_->wakeWorker();
    return true;
}

bool VideoPlayerCore::pause()
{
    std::lock_guard lock(impl_->presentMutex);
    const auto currentState = impl_->state.load(std::memory_order_acquire);
    if (currentState == State::Closed || currentState == State::Error) {
        return false;
    }
    impl_->internalBase100ns = impl_->internalClock100ns();
    impl_->internalPaused = true;
    impl_->clock100ns.store(impl_->internalBase100ns, std::memory_order_release);
    impl_->pausedAtomic.store(true, std::memory_order_release);
    if (currentState != State::Opening && currentState != State::Ended && currentState != State::Seeking) {
        impl_->setState(State::Paused);
    }
    impl_->wakeWorker();
    return true;
}

bool VideoPlayerCore::seek(double seconds)
{
    std::int64_t target100ns = 0;
    if (!secondsTo100ns(std::max(0.0, seconds), target100ns)) {
        return false;
    }
    std::lock_guard lock(impl_->presentMutex);
    const auto currentState = impl_->state.load(std::memory_order_acquire);
    if (currentState == State::Closed || currentState == State::Error) {
        return false;
    }
    const double target = static_cast<double>(target100ns) / 10'000'000.0;
    impl_->externalMode = true;
    impl_->haveExternalClock = true;
    // The caller drives the external clock from the seek target on the next
    // update; remembering it here prevents update() from classifying that jump
    // as a discontinuity and requesting a second (redundant) seek, which would
    // double the expensive hardware-decoder flush/catch-up.
    impl_->lastExternalSeconds = target;
    impl_->internalPaused = true;
    impl_->internalBase100ns = target100ns;
    impl_->internalEpoch = std::chrono::steady_clock::now();
    impl_->clock100ns.store(target100ns, std::memory_order_release);
    impl_->pausedAtomic.store(true, std::memory_order_release);
    impl_->requestSeekLocked(target);
    impl_->wakeWorker();
    return true;
}

bool VideoPlayerCore::setExternalClock(double seconds, bool paused)
{
    std::int64_t target100ns = 0;
    if (!secondsTo100ns(std::max(0.0, seconds), target100ns)) {
        return false;
    }
    std::lock_guard lock(impl_->presentMutex);
    const auto currentState = impl_->state.load(std::memory_order_acquire);
    if (currentState == State::Closed || currentState == State::Error) {
        return false;
    }
    const double clamped = static_cast<double>(target100ns) / 10'000'000.0;
    impl_->externalMode = true;
    impl_->pausedAtomic.store(paused, std::memory_order_release);
    impl_->playbackStarted.store(true, std::memory_order_release);
    if (!impl_->haveExternalClock) {
        impl_->haveExternalClock = true;
        impl_->lastExternalSeconds = clamped;
        if (clamped > kInitialSeekThresholdSeconds) {
            impl_->requestSeekLocked(clamped);
        }
    } else {
        const double delta = clamped - impl_->lastExternalSeconds;
        if (delta < 0.0 && -delta > std::max(kBackwardSeekMinimumSeconds, impl_->frameDurationSeconds() * 2.0)) {
            impl_->requestSeekLocked(clamped);
        } else if (delta > 0.0 && delta > std::max(kForwardSeekMinimumSeconds, impl_->frameDurationSeconds() * 4.0)) {
            impl_->requestSeekLocked(clamped);
        }
        impl_->lastExternalSeconds = clamped;
    }
    impl_->clock100ns.store(target100ns, std::memory_order_release);
    if (currentState != State::Opening && currentState != State::Ended && currentState != State::Seeking) {
        impl_->setState(paused ? State::Paused : State::Playing);
    }
    // Legacy getters drive presentation through the tick; run it once so the
    // clock/state changes are visible immediately.
    UpdateResult result;
    impl_->tickLocked(target100ns, paused, result);
    impl_->wakeWorker();
    return true;
}

bool VideoPlayerCore::setOutputLimit(OutputLimit outputLimit)
{
    std::lock_guard lock(impl_->presentMutex);
    const auto currentState = impl_->state.load(std::memory_order_acquire);
    if (currentState == State::Closed || currentState == State::Error) {
        return false;
    }
    {
        std::lock_guard controlLock(impl_->controlMutex);
        if (impl_->control.pendingLimit.mode == outputLimit.mode
            && impl_->control.pendingLimit.width == outputLimit.width
            && impl_->control.pendingLimit.height == outputLimit.height) {
            return true;
        }
        impl_->control.pendingLimit = outputLimit;
        impl_->control.reconfigurePending = true;
        impl_->controlGeneration.fetch_add(1, std::memory_order_release);
    }
    impl_->setState(State::Seeking);
    impl_->wakeWorker();
    return true;
}

VideoPlayerCore::UpdateResult VideoPlayerCore::update(double seconds, bool paused)
{
    UpdateResult result;
    if (!std::isfinite(seconds)) {
        seconds = 0.0;
    }
    seconds = std::max(0.0, seconds);
    std::int64_t clock = 0;
    if (!secondsTo100ns(seconds, clock)) {
        clock = static_cast<std::int64_t>(kMaximumTimestampSeconds * 10'000'000.0);
    }
    std::lock_guard lock(impl_->presentMutex);
    const auto currentState = impl_->state.load(std::memory_order_acquire);
    if (currentState == State::Closed) {
        result.packed = kUpdateInvalidValue;
        return result;
    }
    impl_->externalMode = true;
    impl_->pausedAtomic.store(paused, std::memory_order_release);
    if (!paused) {
        impl_->playbackStarted.store(true, std::memory_order_release);
    }
    if (!impl_->haveExternalClock) {
        impl_->haveExternalClock = true;
        impl_->lastExternalSeconds = seconds;
        if (seconds > kInitialSeekThresholdSeconds) {
            impl_->requestSeekLocked(seconds);
        }
    } else {
        const double delta = seconds - impl_->lastExternalSeconds;
        const double frameDuration = impl_->frameDurationSeconds();
        if (delta < 0.0 && -delta > std::max(kBackwardSeekMinimumSeconds, frameDuration * 2.0)) {
            impl_->requestSeekLocked(seconds);
        } else if (delta > 0.0 && delta > std::max(kForwardSeekMinimumSeconds, frameDuration * 4.0)) {
            impl_->requestSeekLocked(seconds);
        }
        impl_->lastExternalSeconds = seconds;
    }
    impl_->clock100ns.store(clock, std::memory_order_release);
    const auto stateNow = impl_->state.load(std::memory_order_acquire);
    if (stateNow != State::Opening && stateNow != State::Ended && stateNow != State::Seeking && stateNow != State::Error) {
        impl_->setState(paused ? State::Paused : State::Playing);
    }
    const bool postSeekBefore = impl_->postSeekFirstFrame.load(std::memory_order_acquire);
    impl_->tickLocked(clock, paused, result);
    if (impl_->updateLogRemaining > 0) {
        --impl_->updateLogRemaining;
        ivideo::debug::write(
            "player \"%s\": update log clock=%.4f paused=%d postSeek=%d -> newFrame=%d serial=%u "
            "presentedPts=%.4f slot=%u gpuBinding=%d presentOk=%d gpuPath=%d seeking=%d state=%d",
            impl_->path.c_str(), seconds, paused ? 1 : 0, postSeekBefore ? 1 : 0, result.newFrame ? 1 : 0,
            result.frameSerial, impl_->presentedPts100ns >= 0
                ? static_cast<double>(impl_->presentedPts100ns) / 10'000'000.0
                : -1.0,
            static_cast<unsigned>(result.uploadSlot), impl_->gpuBinding, impl_->lastPresentResult ? 1 : 0,
            result.gpu ? 1 : 0, result.seeking ? 1 : 0, static_cast<int>(impl_->state.load(std::memory_order_acquire)));
    }
    result.formatGeneration = impl_->formatGeneration.load(std::memory_order_acquire) & static_cast<std::uint32_t>(kUpdateGenerationMask);
    result.ended = impl_->ended.load(std::memory_order_acquire);
    result.error = impl_->state.load(std::memory_order_acquire) == State::Error;
    result.seeking = impl_->state.load(std::memory_order_acquire) == State::Seeking;
    result.playing = !paused && !result.ended && !result.error;
    result.packed = static_cast<double>(impl_->packResultLocked(result));
    impl_->writeStatusLocked(result);
    impl_->wakeWorker();
    return result;
}

std::int32_t VideoPlayerCore::bindUploadBuffer(void* data, std::size_t bytes)
{
    std::unique_lock lock(impl_->presentMutex);
    const std::int32_t frameBytes = impl_->publishedFrameBytes.load(std::memory_order_acquire);
    const auto slotCount = data != nullptr && frameBytes > 0
        ? static_cast<std::int32_t>(std::min<std::size_t>(
            static_cast<std::size_t>(kMaximumUploadSlots), bytes / static_cast<std::size_t>(frameBytes)))
        : 0;
    if (data != nullptr && slotCount <= 0) {
        return 0;
    }
    {
        // The worker keeps this lock until its write and publication complete.
        // Once acquired, no write can still reference the old GML allocation.
        std::lock_guard bindLock(impl_->bindMutex);
        impl_->uploadData = static_cast<std::uint8_t*>(data);
        impl_->uploadBytes = data != nullptr ? bytes : 0;
        impl_->uploadSlotCount = slotCount;
        impl_->uploadBoundFrameBytes = data != nullptr ? frameBytes : 0;
        ++impl_->uploadGeneration;
        impl_->uploadGenerationAtomic.store(impl_->uploadGeneration, std::memory_order_release);
        if (impl_->publishedMode.load(std::memory_order_acquire) == static_cast<std::int32_t>(PresentationMode::Upload)) {
            // Producer publication is fenced by bindMutex, and presentation is
            // excluded by presentMutex: retire every old upload entry now.
            impl_->resetPresentationLocked();
        }
    }
    impl_->wakeWorker();
    const bool waiting = impl_->publishedMode.load(std::memory_order_acquire) == static_cast<std::int32_t>(PresentationMode::Waiting);
    lock.unlock();
    if (data != nullptr && waiting) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
        while (std::chrono::steady_clock::now() < deadline) {
            if (impl_->publishedMode.load(std::memory_order_acquire) == static_cast<std::int32_t>(PresentationMode::Upload)
                && impl_->ring.size() > 0) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    return slotCount;
}

std::int32_t VideoPlayerCore::bindSurface()
{
    std::lock_guard lock(impl_->presentMutex);
    const auto currentState = impl_->state.load(std::memory_order_acquire);
    if (currentState == State::Closed || currentState == State::Error) {
        return -1;
    }
    if (impl_->gpuBackend == nullptr) {
        return 0;
    }
    if (!impl_->gpuBackend->available()) {
        // The GLES backend disables itself after the mobile EGL context could not
        // be rebuilt (or debug.ivideo.gles=0). Request the CPU fallback so a
        // player that is still published as SurfaceGPU does not get stuck
        // retrying bind_surface() forever.
        if (impl_->publishedPresentMode.load(std::memory_order_acquire)
            == static_cast<std::int32_t>(IVideoPresentMode::SurfaceGPU)) {
            impl_->requestSoftwareFallbackLocked();
        }
        return 0;
    }
    const std::uint64_t dims = impl_->packedOutputDims.load(std::memory_order_acquire);
    const auto width = static_cast<std::int32_t>(unpackWidth(dims));
    const auto height = static_cast<std::int32_t>(unpackHeight(dims));
    if (width <= 0 || height <= 0) {
        return 0;
    }
    const std::int32_t binding = impl_->gpuBackend->bindCurrentTargetOutput(width, height);
    ivideo::debug::write("player \"%s\": bindCurrentTargetOutput(%d,%d) -> binding=%d", impl_->path.c_str(), width,
        height, binding);
    if (binding <= 0) {
        if (impl_->publishedPresentMode.load(std::memory_order_acquire) == static_cast<std::int32_t>(IVideoPresentMode::SurfaceGPU)) {
            impl_->requestSoftwareFallbackLocked();
        }
        return binding < 0 ? -1 : 0;
    }
    if (impl_->gpuBinding > 0) {
        impl_->gpuBackend->releaseOutput(impl_->gpuBinding);
    }
    impl_->gpuBinding = binding;
    impl_->gpuNeedsRebind = false;
    impl_->retainedNeedsPresent = impl_->retainedValid;
    impl_->wakeWorker();
    return 1;
}

bool VideoPlayerCore::bindStatusBuffer(void* data, std::size_t bytes)
{
    if (data == nullptr || bytes < sizeof(PlayerStatusBuffer)) {
        return false;
    }
    std::lock_guard lock(impl_->presentMutex);
    impl_->statusData = static_cast<std::uint8_t*>(data);
    impl_->statusBytes = bytes;
    return true;
}

bool VideoPlayerCore::gpuActive() const noexcept
{
    return impl_->publishedPresentMode.load(std::memory_order_acquire) == static_cast<std::int32_t>(IVideoPresentMode::SurfaceGPU);
}

std::int32_t VideoPlayerCore::presentMode() const noexcept
{
    const auto mode = impl_->publishedMode.load(std::memory_order_acquire);
    if (mode == static_cast<std::int32_t>(PresentationMode::Gpu)) {
        return static_cast<std::int32_t>(IVideoPresentMode::SurfaceGPU);
    }
    if (mode == static_cast<std::int32_t>(PresentationMode::Upload)
        || mode == static_cast<std::int32_t>(PresentationMode::Waiting)) {
        return static_cast<std::int32_t>(IVideoPresentMode::BufferCPU);
    }
    if (mode == static_cast<std::int32_t>(PresentationMode::Compat)) {
        return static_cast<std::int32_t>(IVideoPresentMode::BufferCPU);
    }
    return static_cast<std::int32_t>(IVideoPresentMode::None);
}

VideoPlayerCore::State VideoPlayerCore::state() const noexcept
{
    return impl_->state.load(std::memory_order_acquire);
}

std::int32_t VideoPlayerCore::width() const noexcept
{
    return static_cast<std::int32_t>(unpackWidth(impl_->packedOutputDims.load(std::memory_order_acquire)));
}

std::int32_t VideoPlayerCore::height() const noexcept
{
    return static_cast<std::int32_t>(unpackHeight(impl_->packedOutputDims.load(std::memory_order_acquire)));
}

std::int32_t VideoPlayerCore::sourceWidth() const noexcept
{
    return static_cast<std::int32_t>(unpackWidth(impl_->packedSourceDims.load(std::memory_order_acquire)));
}

std::int32_t VideoPlayerCore::sourceHeight() const noexcept
{
    return static_cast<std::int32_t>(unpackHeight(impl_->packedSourceDims.load(std::memory_order_acquire)));
}

std::int32_t VideoPlayerCore::formatGeneration() const noexcept
{
    return static_cast<std::int32_t>(impl_->formatGeneration.load(std::memory_order_acquire) & static_cast<std::uint32_t>(kUpdateGenerationMask));
}

double VideoPlayerCore::duration() const noexcept
{
    return impl_->publishedDuration.load(std::memory_order_acquire);
}

std::int32_t VideoPlayerCore::frameBytes() const noexcept
{
    return impl_->publishedFrameBytes.load(std::memory_order_acquire);
}

std::int32_t VideoPlayerCore::decodeBackend() const noexcept
{
    return impl_->publishedDecodeBackend.load(std::memory_order_acquire);
}

std::int32_t VideoPlayerCore::frameSerial()
{
    std::lock_guard lock(impl_->presentMutex);
    const auto currentState = impl_->state.load(std::memory_order_acquire);
    if (currentState == State::Closed) {
        return 0;
    }
    UpdateResult result;
    std::int64_t clock = 0;
    bool paused = true;
    impl_->legacyClock(clock, paused);
    impl_->tickLocked(clock, paused, result);
    return static_cast<std::int32_t>(impl_->presentedSerial);
}

double VideoPlayerCore::frameTimestamp()
{
    std::lock_guard lock(impl_->presentMutex);
    const auto currentState = impl_->state.load(std::memory_order_acquire);
    if (currentState == State::Closed) {
        return -1.0;
    }
    UpdateResult result;
    std::int64_t clock = 0;
    bool paused = true;
    impl_->legacyClock(clock, paused);
    impl_->tickLocked(clock, paused, result);
    if (impl_->presentedPts100ns < 0) {
        return -1.0;
    }
    return static_cast<double>(impl_->presentedPts100ns) / 10'000'000.0;
}

bool VideoPlayerCore::copyFrame(void* destination, std::size_t destinationBytes)
{
    if (destination == nullptr) {
        return false;
    }
    std::lock_guard lock(impl_->presentMutex);
    const auto currentState = impl_->state.load(std::memory_order_acquire);
    if (currentState == State::Closed || currentState == State::Error) {
        return false;
    }
    UpdateResult result;
    std::int64_t clock = 0;
    bool paused = true;
    impl_->legacyClock(clock, paused);
    impl_->tickLocked(clock, paused, result);
    if (impl_->presentedSlot == kInvalidSlot) {
        return false;
    }
    const std::int32_t frameBytes = impl_->publishedFrameBytes.load(std::memory_order_acquire);
    if (frameBytes <= 0 || destinationBytes < static_cast<std::size_t>(frameBytes)) {
        return false;
    }
    const auto mode = impl_->publishedMode.load(std::memory_order_acquire);
    if (mode == static_cast<std::int32_t>(PresentationMode::Upload)) {
        std::uint8_t* data = nullptr;
        std::size_t offset = 0;
        {
            std::lock_guard bindLock(impl_->bindMutex);
            if (impl_->uploadData == nullptr || impl_->uploadBoundFrameBytes != frameBytes) {
                return false;
            }
            data = impl_->uploadData;
            offset = static_cast<std::size_t>(impl_->presentedSlot) * static_cast<std::size_t>(frameBytes);
        }
        std::memcpy(destination, data + offset, static_cast<std::size_t>(frameBytes));
        return true;
    }
    if (mode == static_cast<std::int32_t>(PresentationMode::Compat)) {
        std::shared_ptr<std::uint8_t[]> pool;
        std::uint32_t poolFrameBytes = 0;
        {
            std::lock_guard bindLock(impl_->bindMutex);
            pool = impl_->compatPool;
            poolFrameBytes = impl_->compatPoolFrameBytes;
        }
        if (pool == nullptr || poolFrameBytes != static_cast<std::uint32_t>(frameBytes)) {
            return false;
        }
        const std::size_t offset = static_cast<std::size_t>(impl_->presentedSlot) * static_cast<std::size_t>(frameBytes);
        std::memcpy(destination, pool.get() + offset, static_cast<std::size_t>(frameBytes));
        return true;
    }
    return false;
}

std::string VideoPlayerCore::error() const
{
    return impl_->error();
}
