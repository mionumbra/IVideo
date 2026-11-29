#include "native/IVideo_gpu.h"

#include <memory>

// Null GPU backend: used on every target that has no GPU presentation backend
// compiled in, and as the always-available fallback for non-Windows builds. On
// Windows the D3D11 backend in IVideo_d3d11.cpp owns
// ivideo::createVideoGpuBackend(), and on Android the GLES backend in
// IVideo_gles.cpp owns it, so this file intentionally defines nothing there
// (exactly one factory definition per platform build).
#if !defined(_WIN32) && !defined(__ANDROID__)

namespace ivideo {
namespace {

class NullGpuBackend final : public IVideoGpuBackend {
public:
    GpuBackendKind kind() const noexcept override { return GpuBackendKind::None; }
    bool initialize(void* /*device*/, void* /*context*/, void* /*swapchain*/) override { return false; }
    void shutdown() override {}
    bool available() const noexcept override { return false; }
    AVBufferRef* hwDeviceContext() const noexcept override { return nullptr; }
    int hwPixelFormat() const noexcept override { return 0; }
    std::int32_t bindCurrentTargetOutput(std::int32_t /*width*/, std::int32_t /*height*/) override { return 0; }
    void releaseOutput(std::int32_t /*binding*/) noexcept override {}
    bool presentFrame(std::int32_t /*binding*/, const AVFrame* /*frame*/, const PresentRect& /*dest*/) override
    {
        return false;
    }
    bool isOutputValid(std::int32_t /*binding*/) const noexcept override { return false; }
};

} // namespace

std::unique_ptr<IVideoGpuBackend> createVideoGpuBackend()
{
    return std::make_unique<NullGpuBackend>();
}

} // namespace ivideo

#endif // !defined(_WIN32)
