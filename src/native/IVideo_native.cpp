#include "IVideo_native.h"

#include "IVideo_core.h"
#include "IVideo_ffmpeg_decoder.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

using gm::wire::GMBuffer;
using gm_enums::IVideoState;

namespace {

constexpr std::size_t kFrameQueueCapacity = 3;
constexpr double kClockDiscontinuitySeconds = 0.5;

class Player final {
public:
    Player(std::string path, OutputLimit outputLimit)
        : path_(std::move(path)), outputLimit_(outputLimit) {}

    ~Player()
    {
        close();
        decoder_.setInterruptFlag(nullptr);
    }

    void start()
    {
        stopRequested_.store(false, std::memory_order_relaxed);
        decoder_.setInterruptFlag(&stopRequested_);
        state_.store(IVideoState::Opening);
        worker_ = std::thread(&Player::workerMain, this);
    }

    void close()
    {
        stopRequested_.store(true, std::memory_order_relaxed);
        {
            std::lock_guard lock(mutex_);
            if (stop_) {
                return;
            }
            stop_ = true;
        }
        condition_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
        state_.store(IVideoState::Closed);
    }

    bool play()
    {
        std::lock_guard lock(mutex_);
        if (!isUsableLocked()) {
            return false;
        }
        const bool restart = atEnd_;
        externalClock_ = false;
        playbackStarted_ = true;
        paused_ = false;
        clockEpoch_ = std::chrono::steady_clock::now();
        clockEpochSeconds_ = restart ? 0.0 : presentedPtsSecondsLocked();
        if (restart) {
            internalClockSeconds_ = 0.0;
            requestSeekLocked(0.0);
        } else if (state_.load() != IVideoState::Opening && !seekInFlight_) {
            state_.store(IVideoState::Playing);
        }
        condition_.notify_all();
        return true;
    }

    bool pause()
    {
        std::lock_guard lock(mutex_);
        if (!isUsableLocked()) {
            return false;
        }
        internalClockSeconds_ = currentClockSecondsLocked();
        playbackStarted_ = true;
        paused_ = true;
        if (state_.load() != IVideoState::Opening && !seekInFlight_ && !atEnd_) {
            state_.store(IVideoState::Paused);
        }
        return true;
    }

    bool seek(double seconds)
    {
        std::int64_t ignored = 0;
        if (!secondsTo100ns(std::max(0.0, seconds), ignored)) {
            return false;
        }
        std::lock_guard lock(mutex_);
        if (!isUsableLocked()) {
            return false;
        }
        seconds = std::max(0.0, seconds);
        if (externalClock_) {
            externalClockSeconds_ = seconds;
        } else {
            internalClockSeconds_ = seconds;
            clockEpochSeconds_ = seconds;
            clockEpoch_ = std::chrono::steady_clock::now();
        }
        requestSeekLocked(seconds);
        return true;
    }

    bool setExternalClock(double seconds, bool paused)
    {
        std::int64_t ignored = 0;
        if (!secondsTo100ns(std::max(0.0, seconds), ignored)) {
            return false;
        }
        std::lock_guard lock(mutex_);
        if (!isUsableLocked()) {
            return false;
        }
        seconds = std::max(0.0, seconds);
        if (!externalClock_ || std::abs(seconds - externalClockSeconds_) > kClockDiscontinuitySeconds
            || (atEnd_ && seconds < externalClockSeconds_)) {
            requestSeekLocked(seconds);
        }
        externalClock_ = true;
        playbackStarted_ = true;
        externalClockSeconds_ = seconds;
        paused_ = paused;
        if (!seekPending_ && !seekInFlight_ && !atEnd_) {
            state_.store(paused ? IVideoState::Paused : IVideoState::Playing);
        }
        promoteFrameLocked(seconds);
        condition_.notify_all();
        return true;
    }

    bool setOutputLimit(OutputLimit outputLimit)
    {
        std::lock_guard lock(mutex_);
        if (!isUsableLocked()) {
            return false;
        }
        if (outputLimit_.mode == outputLimit.mode
            && outputLimit_.width == outputLimit.width
            && outputLimit_.height == outputLimit.height) {
            return true;
        }
        outputLimit_ = outputLimit;
        reconfigurePending_ = true;
        seekInFlight_ = true;
        atEnd_ = false;
        ++seekGeneration_;
        frames_.clear();
        presentedFrame_.reset();
        state_.store(IVideoState::Seeking);
        condition_.notify_all();
        return true;
    }

    IVideoState state() const noexcept { return state_.load(); }
    std::int32_t width() const noexcept { return static_cast<std::int32_t>(formatDimensions_.load() >> 32); }
    std::int32_t height() const noexcept { return static_cast<std::int32_t>(formatDimensions_.load() & 0xFFFFFFFFu); }
    std::int32_t sourceWidth() const noexcept { return sourceWidth_.load(); }
    std::int32_t sourceHeight() const noexcept { return sourceHeight_.load(); }
    std::int32_t formatGeneration() const noexcept { return formatGeneration_.load(); }
    double duration() const noexcept { return durationSeconds_.load(); }

    std::int32_t frameSerial()
    {
        std::lock_guard lock(mutex_);
        promoteFrameLocked(currentClockSecondsLocked());
        return frameSerial_;
    }

    double frameTimestamp()
    {
        std::lock_guard lock(mutex_);
        promoteFrameLocked(currentClockSecondsLocked());
        return presentedFrame_ ? static_cast<double>(presentedFrame_->pts100ns) / 10'000'000.0 : -1.0;
    }

    std::int32_t frameBytes() const noexcept { return frameBytes_.load(); }

    bool copyFrame(GMBuffer destination)
    {
        std::lock_guard lock(mutex_);
        promoteFrameLocked(currentClockSecondsLocked());
        if (!presentedFrame_ || destination.data() == nullptr || destination.length() < presentedFrame_->rgba.size()) {
            return false;
        }
        std::memcpy(destination.data(), presentedFrame_->rgba.data(), presentedFrame_->rgba.size());
        return true;
    }

    std::string error() const
    {
        std::lock_guard lock(mutex_);
        return error_;
    }

private:
    bool isUsableLocked() const noexcept
    {
        const auto state = state_.load();
        return !stop_ && state != IVideoState::Closed && state != IVideoState::Error;
    }

    double presentedPtsSecondsLocked() const noexcept
    {
        return presentedFrame_ ? static_cast<double>(presentedFrame_->pts100ns) / 10'000'000.0 : internalClockSeconds_;
    }

    double currentClockSecondsLocked() const noexcept
    {
        if (externalClock_) {
            return externalClockSeconds_;
        }
        if (paused_) {
            return internalClockSeconds_;
        }
        const auto elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - clockEpoch_).count();
        return clockEpochSeconds_ + elapsed;
    }

    void requestSeekLocked(double seconds)
    {
        seekTargetSeconds_ = seconds;
        seekPending_ = true;
        seekInFlight_ = true;
        atEnd_ = false;
        ++seekGeneration_;
        frames_.clear();
        presentedFrame_.reset();
        state_.store(IVideoState::Seeking);
        condition_.notify_all();
    }

    void promoteFrameLocked(double clockSeconds)
    {
        std::int64_t clock100ns = 0;
        if (!secondsTo100ns(std::max(0.0, clockSeconds), clock100ns)) {
            return;
        }
        bool changed = false;
        while (!frames_.empty() && frames_.front()->pts100ns <= clock100ns) {
            presentedFrame_ = std::move(frames_.front());
            frames_.pop_front();
            changed = true;
        }
        if (!presentedFrame_ && !frames_.empty()) {
            presentedFrame_ = std::move(frames_.front());
            frames_.pop_front();
            changed = true;
        }
        if (changed) {
            frameSerial_ = frameSerial_ == INT32_MAX ? 1 : frameSerial_ + 1;
            condition_.notify_all();
        }
    }

    void setError(std::string message)
    {
        {
            std::lock_guard lock(mutex_);
            error_ = std::move(message);
        }
        state_.store(IVideoState::Error);
        condition_.notify_all();
    }

    void updateFormatFromDecoder()
    {
        sourceWidth_.store(static_cast<std::int32_t>(decoder_.sourceWidth()));
        sourceHeight_.store(static_cast<std::int32_t>(decoder_.sourceHeight()));
        formatDimensions_.store(packDimensions(decoder_.outputWidth(), decoder_.outputHeight()));
        frameBytes_.store(decoder_.frameBytes());
        durationSeconds_.store(decoder_.duration());
        formatGeneration_.fetch_add(1);
    }

    void workerMain()
    {
        try {
            OutputLimit initialOutputLimit;
            {
                std::lock_guard lock(mutex_);
                initialOutputLimit = outputLimit_;
            }
            std::string openError;
            if (!decoder_.open(path_, initialOutputLimit, openError)) {
                if (!stopRequested_.load(std::memory_order_relaxed)) {
                    setError(std::move(openError));
                }
                return;
            }
            updateFormatFromDecoder();
            {
                std::lock_guard lock(mutex_);
                if (seekPending_) {
                    state_.store(IVideoState::Seeking);
                } else if (!playbackStarted_) {
                    state_.store(IVideoState::Ready);
                } else {
                    state_.store(paused_ ? IVideoState::Paused : IVideoState::Playing);
                }
            }

            while (true) {
                double seekTarget = 0.0;
                bool doSeek = false;
                bool doReconfigure = false;
                std::uint64_t decodeGeneration = 0;
                {
                    std::unique_lock lock(mutex_);
                    condition_.wait(lock, [this] {
                        return stop_ || reconfigurePending_ || seekPending_ || frames_.size() < kFrameQueueCapacity;
                    });
                    if (stop_) {
                        break;
                    }
                    if (reconfigurePending_) {
                        reconfigurePending_ = false;
                        doReconfigure = true;
                    }
                    if (seekPending_) {
                        seekTarget = seekTargetSeconds_;
                        seekPending_ = false;
                        doSeek = true;
                    }
                    decodeGeneration = seekGeneration_;
                }

                if (doReconfigure) {
                    OutputLimit outputLimit;
                    {
                        std::lock_guard lock(mutex_);
                        outputLimit = outputLimit_;
                    }
                    std::string reconfigureError;
                    if (!decoder_.reconfigureOutput(outputLimit, reconfigureError)) {
                        setError(std::move(reconfigureError));
                        break;
                    }
                    updateFormatFromDecoder();
                    std::lock_guard lock(mutex_);
                    frames_.clear();
                    presentedFrame_.reset();
                }

                if (doSeek) {
                    std::string seekError;
                    if (!decoder_.seek(seekTarget, seekError)) {
                        setError(std::move(seekError));
                        break;
                    }
                }

                bool ended = false;
                bool formatChanged = false;
                std::shared_ptr<Frame> frame;
                std::string decodeError;
                if (!decoder_.readFrame(frame, ended, formatChanged, decodeError)) {
                    if (!stopRequested_.load(std::memory_order_relaxed)) {
                        setError(std::move(decodeError));
                    }
                    break;
                }

                if (ended) {
                    std::unique_lock lock(mutex_);
                    if (decodeGeneration != seekGeneration_ || seekPending_ || reconfigurePending_) {
                        continue;
                    }
                    atEnd_ = true;
                    seekInFlight_ = false;
                    state_.store(IVideoState::Ended);
                    condition_.wait(lock, [this] { return stop_ || reconfigurePending_ || seekPending_; });
                    continue;
                }
                if (!frame) {
                    continue;
                }

                if (formatChanged) {
                    std::lock_guard lock(mutex_);
                    if (decodeGeneration != seekGeneration_ || seekPending_ || reconfigurePending_) {
                        continue;
                    }
                    frames_.clear();
                    presentedFrame_.reset();
                    updateFormatFromDecoder();
                }

                {
                    std::lock_guard lock(mutex_);
                    if (decodeGeneration != seekGeneration_ || seekPending_) {
                        continue;
                    }
                    frames_.push_back(std::move(frame));
                    atEnd_ = false;
                    if (seekInFlight_) {
                        seekInFlight_ = false;
                        state_.store(paused_ ? IVideoState::Paused : IVideoState::Playing);
                    } else if (state_.load() == IVideoState::Ready && playbackStarted_) {
                        state_.store(paused_ ? IVideoState::Paused : IVideoState::Playing);
                    }
                }
                condition_.notify_all();
            }
        } catch (const std::exception& exception) {
            setError(std::string("Decoder worker failed: ") + exception.what());
        } catch (...) {
            setError("Decoder worker failed with an unknown exception");
        }
    }

    std::string path_;
    FFmpegDecoder decoder_;
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    std::thread worker_;
    std::deque<std::shared_ptr<Frame>> frames_;
    std::shared_ptr<Frame> presentedFrame_;
    std::string error_;

    std::atomic<IVideoState> state_{IVideoState::Closed};
    std::atomic<std::uint64_t> formatDimensions_{0};
    std::atomic<std::int32_t> frameBytes_{0};
    std::atomic<std::int32_t> formatGeneration_{0};
    std::atomic<std::int32_t> sourceWidth_{0};
    std::atomic<std::int32_t> sourceHeight_{0};
    std::atomic<double> durationSeconds_{0.0};
    std::atomic_bool stopRequested_{false};

    bool stop_ = false;
    bool paused_ = true;
    bool playbackStarted_ = false;
    bool externalClock_ = false;
    bool seekPending_ = false;
    bool seekInFlight_ = false;
    bool reconfigurePending_ = false;
    bool atEnd_ = false;
    OutputLimit outputLimit_;
    double seekTargetSeconds_ = 0.0;
    double externalClockSeconds_ = 0.0;
    double internalClockSeconds_ = 0.0;
    double clockEpochSeconds_ = 0.0;
    std::chrono::steady_clock::time_point clockEpoch_ = std::chrono::steady_clock::now();
    std::int32_t frameSerial_ = 0;
    std::uint64_t seekGeneration_ = 0;
};

std::mutex registryMutex;
std::mutex lifecycleMutex;
std::unordered_map<std::int32_t, std::shared_ptr<Player>> players;
std::atomic<std::int32_t> nextHandle{1};

enum class LifecycleState {
    Stopped,
    Running,
    ShuttingDown
};

LifecycleState lifecycleState = LifecycleState::Stopped;

std::shared_ptr<Player> findPlayer(std::int32_t handle)
{
    std::lock_guard lock(registryMutex);
    const auto iterator = players.find(handle);
    return iterator == players.end() ? nullptr : iterator->second;
}

std::int32_t openPlayer(std::string_view path, OutputLimit outputLimit)
{
    std::lock_guard lifecycleLock(lifecycleMutex);
    if (lifecycleState != LifecycleState::Running || path.empty()) {
        return 0;
    }
    try {
        const auto handle = nextHandle.fetch_add(1);
        if (handle <= 0) {
            return 0;
        }
        auto player = std::make_shared<Player>(std::string(path), outputLimit);
        {
            std::lock_guard lock(registryMutex);
            players.emplace(handle, player);
        }
        try {
            player->start();
        } catch (...) {
            std::lock_guard lock(registryMutex);
            players.erase(handle);
            return 0;
        }
        return handle;
    } catch (...) {
        return 0;
    }
}

} // namespace

void ivideo_init()
{
    std::lock_guard lifecycleLock(lifecycleMutex);
    if (lifecycleState == LifecycleState::Running) {
        return;
    }
    lifecycleState = LifecycleState::Running;
}

void ivideo_shutdown()
{
    std::unique_lock lifecycleLock(lifecycleMutex);
    if (lifecycleState != LifecycleState::Running) {
        return;
    }
    lifecycleState = LifecycleState::ShuttingDown;
    std::vector<std::shared_ptr<Player>> closing;
    {
        std::lock_guard lock(registryMutex);
        for (auto& [handle, player] : players) {
            static_cast<void>(handle);
            closing.push_back(std::move(player));
        }
        players.clear();
    }
    for (const auto& player : closing) {
        player->close();
    }
    lifecycleState = LifecycleState::Stopped;
}

bool ivideo_is_supported()
{
    return true;
}

std::int32_t ivideo_get_backend()
{
    return 1;
}

std::int32_t ivideo_open(std::string_view path)
{
    return openPlayer(path, {});
}

std::int32_t ivideo_open_ex(std::string_view path, std::int32_t mode, std::int32_t width, std::int32_t height)
{
    OutputLimit outputLimit;
    if (!makeOutputLimit(mode, width, height, outputLimit)) {
        return 0;
    }
    return openPlayer(path, outputLimit);
}

bool ivideo_close(std::int32_t handle)
{
    std::shared_ptr<Player> player;
    {
        std::lock_guard lock(registryMutex);
        const auto iterator = players.find(handle);
        if (iterator == players.end()) {
            return false;
        }
        player = std::move(iterator->second);
        players.erase(iterator);
    }
    player->close();
    return true;
}

bool ivideo_play(std::int32_t handle)
{
    const auto player = findPlayer(handle);
    return player && player->play();
}

bool ivideo_pause(std::int32_t handle)
{
    const auto player = findPlayer(handle);
    return player && player->pause();
}

bool ivideo_seek(std::int32_t handle, double seconds)
{
    const auto player = findPlayer(handle);
    return player && player->seek(seconds);
}

bool ivideo_set_external_clock(std::int32_t handle, double seconds, bool paused)
{
    const auto player = findPlayer(handle);
    return player && player->setExternalClock(seconds, paused);
}

bool ivideo_set_output_limit(std::int32_t handle, std::int32_t mode, std::int32_t width, std::int32_t height)
{
    OutputLimit outputLimit;
    if (!makeOutputLimit(mode, width, height, outputLimit)) {
        return false;
    }
    const auto player = findPlayer(handle);
    return player && player->setOutputLimit(outputLimit);
}

std::int32_t ivideo_get_state(std::int32_t handle)
{
    const auto player = findPlayer(handle);
    return player ? static_cast<std::int32_t>(player->state()) : static_cast<std::int32_t>(IVideoState::Closed);
}

std::int32_t ivideo_get_width(std::int32_t handle)
{
    const auto player = findPlayer(handle);
    return player ? player->width() : 0;
}

std::int32_t ivideo_get_height(std::int32_t handle)
{
    const auto player = findPlayer(handle);
    return player ? player->height() : 0;
}

std::int32_t ivideo_get_source_width(std::int32_t handle)
{
    const auto player = findPlayer(handle);
    return player ? player->sourceWidth() : 0;
}

std::int32_t ivideo_get_source_height(std::int32_t handle)
{
    const auto player = findPlayer(handle);
    return player ? player->sourceHeight() : 0;
}

std::int32_t ivideo_get_format_generation(std::int32_t handle)
{
    const auto player = findPlayer(handle);
    return player ? player->formatGeneration() : 0;
}

double ivideo_get_duration(std::int32_t handle)
{
    const auto player = findPlayer(handle);
    return player ? player->duration() : 0.0;
}

std::int32_t ivideo_get_frame_serial(std::int32_t handle)
{
    const auto player = findPlayer(handle);
    return player ? player->frameSerial() : 0;
}

double ivideo_get_frame_timestamp(std::int32_t handle)
{
    const auto player = findPlayer(handle);
    return player ? player->frameTimestamp() : -1.0;
}

std::int32_t ivideo_get_frame_bytes(std::int32_t handle)
{
    const auto player = findPlayer(handle);
    return player ? player->frameBytes() : 0;
}

bool ivideo_copy_frame(std::int32_t handle, GMBuffer destination)
{
    const auto player = findPlayer(handle);
    return player && player->copyFrame(destination);
}

std::string ivideo_get_error(std::int32_t handle)
{
    const auto player = findPlayer(handle);
    return player ? player->error() : "Invalid video handle";
}
