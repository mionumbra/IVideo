// d3d11va_probe.cpp - Phase 1 standalone probe for the IVideo D3D11 GPU backend.
//
// Verifies on this machine (AMD Vega 8 / Windows 11):
//   1. D3D11VA hardware decode of H.264 and HEVC on a D3D11 device created exactly
//      like the GameMaker runner device: D3D11_CREATE_DEVICE_BGRA_SUPPORT |
//      D3D11_CREATE_DEVICE_VIDEO_SUPPORT.
//   2. ID3D11VideoDevice / ID3D11VideoContext / ID3D11VideoProcessor creation,
//      CheckVideoProcessorFormat for NV12 input and RGBA8/BGRA8/R10 output,
//      NV12 -> R8G8B8A8_UNORM VideoProcessorBlt (with and without scaling, and
//      onto a sub-rectangle of a larger "surface-like" texture).
//   3. Per-frame timings (decode wall, blit submission, GPU completion) and
//      throughput, plus a pure software-decode baseline.
//   4. Color correctness vs a CPU swscale reference (BT.709 limited -> full RGB
//      and BT.601 limited -> full RGB), with PPM dumps for eyeballing.
//
// This probe intentionally mirrors the production integration shape:
//   * the D3D11 device/context are supplied externally (in production they come
//     from GML os_get_info()); the probe creates its own with the same flags,
//   * the output is a plain ID3D11Texture2D render-target-like texture (in
//     production this is the GameMaker surface queried from OMGetRenderTargets),
//   * no graphics pipeline state (OM/RS/PS/IA) is touched; only ID3D11VideoContext
//     calls are used for the conversion/present step.
//
// Build (from the repo root):
//   cmake -S spike -B spike/build -G "Visual Studio 18 2026" -A x64 -T v145
//   cmake --build spike/build --config Release
//
// Run:
//   spike\build\Release\d3d11va_probe.exe <video> [--frames N] [--out DIR]
//       [--sw-bench] [--caps-only] [--debug-layer] [--no-compare]
//
// Output: console lines prefixed PROBE / RESULT / WARN / FAIL, plus PPM images and
// probe-report.txt in the output directory.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>
#include <libavutil/pixdesc.h>
#include <libswscale/swscale.h>
}

namespace {

using Clock = std::chrono::steady_clock;
using Ms = std::chrono::duration<double, std::milli>;

// ---------------------------------------------------------------------------
// logging
// ---------------------------------------------------------------------------
FILE* g_logFile = nullptr;
bool g_verbose = true;

void logLine(const char* kind, const char* fmt, va_list args)
{
    char message[2048];
    vsnprintf(message, sizeof(message), fmt, args);
    printf("[%s] %s\n", kind, message);
    if (g_logFile) {
        fprintf(g_logFile, "[%s] %s\n", kind, message);
    }
    fflush(stdout);
}

void LOG(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    logLine("PROBE", fmt, args);
    va_end(args);
}

void RESULT(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    logLine("RESULT", fmt, args);
    va_end(args);
}

void WARN(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    logLine("WARN", fmt, args);
    va_end(args);
}

void FAIL(const char* fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    logLine("FAIL", fmt, args);
    va_end(args);
}

// ---------------------------------------------------------------------------
// tiny COM helper
// ---------------------------------------------------------------------------
template <typename T>
class ComPtr {
public:
    ComPtr() = default;
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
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

const char* dxgiFormatName(DXGI_FORMAT format)
{
    switch (format) {
    case DXGI_FORMAT_NV12: return "NV12";
    case DXGI_FORMAT_P010: return "P010";
    case DXGI_FORMAT_P016: return "P016";
    case DXGI_FORMAT_420_OPAQUE: return "420_OPAQUE";
    case DXGI_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
    case DXGI_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
    case DXGI_FORMAT_R10G10B10A2_UNORM: return "R10G10B10A2_UNORM";
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return "R16G16B16A16_FLOAT";
    default: return "OTHER";
    }
}

std::string formatGUID(const GUID& guid)
{
    char buffer[64];
    snprintf(
        buffer,
        sizeof(buffer),
        "{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
        static_cast<unsigned long>(guid.Data1),
        guid.Data2,
        guid.Data3,
        guid.Data4[0],
        guid.Data4[1],
        guid.Data4[2],
        guid.Data4[3],
        guid.Data4[4],
        guid.Data4[5],
        guid.Data4[6],
        guid.Data4[7]);
    return buffer;
}

// Video decoder profile GUIDs (values from d3d11.h; avoided INITGUID linkage games).
const GUID kH264VldNoFgt = {0x1b81be68, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
const GUID kH264VldFgt = {0x1b81be69, 0xa0c7, 0x11d3, {0xb9, 0x84, 0x00, 0xc0, 0x4f, 0x2e, 0x73, 0xc5}};
const GUID kHevcVldMain = {0x5b11d51b, 0x2f4c, 0x4452, {0xbc, 0xc3, 0x09, 0xf2, 0xa1, 0x16, 0x0c, 0xc0}};
const GUID kHevcVldMain10 = {0x107af0e0, 0xef1a, 0x4d19, {0xab, 0xa8, 0x67, 0xa1, 0x63, 0x07, 0x3d, 0x13}};

const char* profileName(const GUID& guid)
{
    if (IsEqualGUID(guid, kH264VldNoFgt)) return "H264_VLD_NOFGT";
    if (IsEqualGUID(guid, kH264VldFgt)) return "H264_VLD_FGT";
    if (IsEqualGUID(guid, kHevcVldMain)) return "HEVC_VLD_MAIN";
    if (IsEqualGUID(guid, kHevcVldMain10)) return "HEVC_VLD_MAIN10";
    return "other";
}

// ---------------------------------------------------------------------------
// D3D11 device creation (mirrors GameMaker runner CreateDevice())
// ---------------------------------------------------------------------------
struct D3DContext {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11VideoDevice> videoDevice;
    ComPtr<ID3D11VideoContext> videoContext;
    ComPtr<ID3D11VideoContext1> videoContext1;
    ComPtr<ID3D11Query> eventQuery;
    ComPtr<ID3D11InfoQueue> infoQueue;
    DXGI_ADAPTER_DESC adapterDesc{};
    D3D_FEATURE_LEVEL featureLevel = D3D_FEATURE_LEVEL_10_0;
    bool debugLayer = false;
};

bool createDevice(D3DContext& out, bool tryDebugLayer)
{
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    if (tryDebugLayer) {
        flags |= D3D11_CREATE_DEVICE_DEBUG;
    }
    D3D_FEATURE_LEVEL featureLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };

    HRESULT hr = S_OK;
    for (int attempt = 0; attempt < 2; ++attempt) {
        hr = D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            flags,
            featureLevels,
            attempt == 0 ? 4u : 3u,
            D3D11_SDK_VERSION,
            out.device.put(),
            &out.featureLevel,
            out.context.put());
        if (hr == E_INVALIDARG && attempt == 0) {
            // OS/driver without the D3D11.1 runtime entry point: retry without FL 11_1.
            continue;
        }
        break;
    }
    if (FAILED(hr)) {
        if (tryDebugLayer) {
            WARN("D3D11CreateDevice(DEBUG) failed hr=0x%08lX; retrying without debug layer", static_cast<unsigned long>(hr));
            if (!createDevice(out, false)) return false;
            return true;
        }
        FAIL("D3D11CreateDevice failed hr=0x%08lX", static_cast<unsigned long>(hr));
        return false;
    }
    if (tryDebugLayer) {
        out.debugLayer = true;
        if (SUCCEEDED(out.device->QueryInterface(__uuidof(ID3D11InfoQueue), reinterpret_cast<void**>(out.infoQueue.put())))) {
            LOG("D3D11 debug layer enabled (InfoQueue available)");
        }
    }

    // Adapter name (for the report).
    ComPtr<IDXGIDevice> dxgiDevice;
    if (SUCCEEDED(out.device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(dxgiDevice.put())))) {
        ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(dxgiDevice->GetAdapter(adapter.put()))) {
            adapter->GetDesc(&out.adapterDesc);
            char name[256];
            WideCharToMultiByte(CP_UTF8, 0, out.adapterDesc.Description, -1, name, sizeof(name), nullptr, nullptr);
            LOG("D3D11 device: adapter=\"%s\" luid=%08lX:%08lX fl=0x%04X flags=0x%X",
                name,
                static_cast<unsigned long>(out.adapterDesc.AdapterLuid.HighPart),
                static_cast<unsigned long>(out.adapterDesc.AdapterLuid.LowPart),
                static_cast<unsigned int>(out.featureLevel),
                flags);
        }
    }

    HRESULT hrVideoDevice = out.device->QueryInterface(__uuidof(ID3D11VideoDevice), reinterpret_cast<void**>(out.videoDevice.put()));
    HRESULT hrVideoContext = out.context->QueryInterface(__uuidof(ID3D11VideoContext), reinterpret_cast<void**>(out.videoContext.put()));
    // ID3D11VideoContext1 is what can actually select BT.709/BT.601 matrix
    // coefficients via DXGI_COLOR_SPACE_TYPE (the legacy DXVA-HD color-space
    // struct is SD/HD boolean style and this AMD driver ignores its matrix bit).
    HRESULT hrVideoContext1 = E_NOINTERFACE;
    if (out.videoContext) {
        hrVideoContext1 = out.videoContext->QueryInterface(
            __uuidof(ID3D11VideoContext1), reinterpret_cast<void**>(out.videoContext1.put()));
    }
    LOG("ID3D11VideoDevice QI hr=0x%08lX ; ID3D11VideoContext QI hr=0x%08lX ; ID3D11VideoContext1 QI hr=0x%08lX",
        static_cast<unsigned long>(hrVideoDevice),
        static_cast<unsigned long>(hrVideoContext),
        static_cast<unsigned long>(hrVideoContext1));
    RESULT("video_context1=%s", out.videoContext1 ? "yes" : "no");
    if (FAILED(hrVideoDevice) || FAILED(hrVideoContext)) {
        FAIL("video device/context unavailable: device was not created with D3D11_CREATE_DEVICE_VIDEO_SUPPORT?");
        return false;
    }

    D3D11_QUERY_DESC qd{};
    qd.Query = D3D11_QUERY_EVENT;
    if (FAILED(out.device->CreateQuery(&qd, out.eventQuery.put()))) {
        FAIL("CreateQuery(D3D11_QUERY_EVENT) failed");
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// AV (FFmpeg) decoder wrapper: software or D3D11VA hardware
// ---------------------------------------------------------------------------
bool hwDecodeFailed = false;

enum AVPixelFormat selectPixelFormat(AVCodecContext* ctx, const enum AVPixelFormat* formats)
{
    (void)ctx;
    for (const enum AVPixelFormat* p = formats; *p != AV_PIX_FMT_NONE; ++p) {
        if (*p == AV_PIX_FMT_D3D11) {
            return *p;
        }
    }
    // Hardware decode not offered for this stream -> let FFmpeg pick software.
    hwDecodeFailed = true;
    return formats[0];
}

struct AvDecoder {
    AVFormatContext* formatContext = nullptr;
    AVCodecContext* codecContext = nullptr;
    AVBufferRef* hwDeviceContext = nullptr;
    AVPacket* packet = nullptr;
    AVFrame* frame = nullptr;
    const AVCodec* codec = nullptr;
    int streamIndex = -1;
    bool eof = false;
    bool hwRequested = false;
    bool hwActive = false;
    int extraHwFrames = 0; // 0 = FFmpeg default (diagnostic knob)
    std::int64_t startTimestamp = 0;
    // Per-send timing diagnostics (filled by next()).
    double firstSendMs = 0.0;
    double maxSendMs = 0.0;
    int sendCount = 0;

    ~AvDecoder() { close(); }

    bool open(const std::string& path, ID3D11Device* device, ID3D11DeviceContext* deviceContext, bool hardware, std::string& error)
    {
        close();
        hwRequested = hardware;

        int result = avformat_open_input(&formatContext, path.c_str(), nullptr, nullptr);
        if (result < 0) {
            error = "avformat_open_input failed (" + std::to_string(result) + ")";
            return false;
        }
        result = avformat_find_stream_info(formatContext, nullptr);
        if (result < 0) {
            error = "avformat_find_stream_info failed (" + std::to_string(result) + ")";
            return false;
        }
        result = av_find_best_stream(formatContext, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
        if (result < 0) {
            error = "no video stream (" + std::to_string(result) + ")";
            return false;
        }
        streamIndex = result;
        AVStream* stream = formatContext->streams[streamIndex];

        codecContext = avcodec_alloc_context3(codec);
        if (!codecContext) {
            error = "avcodec_alloc_context3 failed";
            return false;
        }
        result = avcodec_parameters_to_context(codecContext, stream->codecpar);
        if (result < 0) {
            error = "avcodec_parameters_to_context failed";
            return false;
        }
        if (hardware && extraHwFrames > 0) {
            codecContext->extra_hw_frames = extraHwFrames;
        }

        if (hardware) {
            hwDeviceContext = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
            if (!hwDeviceContext) {
                error = "av_hwdevice_ctx_alloc(D3D11VA) failed";
                return false;
            }
            auto* hwDevice = reinterpret_cast<AVHWDeviceContext*>(hwDeviceContext->data);
            auto* d3d11 = reinterpret_cast<AVD3D11VADeviceContext*>(hwDevice->hwctx);
            device->AddRef();
            d3d11->device = device;
            if (deviceContext) {
                deviceContext->AddRef();
                d3d11->device_context = deviceContext;
            }
            result = av_hwdevice_ctx_init(hwDeviceContext);
            if (result < 0) {
                error = "av_hwdevice_ctx_init(D3D11VA) failed (" + std::to_string(result) + ")";
                return false;
            }
            codecContext->hw_device_ctx = av_buffer_ref(hwDeviceContext);
            codecContext->get_format = selectPixelFormat;
        }

        result = avcodec_open2(codecContext, codec, nullptr);
        if (result < 0) {
            error = "avcodec_open2 failed (" + std::to_string(result) + ")";
            return false;
        }

        packet = av_packet_alloc();
        frame = av_frame_alloc();
        if (!packet || !frame) {
            error = "av_packet_alloc/av_frame_alloc failed";
            return false;
        }

        if (stream->start_time != AV_NOPTS_VALUE) {
            startTimestamp = stream->start_time;
        }
        return true;
    }

    // 1 = frame produced in |frame|, 0 = end of stream, -1 = error
    int next(std::string& error)
    {
        while (true) {
            int result = avcodec_receive_frame(codecContext, frame);
            if (result == 0) {
                hwActive = frame->format == AV_PIX_FMT_D3D11;
                return 1;
            }
            if (result != AVERROR(EAGAIN) && result != AVERROR_EOF) {
                error = "avcodec_receive_frame failed (" + std::to_string(result) + ")";
                return -1;
            }
            if (eof) {
                return 0;
            }
            result = av_read_frame(formatContext, packet);
            if (result == AVERROR_EOF) {
                eof = true;
                avcodec_send_packet(codecContext, nullptr);
                continue;
            }
            if (result < 0) {
                error = "av_read_frame failed (" + std::to_string(result) + ")";
                return -1;
            }
            if (packet->stream_index == streamIndex) {
                const auto sendStart = Clock::now();
                result = avcodec_send_packet(codecContext, packet);
                const double sendMs = std::chrono::duration_cast<Ms>(Clock::now() - sendStart).count();
                ++sendCount;
                if (sendCount == 1) {
                    firstSendMs = sendMs;
                }
                maxSendMs = std::max(maxSendMs, sendMs);
                av_packet_unref(packet);
                if (result < 0) {
                    error = "avcodec_send_packet failed (" + std::to_string(result) + ")";
                    return -1;
                }
            } else {
                av_packet_unref(packet);
            }
        }
    }

    bool rewind(std::string& error)
    {
        if (!formatContext || !codecContext) {
            error = "decoder not open";
            return false;
        }
        std::int64_t timestamp = startTimestamp;
        if (av_seek_frame(formatContext, streamIndex, timestamp, AVSEEK_FLAG_BACKWARD) < 0) {
            error = "av_seek_frame failed";
            return false;
        }
        avcodec_flush_buffers(codecContext);
        eof = false;
        return true;
    }

    void close()
    {
        if (packet) av_packet_free(&packet);
        if (frame) av_frame_free(&frame);
        if (codecContext) avcodec_free_context(&codecContext);
        if (hwDeviceContext) av_buffer_unref(&hwDeviceContext);
        if (formatContext) avformat_close_input(&formatContext);
        codec = nullptr;
        streamIndex = -1;
        eof = false;
        hwActive = false;
    }

    int width() const { return codecContext ? codecContext->width : 0; }
    int height() const { return codecContext ? codecContext->height : 0; }
    const char* codecName() const { return codec ? codec->name : "?"; }
};

// ---------------------------------------------------------------------------
// Video processor presenter: NV12-like input -> RGBA output texture
// ---------------------------------------------------------------------------
struct Presenter {
    D3DContext* d3d = nullptr;
    ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
    ComPtr<ID3D11VideoProcessor> processor;
    ComPtr<ID3D11Texture2D> outputTexture;
    ComPtr<ID3D11VideoProcessorOutputView> outputView;
    ComPtr<ID3D11RenderTargetView> outputRTV;
    ComPtr<ID3D11Texture2D> stagingTexture;
    std::map<std::pair<ID3D11Texture2D*, std::intptr_t>, ID3D11VideoProcessorInputView*> inputViews;

    int inWidth = 0;
    int inHeight = 0;
    int srcWidth = 0;
    int srcHeight = 0;
    UINT outWidth = 0;
    UINT outHeight = 0;
    DXGI_FORMAT outFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    bool useOutputTargetRect = false;
    RECT outputTargetRect{};
    std::vector<std::uint8_t> readback;

    ~Presenter() { shutdown(); }

    bool createEnumerator(int inputWidth, int inputHeight, UINT outputWidth, UINT outputHeight, int frameRateNum, int frameRateDen, std::string& error)
    {
        enumerator.reset();
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
        desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        desc.InputFrameRate.Numerator = frameRateNum > 0 ? static_cast<UINT>(frameRateNum) : 60;
        desc.InputFrameRate.Denominator = frameRateDen > 0 ? static_cast<UINT>(frameRateDen) : 1;
        desc.InputWidth = static_cast<UINT>(inputWidth);
        desc.InputHeight = static_cast<UINT>(inputHeight);
        desc.OutputFrameRate.Numerator = desc.InputFrameRate.Numerator;
        desc.OutputFrameRate.Denominator = desc.InputFrameRate.Denominator;
        desc.OutputWidth = outputWidth;
        desc.OutputHeight = outputHeight;
        desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

        HRESULT hr = d3d->videoDevice->CreateVideoProcessorEnumerator(&desc, enumerator.put());
        if (FAILED(hr)) {
            error = "CreateVideoProcessorEnumerator failed hr=" + std::to_string(static_cast<unsigned long>(hr));
            return false;
        }
        return true;
    }

    bool createProcessor(std::string& error)
    {
        processor.reset();
        D3D11_VIDEO_PROCESSOR_CAPS caps{};
        HRESULT hr = enumerator->GetVideoProcessorCaps(&caps);
        if (FAILED(hr)) {
            error = "GetVideoProcessorCaps failed";
            return false;
        }
        if (caps.RateConversionCapsCount == 0) {
            error = "no video processor rate conversion caps";
            return false;
        }
        hr = d3d->videoDevice->CreateVideoProcessor(enumerator.get(), 0, processor.put());
        if (FAILED(hr)) {
            error = "CreateVideoProcessor failed hr=" + std::to_string(static_cast<unsigned long>(hr));
            return false;
        }
        // Progressive frames, explicit source rect; output target rect optional.
        d3d->videoContext->VideoProcessorSetStreamFrameFormat(processor.get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        RECT sourceRect{0, 0, srcWidth, srcHeight};
        d3d->videoContext->VideoProcessorSetStreamSourceRect(processor.get(), 0, TRUE, &sourceRect);
        if (useOutputTargetRect) {
            d3d->videoContext->VideoProcessorSetOutputTargetRect(processor.get(), TRUE, &outputTargetRect);
            d3d->videoContext->VideoProcessorSetStreamDestRect(processor.get(), 0, FALSE, nullptr);
        } else {
            d3d->videoContext->VideoProcessorSetOutputTargetRect(processor.get(), FALSE, nullptr);
            RECT destRect{0, 0, static_cast<LONG>(outWidth), static_cast<LONG>(outHeight)};
            d3d->videoContext->VideoProcessorSetStreamDestRect(processor.get(), 0, TRUE, &destRect);
        }
        return true;
    }

    bool createOutput(std::string& error)
    {
        outputView.reset();
        outputRTV.reset();
        outputTexture.reset();
        stagingTexture.reset();
        readback.clear();

        D3D11_TEXTURE2D_DESC textureDesc{};
        textureDesc.Width = outWidth;
        textureDesc.Height = outHeight;
        textureDesc.MipLevels = 1;
        textureDesc.ArraySize = 1;
        textureDesc.Format = outFormat;
        textureDesc.SampleDesc.Count = 1;
        textureDesc.SampleDesc.Quality = 0;
        textureDesc.Usage = D3D11_USAGE_DEFAULT;
        textureDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        textureDesc.CPUAccessFlags = 0;
        textureDesc.MiscFlags = 0;

        HRESULT hr = d3d->device->CreateTexture2D(&textureDesc, nullptr, outputTexture.put());
        if (FAILED(hr)) {
            error = "CreateTexture2D(output) failed hr=" + std::to_string(static_cast<unsigned long>(hr));
            return false;
        }

        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC viewDesc{};
        viewDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        viewDesc.Texture2D.MipSlice = 0;
        hr = d3d->videoDevice->CreateVideoProcessorOutputView(
            outputTexture.get(), enumerator.get(), &viewDesc, outputView.put());
        if (FAILED(hr)) {
            error = "CreateVideoProcessorOutputView failed hr=" + std::to_string(static_cast<unsigned long>(hr));
            return false;
        }

        // RTV only needed by the probe itself to clear the "surface" before a
        // sub-rect blit; production would not create one on the GM surface.
        hr = d3d->device->CreateRenderTargetView(outputTexture.get(), nullptr, outputRTV.put());
        if (FAILED(hr)) {
            error = "CreateRenderTargetView(output) failed";
            return false;
        }

        D3D11_TEXTURE2D_DESC stagingDesc = textureDesc;
        stagingDesc.Usage = D3D11_USAGE_STAGING;
        stagingDesc.BindFlags = 0;
        stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        hr = d3d->device->CreateTexture2D(&stagingDesc, nullptr, stagingTexture.put());
        if (FAILED(hr)) {
            error = "CreateTexture2D(staging) failed";
            return false;
        }
        return true;
    }

    bool setColorSpaces(bool explicitBt709LimitedToFullRgb)
    {
        if (!processor) return false;
        if (!explicitBt709LimitedToFullRgb) {
            return true; // leave driver defaults
        }
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE input{};
        input.Usage = 0;                                    // playback
        input.RGB_Range = 0;                                // full (ignored for YCbCr)
        input.YCbCr_Matrix = 1;                             // BT.709
        input.YCbCr_xvYCC = 0;
        input.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        d3d->videoContext->VideoProcessorSetStreamColorSpace(processor.get(), 0, &input);

        D3D11_VIDEO_PROCESSOR_COLOR_SPACE output{};
        output.Usage = 0;
        output.RGB_Range = 0;                               // full 0-255 RGB output
        output.YCbCr_Matrix = 1;
        output.YCbCr_xvYCC = 0;
        output.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        d3d->videoContext->VideoProcessorSetOutputColorSpace(processor.get(), &output);
        return true;
    }

    bool setColorSpaces1(DXGI_COLOR_SPACE_TYPE input, DXGI_COLOR_SPACE_TYPE output)
    {
        if (!d3d || !d3d->videoContext1 || !processor) {
            return false;
        }
        d3d->videoContext1->VideoProcessorSetStreamColorSpace1(processor.get(), 0, input);
        d3d->videoContext1->VideoProcessorSetOutputColorSpace1(processor.get(), output);
        return true;
    }

    ID3D11VideoProcessorInputView* inputView(ID3D11Texture2D* texture, std::intptr_t slice, std::string& error)
    {
        const auto key = std::make_pair(texture, slice);
        auto it = inputViews.find(key);
        if (it != inputViews.end()) {
            return it->second;
        }
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC viewDesc{};
        viewDesc.FourCC = 0;
        viewDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        viewDesc.Texture2D.MipSlice = 0;
        viewDesc.Texture2D.ArraySlice = static_cast<UINT>(slice);
        ID3D11VideoProcessorInputView* view = nullptr;
        HRESULT hr = d3d->videoDevice->CreateVideoProcessorInputView(
            texture, enumerator.get(), &viewDesc, &view);
        if (FAILED(hr)) {
            error = "CreateVideoProcessorInputView failed hr=" + std::to_string(static_cast<unsigned long>(hr));
            return nullptr;
        }
        inputViews[key] = view;
        return view;
    }

    bool blit(ID3D11Texture2D* texture, std::intptr_t slice, std::string& error)
    {
        ID3D11VideoProcessorInputView* view = inputView(texture, slice, error);
        if (!view) return false;
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.OutputIndex = 0;
        stream.InputFrameOrField = 0;
        stream.PastFrames = 0;
        stream.FutureFrames = 0;
        stream.pInputSurface = view;
        HRESULT hr = d3d->videoContext->VideoProcessorBlt(processor.get(), outputView.get(), 0, 1, &stream);
        if (FAILED(hr)) {
            error = "VideoProcessorBlt failed hr=" + std::to_string(static_cast<unsigned long>(hr));
            return false;
        }
        return true;
    }

    void clearOutput(float r, float g, float b, float a)
    {
        const float color[4] = {r, g, b, a};
        d3d->context->ClearRenderTargetView(outputRTV.get(), color);
    }

    bool readbackRGBA(std::string& error)
    {
        if (!stagingTexture) {
            error = "no staging texture";
            return false;
        }
        d3d->context->CopyResource(stagingTexture.get(), outputTexture.get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        HRESULT hr = d3d->context->Map(stagingTexture.get(), 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(hr)) {
            error = "Map(staging) failed hr=" + std::to_string(static_cast<unsigned long>(hr));
            return false;
        }
        const std::size_t rowBytes = static_cast<std::size_t>(outWidth) * 4;
        readback.resize(rowBytes * outHeight);
        for (UINT y = 0; y < outHeight; ++y) {
            memcpy(readback.data() + rowBytes * y,
                   static_cast<const std::uint8_t*>(mapped.pData) + static_cast<std::size_t>(mapped.RowPitch) * y,
                   rowBytes);
        }
        d3d->context->Unmap(stagingTexture.get(), 0);
        return true;
    }

    bool waitGpu()
    {
        d3d->context->End(d3d->eventQuery.get());
        d3d->context->Flush();
        HRESULT hr = S_FALSE;
        while ((hr = d3d->context->GetData(d3d->eventQuery.get(), nullptr, 0, 0)) == S_FALSE) {
            YieldProcessor();
        }
        return SUCCEEDED(hr);
    }

    void shutdown()
    {
        for (auto& entry : inputViews) {
            if (entry.second) entry.second->Release();
        }
        inputViews.clear();
        stagingTexture.reset();
        outputRTV.reset();
        outputView.reset();
        outputTexture.reset();
        processor.reset();
        enumerator.reset();
    }
};

// ---------------------------------------------------------------------------
// image helpers
// ---------------------------------------------------------------------------
bool writePPM(const std::string& path, const std::uint8_t* rgba, int width, int height, int rowPitch, std::string& error)
{
    FILE* file = nullptr;
    if (fopen_s(&file, path.c_str(), "wb") != 0 || !file) {
        error = "cannot open " + path;
        return false;
    }
    fprintf(file, "P6\n%d %d\n255\n", width, height);
    std::vector<std::uint8_t> row(static_cast<std::size_t>(width) * 3);
    for (int y = 0; y < height; ++y) {
        const std::uint8_t* src = rgba + static_cast<std::ptrdiff_t>(rowPitch) * y;
        for (int x = 0; x < width; ++x) {
            row[static_cast<std::size_t>(x) * 3 + 0] = src[x * 4 + 0];
            row[static_cast<std::size_t>(x) * 3 + 1] = src[x * 4 + 1];
            row[static_cast<std::size_t>(x) * 3 + 2] = src[x * 4 + 2];
        }
        fwrite(row.data(), 1, row.size(), file);
    }
    fclose(file);
    return true;
}

struct DiffStats {
    double meanAbs = 0.0;
    int maxAbs = 0;
    double meanAbsChannel[3] = {0.0, 0.0, 0.0};
    int maxAbsChannel[3] = {0, 0, 0};
    double psnr = 0.0;
    bool valid = false;
};

DiffStats compareRGB(
    const std::uint8_t* a,
    int strideA,
    const std::uint8_t* b,
    int strideB,
    int width,
    int height)
{
    DiffStats stats;
    double sum = 0.0;
    double sumSq = 0.0;
    long long count = 0;
    for (int y = 0; y < height; ++y) {
        const std::uint8_t* rowA = a + static_cast<std::ptrdiff_t>(strideA) * y;
        const std::uint8_t* rowB = b + static_cast<std::ptrdiff_t>(strideB) * y;
        for (int x = 0; x < width; ++x) {
            for (int c = 0; c < 3; ++c) {
                const int d = std::abs(static_cast<int>(rowA[x * 4 + c]) - static_cast<int>(rowB[x * 4 + c]));
                sum += d;
                sumSq += static_cast<double>(d) * d;
                stats.meanAbsChannel[c] += d;
                stats.maxAbsChannel[c] = std::max(stats.maxAbsChannel[c], d);
                stats.maxAbs = std::max(stats.maxAbs, d);
                ++count;
            }
        }
    }
    if (count == 0) {
        return stats;
    }
    stats.meanAbs = sum / static_cast<double>(count);
    for (int c = 0; c < 3; ++c) {
        stats.meanAbsChannel[c] /= static_cast<double>(width) * height;
    }
    const double mse = sumSq / static_cast<double>(count);
    stats.psnr = mse <= 0.0 ? 99.0 : 10.0 * std::log10((255.0 * 255.0) / mse);
    stats.valid = true;
    return stats;
}

// ---------------------------------------------------------------------------
// swscale reference conversion
// ---------------------------------------------------------------------------
struct SwsReference {
    SwsContext* context = nullptr;
    int width = 0;
    int height = 0;
    bool bt709_ = false;
    bool fullRange_ = false;
    std::vector<std::uint8_t> rgba;

    ~SwsReference() { release(); }

    void release()
    {
        if (context) {
            sws_freeContext(context);
            context = nullptr;
        }
        rgba.clear();
    }

    // matrix/range selectable reference: bt709 selects BT.709 coefficients,
    // otherwise BT.601; fullRange selects full-range (JPEG) input, otherwise
    // limited (MPEG) input. Output is always full-range 8-bit RGB.
    bool convertRange(
        AVFrame* frame,
        int outputWidth,
        int outputHeight,
        bool bt709,
        bool fullRange,
        std::string& error)
    {
        const int inputWidth = frame->width;
        const int inputHeight = frame->height;
        auto inputFormat = static_cast<AVPixelFormat>(frame->format);
        if (inputFormat == AV_PIX_FMT_D3D11) {
            error = "cannot sws_scale a D3D11 hardware frame";
            return false;
        }
        if (!context || width != outputWidth || height != outputHeight || bt709_ != bt709 || fullRange_ != fullRange) {
            release();
            context = sws_getContext(
                inputWidth,
                inputHeight,
                inputFormat,
                outputWidth,
                outputHeight,
                AV_PIX_FMT_RGBA,
                SWS_BILINEAR,
                nullptr,
                nullptr,
                nullptr);
            if (!context) {
                error = "sws_getContext failed";
                return false;
            }
            width = outputWidth;
            height = outputHeight;
            bt709_ = bt709;
            fullRange_ = fullRange;
            const int* coefficients = sws_getCoefficients(bt709 ? SWS_CS_ITU709 : SWS_CS_ITU601);
            // libswscale range flags: 1 = JPEG/full, 0 = MPEG/limited
            // (see libswscale/swscale.h sws_setColorspaceDetails docs).
            sws_setColorspaceDetails(
                context,
                coefficients,
                fullRange ? 1 : 0, // src range: 1 = full (JPEG), 0 = limited (MPEG)
                coefficients,
                1,                 // dst range: 1 = full RGB output
                0,
                1 << 16,
                1 << 16);
        }
        rgba.resize(static_cast<std::size_t>(outputWidth) * outputHeight * 4);
        std::uint8_t* destination[4] = {rgba.data(), nullptr, nullptr, nullptr};
        int destinationStride[4] = {outputWidth * 4, 0, 0, 0};
        const int converted = sws_scale(
            context, frame->data, frame->linesize, 0, inputHeight, destination, destinationStride);
        if (converted <= 0) {
            error = "sws_scale failed";
            return false;
        }
        return true;
    }

    // Legacy helper used by the first probe pass: BT.709 limited -> full RGB, or
    // the swscale defaults when false.
    bool convert(AVFrame* frame, int outputWidth, int outputHeight, bool bt709LimitedToFull, std::string& error)
    {
        return convertRange(frame, outputWidth, outputHeight, bt709LimitedToFull, false, error);
    }
};

// ---------------------------------------------------------------------------
// misc
// ---------------------------------------------------------------------------
struct Options {
    std::string video;
    std::string outDir = "spike/out";
    int frames = 180;
    bool swBench = false;
    bool capsOnly = false;
    bool debugLayer = false;
    bool compare = true;
    bool disableCompareFlag = false;
    bool experiments = false;
    bool multithread = false;
    // Seek isolation test.
    bool seekTest = false;
    bool seekMtProtect = true;
    bool seekSoftware = false;
    int seekDecoders = 1;
    int seekHwFrames = 0;
    int seekPreFrames = 60;
    double seekSeconds = 1.5;
    int seekMode = 0;
    int seekRepeats = 1;
    bool avDebug = false;
    bool seekCorrectness = false;
    int windowFrames = 3;
};

struct TimingAccumulator {
    double sum = 0.0;
    double minMs = 1e30;
    double maxMs = 0.0;
    int count = 0;

    void add(double ms)
    {
        sum += ms;
        minMs = std::min(minMs, ms);
        maxMs = std::max(maxMs, ms);
        ++count;
    }
    double avg() const { return count ? sum / count : 0.0; }
};

using FrameTimePoint = Clock::time_point;
inline double msSince(FrameTimePoint start)
{
    return std::chrono::duration_cast<Ms>(Clock::now() - start).count();
}

// ---------------------------------------------------------------------------
// caps reporting
// ---------------------------------------------------------------------------
void reportCodecHwConfigs(const char* codecName)
{
    const AVCodec* codec = avcodec_find_decoder_by_name(codecName);
    if (!codec) {
        WARN("libavcodec decoder \"%s\" not found", codecName);
        return;
    }
    LOG("libavcodec hw configs for %s:", codecName);
    for (int index = 0;; ++index) {
        const AVCodecHWConfig* config = avcodec_get_hw_config(codec, index);
        if (!config) break;
        const char* deviceName = config->device_type != AV_HWDEVICE_TYPE_NONE
            ? av_hwdevice_get_type_name(config->device_type)
            : "(none)";
        LOG("   hw[%d] device=%s methods=0x%X pix_fmt=%s",
            index,
            deviceName,
            config->methods,
            config->pix_fmt != AV_PIX_FMT_NONE ? av_get_pix_fmt_name(config->pix_fmt) : "(none)");
    }
}

void reportVideoDeviceCaps(D3DContext& d3d)
{
    UINT profileCount = d3d.videoDevice->GetVideoDecoderProfileCount();
    LOG("D3D11 video decoder profiles: %u", profileCount);
    bool h264Nv12 = false;
    bool h264P010 = false;
    bool hevcMainNv12 = false;
    bool hevcMainP010 = false;
    bool hevcMain10P010 = false;
    for (UINT index = 0; index < profileCount; ++index) {
        GUID guid{};
        if (FAILED(d3d.videoDevice->GetVideoDecoderProfile(index, &guid))) continue;
        BOOL nv12 = FALSE;
        BOOL p010 = FALSE;
        d3d.videoDevice->CheckVideoDecoderFormat(&guid, DXGI_FORMAT_NV12, &nv12);
        d3d.videoDevice->CheckVideoDecoderFormat(&guid, DXGI_FORMAT_P010, &p010);
        LOG("   profile[%u] %-18s %s NV12=%s P010=%s",
            index,
            profileName(guid),
            formatGUID(guid).c_str(),
            nv12 ? "yes" : "no",
            p010 ? "yes" : "no");
        if (IsEqualGUID(guid, kH264VldNoFgt)) {
            h264Nv12 = nv12 != FALSE;
            h264P010 = p010 != FALSE;
        }
        if (IsEqualGUID(guid, kHevcVldMain)) {
            hevcMainNv12 = nv12 != FALSE;
            hevcMainP010 = p010 != FALSE;
        }
        if (IsEqualGUID(guid, kHevcVldMain10)) {
            hevcMain10P010 = p010 != FALSE;
        }
    }
    RESULT("vp_decode_h264_nv12=%s", h264Nv12 ? "yes" : "no");
    RESULT("vp_decode_h264_p010=%s", h264P010 ? "yes" : "no");
    RESULT("vp_decode_hevc_main_nv12=%s", hevcMainNv12 ? "yes" : "no");
    RESULT("vp_decode_hevc_main_p010=%s", hevcMainP010 ? "yes" : "no");
    RESULT("vp_decode_hevc_main10_p010=%s", hevcMain10P010 ? "yes" : "no");
}

void reportProcessorCaps(D3DContext& d3d, int inputWidth, int inputHeight, int outputWidth, int outputHeight)
{
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
    desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    desc.InputFrameRate.Numerator = 60;
    desc.InputFrameRate.Denominator = 1;
    desc.InputWidth = static_cast<UINT>(inputWidth);
    desc.InputHeight = static_cast<UINT>(inputHeight);
    desc.OutputFrameRate.Numerator = 60;
    desc.OutputFrameRate.Denominator = 1;
    desc.OutputWidth = static_cast<UINT>(outputWidth);
    desc.OutputHeight = static_cast<UINT>(outputHeight);
    desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

    ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
    HRESULT hr = d3d.videoDevice->CreateVideoProcessorEnumerator(&desc, enumerator.put());
    if (FAILED(hr)) {
        FAIL("CreateVideoProcessorEnumerator(%dx%d -> %dx%d) failed hr=0x%08lX",
             inputWidth, inputHeight, outputWidth, outputHeight, static_cast<unsigned long>(hr));
        RESULT("vp_processor_created=no");
        return;
    }
    RESULT("vp_processor_created=yes");

    const DXGI_FORMAT inputFormats[] = {DXGI_FORMAT_NV12, DXGI_FORMAT_P010, DXGI_FORMAT_P016, DXGI_FORMAT_420_OPAQUE};
    for (DXGI_FORMAT format : inputFormats) {
        UINT support = 0;
        hr = enumerator->CheckVideoProcessorFormat(format, &support);
        RESULT("vp_input_format %-12s support=0x%X (%s%s%s)",
            dxgiFormatName(format),
            support,
            (support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT) ? "input " : "",
            (support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT) ? "output " : "",
            support == 0 ? "none" : "");
    }
    const DXGI_FORMAT outputFormats[] = {
        DXGI_FORMAT_R8G8B8A8_UNORM,
        DXGI_FORMAT_B8G8R8A8_UNORM,
        DXGI_FORMAT_R10G10B10A2_UNORM,
        DXGI_FORMAT_R16G16B16A16_FLOAT,
        DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
    };
    for (DXGI_FORMAT format : outputFormats) {
        UINT support = 0;
        enumerator->CheckVideoProcessorFormat(format, &support);
        RESULT("vp_output_format %-20s support=0x%X (%s)",
            dxgiFormatName(format) == std::string("OTHER") ? "other" : dxgiFormatName(format),
            support,
            (support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT) ? "output" : "not-output");
    }

    D3D11_VIDEO_PROCESSOR_CAPS caps{};
    if (SUCCEEDED(enumerator->GetVideoProcessorCaps(&caps))) {
        LOG("VP caps: DeviceCaps=0x%X FeatureCaps=0x%X FilterCaps=0x%X InputFormatCaps=0x%X AutoStreamCaps=0x%X StereoCaps=0x%X RateConversionCapsCount=%u MaxInputStreams=%u MaxStreamStates=%u",
            caps.DeviceCaps, caps.FeatureCaps, caps.FilterCaps, caps.InputFormatCaps,
            caps.AutoStreamCaps, caps.StereoCaps, caps.RateConversionCapsCount,
            caps.MaxInputStreams, caps.MaxStreamStates);
        for (UINT index = 0; index < caps.RateConversionCapsCount; ++index) {
            D3D11_VIDEO_PROCESSOR_RATE_CONVERSION_CAPS rateCaps{};
            if (SUCCEEDED(enumerator->GetVideoProcessorRateConversionCaps(index, &rateCaps))) {
                LOG("   rateCaps[%u]: PastFrames=%u FutureFrames=%u ProcessorCaps=0x%X ITelecineCaps=0x%X CustomRateCount=%u",
                    index, rateCaps.PastFrames, rateCaps.FutureFrames, rateCaps.ProcessorCaps,
                    rateCaps.ITelecineCaps, rateCaps.CustomRateCount);
            }
        }
    }

    // Output-view creation matrix: surface-like textures (RTV|SRV), MSAA rejection.
    struct OutputViewTest {
        const char* name;
        DXGI_FORMAT format;
        UINT sampleCount;
        UINT bindFlags;
        bool expectSuccess;
    };
    const OutputViewTest tests[] = {
        {"RGBA8 RTV|SRV", DXGI_FORMAT_R8G8B8A8_UNORM, 1, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, true},
        {"RGBA8 RTV only", DXGI_FORMAT_R8G8B8A8_UNORM, 1, D3D11_BIND_RENDER_TARGET, true},
        {"BGRA8 RTV|SRV", DXGI_FORMAT_B8G8R8A8_UNORM, 1, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, true},
        {"R10G10B10A2 RTV|SRV", DXGI_FORMAT_R10G10B10A2_UNORM, 1, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, true},
        {"RGBA8 MSAA2 RTV", DXGI_FORMAT_R8G8B8A8_UNORM, 2, D3D11_BIND_RENDER_TARGET, false},
    };
    for (const OutputViewTest& test : tests) {
        D3D11_TEXTURE2D_DESC textureDesc{};
        textureDesc.Width = static_cast<UINT>(outputWidth);
        textureDesc.Height = static_cast<UINT>(outputHeight);
        textureDesc.MipLevels = 1;
        textureDesc.ArraySize = 1;
        textureDesc.Format = test.format;
        textureDesc.SampleDesc.Count = test.sampleCount;
        textureDesc.Usage = D3D11_USAGE_DEFAULT;
        textureDesc.BindFlags = test.bindFlags;
        ComPtr<ID3D11Texture2D> texture;
        HRESULT textureHr = d3d.device->CreateTexture2D(&textureDesc, nullptr, texture.put());
        HRESULT viewHr = E_FAIL;
        if (SUCCEEDED(textureHr)) {
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC viewDesc{};
            viewDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            viewDesc.Texture2D.MipSlice = 0;
            ComPtr<ID3D11VideoProcessorOutputView> view;
            viewHr = d3d.videoDevice->CreateVideoProcessorOutputView(texture.get(), enumerator.get(), &viewDesc, view.put());
        }
        RESULT("vp_output_view %-22s %s (textureHr=0x%08lX viewHr=0x%08lX, expected %s)",
            test.name,
            SUCCEEDED(viewHr) ? "created" : "FAILED",
            static_cast<unsigned long>(textureHr),
            static_cast<unsigned long>(viewHr),
            test.expectSuccess ? "success" : "failure");
    }
}

// ---------------------------------------------------------------------------
// H.273 -> DXGI color space mapping used for the ID3D11VideoContext1 path.
// The legacy D3D11_VIDEO_PROCESSOR_COLOR_SPACE is a DXVA-HD SD/HD boolean style
// struct; the AMD Vega 8 driver does not apply its matrix bit (verified by
// experiment), so the production backend must use VideoContext1.
// ---------------------------------------------------------------------------
struct FrameColorSpace {
    DXGI_COLOR_SPACE_TYPE input = DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
    DXGI_COLOR_SPACE_TYPE output = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    bool hdr = false;
    bool bt709 = true;
    bool fullRange = false;
};

FrameColorSpace mapFrameColorSpace(const AVFrame* frame)
{
    FrameColorSpace result;
    const bool highDefinition = frame->height > 576;
    AVColorSpace matrix = frame->colorspace;
    if (matrix == AVCOL_SPC_UNSPECIFIED || matrix == AVCOL_SPC_RESERVED || matrix == AVCOL_SPC_NB) {
        matrix = highDefinition ? AVCOL_SPC_BT709 : AVCOL_SPC_BT470BG;
    }
    result.bt709 = matrix == AVCOL_SPC_BT709;
    const bool p2020 = matrix == AVCOL_SPC_BT2020_NCL || matrix == AVCOL_SPC_BT2020_CL;
    result.fullRange = frame->color_range == AVCOL_RANGE_JPEG;
    result.hdr = frame->color_trc == AVCOL_TRC_SMPTE2084
        || frame->color_trc == AVCOL_TRC_ARIB_STD_B67
        || frame->color_trc == AVCOL_TRC_SMPTE428;
    if (p2020) {
        result.input = result.fullRange
            ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020
            : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020;
    } else if (result.bt709) {
        result.input = result.fullRange
            ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709
            : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
    } else {
        result.input = result.fullRange
            ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601
            : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601;
    }
    return result;
}

const char* colorSpaceName(DXGI_COLOR_SPACE_TYPE space)
{
    switch (space) {
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709: return "YUV STUDIO P709";
    case DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709: return "YUV FULL P709";
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601: return "YUV STUDIO P601";
    case DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601: return "YUV FULL P601";
    case DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020: return "YUV STUDIO P2020";
    case DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P2020: return "YUV FULL P2020";
    case DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709: return "RGB FULL P709";
    case DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709: return "RGB FULL G10 P709";
    default: return "other";
    }
}

// ---------------------------------------------------------------------------
// Phase 1b: directed experiments (colour-space knobs, output placement knobs)
//
// The first probe run showed the NV12->RGB conversion matching a BT.601-limited
// reference regardless of VideoProcessorSetStreamColorSpace/OutputColorSpace,
// and the output target rectangle having no visible effect. These experiments
// isolate exactly which ID3D11VideoContext state actually reaches the AMD Vega 8
// driver, so the production backend can be written against real behaviour.
// ---------------------------------------------------------------------------
struct ExpOutput {
    D3DContext* d3d = nullptr;
    ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
    ComPtr<ID3D11VideoProcessor> processor;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11VideoProcessorOutputView> view;
    ComPtr<ID3D11RenderTargetView> rtv;
    ComPtr<ID3D11Texture2D> staging;
    UINT width = 0;
    UINT height = 0;
    std::vector<std::uint8_t> pixels;

    bool createProcessor(
        D3DContext& owner,
        int inputWidth,
        int inputHeight,
        UINT outputWidth,
        UINT outputHeight,
        D3D11_VIDEO_USAGE usage,
        std::string& error)
    {
        d3d = &owner;
        width = outputWidth;
        height = outputHeight;
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
        desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        desc.InputFrameRate.Numerator = 60;
        desc.InputFrameRate.Denominator = 1;
        desc.InputWidth = static_cast<UINT>(inputWidth);
        desc.InputHeight = static_cast<UINT>(inputHeight);
        desc.OutputFrameRate = desc.InputFrameRate;
        desc.OutputWidth = outputWidth;
        desc.OutputHeight = outputHeight;
        desc.Usage = usage;
        HRESULT hr = d3d->videoDevice->CreateVideoProcessorEnumerator(&desc, enumerator.put());
        if (FAILED(hr)) {
            error = "exp CreateVideoProcessorEnumerator failed";
            return false;
        }
        hr = d3d->videoDevice->CreateVideoProcessor(enumerator.get(), 0, processor.put());
        if (FAILED(hr)) {
            error = "exp CreateVideoProcessor failed";
            return false;
        }
        RECT sourceRect{0, 0, static_cast<LONG>(inputWidth), static_cast<LONG>(inputHeight)};
        d3d->videoContext->VideoProcessorSetStreamSourceRect(processor.get(), 0, TRUE, &sourceRect);
        d3d->videoContext->VideoProcessorSetStreamFrameFormat(processor.get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        return true;
    }

    bool createOutput(std::string& error)
    {
        D3D11_TEXTURE2D_DESC textureDesc{};
        textureDesc.Width = width;
        textureDesc.Height = height;
        textureDesc.MipLevels = 1;
        textureDesc.ArraySize = 1;
        textureDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        textureDesc.SampleDesc.Count = 1;
        textureDesc.Usage = D3D11_USAGE_DEFAULT;
        textureDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        HRESULT hr = d3d->device->CreateTexture2D(&textureDesc, nullptr, texture.put());
        if (FAILED(hr)) {
            error = "exp CreateTexture2D failed";
            return false;
        }
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC viewDesc{};
        viewDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        viewDesc.Texture2D.MipSlice = 0;
        hr = d3d->videoDevice->CreateVideoProcessorOutputView(texture.get(), enumerator.get(), &viewDesc, view.put());
        if (FAILED(hr)) {
            error = "exp CreateVideoProcessorOutputView failed";
            return false;
        }
        hr = d3d->device->CreateRenderTargetView(texture.get(), nullptr, rtv.put());
        if (FAILED(hr)) {
            error = "exp CreateRenderTargetView failed";
            return false;
        }
        D3D11_TEXTURE2D_DESC stagingDesc = textureDesc;
        stagingDesc.Usage = D3D11_USAGE_STAGING;
        stagingDesc.BindFlags = 0;
        stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        hr = d3d->device->CreateTexture2D(&stagingDesc, nullptr, staging.put());
        if (FAILED(hr)) {
            error = "exp CreateTexture2D(staging) failed";
            return false;
        }
        return true;
    }

    void applyColor(int mode)
    {
        ID3D11VideoProcessor* p = processor.get();
        ID3D11VideoContext* vc = d3d->videoContext.get();
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE in{};
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE out{};
        bool setInput = false;
        bool setOutput = false;
        switch (mode) {
        case 0: // driver defaults, no calls at all
            break;
        case 1: // stream BT.601 limited -> output full RGB
            in.YCbCr_Matrix = 0;
            in.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
            setInput = true;
            out.RGB_Range = 0;
            out.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
            setOutput = true;
            break;
        case 2: // stream BT.709 limited -> output full RGB
            in.YCbCr_Matrix = 1;
            in.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
            setInput = true;
            out.RGB_Range = 0;
            out.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
            setOutput = true;
            break;
        case 3: // stream BT.709 full range -> output full RGB
            in.YCbCr_Matrix = 1;
            in.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
            setInput = true;
            out.RGB_Range = 0;
            out.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
            setOutput = true;
            break;
        case 4: // stream BT.709 limited -> output LIMITED RGB
            in.YCbCr_Matrix = 1;
            in.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
            setInput = true;
            out.RGB_Range = 1;
            out.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
            setOutput = true;
            break;
        case 5: // Usage = video processing on both ends
            in.Usage = 1;
            in.YCbCr_Matrix = 1;
            in.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
            setInput = true;
            out.Usage = 1;
            out.RGB_Range = 0;
            out.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
            setOutput = true;
            break;
        case 6: // input call only: matrix 709, nominal range 0_255
            in.YCbCr_Matrix = 1;
            in.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
            setInput = true;
            break;
        case 7: // input call only: matrix 709, nominal range 16_235
            in.YCbCr_Matrix = 1;
            in.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
            setInput = true;
            break;
        case 8: // output call only: full RGB, 0_255 nominal
            out.RGB_Range = 0;
            out.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
            setOutput = true;
            break;
        default:
            break;
        }
        if (setInput) {
            vc->VideoProcessorSetStreamColorSpace(p, 0, &in);
        }
        if (setOutput) {
            vc->VideoProcessorSetOutputColorSpace(p, &out);
        }
    }

    // ID3D11VideoContext1 path: DXGI_COLOR_SPACE_TYPE selects exact matrix/range.
    // Note: the VideoContext1 colour-space setters return void (not HRESULT), so
    // a driver that silently ignores them cannot be detected; only pixel probes.
    struct ColorCallResult {
        bool streamCalled = false;
        bool outputCalled = false;
    };

    ColorCallResult applyColor1(DXGI_COLOR_SPACE_TYPE input, DXGI_COLOR_SPACE_TYPE output)
    {
        ColorCallResult result;
        if (!d3d || !d3d->videoContext1 || !processor) {
            return result;
        }
        d3d->videoContext1->VideoProcessorSetStreamColorSpace1(processor.get(), 0, input);
        d3d->videoContext1->VideoProcessorSetOutputColorSpace1(processor.get(), output);
        result.streamCalled = true;
        result.outputCalled = true;
        return result;
    }

    ColorCallResult applyStreamColorSpace1(DXGI_COLOR_SPACE_TYPE input)
    {
        ColorCallResult result;
        if (!d3d || !d3d->videoContext1 || !processor) {
            return result;
        }
        d3d->videoContext1->VideoProcessorSetStreamColorSpace1(processor.get(), 0, input);
        result.streamCalled = true;
        return result;
    }

    // mode: 1 = stream dest rect only, 2 = output target rect only,
    //       3 = output target rect + local stream dest rect, 4 = explicit full dest.
    void applyPlacement(int mode, RECT destination)
    {
        ID3D11VideoProcessor* p = processor.get();
        ID3D11VideoContext* vc = d3d->videoContext.get();
        vc->VideoProcessorSetOutputTargetRect(p, FALSE, nullptr);
        vc->VideoProcessorSetStreamDestRect(p, 0, FALSE, nullptr);
        switch (mode) {
        case 1:
            vc->VideoProcessorSetStreamDestRect(p, 0, TRUE, &destination);
            break;
        case 2:
            vc->VideoProcessorSetOutputTargetRect(p, TRUE, &destination);
            break;
        case 3: {
            RECT local{0, 0, destination.right - destination.left, destination.bottom - destination.top};
            vc->VideoProcessorSetOutputTargetRect(p, TRUE, &destination);
            vc->VideoProcessorSetStreamDestRect(p, 0, TRUE, &local);
            break;
        }
        case 4: {
            RECT full{0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
            vc->VideoProcessorSetStreamDestRect(p, 0, TRUE, &full);
            break;
        }
        default:
            break;
        }
    }

    void clear(float r, float g, float b, float a)
    {
        const float color[4] = {r, g, b, a};
        d3d->context->ClearRenderTargetView(rtv.get(), color);
    }

    bool blit(ID3D11Texture2D* inputTexture, std::intptr_t slice, std::string& error)
    {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputViewDesc{};
        inputViewDesc.FourCC = 0;
        inputViewDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        inputViewDesc.Texture2D.MipSlice = 0;
        inputViewDesc.Texture2D.ArraySlice = static_cast<UINT>(slice);
        ComPtr<ID3D11VideoProcessorInputView> inputView;
        HRESULT hr = d3d->videoDevice->CreateVideoProcessorInputView(
            inputTexture, enumerator.get(), &inputViewDesc, inputView.put());
        if (FAILED(hr)) {
            error = "exp CreateVideoProcessorInputView failed";
            return false;
        }
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.OutputIndex = 0;
        stream.InputFrameOrField = 0;
        stream.pInputSurface = inputView.get();
        hr = d3d->videoContext->VideoProcessorBlt(processor.get(), view.get(), 0, 1, &stream);
        if (FAILED(hr)) {
            error = "exp VideoProcessorBlt failed";
            return false;
        }
        return true;
    }

    bool readback(std::string& error)
    {
        d3d->context->CopyResource(staging.get(), texture.get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        HRESULT hr = d3d->context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped);
        if (FAILED(hr)) {
            error = "exp Map failed";
            return false;
        }
        const std::size_t rowBytes = static_cast<std::size_t>(width) * 4;
        pixels.resize(rowBytes * height);
        for (UINT y = 0; y < height; ++y) {
            memcpy(pixels.data() + rowBytes * y,
                   static_cast<const std::uint8_t*>(mapped.pData) + static_cast<std::size_t>(mapped.RowPitch) * y,
                   rowBytes);
        }
        d3d->context->Unmap(staging.get(), 0);
        return true;
    }
};

struct RegionAnalysis {
    int outsideChangedPixels = 0;
    int insideMagentaPixels = 0;
    DiffStats insideVs601{};
    DiffStats insideVs709{};
    DiffStats wholeVs601{};
    DiffStats wholeVs709{};
};

RegionAnalysis analyzePlacement(
    const std::vector<std::uint8_t>& pixels,
    int width,
    int height,
    RECT destination,
    const std::vector<std::uint8_t>& reference601,
    const std::vector<std::uint8_t>& reference709,
    int referenceWidth,
    int referenceHeight)
{
    RegionAnalysis analysis;
    auto isMagenta = [](const std::uint8_t* p) {
        return p[0] == 255 && p[1] == 0 && p[2] == 255;
    };
    for (int y = 0; y < height; ++y) {
        const std::uint8_t* row = pixels.data() + static_cast<std::size_t>(y) * width * 4;
        for (int x = 0; x < width; ++x) {
            const bool inside = x >= destination.left && x < destination.right && y >= destination.top && y < destination.bottom;
            if (inside) {
                if (isMagenta(row + x * 4)) {
                    ++analysis.insideMagentaPixels;
                }
            } else if (!isMagenta(row + x * 4)) {
                ++analysis.outsideChangedPixels;
            }
        }
    }
    const int regionWidth = referenceWidth;
    const int regionHeight = referenceHeight;
    if (regionWidth > 0 && regionHeight > 0) {
        std::vector<std::uint8_t> region(static_cast<std::size_t>(regionWidth) * regionHeight * 4);
        for (int y = 0; y < regionHeight; ++y) {
            memcpy(region.data() + static_cast<std::size_t>(y) * regionWidth * 4,
                   pixels.data() + static_cast<std::size_t>(y + destination.top) * width * 4 + destination.left * 4,
                   static_cast<std::size_t>(regionWidth) * 4);
        }
        analysis.insideVs601 = compareRGB(region.data(), regionWidth * 4, reference601.data(), regionWidth * 4, regionWidth, regionHeight);
        analysis.insideVs709 = compareRGB(region.data(), regionWidth * 4, reference709.data(), regionWidth * 4, regionWidth, regionHeight);
    }
    analysis.wholeVs601 = compareRGB(pixels.data(), width * 4, reference601.data(), width * 4, width, height);
    analysis.wholeVs709 = compareRGB(pixels.data(), width * 4, reference709.data(), width * 4, width, height);
    return analysis;
}

void runExperiments(D3DContext& d3d, const std::string& videoPath, const std::string& outDir)
{
    LOG("--- directed experiments (colour space / placement) ---");
    std::string error;
    AvDecoder hardware;
    AvDecoder software;
    if (!hardware.open(videoPath, d3d.device.get(), d3d.context.get(), true, error)) {
        FAIL("experiments: hw decoder open failed: %s", error.c_str());
        return;
    }
    if (!software.open(videoPath, nullptr, nullptr, false, error)) {
        FAIL("experiments: sw decoder open failed: %s", error.c_str());
        return;
    }
    const int targetFrame = 30;
    int hardwareIndex = -1;
    int softwareIndex = -1;
    while (hardwareIndex < targetFrame) {
        if (hardware.next(error) != 1) {
            FAIL("experiments: hw decode failed: %s", error.c_str());
            return;
        }
        ++hardwareIndex;
    }
    while (softwareIndex < targetFrame) {
        if (software.next(error) != 1) {
            FAIL("experiments: sw decode failed: %s", error.c_str());
            return;
        }
        ++softwareIndex;
    }
    AVFrame* frame = hardware.frame;
    if (frame->format != AV_PIX_FMT_D3D11) {
        FAIL("experiments: not a hardware frame");
        return;
    }
    auto* inputTexture = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
    const auto slice = reinterpret_cast<std::intptr_t>(frame->data[1]);
    const int width = hardware.width();
    const int height = hardware.height();
    const int scaledWidth = width * 2 / 3;
    const int scaledHeight = height * 2 / 3;

    SwsReference reference601;
    SwsReference reference709;
    SwsReference scaledReference601;
    SwsReference scaledReference709;
    if (!reference601.convert(software.frame, width, height, false, error) ||
        !reference709.convert(software.frame, width, height, true, error) ||
        !scaledReference601.convert(software.frame, scaledWidth, scaledHeight, false, error) ||
        !scaledReference709.convert(software.frame, scaledWidth, scaledHeight, true, error)) {
        FAIL("experiments: sws references failed: %s", error.c_str());
        return;
    }
    const std::vector<std::uint8_t> full601(reference601.rgba.begin(), reference601.rgba.end());
    const std::vector<std::uint8_t> full709(reference709.rgba.begin(), reference709.rgba.end());
    const std::vector<std::uint8_t> scaled601(scaledReference601.rgba.begin(), scaledReference601.rgba.end());
    const std::vector<std::uint8_t> scaled709(scaledReference709.rgba.begin(), scaledReference709.rgba.end());
    (void)outDir;

    auto newOutput = [&](D3D11_VIDEO_USAGE usage, ExpOutput& output, bool createImmediately) {
        if (!output.createProcessor(d3d, width, height, static_cast<UINT>(width), static_cast<UINT>(height), usage, error)) {
            FAIL("experiments: createProcessor failed: %s", error.c_str());
            return false;
        }
        if (createImmediately && !output.createOutput(error)) {
            FAIL("experiments: createOutput failed: %s", error.c_str());
            return false;
        }
        return true;
    };

    // Sanity: clear + readback path works.
    {
        ExpOutput output;
        if (newOutput(D3D11_VIDEO_USAGE_PLAYBACK_NORMAL, output, true)) {
            output.clear(1.0f, 0.0f, 1.0f, 1.0f);
            if (output.readback(error)) {
                int nonMagenta = 0;
                for (UINT i = 0; i < output.width * output.height; ++i) {
                    const std::uint8_t* p = output.pixels.data() + static_cast<std::size_t>(i) * 4;
                    if (!(p[0] == 255 && p[1] == 0 && p[2] == 255)) ++nonMagenta;
                }
                LOG("sanity clear+readback: %dx%d non-magenta pixels=%d (expect 0)", width, height, nonMagenta);
            } else {
                FAIL("sanity readback failed: %s", error.c_str());
            }
        }
    }

    // Colour-space variants: which knob actually changes the conversion?
    for (int mode = 0; mode < 6; ++mode) {
        ExpOutput output;
        if (!newOutput(D3D11_VIDEO_USAGE_PLAYBACK_NORMAL, output, true)) break;
        output.applyColor(mode);
        if (!output.blit(inputTexture, slice, error)) {
            FAIL("experiments: colour mode %d blit failed: %s", mode, error.c_str());
            continue;
        }
        if (!output.readback(error)) {
            FAIL("experiments: colour mode %d readback failed: %s", mode, error.c_str());
            continue;
        }
        const DiffStats vs601 = compareRGB(output.pixels.data(), width * 4, full601.data(), width * 4, width, height);
        const DiffStats vs709 = compareRGB(output.pixels.data(), width * 4, full709.data(), width * 4, width, height);
        LOG("colour mode=%d (0=default 1=601lim 2=709lim 3=709full 4=709lim->RGBlim 5=usage=video): vs601=%.2f/%d vs709=%.2f/%d",
            mode, vs601.meanAbs, vs601.maxAbs, vs709.meanAbs, vs709.maxAbs);
        RESULT("exp_color mode=%d mean_vs601=%.2f mean_vs709=%.2f", mode, vs601.meanAbs, vs709.meanAbs);
    }

    // Colour applied before output-view creation (state ordering variant).
    {
        ExpOutput output;
        if (newOutput(D3D11_VIDEO_USAGE_PLAYBACK_NORMAL, output, false)) {
            output.applyColor(2);
            if (output.createOutput(error) && output.blit(inputTexture, slice, error) && output.readback(error)) {
                const DiffStats vs601 = compareRGB(output.pixels.data(), width * 4, full601.data(), width * 4, width, height);
                const DiffStats vs709 = compareRGB(output.pixels.data(), width * 4, full709.data(), width * 4, width, height);
                LOG("colour mode=2 set before output-view creation: vs601=%.2f vs709=%.2f", vs601.meanAbs, vs709.meanAbs);
                RESULT("exp_color_order mean_vs601=%.2f mean_vs709=%.2f", vs601.meanAbs, vs709.meanAbs);
            } else {
                FAIL("colour order experiment failed: %s", error.c_str());
            }
        }
    }

    // Usage mode: does OPTIMAL_QUALITY change colour handling?
    for (int usageIndex = 0; usageIndex < 2; ++usageIndex) {
        const D3D11_VIDEO_USAGE usage = usageIndex == 0
            ? D3D11_VIDEO_USAGE_PLAYBACK_NORMAL
            : D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;
        for (int mode = 0; mode < 2; ++mode) {
            const int colourMode = mode == 0 ? 0 : 2;
            ExpOutput output;
            if (!newOutput(usage, output, true)) continue;
            output.applyColor(colourMode);
            if (!output.blit(inputTexture, slice, error) || !output.readback(error)) {
                FAIL("experiments: usage experiment (%d,%d) failed: %s", usageIndex, colourMode, error.c_str());
                continue;
            }
            const DiffStats vs601 = compareRGB(output.pixels.data(), width * 4, full601.data(), width * 4, width, height);
            const DiffStats vs709 = compareRGB(output.pixels.data(), width * 4, full709.data(), width * 4, width, height);
            LOG("usage=%s colour=%d: vs601=%.2f vs709=%.2f",
                usageIndex == 0 ? "PLAYBACK_NORMAL" : "OPTIMAL_QUALITY", colourMode,
                vs601.meanAbs, vs709.meanAbs);
            RESULT("exp_usage usage=%d colour=%d mean_vs601=%.2f mean_vs709=%.2f",
                usageIndex, colourMode, vs601.meanAbs, vs709.meanAbs);
        }
    }

    // Placement variants: where does the video land inside a 1920x1080 canvas?
    RECT destination{160, 90, 160 + scaledWidth, 90 + scaledHeight};
    for (int placement = 1; placement <= 4; ++placement) {
        ExpOutput output;
        if (!newOutput(D3D11_VIDEO_USAGE_PLAYBACK_NORMAL, output, true)) break;
        output.applyColor(2);
        output.applyPlacement(placement, destination);
        output.clear(1.0f, 0.0f, 1.0f, 1.0f);
        if (!output.blit(inputTexture, slice, error)) {
            FAIL("experiments: placement %d blit failed: %s", placement, error.c_str());
            continue;
        }
        if (!output.readback(error)) {
            FAIL("experiments: placement %d readback failed: %s", placement, error.c_str());
            continue;
        }
        const RegionAnalysis analysis = analyzePlacement(
            output.pixels, width, height, destination, scaled601, scaled709, scaledWidth, scaledHeight);
        LOG("placement mode=%d (1=streamDest 2=outTarget 3=outTarget+localDest 4=fullDest): outsideChanged=%d insideMagenta=%d inside_vs601=%.2f inside_vs709=%.2f",
            placement, analysis.outsideChangedPixels, analysis.insideMagentaPixels,
            analysis.insideVs601.meanAbs, analysis.insideVs709.meanAbs);
        RESULT("exp_placement mode=%d outside_changed=%d inside_magenta=%d inside_vs601=%.2f inside_vs709=%.2f",
            placement, analysis.outsideChangedPixels, analysis.insideMagentaPixels,
            analysis.insideVs601.meanAbs, analysis.insideVs709.meanAbs);
    }

    // Source-rect handling: crop 1080 display lines out of the 1088-tall surface.
    for (int sourceRect = 1; sourceRect >= 0; --sourceRect) {
        ExpOutput output;
        if (!newOutput(D3D11_VIDEO_USAGE_PLAYBACK_NORMAL, output, true)) break;
        output.applyColor(2);
        if (!sourceRect) {
            d3d.videoContext->VideoProcessorSetStreamSourceRect(output.processor.get(), 0, FALSE, nullptr);
        }
        if (!output.blit(inputTexture, slice, error) || !output.readback(error)) {
            FAIL("experiments: source-rect=%d failed: %s", sourceRect, error.c_str());
            continue;
        }
        const DiffStats vs601 = compareRGB(output.pixels.data(), width * 4, full601.data(), width * 4, width, height);
        const DiffStats vs709 = compareRGB(output.pixels.data(), width * 4, full709.data(), width * 4, width, height);
        LOG("sourceRect=%s: vs601=%.2f vs709=%.2f", sourceRect ? "enabled" : "disabled", vs601.meanAbs, vs709.meanAbs);
        RESULT("exp_source_rect enabled=%d mean_vs601=%.2f mean_vs709=%.2f", sourceRect, vs601.meanAbs, vs709.meanAbs);
    }
}

// ---------------------------------------------------------------------------
// Colour correctness / scaling quality using the production colour path
// (ID3D11VideoContext1 + DXGI_COLOR_SPACE_TYPE), validated against libswscale
// with the same matrix/range.
// ---------------------------------------------------------------------------
bool decodePairToFrame(AvDecoder& hardware, AvDecoder& software, int frameIndex, std::string& error)
{
    int hardwareIndex = -1;
    int softwareIndex = -1;
    while (hardwareIndex < frameIndex) {
        if (hardware.next(error) != 1) {
            return false;
        }
        ++hardwareIndex;
    }
    while (softwareIndex < frameIndex) {
        if (software.next(error) != 1) {
            return false;
        }
        ++softwareIndex;
    }
    return hardware.frame->format == AV_PIX_FMT_D3D11;
}

// ---------------------------------------------------------------------------
// Two-pass colour workaround experiment.
//
// The AMD driver ignores limited-range (studio) YCbCr colour spaces but honours
// full-range ones. Idea: pass 1 uses the video processor to convert the decoded
// limited-range NV12 into a full-range NV12 texture, then pass 2 declares the
// input as full-range BT.709 (which this driver honours) and converts to RGBA8.
// Both passes stay inside the D3D11 video API (no graphics pipeline state).
// ---------------------------------------------------------------------------
struct Nv12Pass {
    D3DContext* d3d = nullptr;
    ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
    ComPtr<ID3D11VideoProcessor> processor;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11VideoProcessorOutputView> outputView;
    UINT width = 0;
    UINT height = 0;

    bool create(D3DContext& owner, int inputWidth, int inputHeight, UINT outputWidth, UINT outputHeight, std::string& error)
    {
        d3d = &owner;
        width = outputWidth;
        height = outputHeight;
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
        content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        content.InputFrameRate.Numerator = 60;
        content.InputFrameRate.Denominator = 1;
        content.InputWidth = static_cast<UINT>(inputWidth);
        content.InputHeight = static_cast<UINT>(inputHeight);
        content.OutputFrameRate = content.InputFrameRate;
        content.OutputWidth = outputWidth;
        content.OutputHeight = outputHeight;
        content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        if (FAILED(d3d->videoDevice->CreateVideoProcessorEnumerator(&content, enumerator.put()))) {
            error = "nv12pass enumerator failed";
            return false;
        }
        if (FAILED(d3d->videoDevice->CreateVideoProcessor(enumerator.get(), 0, processor.put()))) {
            error = "nv12pass processor failed";
            return false;
        }
        d3d->videoContext->VideoProcessorSetStreamFrameFormat(processor.get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        RECT sourceRect{0, 0, inputWidth, inputHeight};
        d3d->videoContext->VideoProcessorSetStreamSourceRect(processor.get(), 0, TRUE, &sourceRect);

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = outputWidth;
        desc.Height = outputHeight;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_NV12;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET;
        HRESULT hr = d3d->device->CreateTexture2D(&desc, nullptr, texture.put());
        if (FAILED(hr)) {
            desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            hr = d3d->device->CreateTexture2D(&desc, nullptr, texture.put());
        }
        if (FAILED(hr)) {
            error = "nv12pass CreateTexture2D(NV12 output) failed hr=" + std::to_string(static_cast<unsigned long>(hr));
            return false;
        }
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC viewDesc{};
        viewDesc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        viewDesc.Texture2D.MipSlice = 0;
        hr = d3d->videoDevice->CreateVideoProcessorOutputView(texture.get(), enumerator.get(), &viewDesc, outputView.put());
        if (FAILED(hr)) {
            error = "nv12pass CreateVideoProcessorOutputView failed hr=" + std::to_string(static_cast<unsigned long>(hr));
            return false;
        }
        return true;
    }

    bool blit(ID3D11Texture2D* inputTexture, std::intptr_t slice, std::string& error)
    {
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputDesc{};
        inputDesc.FourCC = 0;
        inputDesc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        inputDesc.Texture2D.MipSlice = 0;
        inputDesc.Texture2D.ArraySlice = static_cast<UINT>(slice);
        ComPtr<ID3D11VideoProcessorInputView> inputView;
        if (FAILED(d3d->videoDevice->CreateVideoProcessorInputView(
                inputTexture, enumerator.get(), &inputDesc, inputView.put()))) {
            error = "nv12pass input view failed";
            return false;
        }
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = inputView.get();
        if (FAILED(d3d->videoContext->VideoProcessorBlt(processor.get(), outputView.get(), 0, 1, &stream))) {
            error = "nv12pass blit failed";
            return false;
        }
        return true;
    }
};

void runTwoPassColorExperiment(
    D3DContext& d3d,
    AVFrame* hardwareFrame,
    AVFrame* softwareFrame,
    int width,
    int height,
    const std::string& outDir)
{
    LOG("--- two-pass colour workaround experiment (NV12 limited -> NV12 full -> RGBA8 full 709) ---");
    std::string error;
    auto* inputTexture = reinterpret_cast<ID3D11Texture2D*>(hardwareFrame->data[0]);
    const auto slice = reinterpret_cast<std::intptr_t>(hardwareFrame->data[1]);

    SwsReference referenceLim709;
    SwsReference referenceFull709;
    if (!referenceLim709.convertRange(softwareFrame, width, height, true, false, error) ||
        !referenceFull709.convertRange(softwareFrame, width, height, true, true, error)) {
        FAIL("two-pass: sws refs failed: %s", error.c_str());
        return;
    }

    // Pass 1 output colour spaces to try (range expansion happens on the output side).
    struct OutputSpaceOption {
        const char* name;
        bool setOutputSpace;
        DXGI_COLOR_SPACE_TYPE space;
    };
    const OutputSpaceOption outputSpaces[] = {
        {"none", false, DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709},
        {"output_full709", true, DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709},
        {"output_full601", true, DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601},
        {"output_studio709", true, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709},
    };

    for (const OutputSpaceOption& option : outputSpaces) {
        Nv12Pass pass1;
        if (!pass1.create(d3d, width, height, static_cast<UINT>(width), static_cast<UINT>(height), error)) {
            WARN("two-pass: pass1 (%s) unavailable: %s", option.name, error.c_str());
            RESULT("twopass %s unavailable", option.name);
            continue;
        }
        if (option.setOutputSpace && d3d.videoContext1) {
            d3d.videoContext1->VideoProcessorSetOutputColorSpace1(pass1.processor.get(), option.space);
        }
        if (!pass1.blit(inputTexture, slice, error)) {
            FAIL("two-pass: pass1 blit failed: %s", error.c_str());
            continue;
        }

        ExpOutput pass2;
        if (!pass2.createProcessor(d3d, width, height, static_cast<UINT>(width), static_cast<UINT>(height),
                D3D11_VIDEO_USAGE_PLAYBACK_NORMAL, error) ||
            !pass2.createOutput(error)) {
            FAIL("two-pass: pass2 setup failed: %s", error.c_str());
            continue;
        }
        // Intermediate is full range; declaring FULL_709 is honoured by this driver.
        if (d3d.videoContext1) {
            d3d.videoContext1->VideoProcessorSetStreamColorSpace1(
                pass2.processor.get(), 0, DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709);
            d3d.videoContext1->VideoProcessorSetOutputColorSpace1(
                pass2.processor.get(), DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        }
        if (!pass2.blit(pass1.texture.get(), 0, error) || !pass2.readback(error)) {
            FAIL("two-pass: pass2 blit failed: %s", error.c_str());
            continue;
        }
        const DiffStats vsLim709 = compareRGB(
            pass2.pixels.data(), width * 4, referenceLim709.rgba.data(), width * 4, width, height);
        const DiffStats vsFull709 = compareRGB(
            pass2.pixels.data(), width * 4, referenceFull709.rgba.data(), width * 4, width, height);
        LOG("two-pass pass1OutputSpace=%s: vs correct BT.709 limited ref mean=%.2f max=%d; vs full-range 709 ref mean=%.2f max=%d",
            option.name, vsLim709.meanAbs, vsLim709.maxAbs, vsFull709.meanAbs, vsFull709.maxAbs);
        RESULT("twopass %s mean_vs_lim709=%.2f max=%d mean_vs_full709=%.2f",
            option.name, vsLim709.meanAbs, vsLim709.maxAbs, vsFull709.meanAbs);
        if (std::strcmp(option.name, "output_full709") == 0) {
            std::string ignored;
            writePPM(outDir + "/twopass_result.ppm", pass2.pixels.data(), width, height, width * 4, ignored);
        }
    }
}

void runColorExperiments(D3DContext& d3d, const std::string& videoPath, const std::string& outDir)
{
    LOG("--- colour correctness / scaling quality (ID3D11VideoContext1) ---");
    std::string error;
    AvDecoder hardware;
    AvDecoder software;
    if (!hardware.open(videoPath, d3d.device.get(), d3d.context.get(), true, error)) {
        FAIL("colour: hw decoder open failed: %s", error.c_str());
        return;
    }
    if (!software.open(videoPath, nullptr, nullptr, false, error)) {
        FAIL("colour: sw decoder open failed: %s", error.c_str());
        return;
    }
    if (!decodePairToFrame(hardware, software, 30, error)) {
        FAIL("colour: decode to frame 30 failed: %s", error.c_str());
        return;
    }
    AVFrame* hwFrame = hardware.frame;
    auto* inputTexture = reinterpret_cast<ID3D11Texture2D*>(hwFrame->data[0]);
    const auto slice = reinterpret_cast<std::intptr_t>(hwFrame->data[1]);
    const int width = hardware.width();
    const int height = hardware.height();
    const int scaledWidth = width * 2 / 3;
    const int scaledHeight = height * 2 / 3;
    const FrameColorSpace mapped = mapFrameColorSpace(hwFrame);
    LOG("frame 30: colorspace=%s range=%s trc=%s primaries=%s -> %s (hdr=%s)",
        av_color_space_name(hwFrame->colorspace),
        av_color_range_name(hwFrame->color_range),
        av_color_transfer_name(hwFrame->color_trc),
        av_color_primaries_name(hwFrame->color_primaries),
        colorSpaceName(mapped.input),
        mapped.hdr ? "yes(CPU fallback in v1)" : "no");
    RESULT("mapped_input_colorspace=%d", static_cast<int>(mapped.input));
    RESULT("mapped_input_colorspace_name=%s", colorSpaceName(mapped.input));

    SwsReference referenceLim709;
    SwsReference referenceLim601;
    SwsReference referenceFull709;
    SwsReference referenceFull601;
    if (!referenceLim709.convertRange(software.frame, width, height, true, false, error) ||
        !referenceLim601.convertRange(software.frame, width, height, false, false, error) ||
        !referenceFull709.convertRange(software.frame, width, height, true, true, error) ||
        !referenceFull601.convertRange(software.frame, width, height, false, true, error)) {
        FAIL("colour: sws references failed: %s", error.c_str());
        return;
    }
    const std::vector<std::uint8_t> lim709(referenceLim709.rgba.begin(), referenceLim709.rgba.end());
    const std::vector<std::uint8_t> lim601(referenceLim601.rgba.begin(), referenceLim601.rgba.end());
    const std::vector<std::uint8_t> full709(referenceFull709.rgba.begin(), referenceFull709.rgba.end());
    const std::vector<std::uint8_t> full601(referenceFull601.rgba.begin(), referenceFull601.rgba.end());

    const std::vector<std::uint8_t>& mappedReference = mapped.fullRange
        ? (mapped.bt709 ? full709 : full601)
        : (mapped.bt709 ? lim709 : lim601);
    const char* mappedReferenceName = mapped.fullRange
        ? (mapped.bt709 ? "sws BT.709 full" : "sws BT.601 full")
        : (mapped.bt709 ? "sws BT.709 limited" : "sws BT.601 limited");

    auto compareAll = [&](const std::vector<std::uint8_t>& pixels, const char* label) {
        const DiffStats vsLim709 = compareRGB(pixels.data(), width * 4, lim709.data(), width * 4, width, height);
        const DiffStats vsLim601 = compareRGB(pixels.data(), width * 4, lim601.data(), width * 4, width, height);
        const DiffStats vsFull709 = compareRGB(pixels.data(), width * 4, full709.data(), width * 4, width, height);
        const DiffStats vsFull601 = compareRGB(pixels.data(), width * 4, full601.data(), width * 4, width, height);
        LOG("%s: vs lim709=%.2f/%d lim601=%.2f/%d full709=%.2f/%d full601=%.2f/%d",
            label, vsLim709.meanAbs, vsLim709.maxAbs, vsLim601.meanAbs, vsLim601.maxAbs,
            vsFull709.meanAbs, vsFull709.maxAbs, vsFull601.meanAbs, vsFull601.maxAbs);
        RESULT("exp_color %s lim709=%.2f lim601=%.2f full709=%.2f full601=%.2f",
            label, vsLim709.meanAbs, vsLim601.meanAbs, vsFull709.meanAbs, vsFull601.meanAbs);
    };

    // Save the four swscale references for external validation (ffmpeg CLI).
    {
        std::string ignored;
        writePPM(outDir + "/sws_ref_lim709.ppm", lim709.data(), width, height, width * 4, ignored);
        writePPM(outDir + "/sws_ref_lim601.ppm", lim601.data(), width, height, width * 4, ignored);
        writePPM(outDir + "/sws_ref_full709.ppm", full709.data(), width, height, width * 4, ignored);
        writePPM(outDir + "/sws_ref_full601.ppm", full601.data(), width, height, width * 4, ignored);
    }

    // 1) Variant matrix: legacy DXVA-HD colour-space API vs ID3D11VideoContext1.
    struct Variant {
        const char* name;
        int legacyMode; // -1 = no legacy call
        bool useContext1;
        bool context1Output;
        DXGI_COLOR_SPACE_TYPE context1Input;
        DXGI_COLOR_SPACE_TYPE context1OutputSpace;
        bool beforeOutputView;
    };
    const Variant variants[] = {
        {"default", -1, false, false, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, false},
        {"legacy_709_limited", 2, false, false, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, false},
        {"legacy_709_range255", 3, false, false, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, false},
        {"legacy_709_limited_only", 7, false, false, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, false},
        {"cs1_studio709_stream_only", -1, true, false, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, false},
        {"cs1_studio709_both", -1, true, true, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, false},
        {"cs1_studio709_before_output", -1, true, true, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, true},
        {"cs1_studio709_out_studio", -1, true, true, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709, DXGI_COLOR_SPACE_RGB_STUDIO_G22_NONE_P709, false},
        {"cs1_full709_both", -1, true, true, DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, false},
        {"cs1_g24_studio709", -1, true, true, DXGI_COLOR_SPACE_YCBCR_STUDIO_G24_LEFT_P709, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, false},
        {"cs1_studio2020", -1, true, true, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P2020, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P2020, false},
        {"legacy709_limited+cs1_studio709", 7, true, true, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709, false},
    };
    for (const Variant& variant : variants) {
        ExpOutput output;
        if (!output.createProcessor(d3d, width, height, static_cast<UINT>(width), static_cast<UINT>(height),
                D3D11_VIDEO_USAGE_PLAYBACK_NORMAL, error)) {
            FAIL("colour: %s processor setup failed: %s", variant.name, error.c_str());
            continue;
        }
        bool streamCalled = false;
        bool outputCalled = false;
        if (variant.beforeOutputView) {
            if (variant.useContext1) {
                const ExpOutput::ColorCallResult result = output.applyColor1(variant.context1Input, variant.context1OutputSpace);
                streamCalled = result.streamCalled;
                outputCalled = result.outputCalled;
            }
            if (!output.createOutput(error)) {
                FAIL("colour: %s output view failed: %s", variant.name, error.c_str());
                continue;
            }
        } else {
            if (!output.createOutput(error)) {
                FAIL("colour: %s output view failed: %s", variant.name, error.c_str());
                continue;
            }
            if (variant.legacyMode >= 0) {
                output.applyColor(variant.legacyMode);
            }
            if (variant.useContext1) {
                if (variant.context1Output) {
                    const ExpOutput::ColorCallResult result =
                        output.applyColor1(variant.context1Input, variant.context1OutputSpace);
                    streamCalled = result.streamCalled;
                    outputCalled = result.outputCalled;
                } else {
                    streamCalled = output.applyStreamColorSpace1(variant.context1Input).streamCalled;
                }
            }
        }
        if (!output.blit(inputTexture, slice, error) || !output.readback(error)) {
            FAIL("colour: %s blit failed: %s", variant.name, error.c_str());
            continue;
        }
        compareAll(output.pixels, variant.name);
        RESULT("exp_variant %s cs1_stream_called=%d cs1_output_called=%d",
            variant.name, streamCalled ? 1 : 0, outputCalled ? 1 : 0);
        if (std::strcmp(variant.name, "cs1_studio709_both") == 0
            || std::strcmp(variant.name, "default") == 0
            || std::strcmp(variant.name, "cs1_backdrop_test") == 0) {
            std::string ignored;
            writePPM(outDir + "/vp_" + variant.name + ".ppm", output.pixels.data(), width, height, width * 4, ignored);
        }
    }

    // 2) Production mapping (AVFrame metadata -> DXGI_COLOR_SPACE_TYPE), i.e. the
    // exact code path of the shipped backend.
    {
        ExpOutput output;
        if (!output.createProcessor(d3d, width, height, static_cast<UINT>(width), static_cast<UINT>(height),
                D3D11_VIDEO_USAGE_PLAYBACK_NORMAL, error) ||
            !output.createOutput(error)) {
            FAIL("colour: mapped setup failed: %s", error.c_str());
            return;
        }
        const ExpOutput::ColorCallResult call = output.applyColor1(mapped.input, mapped.output);
        if (!output.blit(inputTexture, slice, error) || !output.readback(error)) {
            FAIL("colour: mapped blit failed: %s", error.c_str());
            return;
        }
        const DiffStats stats = compareRGB(
            output.pixels.data(), width * 4, mappedReference.data(), width * 4, width, height);
        LOG("PRODUCTION MAPPING: %s -> %s vs %s: mean=%.3f max=%d psnr=%.1f (cs1 stream called=%d output called=%d)",
            colorSpaceName(mapped.input), colorSpaceName(mapped.output), mappedReferenceName,
            stats.meanAbs, stats.maxAbs, stats.psnr,
            call.streamCalled ? 1 : 0, call.outputCalled ? 1 : 0);
        RESULT("color_gpu_vs_sws mean=%.3f max=%d psnr=%.1f", stats.meanAbs, stats.maxAbs, stats.psnr);
        RESULT("color_target_met=%s", (stats.meanAbs < 2.0 && stats.maxAbs < 8) ? "yes" : "no");
        std::string ignored;
        writePPM(outDir + "/hw_colour_mapped.ppm", output.pixels.data(), width, height, width * 4, ignored);
        writePPM(outDir + "/sws_colour_mapped.ppm", mappedReference.data(), width, height, width * 4, ignored);
    }

    // 3) Scaling quality with the production colour path, both processor usages.
    SwsReference scaledReference;
    if (!scaledReference.convertRange(software.frame, scaledWidth, scaledHeight, mapped.bt709, mapped.fullRange, error)) {
        FAIL("colour: scaled reference failed: %s", error.c_str());
        return;
    }
    for (int usageIndex = 0; usageIndex < 2; ++usageIndex) {
        const D3D11_VIDEO_USAGE usage = usageIndex == 0
            ? D3D11_VIDEO_USAGE_PLAYBACK_NORMAL
            : D3D11_VIDEO_USAGE_OPTIMAL_QUALITY;
        ExpOutput output;
        if (!output.createProcessor(d3d, width, height, static_cast<UINT>(scaledWidth), static_cast<UINT>(scaledHeight), usage, error) ||
            !output.createOutput(error)) {
            FAIL("colour: scaling usage %d setup failed: %s", usageIndex, error.c_str());
            continue;
        }
        output.applyColor1(mapped.input, mapped.output);
        if (!output.blit(inputTexture, slice, error) || !output.readback(error)) {
            FAIL("colour: scaling usage %d blit failed: %s", usageIndex, error.c_str());
            continue;
        }
        const DiffStats stats = compareRGB(
            output.pixels.data(), scaledWidth * 4,
            scaledReference.rgba.data(), scaledWidth * 4, scaledWidth, scaledHeight);
        // Isolate the video processor's scaler quality from the colour-space
        // mismatch: compare against a reference that uses the driver's actual
        // (BT.601) conversion matrix.
        SwsReference scaledDefaultReference;
        DiffStats defaultMatrixStats{};
        if (scaledDefaultReference.convertRange(
                software.frame, scaledWidth, scaledHeight, false, false, error)) {
            defaultMatrixStats = compareRGB(
                output.pixels.data(), scaledWidth * 4,
                scaledDefaultReference.rgba.data(), scaledWidth * 4, scaledWidth, scaledHeight);
        }
        LOG("scaling %dx%d -> %dx%d usage=%s: mean=%.2f max=%d (vs sws mapped matrix); scaler-only mean=%.2f max=%d (vs sws default matrix)",
            width, height, scaledWidth, scaledHeight,
            usageIndex == 0 ? "PLAYBACK_NORMAL" : "OPTIMAL_QUALITY", stats.meanAbs, stats.maxAbs,
            defaultMatrixStats.meanAbs, defaultMatrixStats.maxAbs);
        RESULT("scaling_gpu_vs_sws usage=%s mean=%.2f max=%d",
            usageIndex == 0 ? "playback" : "quality", stats.meanAbs, stats.maxAbs);
        RESULT("scaling_scaler_only usage=%s mean=%.2f max=%d",
            usageIndex == 0 ? "playback" : "quality", defaultMatrixStats.meanAbs, defaultMatrixStats.maxAbs);
        if (usageIndex == 0) {
            std::string ignored;
            const std::string path = outDir + "/hw_scaled_production.ppm";
            writePPM(path, output.pixels.data(), scaledWidth, scaledHeight, scaledWidth * 4, ignored);
        }
    }

    runTwoPassColorExperiment(d3d, hwFrame, software.frame, width, height, outDir);
}

// ---------------------------------------------------------------------------
// Multithread experiment: D3D11VA decode on a worker thread + VP present on the
// main thread, both on the GameMaker immediate context, serialised through
// ID3D10Multithread protection (exactly what GM's built-in video player does).
// ---------------------------------------------------------------------------
void runMultithreadExperiment(D3DContext& d3d, const std::string& videoPath, int maxFrames)
{
    LOG("--- multithread experiment: worker decode + main-thread present ---");
    std::string error;
    // GM VideoPlayer.cpp does exactly this and never turns it off.
    ComPtr<ID3D10Multithread> multithread;
    const HRESULT hr = d3d.device->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(multithread.put()));
    bool protectionBefore = false;
    bool protectionAfter = false;
    BOOL setResult = FALSE;
    if (SUCCEEDED(hr) && multithread) {
        protectionBefore = multithread->GetMultithreadProtected() != FALSE;
        setResult = multithread->SetMultithreadProtected(TRUE);
        protectionAfter = multithread->GetMultithreadProtected() != FALSE;
    }
    LOG("ID3D10Multithread QI hr=0x%08lX, protection before=%d, SetMultithreadProtected(TRUE) returned %d, after=%d",
        static_cast<unsigned long>(hr), protectionBefore ? 1 : 0, setResult ? 1 : 0, protectionAfter ? 1 : 0);
    RESULT("multithread_protection=%s (before=%d after=%d setReturn=%d)",
        protectionAfter ? "yes" : "no", protectionBefore ? 1 : 0, protectionAfter ? 1 : 0, setResult ? 1 : 0);

    AvDecoder decoder;
    if (!decoder.open(videoPath, d3d.device.get(), d3d.context.get(), true, error)) {
        FAIL("multithread: decoder open failed: %s", error.c_str());
        return;
    }
    const int width = decoder.width();
    const int height = decoder.height();
    Presenter presenter;
    presenter.d3d = &d3d;
    presenter.inWidth = width;
    presenter.inHeight = height;
    presenter.srcWidth = width;
    presenter.srcHeight = height;
    presenter.outWidth = static_cast<UINT>(width);
    presenter.outHeight = static_cast<UINT>(height);
    presenter.outFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    presenter.useOutputTargetRect = false;
    const AVRational frameRate = decoder.formatContext->streams[decoder.streamIndex]->avg_frame_rate;
    if (!presenter.createEnumerator(width, height, static_cast<UINT>(width), static_cast<UINT>(height),
            frameRate.num > 0 ? frameRate.num : 60, frameRate.den > 0 ? frameRate.den : 1, error) ||
        !presenter.createProcessor(error) ||
        !presenter.createOutput(error)) {
        FAIL("multithread: presenter setup failed: %s", error.c_str());
        return;
    }
    presenter.setColorSpaces1(DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);

    constexpr int kRingCapacity = 3;
    std::mutex mutex;
    std::condition_variable condition;
    std::deque<AVFrame*> ring;
    bool finished = false;
    std::atomic<bool> workerError{false};
    std::string workerErrorText;
    TimingAccumulator decodeTiming;
    TimingAccumulator waitTiming;
    TimingAccumulator blitTiming;

    const auto workerStart = Clock::now();
    std::thread worker([&] {
        std::string localError;
        int decoded = 0;
        while (decoded < maxFrames) {
            AVFrame* frame = av_frame_alloc();
            if (!frame) {
                workerError = true;
                break;
            }
            const auto start = Clock::now();
            const int next = decoder.next(localError);
            const double decodeMs = msSince(start);
            if (next != 1) {
                av_frame_free(&frame);
                if (next < 0) {
                    workerError = true;
                    workerErrorText = localError;
                }
                break;
            }
            decodeTiming.add(decodeMs);
            av_frame_move_ref(frame, decoder.frame);
            {
                std::unique_lock<std::mutex> lock(mutex);
                condition.wait(lock, [&] { return static_cast<int>(ring.size()) < kRingCapacity || finished; });
                if (finished) {
                    av_frame_free(&frame);
                    break;
                }
                ring.push_back(frame);
            }
            condition.notify_all();
            ++decoded;
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            finished = true;
        }
        condition.notify_all();
    });

    int presented = 0;
    int blitFailures = 0;
    const auto mainStart = Clock::now();
    std::string mainError;
    while (presented < maxFrames) {
        AVFrame* item = nullptr;
        const auto waitStart = Clock::now();
        {
            std::unique_lock<std::mutex> lock(mutex);
            condition.wait(lock, [&] { return !ring.empty() || finished; });
            if (ring.empty()) {
                break;
            }
            item = ring.front();
            ring.pop_front();
        }
        waitTiming.add(msSince(waitStart));
        condition.notify_all();
        auto* texture = reinterpret_cast<ID3D11Texture2D*>(item->data[0]);
        const auto slice = reinterpret_cast<std::intptr_t>(item->data[1]);
        const auto blitStart = Clock::now();
        if (!presenter.blit(texture, slice, mainError)) {
            ++blitFailures;
        }
        blitTiming.add(msSince(blitStart));
        av_frame_free(&item);
        ++presented;
    }
    worker.join();
    const double mainMs = msSince(mainStart);
    const double workerMs = msSince(workerStart);
    const HRESULT removed = d3d.device->GetDeviceRemovedReason();
    RESULT("mt_frames=%d blit_failures=%d device_removed_hr=0x%08lX worker_error=%d",
        presented, blitFailures, static_cast<unsigned long>(removed), workerError ? 1 : 0);
    if (workerError) {
        FAIL("multithread: worker decode error: %s", workerErrorText.c_str());
    }
    if (!mainError.empty()) {
        LOG("multithread main error: %s", mainError.c_str());
    }
    RESULT("mt_decode_ms avg=%.2f max=%.2f", decodeTiming.avg(), decodeTiming.maxMs);
    RESULT("mt_ring_wait_ms avg=%.2f max=%.2f", waitTiming.avg(), waitTiming.maxMs);
    RESULT("mt_blit_submit_ms avg=%.4f max=%.4f", blitTiming.avg(), blitTiming.maxMs);
    RESULT("mt_presented_fps=%.1f", presented > 0 ? 1000.0 * presented / mainMs : 0.0);
    RESULT("mt_worker_wall_ms=%.1f", workerMs);

    // Output sanity: read back the last presented frame and check it is neither
    // black nor white noise corrupt.
    std::string readbackError;
    if (presenter.readbackRGBA(readbackError)) {
        double sum = 0.0;
        long long count = 0;
        int distinct = 0;
        std::uint8_t first = presenter.readback.empty() ? 0 : presenter.readback[0];
        for (std::size_t index = 0; index + 2 < presenter.readback.size(); index += 4) {
            sum += presenter.readback[index] + presenter.readback[index + 1] + presenter.readback[index + 2];
            count += 3;
            if (presenter.readback[index] != first) {
                ++distinct;
            }
        }
        RESULT("mt_output_mean=%.1f distinct_r_samples=%d", count ? sum / static_cast<double>(count) : 0.0, distinct);
    } else {
        WARN("multithread: readback failed: %s", readbackError.c_str());
    }
}

// ---------------------------------------------------------------------------
// Seek isolation test: decode N frames, av_seek_frame(BACKWARD) +
// avcodec_flush_buffers, then drop frames until the target pts is reached while
// measuring every send_packet / receive_frame / av_read_frame duration. Used to
// reproduce the ~1.6 s single-send stall observed inside GameMaker's GPU seek
// path, outside GameMaker, with configurable multithread protection / decoder
// count / extra_hw_frames.
// ---------------------------------------------------------------------------
struct SeekStats {
    bool ok = false;
    std::string error;
    int preDecoded = 0;
    int received = 0;
    int dropped = 0;
    int stallsOver100Ms = 0;
    int seekMode = 0;
    int iterations = 0;
    double maxSendMs = 0.0;
    double maxReceiveMs = 0.0;
    double maxReadMs = 0.0;
    double totalMs = 0.0;
    double seekMs = 0.0;
    double flushMs = 0.0;
    double firstOpenSendMs = 0.0;
    double maxOpenSendMs = 0.0;
    double firstSendAfterFlushMs = 0.0;
    double blitTotalMs = 0.0;
    int topCount = 0;
    double topMs[4] = {0.0, 0.0, 0.0, 0.0};
    char topOp[4][24] = {};

    void record(const char* operation, double milliseconds)
    {
        if (milliseconds > 100.0) {
            ++stallsOver100Ms;
        }
        for (int index = 0; index < topCount; ++index) {
            if (milliseconds > topMs[index]) {
                for (int shift = std::min(topCount, 3); shift > index; --shift) {
                    topMs[shift] = topMs[shift - 1];
                    memcpy(topOp[shift], topOp[shift - 1], sizeof(topOp[shift]));
                }
                topMs[index] = milliseconds;
                snprintf(topOp[index], sizeof(topOp[index]), "%s", operation);
                if (topCount < 4) {
                    ++topCount;
                }
                return;
            }
        }
        if (topCount < 4) {
            topMs[topCount] = milliseconds;
            snprintf(topOp[topCount], sizeof(topOp[topCount]), "%s", operation);
            ++topCount;
        }
    }
};

bool applyMultithreadProtection(D3DContext& d3d, bool enable)
{
    ComPtr<ID3D10Multithread> multithread;
    if (FAILED(d3d.device->QueryInterface(__uuidof(ID3D10Multithread), reinterpret_cast<void**>(multithread.put())))
        || !multithread) {
        LOG("MT protection: ID3D10Multithread unavailable");
        return false;
    }
    const BOOL before = multithread->GetMultithreadProtected();
    multithread->SetMultithreadProtected(enable ? TRUE : FALSE);
    const BOOL after = multithread->GetMultithreadProtected();
    LOG("MT protection: requested=%d before=%d after=%d", enable ? 1 : 0,
        before ? 1 : 0, after ? 1 : 0);
    return after == (enable ? TRUE : FALSE);
}

// seekMode: 0 = seek + flush (normal), 1 = flush only (no seek),
//           2 = seek without flush, 3 = flush before seek,
//           5 = normal + N video-processor blits right after flush (queued GPU
//               work before the first post-flush decode submit),
//           6 = normal but N blits queued before seek+flush.
SeekStats runSeekMeasurement(
    D3DContext& d3d,
    const std::string& path,
    bool hardware,
    int preFrames,
    double seekSeconds,
    int extraHwFrames,
    int seekMode,
    int seekRepeats)
{
    SeekStats stats;
    stats.seekMode = seekMode;
    AvDecoder decoder;
    decoder.extraHwFrames = extraHwFrames;
    if (!decoder.open(path, d3d.device.get(), d3d.context.get(), hardware, stats.error)) {
        return stats;
    }
    AvDecoder* decoderPointer = &decoder;
    AVFrame* savedFrame = av_frame_alloc();
    for (int index = 0; index < preFrames; ++index) {
        if (decoder.next(stats.error) != 1) {
            stats.error = "pre-decode stopped early: " + stats.error;
            av_frame_free(&savedFrame);
            return stats;
        }
        ++stats.preDecoded;
        if (index == preFrames - 1 && savedFrame) {
            av_frame_ref(savedFrame, decoder.frame); // keep the texture for blit interference tests
        }
    }
    stats.firstOpenSendMs = decoderPointer->firstSendMs;
    stats.maxOpenSendMs = decoderPointer->maxSendMs;

    // Optional video processor used by modes 5/6 to put GPU work on the same
    // immediate context right before the post-flush decode submit.
    Presenter presenter;
    presenter.d3d = &d3d;
    bool presenterReady = false;
    if (seekMode >= 5 && savedFrame && savedFrame->data[0]) {
        presenter.inWidth = decoder.width();
        presenter.inHeight = decoder.height();
        presenter.srcWidth = decoder.width();
        presenter.srcHeight = decoder.height();
        presenter.outWidth = static_cast<UINT>(decoder.width());
        presenter.outHeight = static_cast<UINT>(decoder.height());
        presenter.outFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        presenter.useOutputTargetRect = false;
        const AVRational frameRate = decoder.formatContext->streams[decoder.streamIndex]->avg_frame_rate;
        presenterReady =
            presenter.createEnumerator(presenter.inWidth, presenter.inHeight, presenter.outWidth, presenter.outHeight,
                frameRate.num > 0 ? frameRate.num : 60, frameRate.den > 0 ? frameRate.den : 1, stats.error) &&
            presenter.createProcessor(stats.error) &&
            presenter.createOutput(stats.error);
        if (presenterReady) {
            presenter.setColorSpaces1(DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709,
                DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        }
    }
    auto issueBlits = [&](int count) {
        if (!presenterReady || !savedFrame || !savedFrame->data[0]) {
            return;
        }
        auto* texture = reinterpret_cast<ID3D11Texture2D*>(savedFrame->data[0]);
        const auto slice = reinterpret_cast<std::intptr_t>(savedFrame->data[1]);
        const auto start = Clock::now();
        for (int index = 0; index < count; ++index) {
            if (!presenter.blit(texture, slice, stats.error)) {
                break;
            }
        }
        stats.blitTotalMs += msSince(start);
    };

    bool anyIterationSucceeded = false;
    const auto measureStart = Clock::now();
    for (int iteration = 0; iteration < std::max(1, seekRepeats); ++iteration) {
        const double targetSeconds = seekSeconds + static_cast<double>(iteration) * 0.7;
        AVStream* stream = decoder.formatContext->streams[decoder.streamIndex];
        const std::int64_t targetTimestamp = decoder.startTimestamp + av_rescale_q(
            static_cast<std::int64_t>(std::llround(targetSeconds * AV_TIME_BASE)),
            av_make_q(1, AV_TIME_BASE),
            stream->time_base);
        if (seekMode == 6) {
            issueBlits(10);
        }
        const auto iterationStart = Clock::now();
        if (seekMode != 1) {
            if (seekMode == 3) {
                const auto flushStart = Clock::now();
                avcodec_flush_buffers(decoder.codecContext);
                stats.flushMs += msSince(flushStart);
            }
            const auto seekStart = Clock::now();
            if (av_seek_frame(decoder.formatContext, decoder.streamIndex, targetTimestamp, AVSEEK_FLAG_BACKWARD) < 0) {
                stats.error = "av_seek_frame failed";
                break;
            }
            stats.seekMs += msSince(seekStart);
            decoder.eof = false;
        }
        if (seekMode != 2 && seekMode != 3) {
            const auto flushStart = Clock::now();
            avcodec_flush_buffers(decoder.codecContext);
            stats.flushMs += msSince(flushStart);
            decoder.eof = false;
        }
        if (seekMode == 5) {
            issueBlits(10);
        }
        const int receivedBefore = stats.received;
        bool reachedTarget = false;
        int sendsThisIteration = 0;
        int guard = 0;
        while (guard++ < 20000) {
            const auto receiveStart = Clock::now();
            const int receiveResult = avcodec_receive_frame(decoder.codecContext, decoder.frame);
            const double receiveMs = msSince(receiveStart);
            stats.record("receive", receiveMs);
            stats.maxReceiveMs = std::max(stats.maxReceiveMs, receiveMs);
            if (receiveResult == 0) {
                ++stats.received;
                if (seekMode == 1 && stats.received - receivedBefore >= 5) {
                    reachedTarget = true;
                    break;
                }
                const std::int64_t pts = decoder.frame->best_effort_timestamp;
                if (pts == AV_NOPTS_VALUE || pts >= targetTimestamp) {
                    reachedTarget = true;
                    break;
                }
                ++stats.dropped;
                continue;
            }
            if (receiveResult == AVERROR_EOF) {
                stats.error = "eof before target";
                break;
            }
            if (receiveResult != AVERROR(EAGAIN)) {
                stats.error = "avcodec_receive_frame failed (" + std::to_string(receiveResult) + ")";
                break;
            }
            const auto readStart = Clock::now();
            const int readResult = av_read_frame(decoder.formatContext, decoder.packet);
            const double readMs = msSince(readStart);
            stats.record("read", readMs);
            stats.maxReadMs = std::max(stats.maxReadMs, readMs);
            if (readResult == AVERROR_EOF) {
                stats.error = "input eof before target";
                break;
            }
            if (readResult < 0) {
                stats.error = "av_read_frame failed (" + std::to_string(readResult) + ")";
                break;
            }
            if (decoder.packet->stream_index == decoder.streamIndex) {
                const auto sendStart = Clock::now();
                const int sendResult = avcodec_send_packet(decoder.codecContext, decoder.packet);
                const double sendMs = msSince(sendStart);
                stats.record("send", sendMs);
                stats.maxSendMs = std::max(stats.maxSendMs, sendMs);
                if (sendsThisIteration == 0) {
                    stats.firstSendAfterFlushMs = sendMs;
                }
                ++sendsThisIteration;
                av_packet_unref(decoder.packet);
                if (sendResult < 0) {
                    stats.error = "avcodec_send_packet failed (" + std::to_string(sendResult) + ")";
                    break;
                }
            } else {
                av_packet_unref(decoder.packet);
            }
        }
        ++stats.iterations;
        LOG("iteration %d (mode=%d target=%.2fs): seek=%.1fms flush=%.1fms firstSend=%.1fms received=%d dropped=%d reached=%d",
            iteration, seekMode, targetSeconds, stats.seekMs, stats.flushMs,
            stats.firstSendAfterFlushMs, stats.received - receivedBefore,
            stats.dropped, reachedTarget ? 1 : 0);
        if (!reachedTarget && seekMode != 1) {
            break;
        }
        anyIterationSucceeded = true;
        if (seekMode == 1) {
            break;
        }
    }
    stats.totalMs = msSince(measureStart);
    (void)anyIterationSucceeded;
    presenter.shutdown();
    av_frame_free(&savedFrame);
    (void)hardware;
    stats.ok = stats.iterations > 0 && stats.error.empty();
    return stats;
}

void reportSeekStats(D3DContext& d3d, const Options& options, const char* label, const SeekStats& stats)
{
    LOG("%s: mode=%d ok=%d pre=%d received=%d dropped=%d iterations=%d total=%.1fms seek=%.1fms flush=%.1fms firstOpenSend=%.1fms maxOpenSend=%.1fms firstSendAfterFlush=%.1fms max_send=%.1fms max_receive=%.1fms max_read=%.1fms blits=%.1fms stalls>=100ms=%d",
        label, stats.seekMode, stats.ok ? 1 : 0, stats.preDecoded, stats.received, stats.dropped,
        stats.iterations, stats.totalMs, stats.seekMs, stats.flushMs, stats.firstOpenSendMs,
        stats.maxOpenSendMs, stats.firstSendAfterFlushMs, stats.maxSendMs, stats.maxReceiveMs,
        stats.maxReadMs, stats.blitTotalMs, stats.stallsOver100Ms);
    if (!stats.error.empty()) {
        LOG("%s: error=%s", label, stats.error.c_str());
    }
    for (int index = 0; index < stats.topCount; ++index) {
        LOG("%s: top[%d] %s %.1fms", label, index, stats.topOp[index], stats.topMs[index]);
    }
    RESULT("seek mode=%d mt=%d hw=%d decoders=%d hw_frames=%d pre=%d repeats=%d %s ok=%d seek_ms=%.1f flush_ms=%.1f first_open_send_ms=%.1f max_open_send_ms=%.1f first_send_after_flush_ms=%.1f max_send_ms=%.1f max_receive_ms=%.1f max_read_ms=%.1f blit_ms=%.1f stalls100=%d",
        stats.seekMode,
        options.seekMtProtect ? 1 : 0,
        options.seekSoftware ? 0 : 1,
        options.seekDecoders,
        options.seekHwFrames,
        options.seekPreFrames,
        options.seekRepeats,
        label,
        stats.ok ? 1 : 0,
        stats.seekMs, stats.flushMs, stats.firstOpenSendMs, stats.maxOpenSendMs,
        stats.firstSendAfterFlushMs, stats.maxSendMs, stats.maxReceiveMs, stats.maxReadMs,
        stats.blitTotalMs, stats.stallsOver100Ms);
}

void runSeekTest(D3DContext& d3d, const Options& options)
{
    LOG("--- seek isolation test: mode=%d mt_protect=%d hw=%d decoders=%d hw_frames=%d pre_frames=%d repeats=%d seek=%.2fs video=%s ---",
        options.seekMode, options.seekMtProtect ? 1 : 0, options.seekSoftware ? 0 : 1, options.seekDecoders,
        options.seekHwFrames, options.seekPreFrames, options.seekRepeats, options.seekSeconds, options.video.c_str());
    applyMultithreadProtection(d3d, options.seekMtProtect);
    const bool hardware = !options.seekSoftware;
    if (options.seekDecoders <= 1) {
        const SeekStats stats = runSeekMeasurement(d3d, options.video, hardware, options.seekPreFrames,
            options.seekSeconds, options.seekHwFrames, options.seekMode, options.seekRepeats);
        reportSeekStats(d3d, options, "decoder1", stats);
        return;
    }
    SeekStats first;
    SeekStats second;
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    auto worker = [&](SeekStats& out) {
        ready.fetch_add(1, std::memory_order_acq_rel);
        while (!go.load(std::memory_order_acquire)) {
            YieldProcessor();
        }
        out = runSeekMeasurement(d3d, options.video, hardware, options.seekPreFrames,
            options.seekSeconds, options.seekHwFrames, options.seekMode, options.seekRepeats);
    };
    std::thread firstThread([&] { worker(first); });
    std::thread secondThread([&] { worker(second); });
    while (ready.load(std::memory_order_acquire) < 2) {
        YieldProcessor();
    }
    go.store(true, std::memory_order_release);
    firstThread.join();
    secondThread.join();
    reportSeekStats(d3d, options, "decoder1", first);
    reportSeekStats(d3d, options, "decoder2", second);
}

// ---------------------------------------------------------------------------
// Phase A: color correctness + scaling (hardware decode + sws reference)
// ---------------------------------------------------------------------------
struct CompareRunResult {
    bool ran = false;
    DiffStats defaultVs709{};
    DiffStats defaultVs601{};
    DiffStats explicitVs709{};
    DiffStats explicitVs601{};
    DiffStats scaledVs709{};
    DiffStats canvasInsideVsScaled709{};
    int canvasOutsideChangedPixels = 0;
    bool scalingOk = false;
    bool canvasOk = false;
};

CompareRunResult runComparison(
    D3DContext& d3d,
    const std::string& videoPath,
    const std::string& outDir,
    const std::vector<int>& sampleIndices)
{
    CompareRunResult result;
    std::string error;

    AvDecoder hardware;
    AvDecoder software;
    if (!hardware.open(videoPath, d3d.device.get(), d3d.context.get(), true, error)) {
        FAIL("hardware decoder open failed: %s", error.c_str());
        return result;
    }
    if (!software.open(videoPath, nullptr, nullptr, false, error)) {
        FAIL("software reference decoder open failed: %s", error.c_str());
        return result;
    }
    if (!hardware.codecContext->hw_device_ctx) {
        FAIL("no hw_device_ctx attached to hardware decoder");
        return result;
    }

    Presenter presenter;
    presenter.d3d = &d3d;
    bool presenterConfigured = false;

    const int sourceWidth = hardware.width();
    const int sourceHeight = hardware.height();
    const AVRational frameRate = hardware.formatContext->streams[hardware.streamIndex]->avg_frame_rate;
    const int frameRateNum = frameRate.num > 0 ? frameRate.num : 60;
    const int frameRateDen = frameRate.den > 0 ? frameRate.den : 1;

    std::vector<std::uint8_t> sw709;
    std::vector<std::uint8_t> sw601;
    SwsReference sws709;
    SwsReference sws601;

    int hardwareIndex = -1;
    int softwareIndex = -1;
    int framesDecoded = 0;
    int hwTextureWidth = 0;
    int hwTextureHeight = 0;
    DXGI_FORMAT hwTextureFormat = DXGI_FORMAT_UNKNOWN;
    int hwArraySize = 0;
    char swFormatName[64] = "?";

    auto advanceHardwareTo = [&](int targetIndex) {
        while (hardwareIndex < targetIndex) {
            const int nextResult = hardware.next(error);
            if (nextResult != 1) {
                if (nextResult < 0) FAIL("hardware decode failed at frame %d: %s", hardwareIndex + 1, error.c_str());
                return false;
            }
            ++hardwareIndex;
        }
        return true;
    };
    auto advanceSoftwareTo = [&](int targetIndex) {
        while (softwareIndex < targetIndex) {
            const int nextResult = software.next(error);
            if (nextResult != 1) {
                if (nextResult < 0) FAIL("software decode failed at frame %d: %s", softwareIndex + 1, error.c_str());
                return false;
            }
            ++softwareIndex;
        }
        return true;
    };

    for (std::size_t sample = 0; sample < sampleIndices.size(); ++sample) {
        const int targetIndex = sampleIndices[sample];
        if (!advanceHardwareTo(targetIndex)) break;
        if (!advanceSoftwareTo(targetIndex)) break;
        ++framesDecoded;

        AVFrame* hwFrame = hardware.frame;
        if (hwFrame->format != AV_PIX_FMT_D3D11) {
            FAIL("frame %d is not a D3D11 hardware frame (format=%s); HW decode not active",
                 targetIndex, av_get_pix_fmt_name(static_cast<AVPixelFormat>(hwFrame->format)));
            break;
        }
        auto* texture = reinterpret_cast<ID3D11Texture2D*>(hwFrame->data[0]);
        const auto slice = reinterpret_cast<std::intptr_t>(hwFrame->data[1]);
        if (!texture) {
            FAIL("null hardware texture for frame %d", targetIndex);
            break;
        }
        D3D11_TEXTURE2D_DESC textureDesc{};
        texture->GetDesc(&textureDesc);
        if (sample == 0) {
            const auto* frames = reinterpret_cast<AVHWFramesContext*>(hwFrame->hw_frames_ctx->data);
            snprintf(swFormatName, sizeof(swFormatName), "%s", av_get_pix_fmt_name(frames->sw_format));
            hwTextureWidth = static_cast<int>(textureDesc.Width);
            hwTextureHeight = static_cast<int>(textureDesc.Height);
            hwTextureFormat = textureDesc.Format;
            hwArraySize = static_cast<int>(textureDesc.ArraySize);
            LOG("HW decode active: stream %s %dx%d, surface %s %ux%u array=%u bind=0x%X misc=0x%X, slice=%ld, pts=%ld",
                hardware.codecName(), sourceWidth, sourceHeight,
                dxgiFormatName(textureDesc.Format), textureDesc.Width, textureDesc.Height,
                textureDesc.ArraySize, textureDesc.BindFlags, textureDesc.MiscFlags,
                static_cast<long>(slice), static_cast<long>(hwFrame->pts));
            RESULT("hw_decode_active=yes");
            RESULT("hw_surface_format=%s", dxgiFormatName(textureDesc.Format));
            RESULT("hw_surface_size=%ux%u", textureDesc.Width, textureDesc.Height);
            RESULT("hw_surface_array_size=%u", textureDesc.ArraySize);
            RESULT("hw_frames_sw_format=%s", swFormatName);
            RESULT("hw_frame_width_height=%dx%d", hwFrame->width, hwFrame->height);
            if (textureDesc.Format != DXGI_FORMAT_NV12) {
                WARN("unexpected hardware surface format %s (expected NV12)", dxgiFormatName(textureDesc.Format));
            }
        }

        // Configure presenter for full-surface present the first time. Content dims
        // are the decoder display dims; the output texture is "surface"-sized.
        if (!presenterConfigured) {
            presenter.inWidth = sourceWidth;
            presenter.inHeight = sourceHeight;
            presenter.srcWidth = sourceWidth;
            presenter.srcHeight = sourceHeight;
            presenter.outWidth = static_cast<UINT>(sourceWidth);
            presenter.outHeight = static_cast<UINT>(sourceHeight);
            presenter.outFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
            presenter.useOutputTargetRect = false;
            if (!presenter.createEnumerator(sourceWidth, sourceHeight, static_cast<UINT>(sourceWidth), static_cast<UINT>(sourceHeight), frameRateNum, frameRateDen, error) ||
                !presenter.createProcessor(error) ||
                !presenter.createOutput(error)) {
                FAIL("presenter setup failed: %s", error.c_str());
                break;
            }
            presenterConfigured = true;
            LOG("Presenter configured: %dx%d %s surface -> %dx%d R8G8B8A8_UNORM",
                sourceWidth, sourceHeight, swFormatName, sourceWidth, sourceHeight);
        }

        // 1) default driver color spaces
        if (!presenter.setColorSpaces(false)) {
            FAIL("setColorSpaces(default) failed");
            break;
        }
        if (!presenter.blit(texture, slice, error) || !presenter.readbackRGBA(error)) {
            FAIL("default-colorspace blit/readback failed: %s", error.c_str());
            break;
        }
        std::vector<std::uint8_t> hwDefault = presenter.readback;

        // 2) explicit BT.709 limited -> full RGB
        presenter.setColorSpaces(true);
        if (!presenter.blit(texture, slice, error) || !presenter.readbackRGBA(error)) {
            FAIL("explicit-colorspace blit/readback failed: %s", error.c_str());
            break;
        }
        std::vector<std::uint8_t> hw709 = presenter.readback;

        // software references at source resolution
        if (!sws709.convert(software.frame, sourceWidth, sourceHeight, true, error)) {
            FAIL("sws709 reference failed: %s", error.c_str());
            break;
        }
        sw709.assign(sws709.rgba.begin(), sws709.rgba.end());
        if (!sws601.convert(software.frame, sourceWidth, sourceHeight, false, error)) {
            FAIL("sws601 reference failed: %s", error.c_str());
            break;
        }
        sw601.assign(sws601.rgba.begin(), sws601.rgba.end());

        const int stride = sourceWidth * 4;
        result.defaultVs709 = compareRGB(hwDefault.data(), stride, sw709.data(), stride, sourceWidth, sourceHeight);
        result.defaultVs601 = compareRGB(hwDefault.data(), stride, sw601.data(), stride, sourceWidth, sourceHeight);
        result.explicitVs709 = compareRGB(hw709.data(), stride, sw709.data(), stride, sourceWidth, sourceHeight);
        result.explicitVs601 = compareRGB(hw709.data(), stride, sw601.data(), stride, sourceWidth, sourceHeight);
        LOG("frame %d color diff (mean abs / max abs / psnr): default-vs-sws709=%.2f/%d/%.1f default-vs-sws601=%.2f/%d/%.1f explicit709-vs-sws709=%.2f/%d/%.1f explicit709-vs-sws601=%.2f/%d/%.1f",
            targetIndex,
            result.defaultVs709.meanAbs, result.defaultVs709.maxAbs, result.defaultVs709.psnr,
            result.defaultVs601.meanAbs, result.defaultVs601.maxAbs, result.defaultVs601.psnr,
            result.explicitVs709.meanAbs, result.explicitVs709.maxAbs, result.explicitVs709.psnr,
            result.explicitVs601.meanAbs, result.explicitVs601.maxAbs, result.explicitVs601.psnr);

        char path[1024];
        if (sample == 1) {
            std::string ignored;
            snprintf(path, sizeof(path), "%s/hw_default.ppm", outDir.c_str());
            writePPM(path, hwDefault.data(), sourceWidth, sourceHeight, stride, ignored);
            snprintf(path, sizeof(path), "%s/hw_explicit709.ppm", outDir.c_str());
            writePPM(path, hw709.data(), sourceWidth, sourceHeight, stride, ignored);
            snprintf(path, sizeof(path), "%s/sws709.ppm", outDir.c_str());
            writePPM(path, sw709.data(), sourceWidth, sourceHeight, stride, ignored);
            snprintf(path, sizeof(path), "%s/sws601.ppm", outDir.c_str());
            writePPM(path, sw601.data(), sourceWidth, sourceHeight, stride, ignored);

            // 3) scaling test: 1920x1080 -> 1280x720, compare against sws bilinear.
            const int scaledWidth = sourceWidth * 2 / 3;
            const int scaledHeight = sourceHeight * 2 / 3;
            presenter.shutdown();
            presenter.inWidth = sourceWidth;
            presenter.inHeight = sourceHeight;
            presenter.srcWidth = sourceWidth;
            presenter.srcHeight = sourceHeight;
            presenter.outWidth = static_cast<UINT>(scaledWidth);
            presenter.outHeight = static_cast<UINT>(scaledHeight);
            presenter.outFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
            presenter.useOutputTargetRect = false;
            const bool scaledConfigured =
                presenter.createEnumerator(presenter.inWidth, presenter.inHeight, presenter.outWidth, presenter.outHeight, frameRateNum, frameRateDen, error) &&
                presenter.createProcessor(error) &&
                presenter.createOutput(error);
            if (scaledConfigured) {
                presenter.setColorSpaces(true);
                if (presenter.blit(texture, slice, error) && presenter.readbackRGBA(error)) {
                    SwsReference scaledSws709;
                    SwsReference scaledSws601;
                    if (scaledSws709.convert(software.frame, scaledWidth, scaledHeight, true, error) &&
                        scaledSws601.convert(software.frame, scaledWidth, scaledHeight, false, error)) {
                        const DiffStats scaledVs709 = compareRGB(
                            presenter.readback.data(), scaledWidth * 4,
                            scaledSws709.rgba.data(), scaledWidth * 4,
                            scaledWidth, scaledHeight);
                        const DiffStats scaledVs601 = compareRGB(
                            presenter.readback.data(), scaledWidth * 4,
                            scaledSws601.rgba.data(), scaledWidth * 4,
                            scaledWidth, scaledHeight);
                        result.scaledVs709 = scaledVs709.meanAbs <= scaledVs601.meanAbs ? scaledVs709 : scaledVs601;
                        result.scalingOk = std::min(scaledVs709.meanAbs, scaledVs601.meanAbs) < 12.0;
                        snprintf(path, sizeof(path), "%s/hw_scaled_%dx%d.ppm", outDir.c_str(), scaledWidth, scaledHeight);
                        std::string ignoredWrite;
                        writePPM(path, presenter.readback.data(), scaledWidth, scaledHeight, scaledWidth * 4, ignoredWrite);
                        snprintf(path, sizeof(path), "%s/sws_scaled_%dx%d.ppm", outDir.c_str(), scaledWidth, scaledHeight);
                        writePPM(path, scaledSws709.rgba.data(), scaledWidth, scaledHeight, scaledWidth * 4, ignoredWrite);
                        LOG("scaled blit %dx%d -> %dx%d: mean abs diff vs sws709 = %.2f (max %d), vs sws601 = %.2f (max %d)",
                            sourceWidth, sourceHeight, scaledWidth, scaledHeight,
                            scaledVs709.meanAbs, scaledVs709.maxAbs, scaledVs601.meanAbs, scaledVs601.maxAbs);
                        RESULT("vp_scaling=%s (mean_abs=%.2f)", result.scalingOk ? "yes" : "weak", result.scaledVs709.meanAbs);
                    }
                } else {
                    FAIL("scaled blit/readback failed: %s", error.c_str());
                }
            } else {
                FAIL("scaled presenter setup failed: %s", error.c_str());
            }

            // 4) surface-like sub-rect blit: full 1920x1080 canvas, video at (160,90,1280x720).
            presenter.shutdown();
            presenter.inWidth = sourceWidth;
            presenter.inHeight = sourceHeight;
            presenter.srcWidth = sourceWidth;
            presenter.srcHeight = sourceHeight;
            presenter.outWidth = static_cast<UINT>(sourceWidth);
            presenter.outHeight = static_cast<UINT>(sourceHeight);
            presenter.outFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
            presenter.useOutputTargetRect = true;
            presenter.outputTargetRect = RECT{160, 90, 160 + 1280, 90 + 720};
            const bool canvasConfigured =
                presenter.createEnumerator(presenter.inWidth, presenter.inHeight, presenter.outWidth, presenter.outHeight, frameRateNum, frameRateDen, error) &&
                presenter.createProcessor(error) &&
                presenter.createOutput(error);
            if (canvasConfigured) {
                presenter.setColorSpaces(true);
                presenter.clearOutput(1.0f, 0.0f, 1.0f, 1.0f); // magenta "existing surface content"
                if (presenter.blit(texture, slice, error) && presenter.readbackRGBA(error)) {
                    SwsReference canvasSws;
                    if (canvasSws.convert(software.frame, 1280, 720, true, error)) {
                        // compare inside region
                        std::vector<std::uint8_t> inside(static_cast<std::size_t>(1280) * 720 * 4);
                        for (int y = 0; y < 720; ++y) {
                            memcpy(inside.data() + static_cast<std::size_t>(y) * 1280 * 4,
                                   presenter.readback.data() + static_cast<std::size_t>(y + 90) * sourceWidth * 4 + 160 * 4,
                                   1280u * 4);
                        }
                        result.canvasInsideVsScaled709 = compareRGB(
                            inside.data(), 1280 * 4, canvasSws.rgba.data(), 1280 * 4, 1280, 720);
                        int outsideChanged = 0;
                        for (UINT y = 0; y < presenter.outHeight; ++y) {
                            if (y >= 90 && y < 90 + 720) continue;
                            const std::uint8_t* row = presenter.readback.data() + static_cast<std::size_t>(y) * sourceWidth * 4;
                            for (int x = 0; x < sourceWidth; ++x) {
                                if (row[x * 4 + 0] != 255 || row[x * 4 + 1] != 0 || row[x * 4 + 2] != 255) ++outsideChanged;
                            }
                        }
                        for (int y = 90; y < 90 + 720; ++y) {
                            const std::uint8_t* row = presenter.readback.data() + static_cast<std::size_t>(y) * sourceWidth * 4;
                            for (int x = 0; x < sourceWidth; ++x) {
                                if (x >= 160 && x < 160 + 1280) continue;
                                if (row[x * 4 + 0] != 255 || row[x * 4 + 1] != 0 || row[x * 4 + 2] != 255) ++outsideChanged;
                            }
                        }
                        result.canvasOutsideChangedPixels = outsideChanged;
                        result.canvasOk = outsideChanged == 0 && result.canvasInsideVsScaled709.meanAbs < 8.0;
                        snprintf(path, sizeof(path), "%s/hw_canvas_subrect.ppm", outDir.c_str());
                        std::string ignoredWrite;
                        writePPM(path, presenter.readback.data(), sourceWidth, sourceHeight, sourceWidth * 4, ignoredWrite);
                        LOG("sub-rect blit onto %dx%d canvas: inside mean abs diff vs sws = %.2f, outside changed pixels = %d",
                            sourceWidth, sourceHeight, result.canvasInsideVsScaled709.meanAbs, outsideChanged);
                        RESULT("vp_subrect_present=%s (outside_changed=%d)",
                            result.canvasOk ? "yes" : "no", outsideChanged);
                    }
                } else {
                    FAIL("canvas blit/readback failed: %s", error.c_str());
                }
            } else {
                FAIL("canvas presenter setup failed: %s", error.c_str());
            }
            // restore full-surface presenter for remaining samples
            presenter.shutdown();
            presenter.inWidth = sourceWidth;
            presenter.inHeight = sourceHeight;
            presenter.srcWidth = sourceWidth;
            presenter.srcHeight = sourceHeight;
            presenter.outWidth = static_cast<UINT>(sourceWidth);
            presenter.outHeight = static_cast<UINT>(sourceHeight);
            presenter.outFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
            presenter.useOutputTargetRect = false;
            if (!(presenter.createEnumerator(presenter.inWidth, presenter.inHeight, presenter.outWidth, presenter.outHeight, frameRateNum, frameRateDen, error) &&
                  presenter.createProcessor(error) &&
                  presenter.createOutput(error))) {
                FAIL("restore presenter failed: %s", error.c_str());
                break;
            }
        }
        result.ran = true;
    }

    if (result.ran) {
        RESULT("color_default_vs_sws709 mean_abs=%.2f max=%d psnr=%.1f",
            result.defaultVs709.meanAbs, result.defaultVs709.maxAbs, result.defaultVs709.psnr);
        RESULT("color_default_vs_sws601 mean_abs=%.2f max=%d psnr=%.1f",
            result.defaultVs601.meanAbs, result.defaultVs601.maxAbs, result.defaultVs601.psnr);
        RESULT("color_explicit709_vs_sws709 mean_abs=%.2f max=%d psnr=%.1f",
            result.explicitVs709.meanAbs, result.explicitVs709.maxAbs, result.explicitVs709.psnr);
        RESULT("color_explicit709_vs_sws601 mean_abs=%.2f max=%d psnr=%.1f",
            result.explicitVs601.meanAbs, result.explicitVs601.maxAbs, result.explicitVs601.psnr);
        RESULT("color_best_reference=%s",
            (result.explicitVs709.meanAbs <= result.explicitVs601.meanAbs) ? "bt709" : "bt601");
    }
    (void)framesDecoded;
    return result;
}

// ---------------------------------------------------------------------------
// Phase B: timing (hardware decode + blit + GPU sync)
// ---------------------------------------------------------------------------
struct TimingRunResult {
    bool ran = false;
    int frames = 0;
    double wallMs = 0.0;
    TimingAccumulator decode;
    TimingAccumulator blit;
    TimingAccumulator sync;
    TimingAccumulator total;
    double pureBlitSubmitAvgMs = 0.0;
    double pureBlitSyncAvgMs = 0.0;
};

TimingRunResult runTiming(
    D3DContext& d3d,
    const std::string& videoPath,
    const std::string& outDir,
    int maxFrames,
    int sourceWidth,
    int sourceHeight,
    const char* swFormatHint)
{
    (void)outDir;
    (void)swFormatHint;
    TimingRunResult result;
    std::string error;

    AvDecoder decoder;
    if (!decoder.open(videoPath, d3d.device.get(), d3d.context.get(), true, error)) {
        FAIL("timing decoder open failed: %s", error.c_str());
        return result;
    }
    const AVRational frameRate = decoder.formatContext->streams[decoder.streamIndex]->avg_frame_rate;
    const int frameRateNum = frameRate.num > 0 ? frameRate.num : 60;
    const int frameRateDen = frameRate.den > 0 ? frameRate.den : 1;

    Presenter presenter;
    presenter.d3d = &d3d;
    presenter.inWidth = decoder.width();
    presenter.inHeight = decoder.height();
    presenter.srcWidth = decoder.width();
    presenter.srcHeight = decoder.height();
    presenter.outWidth = static_cast<UINT>(sourceWidth);
    presenter.outHeight = static_cast<UINT>(sourceHeight);
    presenter.outFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
    presenter.useOutputTargetRect = false;
    if (!presenter.createEnumerator(presenter.inWidth, presenter.inHeight, presenter.outWidth, presenter.outHeight, frameRateNum, frameRateDen, error) ||
        !presenter.createProcessor(error) ||
        !presenter.createOutput(error)) {
        FAIL("timing presenter setup failed: %s", error.c_str());
        return result;
    }
    presenter.setColorSpaces1(DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);

    ID3D11Texture2D* lastTexture = nullptr;
    std::intptr_t lastSlice = 0;

    // First frames include decoder/driver warm-up (first Blt can take hundreds of
    // ms); they are decoded but excluded from the per-frame statistics.
    const int warmupFrames = std::min(15, std::max(0, maxFrames / 4));
    int warmupRemaining = warmupFrames;
    FrameTimePoint wallStart = Clock::now();
    while (result.frames < maxFrames) {
        const auto decodeStart = Clock::now();
        const int nextResult = decoder.next(error);
        const double decodeMs = msSince(decodeStart);
        if (nextResult == 0) break;
        if (nextResult < 0) {
            FAIL("timing decode failed: %s", error.c_str());
            break;
        }
        AVFrame* frame = decoder.frame;
        if (frame->format != AV_PIX_FMT_D3D11) {
            FAIL("timing pass: not a hardware frame");
            break;
        }
        auto* texture = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
        const auto slice = reinterpret_cast<std::intptr_t>(frame->data[1]);

        const auto blitStart = Clock::now();
        if (!presenter.blit(texture, slice, error)) {
            FAIL("timing blit failed: %s", error.c_str());
            break;
        }
        const double blitMs = msSince(blitStart);

        const auto syncStart = Clock::now();
        presenter.waitGpu();
        const double syncMs = msSince(syncStart);

        if (warmupRemaining > 0) {
            --warmupRemaining;
            if (warmupRemaining == 0) {
                wallStart = Clock::now();
            }
        } else {
            result.decode.add(decodeMs);
            result.blit.add(blitMs);
            result.sync.add(syncMs);
            result.total.add(decodeMs + blitMs + syncMs);
        }
        ++result.frames;

        if (lastTexture != texture || lastSlice != slice) {
            if (lastTexture) lastTexture->Release();
            texture->AddRef();
            lastTexture = texture;
            lastSlice = slice;
        }
    }
    result.wallMs = msSince(wallStart);
    result.frames = std::max(0, result.frames - warmupFrames);
    result.ran = result.frames > 0;

    // Pure blit microbench on the last decoded frame: submission cost + GPU cost.
    if (lastTexture) {
        const int microFrames = 100;
        const auto submitStart = Clock::now();
        for (int index = 0; index < microFrames; ++index) {
            presenter.blit(lastTexture, lastSlice, error);
        }
        const double submitMs = msSince(submitStart) / microFrames;
        const auto syncStart = Clock::now();
        presenter.waitGpu();
        const double oneSyncMs = msSince(syncStart);
        // second microbench: sync after every blit
        const auto perFrameStart = Clock::now();
        for (int index = 0; index < microFrames; ++index) {
            presenter.blit(lastTexture, lastSlice, error);
            presenter.waitGpu();
        }
        const double perFrameSyncMs = msSince(perFrameStart) / microFrames;
        result.pureBlitSubmitAvgMs = submitMs;
        result.pureBlitSyncAvgMs = perFrameSyncMs - submitMs;
        LOG("pure blit microbench: submit %.3f ms/frame, sync-only %.3f ms/frame, sync-per-frame total %.3f ms/frame (initial flush %.3f ms)",
            result.pureBlitSubmitAvgMs,
            result.pureBlitSyncAvgMs,
            perFrameSyncMs,
            oneSyncMs);
        lastTexture->Release();
    }

    if (result.ran) {
        const double fps = 1000.0 * result.frames / result.wallMs;
        RESULT("timing_frames=%d", result.frames);
        RESULT("timing_decode_ms avg=%.3f min=%.3f max=%.3f",
            result.decode.avg(), result.decode.minMs, result.decode.maxMs);
        RESULT("timing_blit_submit_ms avg=%.4f min=%.4f max=%.4f",
            result.blit.avg(), result.blit.minMs, result.blit.maxMs);
        RESULT("timing_gpu_sync_ms avg=%.3f min=%.3f max=%.3f",
            result.sync.avg(), result.sync.minMs, result.sync.maxMs);
        RESULT("timing_per_frame_serial_ms avg=%.3f", result.total.avg());
        RESULT("timing_fps_serial=%.1f", fps);
        RESULT("timing_pure_blit_submit_ms=%.4f", result.pureBlitSubmitAvgMs);
        RESULT("timing_pure_blit_sync_ms=%.4f", result.pureBlitSyncAvgMs);
    }
    return result;
}

TimingRunResult runSoftwareDecodeBench(const std::string& videoPath, int maxFrames)
{
    TimingRunResult result;
    std::string error;
    AvDecoder decoder;
    if (!decoder.open(videoPath, nullptr, nullptr, false, error)) {
        FAIL("software bench decoder open failed: %s", error.c_str());
        return result;
    }
    const auto wallStart = Clock::now();
    while (result.frames < maxFrames) {
        const auto start = Clock::now();
        const int nextResult = decoder.next(error);
        result.decode.add(msSince(start));
        if (nextResult == 0) break;
        if (nextResult < 0) {
            FAIL("software bench decode failed: %s", error.c_str());
            break;
        }
        ++result.frames;
    }
    result.wallMs = msSince(wallStart);
    result.ran = result.frames > 0;
    if (result.ran) {
        RESULT("sw_decode_fps=%.1f (%d frames in %.1f ms, avg %.2f ms/frame)",
            1000.0 * result.frames / result.wallMs, result.frames, result.wallMs, result.decode.avg());
    }
    return result;
}

// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------
bool parseOptions(int argc, char** argv, Options& options)
{
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--frames" && index + 1 < argc) {
            options.frames = std::max(1, atoi(argv[++index]));
        } else if (argument == "--out" && index + 1 < argc) {
            options.outDir = argv[++index];
        } else if (argument == "--sw-bench") {
            options.swBench = true;
        } else if (argument == "--caps-only") {
            options.capsOnly = true;
        } else if (argument == "--debug-layer") {
            options.debugLayer = true;
        } else if (argument == "--no-compare") {
            options.compare = false;
        } else if (argument == "--experiments") {
            options.experiments = true;
        } else if (argument == "--multithread") {
            options.multithread = true;
        } else if (argument == "--seek-test") {
            options.seekTest = true;
        } else if (argument == "--decoders" && index + 1 < argc) {
            options.seekDecoders = std::max(1, atoi(argv[++index]));
        } else if (argument == "--mt-protect" && index + 1 < argc) {
            options.seekMtProtect = atoi(argv[++index]) != 0;
        } else if (argument == "--hw-frames" && index + 1 < argc) {
            options.seekHwFrames = std::max(0, atoi(argv[++index]));
        } else if (argument == "--pre-frames" && index + 1 < argc) {
            options.seekPreFrames = std::max(1, atoi(argv[++index]));
        } else if (argument == "--seek-seconds" && index + 1 < argc) {
            options.seekSeconds = atof(argv[++index]);
        } else if (argument == "--sw") {
            options.seekSoftware = true;
        } else if (argument == "--seek-repeats" && index + 1 < argc) {
            options.seekRepeats = std::max(1, atoi(argv[++index]));
        } else if (argument == "--seek-mode" && index + 1 < argc) {
            const std::string value = argv[++index];
            if (value == "flush-only") {
                options.seekMode = 1;
            } else if (value == "no-flush") {
                options.seekMode = 2;
            } else if (value == "flush-before") {
                options.seekMode = 3;
            } else if (value == "blit-after-flush") {
                options.seekMode = 5;
            } else if (value == "blit-before-seek") {
                options.seekMode = 6;
            } else {
                options.seekMode = 0;
            }
        } else if (argument == "--avdebug") {
            options.avDebug = true;
        } else if (argument == "--seek-correctness") {
            options.seekCorrectness = true;
        } else if (argument == "--window-frames" && index + 1 < argc) {
            options.windowFrames = std::max(1, atoi(argv[++index]));
        } else if (argument[0] == '-') {
            FAIL("unknown option %s", argument.c_str());
            return false;
        } else if (options.video.empty()) {
            options.video = argument;
        } else {
            FAIL("unexpected extra argument %s", argument.c_str());
            return false;
        }
    }
    if (options.video.empty()) {
        FAIL("usage: d3d11va_probe <video> [--frames N] [--out DIR] [--sw-bench] [--caps-only] [--debug-layer] [--no-compare]");
        return false;
    }
    return true;
}

int runMain(int argc, char** argv)
{
    Options options;
    if (!parseOptions(argc, argv, options)) {
        return 2;
    }
    if (options.avDebug) {
        av_log_set_level(AV_LOG_DEBUG);
    }

    std::error_code fileError;
    std::filesystem::create_directories(options.outDir, fileError);
    const std::string logPath = options.outDir + "/probe-report.txt";
    fopen_s(&g_logFile, logPath.c_str(), "w");

    LOG("=== IVideo D3D11 GPU backend Phase 1 probe ===");
    LOG("video: %s", options.video.c_str());
    LOG("out:   %s", options.outDir.c_str());

    D3DContext d3d;
    if (!createDevice(d3d, options.debugLayer)) {
        return 1;
    }
    if (options.seekTest) {
        runSeekTest(d3d, options);
        LOG("seek-test mode: done");
        return 0;
    }

    reportCodecHwConfigs("h264");
    reportCodecHwConfigs("hevc");

    // Decoded content dims for the caps report: read from the stream itself.
    int contentWidth = 0;
    int contentHeight = 0;
    {
        AVFormatContext* formatContext = nullptr;
        if (avformat_open_input(&formatContext, options.video.c_str(), nullptr, nullptr) == 0) {
            if (avformat_find_stream_info(formatContext, nullptr) == 0) {
                const int streamIndex = av_find_best_stream(formatContext, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
                if (streamIndex >= 0) {
                    contentWidth = formatContext->streams[streamIndex]->codecpar->width;
                    contentHeight = formatContext->streams[streamIndex]->codecpar->height;
                }
            }
            avformat_close_input(&formatContext);
        }
    }
    LOG("content dimensions: %dx%d", contentWidth, contentHeight);
    reportVideoDeviceCaps(d3d);
    if (contentWidth > 0) {
        reportProcessorCaps(d3d, contentWidth, contentHeight, contentWidth, contentHeight);
        if (contentWidth > 1280) {
            reportProcessorCaps(d3d, contentWidth, contentHeight, contentWidth * 2 / 3, contentHeight * 2 / 3);
        }
    }
    if (options.capsOnly) {
        LOG("caps-only mode: done");
        return 0;
    }

    if (options.experiments) {
        runColorExperiments(d3d, options.video, options.outDir);
        LOG("experiments-only mode: done");
        return 0;
    }
    if (options.compare) {
        runColorExperiments(d3d, options.video, options.outDir);
    }

    LOG("--- timing pass ---");
    (void)runTiming(d3d, options.video, options.outDir, options.frames, contentWidth, contentHeight, "NV12");
    if (options.swBench) {
        LOG("--- software decode baseline ---");
        (void)runSoftwareDecodeBench(options.video, std::min(options.frames, 120));
    }
    if (options.multithread) {
        runMultithreadExperiment(d3d, options.video, std::max(120, options.frames));
    }

    LOG("=== probe finished ===");
    return 0;
}

} // namespace

int main(int argc, char** argv)
{
    const int result = runMain(argc, argv);
    if (g_logFile) {
        fflush(g_logFile);
        fclose(g_logFile);
        g_logFile = nullptr;
    }
    return result;
}
