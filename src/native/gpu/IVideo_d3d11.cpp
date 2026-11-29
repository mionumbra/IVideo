#include "native/IVideo_gpu.h"

// Windows D3D11 GPU backend: FFmpeg D3D11VA hardware decode on the GameMaker
// runner's own ID3D11Device + ID3D11VideoProcessor present straight into the
// bound GameMaker surface texture. No CPU copies, no CPU colour conversion.
//
// Threading model (see native-core/Lead contract):
//  - initialize() runs once on the GML main thread before players open and
//    enables ID3D10Multithread protection on the GameMaker device, exactly like
//    the runner's built-in Media Foundation video player does. That serialises
//    the decoder worker's D3D11VA submissions with the main thread's video
//    processor blits on the shared immediate context.
//  - After initialize() the device/context/hw-device state is immutable;
//    hwDeviceContext()/hwPixelFormat() are safe to call from the decoder worker.
//  - bindCurrentTargetOutput()/presentFrame()/releaseOutput()/isOutputValid()
//    are called from the GML main thread only.
//
// Pipeline state: only ID3D11VideoDevice/ID3D11VideoContext(1) calls are made.
// No OM/RS/PS/IA/Viewport etc. graphics state is touched, so GameMaker's own
// state cache stays valid.
//
// v2 scope: NV12 8-bit SDR only. P010/10-bit and HDR transfers return false so
// the player falls back to the CPU path (documented limitation).

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d10_1.h> // ID3D10Multithread (includes d3d10.h)
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <utility>

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/pixfmt.h>
}

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

namespace ivideo {
namespace {

template <typename T>
class ComPtr {
public:
    ComPtr() = default;
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    ComPtr(ComPtr&& other) noexcept : ptr_(other.ptr_) { other.ptr_ = nullptr; }
    ComPtr& operator=(ComPtr&& other) noexcept
    {
        if (this != &other) {
            reset();
            ptr_ = other.ptr_;
            other.ptr_ = nullptr;
        }
        return *this;
    }
    ~ComPtr() { reset(); }

    T** put()
    {
        reset();
        return &ptr_;
    }
    T* get() const { return ptr_; }
    T* operator->() const { return ptr_; }
    explicit operator bool() const { return ptr_ != nullptr; }
    void reset()
    {
        if (ptr_) {
            ptr_->Release();
            ptr_ = nullptr;
        }
    }
    void attach(T* value)
    {
        reset();
        ptr_ = value;
    }
    T* detach()
    {
        T* value = ptr_;
        ptr_ = nullptr;
        return value;
    }

private:
    T* ptr_ = nullptr;
};

struct FrameColorSpace {
    DXGI_COLOR_SPACE_TYPE input = DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
    DXGI_COLOR_SPACE_TYPE output = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    bool fullRange = false;
    bool matrix709 = true;
};

bool isHdrFrame(const AVFrame* frame) noexcept
{
    return frame->color_trc == AVCOL_TRC_SMPTE2084 || frame->color_trc == AVCOL_TRC_ARIB_STD_B67
        || frame->color_trc == AVCOL_TRC_SMPTE428 || frame->color_trc == AVCOL_TRC_BT2020_10
        || frame->color_trc == AVCOL_TRC_BT2020_12 || frame->color_primaries == AVCOL_PRI_BT2020
        || frame->colorspace == AVCOL_SPC_BT2020_NCL || frame->colorspace == AVCOL_SPC_BT2020_CL;
}

// H.273 (AVFrame) -> DXGI_COLOR_SPACE_TYPE. Returns false for colour spaces the
// v1 GPU path does not support (BT.2020 primaries, HDR transfers): those sources
// use the CPU fallback instead of being presented with wrong colours.
bool mapFrameColorSpace(const AVFrame* frame, FrameColorSpace& out)
{
    if (!frame || isHdrFrame(frame)) {
        return false; // HDR / BT.2020 -> CPU fallback
    }
    const bool highDefinition = frame->height > 576;
    AVColorSpace matrix = frame->colorspace;
    if (matrix == AVCOL_SPC_UNSPECIFIED || matrix == AVCOL_SPC_RESERVED || matrix == AVCOL_SPC_NB) {
        matrix = highDefinition ? AVCOL_SPC_BT709 : AVCOL_SPC_BT470BG;
    }
    if (matrix == AVCOL_SPC_BT2020_NCL || matrix == AVCOL_SPC_BT2020_CL) {
        return false; // BT.2020 primaries -> CPU fallback in v1
    }
    out.matrix709 = matrix == AVCOL_SPC_BT709;
    out.fullRange = frame->color_range == AVCOL_RANGE_JPEG;
    out.input = out.matrix709
        ? (out.fullRange ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709)
        : (out.fullRange ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601);
    out.output = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    return true;
}

class D3d11GpuBackend final : public IVideoGpuBackend {
public:
    D3d11GpuBackend() = default;
    ~D3d11GpuBackend() override { shutdown(); }

    D3d11GpuBackend(const D3d11GpuBackend&) = delete;
    D3d11GpuBackend& operator=(const D3d11GpuBackend&) = delete;

    GpuBackendKind kind() const noexcept override { return GpuBackendKind::D3D11; }

    bool initialize(void* device, void* context, void* swapchain) override;
    void shutdown() override;

    bool available() const noexcept override
    {
        return initialized_.load(std::memory_order_acquire) && available_.load(std::memory_order_acquire)
            && !deviceRemoved_.load(std::memory_order_acquire);
    }

    AVBufferRef* hwDeviceContext() const noexcept override
    {
        if (!available()) {
            return nullptr;
        }
        return hwDeviceContext_.load(std::memory_order_acquire);
    }

    int hwPixelFormat() const noexcept override
    {
        return hwDeviceContext() ? static_cast<int>(AV_PIX_FMT_D3D11) : 0;
    }

    std::int32_t bindCurrentTargetOutput(std::int32_t width, std::int32_t height) override;
    void releaseOutput(std::int32_t binding) noexcept override;
    bool presentFrame(std::int32_t binding, const AVFrame* frame, const PresentRect& dest) override;
    PresentStatus presentFrameEx(std::int32_t binding, const AVFrame* frame, const PresentRect& dest) override;
    bool isOutputValid(std::int32_t binding) const noexcept override;

private:
    struct Binding {
        std::int32_t id = 0;
        ComPtr<ID3D11Texture2D> texture;
        std::int32_t width = 0;
        std::int32_t height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;

        // Created lazily by the first presentFrame(): source dimensions are only
        // known once a decoded frame arrives.
        ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
        ComPtr<ID3D11VideoProcessor> processor;
        ComPtr<ID3D11VideoProcessorOutputView> outputView;
        std::map<std::pair<ID3D11Texture2D*, std::intptr_t>, ComPtr<ID3D11VideoProcessorInputView>> inputViews;
        int sourceWidth = 0;
        int sourceHeight = 0;
        DXGI_COLOR_SPACE_TYPE inputColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        DXGI_COLOR_SPACE_TYPE outputColorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
        bool colorSpaceApplied = false;
        bool customDestRect = false;
    };

    bool succeededD3dCall(HRESULT result) const noexcept
    {
        if (result == DXGI_ERROR_DEVICE_REMOVED || result == DXGI_ERROR_DEVICE_RESET) {
            deviceRemoved_.store(true, std::memory_order_release);
        }
        return SUCCEEDED(result);
    }

    PresentStatus presentationFailure() const noexcept
    {
        if (device_ && FAILED(device_->GetDeviceRemovedReason())) {
            deviceRemoved_.store(true, std::memory_order_release);
        }
        return deviceRemoved_.load(std::memory_order_acquire) ? PresentStatus::DeviceLost : PresentStatus::NeedRebind;
    }

    bool ensureProcessor(Binding& binding, int sourceWidth, int sourceHeight);
    void applyColorSpace(Binding& binding, const FrameColorSpace& colorSpace);
    void applyDestRect(Binding& binding, const PresentRect& dest);
    ID3D11VideoProcessorInputView* inputView(Binding& binding, ID3D11Texture2D* texture, std::intptr_t slice);

    // Env-gated diagnostics: set IVIDEO_DEBUG_LOG to write %TEMP%\ivideo-gpu.log.
    void openDebugLog();
    void logMessage(const char* format, ...) const;
    void closeDebugLog();

    mutable std::mutex logMutex_;
    mutable std::FILE* logFile_ = nullptr;
    mutable bool logEnabled_ = false;
    int presentCount_ = 0;
    int failureLogCount_ = 0;

    std::atomic<bool> initialized_{false};
    std::atomic<bool> available_{false};
    mutable std::atomic<bool> deviceRemoved_{false};
    std::atomic<AVBufferRef*> hwDeviceContext_{nullptr};

    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11VideoDevice> videoDevice_;
    ComPtr<ID3D11VideoContext> videoContext_;
    ComPtr<ID3D11VideoContext1> videoContext1_; // Windows 8.1+: exact matrix/range
    ComPtr<ID3D10Multithread> multithread_;

    mutable std::mutex mutex_;
    std::map<std::int32_t, Binding> bindings_;
    std::int32_t nextBindingId_ = 1;
};

void D3d11GpuBackend::openDebugLog()
{
    if (logEnabled_) {
        return;
    }
    char* environment = nullptr;
    _dupenv_s(&environment, nullptr, "IVIDEO_DEBUG_LOG");
    const bool enabled = environment != nullptr && environment[0] != '\0';
    free(environment);
    if (!enabled) {
        return;
    }
    char tempPath[MAX_PATH] = {};
    if (GetTempPathA(MAX_PATH, tempPath) == 0) {
        return;
    }
    char fullPath[MAX_PATH + 32] = {};
    snprintf(fullPath, sizeof(fullPath), "%sivideo-gpu.log", tempPath);
    if (fopen_s(&logFile_, fullPath, "a") != 0 || !logFile_) {
        logFile_ = nullptr;
        return;
    }
    logEnabled_ = true;
    logMessage("=== IVideo D3D11 GPU backend log (pid %lu) ===", static_cast<unsigned long>(GetCurrentProcessId()));
}

void D3d11GpuBackend::logMessage(const char* format, ...) const
{
    if (!logEnabled_ || !logFile_) {
        return;
    }
    va_list arguments;
    va_start(arguments, format);
    {
        std::lock_guard<std::mutex> lock(logMutex_);
        vfprintf(logFile_, format, arguments);
        fputc('\n', logFile_);
        fflush(logFile_);
    }
    va_end(arguments);
}

void D3d11GpuBackend::closeDebugLog()
{
    if (!logEnabled_) {
        return;
    }
    logMessage("=== log closed ===");
    std::lock_guard<std::mutex> lock(logMutex_);
    if (logFile_) {
        fclose(logFile_);
        logFile_ = nullptr;
    }
    logEnabled_ = false;
}

bool D3d11GpuBackend::initialize(void* device, void* context, void* swapchain)
{
    openDebugLog();
    logMessage("initialize: device=%p context=%p swapchain=%p", device, context, swapchain);
    (void)swapchain; // the back buffer is never used: output is a GM surface
    if (initialized_.exchange(true, std::memory_order_acq_rel)) {
        logMessage("initialize: already initialised");
        return false; // safe to call once (until shutdown)
    }
    if (!device || !context) {
        logMessage("initialize: FAILED, null device/context");
        initialized_.store(false, std::memory_order_release);
        return false;
    }
    deviceRemoved_.store(false, std::memory_order_release);

    auto* unknownDevice = reinterpret_cast<IUnknown*>(device);
    auto* unknownContext = reinterpret_cast<IUnknown*>(context);
    HRESULT result = unknownDevice->QueryInterface(__uuidof(ID3D11Device), reinterpret_cast<void**>(device_.put()));
    logMessage("initialize: QI ID3D11Device hr=0x%08lX", static_cast<unsigned long>(result));
    if (!succeededD3dCall(result)) {
        initialized_.store(false, std::memory_order_release);
        return false;
    }
    result = unknownContext->QueryInterface(__uuidof(ID3D11DeviceContext), reinterpret_cast<void**>(context_.put()));
    logMessage("initialize: QI ID3D11DeviceContext hr=0x%08lX", static_cast<unsigned long>(result));
    if (!succeededD3dCall(result)) {
        initialized_.store(false, std::memory_order_release);
        return false;
    }
    result = device_->QueryInterface(__uuidof(ID3D11VideoDevice), reinterpret_cast<void**>(videoDevice_.put()));
    logMessage("initialize: QI ID3D11VideoDevice hr=0x%08lX", static_cast<unsigned long>(result));
    if (!succeededD3dCall(result)) {
        initialized_.store(false, std::memory_order_release);
        return false;
    }
    result = context_->QueryInterface(__uuidof(ID3D11VideoContext), reinterpret_cast<void**>(videoContext_.put()));
    logMessage("initialize: QI ID3D11VideoContext hr=0x%08lX", static_cast<unsigned long>(result));
    if (!succeededD3dCall(result)) {
        initialized_.store(false, std::memory_order_release);
        return false;
    }
    // Optional (Windows 8.1+): only this interface can select exact BT.709/601
    // matrix coefficients. Windows 8.0-era drivers fall back to best effort.
    result = videoContext_->QueryInterface(__uuidof(ID3D11VideoContext1), reinterpret_cast<void**>(videoContext1_.put()));
    if (!succeededD3dCall(result) && deviceRemoved_.load(std::memory_order_acquire)) {
        initialized_.store(false, std::memory_order_release);
        return false;
    }
    logMessage("initialize: QI ID3D11VideoContext1 hr=0x%08lX (%s)",
        static_cast<unsigned long>(result), videoContext1_ ? "available" : "missing, legacy colour fallback");

    // Serialise worker-thread D3D11VA decode with main-thread video processor
    // blits on the shared immediate context. GM's built-in video player does the
    // same (VideoPlayer.cpp); multithread protection is intentionally left
    // enabled afterwards, matching the runner's own behaviour.
    //
    // Diagnostic A/B switch: IVIDEO_MT_PROTECT=0 skips enabling protection so the
    // GM test can isolate driver stalls (unsafe, diagnostic only — do not ship).
    bool multithreadRequested = true;
    {
        char* environment = nullptr;
        _dupenv_s(&environment, nullptr, "IVIDEO_MT_PROTECT");
        if (environment) {
            if (environment[0] == '0') {
                multithreadRequested = false;
            }
            free(environment);
        }
    }
    result = device_->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(multithread_.put()));
    if (!succeededD3dCall(result) || !multithread_) {
        logMessage("initialize: QI ID3D10Multithread hr=0x%08lX -> FAILED", static_cast<unsigned long>(result));
        initialized_.store(false, std::memory_order_release);
        return false;
    }
    const BOOL protectionBefore = multithread_->GetMultithreadProtected();
    if (multithreadRequested) {
        const BOOL setResult = multithread_->SetMultithreadProtected(TRUE);
        const BOOL protectionAfter = multithread_->GetMultithreadProtected();
        logMessage("initialize: multithread protection before=%d setReturned=%d after=%d",
            protectionBefore ? 1 : 0, setResult ? 1 : 0, protectionAfter ? 1 : 0);
        if (!protectionAfter) {
            // Without protection the decoder worker and the GML main thread would
            // race on the runner's immediate context; refuse the GPU path instead.
            logMessage("initialize: FAILED, could not enable multithread protection");
            initialized_.store(false, std::memory_order_release);
            return false;
        }
    } else {
        logMessage("initialize: WARNING IVIDEO_MT_PROTECT=0 diagnostic mode, multithread protection NOT enabled (unsafe, diagnostic only)");
    }

    // FFmpeg D3D11VA hardware device context on the GameMaker device. FFmpeg
    // takes ownership of the references it is given (it releases them when the
    // AVBufferRef dies), so AddRef here.
    AVBufferRef* hardwareDevice = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
    if (!hardwareDevice) {
        logMessage("initialize: FAILED, av_hwdevice_ctx_alloc(D3D11VA)");
        initialized_.store(false, std::memory_order_release);
        return false;
    }
    auto* hardwareDeviceContext = reinterpret_cast<AVHWDeviceContext*>(hardwareDevice->data);
    auto* d3d11va = reinterpret_cast<AVD3D11VADeviceContext*>(hardwareDeviceContext->hwctx);
    device_->AddRef();
    d3d11va->device = device_.get();
    context_->AddRef();
    d3d11va->device_context = context_.get();
    if (av_hwdevice_ctx_init(hardwareDevice) < 0) {
        logMessage("initialize: FAILED, av_hwdevice_ctx_init(D3D11VA)");
        av_buffer_unref(&hardwareDevice);
        initialized_.store(false, std::memory_order_release);
        return false;
    }

    hwDeviceContext_.store(hardwareDevice, std::memory_order_release);
    available_.store(true, std::memory_order_release);
    logMessage("initialize: OK (D3D11VA hardware device ready, available=1)");
    return true;
}

void D3d11GpuBackend::shutdown()
{
    // Lifetime contract (native-core/Lead):
    //  - players are closed before the backend is shut down, so no decoder is
    //    using the D3D11VA device context anymore;
    //  - this method never releases objects below the references the backend
    //    itself acquired (GM keeps its own device/context/swapchain references);
    //  - idempotent and safe after initialize() partially failed or after the
    //    device was removed. Multithread protection is intentionally NOT
    //    reverted (the runner's built-in video player leaves it enabled too).
    std::size_t bindingCount = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bindingCount = bindings_.size();
    }
    logMessage("shutdown: enter (available=%d bindings=%zu deviceLost=%d)",
        available() ? 1 : 0, bindingCount, deviceRemoved_.load() ? 1 : 0);

    available_.store(false, std::memory_order_release);

    // 1) Drop player output bindings first: their output views / input views /
    //    processor objects are the only things that reference GameMaker surface
    //    textures and decoder textures. Nothing else in the backend keeps a
    //    reference to a GM surface, so after this step the surfaces are owned
    //    exclusively by GameMaker again.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& entry : bindings_) {
            logMessage("shutdown: releasing binding=%d", entry.first);
        }
        bindings_.clear();
    }

    // 2) Release the FFmpeg D3D11VA hardware device context (this releases the
    //    device/context references the backend AddRef'd for FFmpeg's ownership).
    AVBufferRef* hardwareDevice = hwDeviceContext_.exchange(nullptr, std::memory_order_acq_rel);
    if (hardwareDevice) {
        logMessage("shutdown: releasing D3D11VA hw device context");
        av_buffer_unref(&hardwareDevice);
    }

    // 3) COM objects in dependency order: objects owned by the device first, the
    //    device/context last. (A Release after device loss is still valid; COM
    //    object release does not touch device state.)
    multithread_.reset();
    videoContext1_.reset();
    videoContext_.reset();
    videoDevice_.reset();
    context_.reset();
    device_.reset();
    deviceRemoved_.store(false, std::memory_order_release);
    // Allow a later session (ivideo_init after ivideo_shutdown) to initialise
    // again on this process-wide backend object.
    initialized_.store(false, std::memory_order_release);
    logMessage("shutdown: done");
    closeDebugLog();
}

std::int32_t D3d11GpuBackend::bindCurrentTargetOutput(std::int32_t width, std::int32_t height)
{
    if (!available() || !device_ || !context_) {
        logMessage("bind: rejected (available=%d device=%d context=%d w=%d h=%d)",
            available() ? 1 : 0, device_ ? 1 : 0, context_ ? 1 : 0, width, height);
        return 0;
    }
    if (deviceRemoved_.load(std::memory_order_acquire)) {
        logMessage("bind: rejected, device removed");
        return 0;
    }
    if (width <= 0 || height <= 0) {
        return 0;
    }

    // Called by the player while the GameMaker surface is the current render
    // target (after surface_set_target + draw_flush).
    ID3D11RenderTargetView* renderTargetView = nullptr;
    context_->OMGetRenderTargets(1, &renderTargetView, nullptr);
    if (!renderTargetView) {
        logMessage("bind: no render target bound (w=%d h=%d)", width, height);
        return 0;
    }
    ComPtr<ID3D11Resource> resource;
    renderTargetView->GetResource(resource.put());
    renderTargetView->Release();
    if (!resource) {
        logMessage("bind: render target view has no resource");
        return 0;
    }
    ComPtr<ID3D11Texture2D> texture;
    if (!succeededD3dCall(resource->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(texture.put())))) {
        logMessage("bind: current render target is not a Texture2D");
        return 0;
    }
    D3D11_TEXTURE2D_DESC description{};
    texture->GetDesc(&description);
    if (description.Width != static_cast<UINT>(width) || description.Height != static_cast<UINT>(height)) {
        logMessage("bind: size mismatch requested=%dx%d texture=%ux%u",
            width, height, description.Width, description.Height);
        return 0;
    }
    if (description.SampleDesc.Count != 1) {
        logMessage("bind: multisampled surface unsupported (count=%u)", description.SampleDesc.Count);
        return 0; // multisampled surfaces cannot be video-processor outputs
    }
    if (description.Format != DXGI_FORMAT_R8G8B8A8_UNORM && description.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
        logMessage("bind: unsupported surface format %u", static_cast<unsigned int>(description.Format));
        return 0; // e.g. RGBA16F / surface formats without RGBA8
    }

    std::lock_guard<std::mutex> lock(mutex_);
    Binding binding;
    binding.id = nextBindingId_++;
    binding.texture = std::move(texture);
    binding.width = width;
    binding.height = height;
    binding.format = description.Format;
    const std::int32_t bindingId = binding.id;
    try {
        bindings_.emplace(bindingId, std::move(binding));
    } catch (...) {
        logMessage("bind: failed, allocation error while registering binding");
        return 0;
    }
    if (nextBindingId_ <= 0) {
        nextBindingId_ = 1;
    }
    logMessage("bind: ok binding=%d texture=%p %dx%d format=%u",
        bindingId, bindings_[bindingId].texture.get(), width, height,
        static_cast<unsigned int>(description.Format));
    return bindingId;
}

void D3d11GpuBackend::releaseOutput(std::int32_t binding) noexcept
{
    std::size_t remaining = 0;
    bool erased = false;
    {
        // Idempotent: unknown/zero/stale ids and calls after shutdown are no-ops
        // (the map is already empty then). Releasing COM views/textures does not
        // touch device state, so this is also safe after device removal.
        std::lock_guard<std::mutex> lock(mutex_);
        erased = bindings_.erase(binding) > 0;
        remaining = bindings_.size();
    }
    logMessage("releaseOutput: binding=%d erased=%d remaining=%zu", binding, erased ? 1 : 0, remaining);
}

bool D3d11GpuBackend::ensureProcessor(Binding& binding, int sourceWidth, int sourceHeight)
{
    if (binding.processor && binding.outputView && binding.sourceWidth == sourceWidth
        && binding.sourceHeight == sourceHeight) {
        return true;
    }

    logMessage("processor: (re)creating binding=%d source=%dx%d output=%dx%d format=%u",
        binding.id, sourceWidth, sourceHeight, binding.width, binding.height,
        static_cast<unsigned int>(binding.format));
    binding.enumerator.reset();
    binding.processor.reset();
    binding.outputView.reset();
    binding.inputViews.clear();

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC contentDescription{};
    contentDescription.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    contentDescription.InputFrameRate.Numerator = 60;
    contentDescription.InputFrameRate.Denominator = 1;
    contentDescription.InputWidth = static_cast<UINT>(sourceWidth);
    contentDescription.InputHeight = static_cast<UINT>(sourceHeight);
    contentDescription.OutputFrameRate = contentDescription.InputFrameRate;
    contentDescription.OutputWidth = static_cast<UINT>(binding.width);
    contentDescription.OutputHeight = static_cast<UINT>(binding.height);
    contentDescription.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

    if (!succeededD3dCall(videoDevice_->CreateVideoProcessorEnumerator(
            &contentDescription, binding.enumerator.put()))) {
        logMessage("processor: CreateVideoProcessorEnumerator FAILED");
        return false;
    }
    D3D11_VIDEO_PROCESSOR_CAPS caps{};
    if (!succeededD3dCall(binding.enumerator->GetVideoProcessorCaps(&caps)) || caps.RateConversionCapsCount == 0) {
        logMessage("processor: GetVideoProcessorCaps FAILED (rateConversionCaps=%u)", caps.RateConversionCapsCount);
        return false;
    }
    if (!succeededD3dCall(videoDevice_->CreateVideoProcessor(binding.enumerator.get(), 0, binding.processor.put()))) {
        logMessage("processor: CreateVideoProcessor FAILED");
        return false;
    }

    videoContext_->VideoProcessorSetStreamFrameFormat(
        binding.processor.get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    RECT sourceRect{0, 0, sourceWidth, sourceHeight};
    videoContext_->VideoProcessorSetStreamSourceRect(binding.processor.get(), 0, TRUE, &sourceRect);

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputViewDescription{};
    outputViewDescription.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    outputViewDescription.Texture2D.MipSlice = 0;
    if (!succeededD3dCall(videoDevice_->CreateVideoProcessorOutputView(
            binding.texture.get(), binding.enumerator.get(), &outputViewDescription, binding.outputView.put()))) {
        logMessage("processor: CreateVideoProcessorOutputView FAILED (surface format=%u)",
            static_cast<unsigned int>(binding.format));
        binding.enumerator.reset();
        binding.processor.reset();
        return false;
    }

    binding.sourceWidth = sourceWidth;
    binding.sourceHeight = sourceHeight;
    binding.colorSpaceApplied = false;
    binding.customDestRect = false;
    logMessage("processor: OK binding=%d", binding.id);
    return true;
}

void D3d11GpuBackend::applyColorSpace(Binding& binding, const FrameColorSpace& colorSpace)
{
    if (binding.colorSpaceApplied && binding.inputColorSpace == colorSpace.input
        && binding.outputColorSpace == colorSpace.output) {
        return;
    }
    binding.inputColorSpace = colorSpace.input;
    binding.outputColorSpace = colorSpace.output;
    binding.colorSpaceApplied = true;
    logMessage("colour: mode=1-pass input=%d output=%d (%s%s matrix, %s range) via %s",
        static_cast<int>(colorSpace.input), static_cast<int>(colorSpace.output),
        colorSpace.matrix709 ? "BT.709" : "BT.601",
        colorSpace.fullRange ? " FULL" : " limited",
        videoContext1_ ? "VideoContext1" : "legacy DXVA-HD (best effort)");

    if (videoContext1_) {
        // This is the only D3D11 API that selects exact matrix coefficients.
        // If the driver rejects a colour space the processor keeps its defaults;
        // the frame is still presented rather than dropped.
        videoContext1_->VideoProcessorSetStreamColorSpace1(
            binding.processor.get(), 0, colorSpace.input);
        videoContext1_->VideoProcessorSetOutputColorSpace1(
            binding.processor.get(), colorSpace.output);
        return;
    }

    // Legacy DXVA-HD fallback (Windows 8.0 drivers). The struct is SD/HD boolean
    // style rather than matrix-precise, so this is best effort only.
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE input{};
    input.Usage = 0;
    input.RGB_Range = 0;
    input.YCbCr_Matrix = colorSpace.matrix709 ? 1 : 0;
    input.YCbCr_xvYCC = 0;
    input.Nominal_Range = colorSpace.fullRange
        ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255
        : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    videoContext_->VideoProcessorSetStreamColorSpace(binding.processor.get(), 0, &input);
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE output{};
    output.Usage = 0;
    output.RGB_Range = 0;
    output.YCbCr_Matrix = colorSpace.matrix709 ? 1 : 0;
    output.YCbCr_xvYCC = 0;
    output.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    videoContext_->VideoProcessorSetOutputColorSpace(binding.processor.get(), &output);
}

void D3d11GpuBackend::applyDestRect(Binding& binding, const PresentRect& dest)
{
    const bool fullSurface = dest.x == 0 && dest.y == 0 && dest.width == binding.width
        && dest.height == binding.height;
    if (fullSurface) {
        if (binding.customDestRect) {
            videoContext_->VideoProcessorSetOutputTargetRect(binding.processor.get(), FALSE, nullptr);
            binding.customDestRect = false;
        }
        return;
    }
    RECT target{dest.x, dest.y, dest.x + dest.width, dest.y + dest.height};
    videoContext_->VideoProcessorSetOutputTargetRect(binding.processor.get(), TRUE, &target);
    RECT local{0, 0, dest.width, dest.height};
    videoContext_->VideoProcessorSetStreamDestRect(binding.processor.get(), 0, TRUE, &local);
    binding.customDestRect = true;
}

ID3D11VideoProcessorInputView* D3d11GpuBackend::inputView(
    Binding& binding, ID3D11Texture2D* texture, std::intptr_t slice)
{
    const auto key = std::make_pair(texture, slice);
    const auto existing = binding.inputViews.find(key);
    if (existing != binding.inputViews.end()) {
        return existing->second.get();
    }
    if (binding.inputViews.size() >= 32) {
        binding.inputViews.clear();
    }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputViewDescription{};
    inputViewDescription.FourCC = 0;
    inputViewDescription.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    inputViewDescription.Texture2D.MipSlice = 0;
    inputViewDescription.Texture2D.ArraySlice = static_cast<UINT>(slice);
    ComPtr<ID3D11VideoProcessorInputView> view;
    if (!succeededD3dCall(videoDevice_->CreateVideoProcessorInputView(
            texture, binding.enumerator.get(), &inputViewDescription, view.put()))) {
        return nullptr;
    }
    ID3D11VideoProcessorInputView* rawView = view.get();
    try {
        binding.inputViews.emplace(key, std::move(view));
    } catch (...) {
        // Allocation failure: drop the cached view; the raw pointer was owned by
        // |view| and is released on unwinding, so the frame is dropped safely.
        return nullptr;
    }
    return rawView;
}

bool D3d11GpuBackend::presentFrame(std::int32_t binding, const AVFrame* frame, const PresentRect& dest)
{
    return presentFrameEx(binding, frame, dest) == PresentStatus::Ok;
}

PresentStatus D3d11GpuBackend::presentFrameEx(std::int32_t binding, const AVFrame* frame, const PresentRect& dest)
{
    ++presentCount_;
    if (deviceRemoved_.load(std::memory_order_acquire)) {
        if (failureLogCount_++ < 8) {
            logMessage("present: failed, device removed");
        }
        return PresentStatus::DeviceLost;
    }
    if (frame == nullptr) {
        return PresentStatus::UnsupportedFrame;
    }
    if (!available() || !context_ || !videoContext_ || !videoDevice_) {
        if (failureLogCount_++ < 8) {
            logMessage("present: failed (available=%d frame=%p context=%d videoContext=%d videoDevice=%d)",
                available() ? 1 : 0, frame, context_ ? 1 : 0, videoContext_ ? 1 : 0, videoDevice_ ? 1 : 0);
        }
        return presentationFailure();
    }
    if (presentationFailure() == PresentStatus::DeviceLost) {
        return PresentStatus::DeviceLost;
    }
    if (frame->format != static_cast<int>(AV_PIX_FMT_D3D11) || !frame->data[0]) {
        if (failureLogCount_++ < 8) {
            logMessage("present: failed, frame is not a D3D11 hardware frame (format=%d)",
                static_cast<int>(frame->format));
        }
        return PresentStatus::UnsupportedFrame;
    }
    if (frame->width <= 0 || frame->height <= 0
        || frame->width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION
        || frame->height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
        if (failureLogCount_++ < 8) {
            logMessage("present: failed, bad frame dimensions %dx%d", frame->width, frame->height);
        }
        return PresentStatus::UnsupportedFrame;
    }

    // Only NV12 8-bit SDR hardware frames can use this video processor path.
    AVPixelFormat surfaceFormat = AV_PIX_FMT_NONE;
    if (frame->hw_frames_ctx) {
        const auto* frames = reinterpret_cast<const AVHWFramesContext*>(frame->hw_frames_ctx->data);
        surfaceFormat = frames->sw_format;
    }
    if (surfaceFormat != AV_PIX_FMT_NONE && surfaceFormat != AV_PIX_FMT_NV12) {
        if (failureLogCount_++ < 8) {
            logMessage("present: failed, unsupported hw surface format %d (only NV12 supported, 10-bit -> CPU fallback)",
                static_cast<int>(surfaceFormat));
        }
        return PresentStatus::UnsupportedFrame;
    }

    FrameColorSpace colorSpace;
    if (!mapFrameColorSpace(frame, colorSpace)) {
        if (failureLogCount_++ < 8) {
            logMessage("present: failed, unsupported colour space (HDR/BT.2020) -> CPU fallback; trc=%d matrix=%d",
                static_cast<int>(frame->color_trc), static_cast<int>(frame->colorspace));
        }
        return PresentStatus::UnsupportedFrame; // HDR / BT.2020 -> CPU fallback (v1)
    }

    auto* texture = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
    const auto slice = reinterpret_cast<std::intptr_t>(frame->data[1]);
    D3D11_TEXTURE2D_DESC textureDescription{};
    texture->GetDesc(&textureDescription);
    if (textureDescription.Format != DXGI_FORMAT_NV12) {
        if (failureLogCount_++ < 8) {
            logMessage("present: failed, hw surface format %u is not NV12", static_cast<unsigned int>(textureDescription.Format));
        }
        return PresentStatus::UnsupportedFrame;
    }

    if (static_cast<UINT>(frame->width) > textureDescription.Width
        || static_cast<UINT>(frame->height) > textureDescription.Height
        || slice < 0 || static_cast<std::uint64_t>(slice) >= textureDescription.ArraySize) {
        return PresentStatus::UnsupportedFrame;
    }
    ComPtr<ID3D11Device> inputDevice;
    texture->GetDevice(inputDevice.put());
    if (inputDevice.get() != device_.get()) {
        return PresentStatus::UnsupportedFrame;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = bindings_.find(binding);
    if (found == bindings_.end()) {
        if (failureLogCount_++ < 8) {
            logMessage("present: failed, unknown binding=%d", binding);
        }
        return presentationFailure();
    }
    Binding& target = found->second;
    if (!target.texture) {
        if (failureLogCount_++ < 8) {
            logMessage("present: failed, binding=%d has no surface texture", binding);
        }
        return presentationFailure();
    }
    D3D11_TEXTURE2D_DESC outputDescription{};
    target.texture->GetDesc(&outputDescription);
    if (outputDescription.Width != static_cast<UINT>(target.width)
        || outputDescription.Height != static_cast<UINT>(target.height)
        || outputDescription.Format != target.format) {
        return PresentStatus::NeedRebind;
    }
    if (!ensureProcessor(target, frame->width, frame->height)) {
        if (failureLogCount_++ < 8) {
            logMessage("present: failed, ensureProcessor binding=%d src=%dx%d", binding, frame->width, frame->height);
        }
        return presentationFailure();
    }
    applyColorSpace(target, colorSpace);
    applyDestRect(target, dest);

    ID3D11VideoProcessorInputView* view = inputView(target, texture, slice);
    if (!view) {
        if (failureLogCount_++ < 8) {
            logMessage("present: failed, input view creation binding=%d texture=%p slice=%ld",
                binding, texture, static_cast<long>(slice));
        }
        return presentationFailure();
    }

    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.OutputIndex = 0;
    stream.InputFrameOrField = 0;
    stream.PastFrames = 0;
    stream.FutureFrames = 0;
    stream.pInputSurface = view;
    const HRESULT result = videoContext_->VideoProcessorBlt(
        target.processor.get(), target.outputView.get(), 0, 1, &stream);
    const bool presented = succeededD3dCall(result);
    if (presentCount_ <= 8 || !presented) {
        logMessage("present: binding=%d frame=%dx%d surface=%ux%u array=%u slice=%ld dest=%d,%d,%d,%d blitHr=0x%08lX",
            binding, frame->width, frame->height,
            textureDescription.Width, textureDescription.Height, textureDescription.ArraySize,
            static_cast<long>(slice), dest.x, dest.y, dest.width, dest.height,
            static_cast<unsigned long>(result));
    }
    return presented ? PresentStatus::Ok : presentationFailure();
}

bool D3d11GpuBackend::isOutputValid(std::int32_t binding) const noexcept
{
    if (!available() || !device_) {
        return false;
    }
    // Query the removed reason once; cache it so a lost device does not cost a
    // driver call every presented frame. A released video-processor output view
    // is safe even after device removal (COM release, no device call).
    if (!deviceRemoved_.load(std::memory_order_acquire)) {
        if (device_->GetDeviceRemovedReason() != S_OK) {
            deviceRemoved_.store(true, std::memory_order_release);
            logMessage("isOutputValid: D3D11 device removed (binding=%d), GPU path will fall back", binding);
            return false;
        }
    }
    if (deviceRemoved_.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = bindings_.find(binding);
    return found != bindings_.end() && found->second.texture.get() != nullptr;
}

} // namespace

std::unique_ptr<IVideoGpuBackend> createVideoGpuBackend()
{
    return std::make_unique<D3d11GpuBackend>();
}

} // namespace ivideo

#endif // defined(_WIN32)
