#include "IVideo_native.h"

#include "IVideo_core.h"
#include "IVideo_gpu.h"
#include "IVideo_platform_debug.h"

#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

using gm::wire::GMBuffer;
using gm_enums::IVideoPresentMode;

namespace {

std::mutex lifecycleMutex;
std::mutex registryMutex;
std::condition_variable closeCv;
std::size_t activeCloses = 0;
std::mutex gpuMutex;

enum class LifecycleState {
    Stopped,
    Running,
    ShuttingDown,
};

LifecycleState lifecycleState = LifecycleState::Stopped;

// Handles are monotonically increasing and never reused. Only live players
// occupy registry storage, and stale handles cannot alias a later player.
//
// The registry and the GPU backend are intentionally heap-allocated and never
// destroyed: DLL unload must never run player/backend destructors after their
// D3D11 resources were released, and cross-TU static destruction order is not
// controllable (this was the GPU-path exit crash). If ivideo_shutdown() is not
// called the process just leaks these few objects on exit.
using PlayerRegistry = std::unordered_map<std::int32_t, std::shared_ptr<VideoPlayerCore>>;

PlayerRegistry& registry()
{
    static auto* value = new PlayerRegistry();
    return *value;
}

// Last issued ID, protected by registryMutex; saturation is permanent.
std::int32_t nextHandle = 0;

struct CloseCompletion {
    std::shared_ptr<VideoPlayerCore> player;

    ~CloseCompletion()
    {
        // Release the final local reference before allowing GPU shutdown.
        player.reset();
        std::lock_guard lock(registryMutex);
        --activeCloses;
        closeCv.notify_all();
    }
};

std::unique_ptr<ivideo::IVideoGpuBackend>& gpuBackendHolder()
{
    static auto* value = new std::unique_ptr<ivideo::IVideoGpuBackend>();
    return *value;
}

std::atomic<std::int32_t> gpuStatus{0};

std::shared_ptr<VideoPlayerCore> findPlayer(std::int32_t handle)
{
    if (handle <= 0) {
        return nullptr;
    }
    std::lock_guard lock(registryMutex);
    const auto found = registry().find(handle);
    return found != registry().end() ? found->second : nullptr;
}

std::int32_t registerPlayer(std::shared_ptr<VideoPlayerCore> player)
{
    if (!player) {
        return 0;
    }
    std::lock_guard lock(registryMutex);
    if (nextHandle == std::numeric_limits<std::int32_t>::max()) {
        return 0;
    }
    const std::int32_t handle = ++nextHandle;
    registry().emplace(handle, std::move(player));
    return handle;
}

void unregisterPlayer(std::int32_t handle)
{
    std::lock_guard lock(registryMutex);
    registry().erase(handle);
}

std::int32_t openPlayer(std::string_view path, OutputLimit outputLimit)
{
    std::lock_guard lifecycleLock(lifecycleMutex);
    if (lifecycleState != LifecycleState::Running || path.empty()) {
        ivideo::debug::write("ivideo_open rejected: lifecycle=%d pathEmpty=%d",
            static_cast<int>(lifecycleState), path.empty() ? 1 : 0);
        return 0;
    }
    try {
        auto player = std::make_shared<VideoPlayerCore>(std::string(path), outputLimit);
        const std::int32_t handle = registerPlayer(player);
        if (handle == 0) {
            return 0;
        }
        try {
            player->start();
        } catch (...) {
            ivideo::debug::error("ivideo_open handle=%d: player start threw", handle);
            unregisterPlayer(handle);
            return 0;
        }
        ivideo::debug::write("ivideo_open handle=%d path=\"%s\" gpuStatus=%d",
            handle, std::string(path).c_str(), gpuStatus.load(std::memory_order_acquire));
        return handle;
    } catch (...) {
        ivideo::debug::error("ivideo_open: allocation threw");
        return 0;
    }
}

void shutdownGpuBackendLocked()
{
    ivideo::debug::write("gpu backend shutdown: begin");
    VideoPlayerCore::setGpuBackend(nullptr);
    if (gpuBackendHolder() != nullptr) {
        gpuBackendHolder()->shutdown();
        ivideo::debug::write("gpu backend shutdown: backend->shutdown() returned");
        gpuBackendHolder().reset();
        ivideo::debug::write("gpu backend shutdown: backend instance destroyed");
    }
    gpuStatus.store(0, std::memory_order_release);
    ivideo::debug::write("gpu backend shutdown: done (status=0)");
}

} // namespace

void ivideo_init()
{
    std::lock_guard lock(lifecycleMutex);
    ivideo::debug::write("ivideo_init (lifecycle=%d)", static_cast<int>(lifecycleState));
    if (lifecycleState == LifecycleState::Running) {
        return;
    }
    lifecycleState = LifecycleState::Running;
}

void ivideo_shutdown()
{
    std::unique_lock lifecycleLock(lifecycleMutex);
    ivideo::debug::write("ivideo_shutdown begin (lifecycle=%d)", static_cast<int>(lifecycleState));
    if (lifecycleState != LifecycleState::Running) {
        ivideo::debug::write("ivideo_shutdown: not running, nothing to do");
        return;
    }
    lifecycleState = LifecycleState::ShuttingDown;
    PlayerRegistry closing;
    {
        std::lock_guard lock(registryMutex);
        closing.swap(registry());
    }
    ivideo::debug::write("ivideo_shutdown: closing %zu player(s)", closing.size());
    for (const auto& entry : closing) {
        entry.second->close();
        ivideo::debug::write("ivideo_shutdown: player closed");
    }
    closing.clear();
    {
        // A concurrent close may already have removed its player from the map.
        // Its decoder must finish before any shared GPU backend is destroyed.
        std::unique_lock lock(registryMutex);
        closeCv.wait(lock, [] { return activeCloses == 0; });
    }
    ivideo::debug::write("ivideo_shutdown: all players closed; shutting down GPU backend");
    {
        std::lock_guard lock(gpuMutex);
        shutdownGpuBackendLocked();
    }
    lifecycleState = LifecycleState::Stopped;
    ivideo::debug::write("ivideo_shutdown done");
}

bool ivideo_is_supported()
{
    return true;
}

std::int32_t ivideo_get_backend()
{
    return 1;
}

bool ivideo_set_gpu_context(void* device, void* context, void* swapchain)
{
    ivideo::debug::write("ivideo_set_gpu_context(device=%p, context=%p, swapchain=%p)", device, context, swapchain);
    std::lock_guard lock(gpuMutex);
    if (device == nullptr || context == nullptr) {
        ivideo::debug::write("ivideo_set_gpu_context rejected: null device/context");
        return false;
    }
    if (gpuBackendHolder() != nullptr && gpuStatus.load(std::memory_order_acquire) == 1) {
        ivideo::debug::write("ivideo_set_gpu_context: already initialised (status=1)");
        return true;
    }
    try {
        auto backend = ivideo::createVideoGpuBackend();
        if (!backend) {
            ivideo::debug::write("ivideo_set_gpu_context: createVideoGpuBackend() returned null");
            gpuStatus.store(0, std::memory_order_release);
            return false;
        }
        ivideo::debug::write("ivideo_set_gpu_context: created backend kind=%d",
            static_cast<int>(backend->kind()));
        const bool initialised = backend->initialize(device, context, swapchain);
        const bool available = backend->available();
        const int pixelFormat = backend->hwPixelFormat();
        ivideo::debug::write("ivideo_set_gpu_context: initialize=%d available=%d hwPixelFormat=%d kind=%d",
            initialised ? 1 : 0, available ? 1 : 0, pixelFormat, static_cast<int>(backend->kind()));
        if (!initialised || !available) {
            backend->shutdown();
            gpuStatus.store(0, std::memory_order_release);
            return false;
        }
        gpuBackendHolder() = std::move(backend);
        VideoPlayerCore::setGpuBackend(gpuBackendHolder().get());
        gpuStatus.store(1, std::memory_order_release);
        ivideo::debug::write("ivideo_set_gpu_context: GPU backend installed (status=1)");
        return true;
    } catch (...) {
        ivideo::debug::error("ivideo_set_gpu_context: exception while creating/initialising backend");
        gpuStatus.store(0, std::memory_order_release);
        return false;
    }
}

std::int32_t ivideo_get_gpu_status()
{
    // Android (and any future GLES target) has no platform pointers to receive
    // from GML: the backend binds itself to the runner's current EGL context the
    // first time this is called on the game/GL thread. GML calls this from
    // __ivideo_ensure_gpu() before the first player opens, which is exactly the
    // moment the context is current, so players started afterwards see an
    // installed backend and can publish the SurfaceGPU presentation mode.
    if (gpuStatus.load(std::memory_order_acquire) == 0) {
        std::lock_guard lock(gpuMutex);
        if (gpuStatus.load(std::memory_order_acquire) == 0 && gpuBackendHolder() == nullptr) {
            try {
                auto backend = ivideo::createVideoGpuBackend();
                if (backend != nullptr && backend->kind() == ivideo::GpuBackendKind::GLES) {
                    const bool initialised = backend->initialize(nullptr, nullptr, nullptr);
                    if (initialised && backend->available()) {
                        gpuBackendHolder() = std::move(backend);
                        VideoPlayerCore::setGpuBackend(gpuBackendHolder().get());
                        gpuStatus.store(1, std::memory_order_release);
                        ivideo::debug::write("ivideo_get_gpu_status: GLES backend installed (status=1)");
                    } else {
                        backend->shutdown();
                        ivideo::debug::write("ivideo_get_gpu_status: GLES backend unavailable");
                    }
                }
            } catch (...) {
                ivideo::debug::error("ivideo_get_gpu_status: exception while creating the GLES backend");
            }
        }
    }
    return gpuStatus.load(std::memory_order_acquire);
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
    std::shared_ptr<VideoPlayerCore> player;
    {
        std::lock_guard lock(registryMutex);
        const auto found = registry().find(handle);
        if (handle <= 0 || found == registry().end()) {
            return false;
        }
        player = std::move(found->second);
        registry().erase(found);
        ++activeCloses;
    }
    const CloseCompletion completion{std::move(player)};
    completion.player->close();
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

double ivideo_update(std::int32_t handle, double seconds, bool paused)
{
    const auto player = findPlayer(handle);
    if (!player) {
        return kUpdateInvalidValue;
    }
    const auto result = player->update(seconds, paused);
    return result.packed;
}

std::int32_t ivideo_bind_surface(std::int32_t handle)
{
    const auto player = findPlayer(handle);
    if (!player) {
        return -1;
    }
    const std::int32_t result = player->bindSurface();
    ivideo::debug::write("ivideo_bind_surface handle=%d -> %d (gpuStatus=%d)", handle, result,
        gpuStatus.load(std::memory_order_acquire));
    return result;
}

std::int32_t ivideo_bind_upload_buffer(std::int32_t handle, GMBuffer buffer)
{
    const auto player = findPlayer(handle);
    if (!player) {
        return -1;
    }
    const std::int32_t slots = player->bindUploadBuffer(buffer.data(), static_cast<std::size_t>(buffer.length()));
    ivideo::debug::write("ivideo_bind_upload_buffer handle=%d data=%p bytes=%llu -> slots=%d", handle, buffer.data(),
        static_cast<unsigned long long>(buffer.length()), slots);
    return slots;
}

bool ivideo_bind_status_buffer(std::int32_t handle, GMBuffer buffer)
{
    const auto player = findPlayer(handle);
    return player && player->bindStatusBuffer(buffer.data(), static_cast<std::size_t>(buffer.length()));
}

std::int32_t ivideo_get_decode_backend(std::int32_t handle)
{
    const auto player = findPlayer(handle);
    return player ? player->decodeBackend() : 0;
}

std::int32_t ivideo_get_present_mode(std::int32_t handle)
{
    const auto player = findPlayer(handle);
    return player ? player->presentMode() : 0;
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
    return player ? static_cast<std::int32_t>(player->state()) : 0;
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
    return player && player->copyFrame(destination.data(), static_cast<std::size_t>(destination.length()));
}

std::string ivideo_get_error(std::int32_t handle)
{
    const auto player = findPlayer(handle);
    return player ? player->error() : "Invalid video handle";
}
