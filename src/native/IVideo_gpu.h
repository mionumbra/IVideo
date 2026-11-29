#pragma once

// Abstract GPU backend for IVideo.
//
// The backend owns platform graphics resources shared with the GameMaker runner
// (on Windows: the runner's ID3D11Device / ID3D11DeviceContext obtained from
// GML os_get_info(), plus FFmpeg's D3D11VA hardware decoder created on that same
// device) and presents decoded frames straight into a GameMaker surface texture
// without any CPU copy or CPU colour conversion.
//
// Design rules:
//  - One backend instance per process. It is created lazily by the ABI layer and
//    shared by all players (the graphics device/context are process-wide).
//  - Output handling is per player: bindCurrentTargetOutput() is called while the
//    destination GameMaker surface is the active render target and returns an
//    opaque binding id. presentFrame(binding, ...) later draws one decoded frame
//    into that surface (outside of any GameMaker draw pass).
//  - The backend must not disturb the GameMaker graphics pipeline state. The
//    Windows backend only uses the D3D11 video API (ID3D11VideoDevice /
//    ID3D11VideoContext) for output; the graphics pipeline state is untouched.
//  - Every method may fail gracefully (return false / 0 / null). The player then
//    falls back to the CPU path (buffer upload + buffer_set_surface).
//
// FFmpeg types are intentionally kept opaque here to avoid leaking headers into
// the ABI translation units that do not need them.

#include <cstdint>
#include <memory>

struct AVFrame;
struct AVBufferRef;

namespace ivideo {

enum class GpuBackendKind : std::int32_t {
    None = 0,
    D3D11 = 1,
    GLES = 2,
};

// Destination rectangle in output-surface pixels (top-left origin).
struct PresentRect {
    std::int32_t x = 0;
    std::int32_t y = 0;
    std::int32_t width = 0;
    std::int32_t height = 0;
};

enum class PresentStatus : std::int32_t {
    Ok = 0,
    NeedRebind = 1,
    UnsupportedFrame = 2,
    DeviceLost = 3,
};

class IVideoGpuBackend {
public:
    virtual ~IVideoGpuBackend() = default;

    virtual GpuBackendKind kind() const noexcept = 0;

    // device/context/swapchain are platform pointers supplied by GML
    // (os_get_info: video_d3d11_device etc.). May be nullptr on unsupported
    // targets. Safe to call once; second call must return false.
    virtual bool initialize(void* device, void* context, void* swapchain) = 0;

    // Releases every GPU object. Idempotent. Called by ivideo_shutdown().
    virtual void shutdown() = 0;

    virtual bool available() const noexcept = 0;

    // Borrowed AVBufferRef of type AV_HWDEVICE_TYPE_D3D11VA, valid until
    // shutdown(). The C++ decoder must av_buffer_ref() it before use and must
    // NOT unref the borrowed reference. Returns nullptr when hardware decode is
    // unavailable (backend then reports kind()==None and available()==false).
    virtual AVBufferRef* hwDeviceContext() const noexcept = 0;

    // AVPixelFormat value the decoder must request via get_format()
    // (AV_PIX_FMT_D3D11). 0 = hardware frames unsupported.
    virtual int hwPixelFormat() const noexcept = 0;

    // True when this backend presents ordinary CPU-decoded YUV frames (no
    // hardware decoder): the player keeps decoded AVFrames instead of
    // converting them to RGBA on the worker, and presentFrame() uploads the
    // planes and converts them on the GPU. Used by the Android GLES backend;
    // the D3D11 backend requires hardware frames and returns false.
    virtual bool supportsCpuFrames() const noexcept { return false; }

    // Bind the currently active GameMaker render target as this player's output.
    // Called while the surface is the current target (surface_set_target +
    // draw_flush). Returns a binding id > 0 on success, 0 when GPU presentation
    // is unavailable for that surface, negative on error. Re-binding replaces
    // the previous output for this binding id... callers treat each successful
    // call as a new binding and release the old one.
    virtual std::int32_t bindCurrentTargetOutput(std::int32_t width, std::int32_t height) = 0;

    // Drop a binding (surface recreated, player closed, backend shutdown).
    virtual void releaseOutput(std::int32_t binding) noexcept = 0;

    // Present one decoded frame into the bound output.
    //  - frame is an FFmpeg AVFrame whose format is hwPixelFormat(); on Windows
    //    frame->data[0] is an ID3D11Texture2D* and frame->data[1] is the array
    //    slice index. The frame is only read, never modified.
    //  - dest is in output-surface pixels. The frame is scaled and converted
    //    (NV12 -> RGBA8) on the GPU.
    // Returns false when the frame cannot be presented (unsupported pixel
    // format, lost surface); the caller counts it as a dropped frame and keeps
    // the CPU fallback available.
    virtual bool presentFrame(std::int32_t binding, const AVFrame* frame, const PresentRect& dest) = 0;

    // Distinguish recoverable output loss from unsupported frames or device loss.
    virtual PresentStatus presentFrameEx(std::int32_t binding, const AVFrame* frame, const PresentRect& dest)
    {
        return presentFrame(binding, frame, dest) ? PresentStatus::Ok : PresentStatus::NeedRebind;
    }

    // True when the output texture behind `binding` is still the one the
    // GameMaker surface currently owns. Returns false after the runner recreated
    // the surface, so the player can request a re-bind.
    virtual bool isOutputValid(std::int32_t binding) const noexcept = 0;
};

// Factory: returns a backend for the current target. Never null; when no GPU
// support is compiled in, returns a null backend (kind()==None).
std::unique_ptr<IVideoGpuBackend> createVideoGpuBackend();

} // namespace ivideo
