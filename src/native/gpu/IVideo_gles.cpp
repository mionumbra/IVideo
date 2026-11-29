#include "native/IVideo_gpu.h"

// Android GLES2 GPU backend: software-decoded FFmpeg frames (YUV420P / YUVJ420P /
// NV12) are uploaded as Y / U / V (or Y / interleaved-UV) textures and converted
// to RGBA by a fragment shader directly into the bound GameMaker surface FBO.
//
// Why this backend exists:
//  - GameMaker's Android runner creates its GLSurfaceView with an ES2 context and
//    executes the whole GML frame (Step/Draw events, and therefore extension
//    calls) inside RunnerJNILib.Process() on the GL thread (see the official
//    runner source: Android_runner/.../DemoRenderer.java onDrawFrame ->
//    RunnerJNILib.Process -> native game loop). The EGL context is therefore
//    current when GML calls into this extension, and OpenGL ES calls are legal.
//  - surface_set_target() binds the GameMaker surface's FBO (Android runner:
//    Files/Graphics_API/Android/TexturesM.cpp, Graphics::SetRenderTarget binds
//    Texture::m_pSurfaceID). ivideo_bind_surface() runs immediately after
//    draw_flush() while that FBO is bound, so the destination texture can be
//    discovered from the current framebuffer rather than from os_get_info().
//
// Threading / correctness contract:
//  - initialize(), bindCurrentTargetOutput(), presentFrame(), releaseOutput(),
//    isOutputValid() and shutdown() must run on the GameMaker GL thread with the
//    runner's EGL context current. The native ABI layer guarantees this by
//    creating the backend from ivideo_get_gpu_status(), which GML calls from the
//    GL thread before opening players.
//  - presentFrame() saves and restores every GL state it touches so GameMaker's
//    renderer/state cache stays valid. It renders during a Step event (outside
//    GameMaker's draw batching), which is safe because the runner's vertex
//    batches are empty at that point.
//
// Scope: 8-bit 4:2:0 SDR only. 10-bit/HDR frames return false and the player
// falls back to the CPU upload path (documented limitation, same policy as the
// Windows D3D11 backend).

#if defined(__ANDROID__)

#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <android/log.h>
#include <sys/system_properties.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <vector>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}

namespace ivideo {
namespace {

constexpr const char* kLogTag = "IVideoGLES";

// Debug/benchmark hooks, settable from adb without rebuilding the APK:
//   adb shell setprop debug.ivideo.gles 0     -> force the portable CPU path
//   adb shell setprop debug.ivideo.gles_perf 1 -> log present cost every ~120 frames
bool propertyEquals(const char* name, const char* expected) noexcept
{
    char value[PROP_VALUE_MAX] = {};
    if (__system_property_get(name, value) <= 0) {
        return false;
    }
    return std::strcmp(value, expected) == 0;
}

int debugShaderMode() noexcept
{
    static int mode = []() {
        char value[PROP_VALUE_MAX] = {};
        if (__system_property_get("debug.ivideo.gles_debug", value) <= 0) {
            return 0;
        }
        return std::atoi(value);
    }();
    return mode;
}

// Other GL users (the GameMaker runner itself) may leave a pending error flag
// behind. Every strict "glGetError() == GL_NO_ERROR" resource check must start
// from a clean slate, otherwise a stale error from unrelated rendering makes
// shader/buffer creation look like it failed.
void drainGlErrors() noexcept
{
    while (glGetError() != GL_NO_ERROR) {
    }
}

void glesLog(int priority, const char* format, ...) noexcept
{
    va_list args;
    va_start(args, format);
    __android_log_vprint(priority, kLogTag, format, args);
    va_end(args);
}

// ---------------------------------------------------------------------------
// GL resources
// ---------------------------------------------------------------------------

struct OutputBinding {
    GLuint framebuffer = 0;
    GLuint texture = 0;
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::int32_t id = 0;
    std::uint64_t contextGeneration = 0;
    bool used = false;
};

struct PlaneTexture {
    GLuint texture = 0;
    GLenum format = 0;
    std::int32_t width = 0;
    std::int32_t height = 0;
};

enum class FrameKind {
    Unsupported = 0,
    Yuv420Planar,
    Yuv420Nv12,
};

// Everything presentFrame() modifies; restored before returning.
struct SavedGlState {
    GLint framebuffer = 0;
    GLint program = 0;
    GLint activeTexture = GL_TEXTURE0;
    GLint arrayBuffer = 0;
    GLint viewport[4]{};
    GLint unpackAlignment = 4;
    GLboolean blend = GL_FALSE;
    GLboolean depthTest = GL_FALSE;
    GLboolean cullFace = GL_FALSE;
    GLboolean scissorTest = GL_FALSE;
    GLboolean dither = GL_FALSE;
    GLint scissorBox[4]{};
    GLboolean colorMask[4]{};

    struct UnitBinding {
        GLint binding2d = 0;
    };
    UnitBinding units[3]{};

    struct AttribState {
        GLint enabled = GL_FALSE;
        GLint buffer = 0;
        GLint size = 4;
        GLint type = GL_FLOAT;
        GLint stride = 0;
        GLint normalized = GL_FALSE;
        void* pointer = nullptr;
    };
    AttribState attribs[2]{};
};

class GlesGpuBackend final : public IVideoGpuBackend {
public:
    GlesGpuBackend() = default;
    ~GlesGpuBackend() override = default;

    GpuBackendKind kind() const noexcept override { return GpuBackendKind::GLES; }

    bool initialize(void* /*device*/, void* /*context*/, void* /*swapchain*/) override
    {
        if (initialized_) {
            return available();
        }
        initialized_ = true;

        // adb debug hook: force the portable CPU presentation path without a
        // rebuild (useful for A/B performance measurements on a device).
        if (propertyEquals("debug.ivideo.gles", "0")) {
            glesLog(ANDROID_LOG_INFO, "initialize: disabled by debug.ivideo.gles=0 (CPU path)");
            available_ = false;
            return false;
        }

        const EGLDisplay display = eglGetCurrentDisplay();
        const EGLContext context = eglGetCurrentContext();
        if (display == EGL_NO_DISPLAY || context == EGL_NO_CONTEXT) {
            glesLog(ANDROID_LOG_WARN, "initialize: no current EGL context (display=%p context=%p)",
                reinterpret_cast<void*>(display), reinterpret_cast<void*>(context));
            available_ = false;
            return false;
        }

        if (lastDisplay_ != display || lastContext_ != context) {
            lastDisplay_ = display;
            lastContext_ = context;
            ++contextGeneration_;
        }
        eglQueryContext(display, context, EGL_CONFIG_ID, &eglConfigId_);

        // Resource creation changes GL state (program, texture units, array
        // buffer); GameMaker's renderer cache must stay valid, so restore the
        // exact state it left behind.
        SavedGlState saved;
        saveState(saved);
        const bool resourcesReady = createGlResources();
        restoreState(saved);
        if (!resourcesReady) {
            destroyGlResources();
            available_ = false;
            return false;
        }

        // Surface size / orientation conventions are probed by the caller; log
        // the context identity once so device runs are self-describing.
        glesLog(ANDROID_LOG_INFO, "initialize ok (display=%p context=%p config=%d GL_VERSION=%s)",
            reinterpret_cast<void*>(display), reinterpret_cast<void*>(context),
            static_cast<int>(eglConfigId_), reinterpret_cast<const char*>(glGetString(GL_VERSION)));
        glResourcesReady_ = true;
        available_ = true;
        return true;
    }

    // GameMaker's Android window uses a GLSurfaceView that does NOT preserve the
    // EGL context across a pause (lock screen, app switch, surface loss): the
    // Java renderer destroys the context and creates a new one on resume, while
    // the native runner keeps running. Every GL object name our backend created
    // belongs to the dead context then, so probe the current context on every GL
    // entry point and rebuild our resources when it changed. The player's own
    // surfaces are re-bound by the GML wrapper afterwards (it detects the lost
    // GameMaker surface), which is why rebuilding lazily here is enough.
    bool ensureGlResources()
    {
        if (!available()) {
            return false;
        }
        const EGLDisplay display = eglGetCurrentDisplay();
        const EGLContext context = eglGetCurrentContext();
        if (display == EGL_NO_DISPLAY || context == EGL_NO_CONTEXT) {
            return false;
        }
        if (glResourcesReady_ && context == lastContext_ && display == lastDisplay_) {
            return true;
        }
        if (glResourcesReady_) {
            glesLog(ANDROID_LOG_INFO,
                "EGL context changed (%p -> %p): rebuilding GL resources (gen %llu -> %llu)",
                reinterpret_cast<void*>(lastContext_), reinterpret_cast<void*>(context),
                static_cast<unsigned long long>(contextGeneration_),
                static_cast<unsigned long long>(contextGeneration_ + 1));
        }
        // Delete only in the owning context; otherwise forget stale names.
        destroyGlResources();
        if (lastDisplay_ != display || lastContext_ != context) {
            lastDisplay_ = display;
            lastContext_ = context;
            ++contextGeneration_;
            contextRebuildFailures_ = 0;
        }
        drainGlErrors();

        SavedGlState saved;
        saveState(saved);
        const bool resourcesReady = createGlResources();
        restoreState(saved);
        if (!resourcesReady) {
            ++contextRebuildFailures_;
            if (contextRebuildFailures_ >= 3) {
                glesLog(ANDROID_LOG_ERROR,
                    "EGL context rebuild failed %d times: GLES presentation disabled for this session",
                    contextRebuildFailures_);
                available_ = false;
            } else {
                glesLog(ANDROID_LOG_WARN,
                    "EGL context rebuild failed (attempt %d/3): retrying on the next GL call",
                    contextRebuildFailures_);
            }
            return false;
        }
        contextRebuildFailures_ = 0;
        eglQueryContext(display, context, EGL_CONFIG_ID, &eglConfigId_);
        glResourcesReady_ = true;
        glesLog(ANDROID_LOG_INFO, "GL resources rebuilt for new EGL context (config=%d)",
            static_cast<int>(eglConfigId_));
        return true;
    }

    void shutdown() override
    {
        if (!initialized_) {
            return;
        }
        destroyGlResources();
        available_ = false;
        initialized_ = false;
        glResourcesReady_ = false;
        contextRebuildFailures_ = 0;
    }

    bool available() const noexcept override { return available_.load(std::memory_order_acquire); }
    AVBufferRef* hwDeviceContext() const noexcept override { return nullptr; }
    int hwPixelFormat() const noexcept override { return 0; }
    bool supportsCpuFrames() const noexcept override { return true; }

    std::int32_t bindCurrentTargetOutput(std::int32_t width, std::int32_t height) override
    {
        if (!available()) {
            return 0;
        }
        if (!ensureGlResources()) {
            glesLog(ANDROID_LOG_WARN, "bind: no usable current GL context (or context rebuild failed)");
            return 0;
        }

        GLint currentFbo = 0;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &currentFbo);
        if (currentFbo == 0) {
            // The default framebuffer has no texture attachment. GameMaker
            // surfaces always render to an FBO, so this is a caller error
            // (ivideo_bind_surface must run while surface_set_target is active).
            glesLog(ANDROID_LOG_WARN, "bind: default framebuffer bound (no surface target)");
            return 0;
        }

        // Drain stale errors left by other GL users before our queries; the
        // runner's own drawing may leave a pending error flag behind, and a
        // strict glGetError() check here would otherwise reject a valid FBO.
        while (glGetError() != GL_NO_ERROR) {
        }

        GLint objectType = 0;
        GLint objectName = 0;
        glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
            GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &objectType);
        const GLenum typeError = glGetError();
        glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
            GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &objectName);
        const GLenum nameError = glGetError();
        if (typeError != GL_NO_ERROR || nameError != GL_NO_ERROR) {
            glesLog(ANDROID_LOG_WARN, "bind: attachment query failed (fbo=%d typeErr=0x%04x nameErr=0x%04x)",
                currentFbo, static_cast<unsigned>(typeError), static_cast<unsigned>(nameError));
            return 0;
        }
        if (objectType != GL_TEXTURE || objectName == 0) {
            glesLog(ANDROID_LOG_WARN, "bind: color attachment is not a texture (type=0x%04x name=%d)",
                static_cast<unsigned>(objectType), objectName);
            return 0;
        }

        if (width <= 0 || height <= 0 || nextBindingId_ == std::numeric_limits<std::int32_t>::max()) {
            return 0;
        }
        OutputBinding* slot = nullptr;
        for (auto& candidate : outputs_) {
            if (candidate.used && candidate.texture == static_cast<GLuint>(objectName)
                && candidate.contextGeneration == contextGeneration_) {
                slot = &candidate;
                break;
            }
            if (!candidate.used && slot == nullptr) {
                slot = &candidate;
            }
        }
        if (slot == nullptr) {
            glesLog(ANDROID_LOG_WARN, "bind: output binding table exhausted");
            return 0;
        }

        if (slot->framebuffer == 0) {
            glGenFramebuffers(1, &slot->framebuffer);
            if (slot->framebuffer == 0) {
                glesLog(ANDROID_LOG_WARN, "bind: glGenFramebuffers failed");
                return 0;
            }
        }
        glBindFramebuffer(GL_FRAMEBUFFER, slot->framebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
            static_cast<GLuint>(objectName), 0);
        const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(currentFbo));
        if (status != GL_FRAMEBUFFER_COMPLETE) {
            glesLog(ANDROID_LOG_WARN, "bind: FBO incomplete 0x%04x (texture=%d)",
                static_cast<unsigned>(status), objectName);
            return 0;
        }

        slot->texture = static_cast<GLuint>(objectName);
        slot->width = width;
        slot->height = height;
        slot->used = true;
        slot->contextGeneration = contextGeneration_;
        slot->id = ++nextBindingId_;

        glesLog(ANDROID_LOG_INFO, "bind ok binding=%d fbo=%d texture=%d %dx%d",
            slot->id, slot->framebuffer, slot->texture, width, height);
        return slot->id;
    }

    void releaseOutput(std::int32_t binding) noexcept override
    {
        OutputBinding* slot = findBinding(binding);
        if (slot == nullptr) {
            return;
        }
        // A later bind may reuse this slot; only the FBO is ours (the texture
        // belongs to GameMaker and must never be deleted here).
        slot->used = false;
        slot->texture = 0;
    }

    bool presentFrame(std::int32_t binding, const AVFrame* frame, const PresentRect& dest) override
    {
        return presentFrameEx(binding, frame, dest) == PresentStatus::Ok;
    }

    PresentStatus presentFrameEx(std::int32_t binding, const AVFrame* frame, const PresentRect& dest) override
    {
        if (!available()) {
            return PresentStatus::DeviceLost;
        }
        const FrameKind kind = classifyFrame(frame);
        if (kind == FrameKind::Unsupported) {
            if (unsupportedLogCount_ < 8) {
                ++unsupportedLogCount_;
                glesLog(ANDROID_LOG_WARN, "presentFrame: unsupported frame (format=%d %dx%d linesize=%d/%d/%d)",
                    frame ? frame->format : -1, frame ? frame->width : 0, frame ? frame->height : 0,
                    frame ? frame->linesize[0] : 0, frame ? frame->linesize[1] : 0,
                    frame ? frame->linesize[2] : 0);
            }
            return PresentStatus::UnsupportedFrame;
        }
        if (!validFramePlanes(frame, kind)) {
            return PresentStatus::UnsupportedFrame;
        }
        if (!ensureGlResources()) {
            return available() ? PresentStatus::NeedRebind : PresentStatus::DeviceLost;
        }
        if (!isOutputValid(binding)) {
            return PresentStatus::NeedRebind;
        }
        OutputBinding* slot = findBinding(binding);

        const auto startTime = std::chrono::steady_clock::now();
        SavedGlState saved;
        saveState(saved);

        drainGlErrors();
        bool presented = false;
        if (uploadFrame(frame, kind)) {
            uploadCount_++;
            presented = drawBoundFrame(*slot, frame, kind, dest);
        }

        restoreState(saved);
        const auto elapsedUs = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - startTime).count();
        if (elapsedUs >= 0) {
            presentTotalUs_ += static_cast<std::uint64_t>(elapsedUs);
            presentMaxUs_ = std::max(presentMaxUs_, static_cast<std::uint64_t>(elapsedUs));
            ++perfSamples_;
            if (perfSamples_ % 300 == 0) {
                glesLog(ANDROID_LOG_INFO, "perf: frames=%llu present_avg_us=%llu present_max_us=%llu",
                    static_cast<unsigned long long>(perfSamples_),
                    static_cast<unsigned long long>(presentTotalUs_ / perfSamples_),
                    static_cast<unsigned long long>(presentMaxUs_));
            }
        }
        if (!presented) {
            ++failCount_;
            if (failCount_ <= 5) {
                glesLog(ANDROID_LOG_WARN, "presentFrame failed (format=%d kind=%d %dx%d)",
                    frame->format, static_cast<int>(kind), frame->width, frame->height);
            }
        } else if (presentLogCount_ < 5) {
            ++presentLogCount_;
            glesLog(ANDROID_LOG_INFO, "present ok #%d %dx%d format=%d kind=%d -> %dx%d",
                presentLogCount_, frame->width, frame->height, frame->format,
                static_cast<int>(kind), dest.width, dest.height);
        }
        return presented ? PresentStatus::Ok : PresentStatus::NeedRebind;
    }

    bool isOutputValid(std::int32_t binding) const noexcept override
    {
        const OutputBinding* slot = findBinding(binding);
        if (!available() || slot == nullptr || slot->texture == 0 || lastContext_ == EGL_NO_CONTEXT
            || eglGetCurrentContext() != lastContext_ || eglGetCurrentDisplay() != lastDisplay_
            || slot->contextGeneration != contextGeneration_) {
            return false;
        }
        return glIsTexture(slot->texture) == GL_TRUE;
    }

private:
    static constexpr std::size_t kMaxOutputs = 16;

    OutputBinding* findBinding(std::int32_t binding) noexcept
    {
        if (binding <= 0) {
            return nullptr;
        }
        for (auto& slot : outputs_) {
            if (slot.used && slot.id == binding) {
                return &slot;
            }
        }
        return nullptr;
    }

    const OutputBinding* findBinding(std::int32_t binding) const noexcept
    {
        return const_cast<GlesGpuBackend*>(this)->findBinding(binding);
    }

    // -----------------------------------------------------------------------
    // Shaders / buffers
    // -----------------------------------------------------------------------

    static GLuint compileShader(GLenum type, const char* source)
    {
        const GLuint shader = glCreateShader(type);
        if (shader == 0) {
            return 0;
        }
        glShaderSource(shader, 1, &source, nullptr);
        glCompileShader(shader);
        GLint compiled = 0;
        glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
        if (compiled != GL_TRUE) {
            GLint logLength = 0;
            glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &logLength);
            char log[512]{};
            if (logLength > 1) {
                glGetShaderInfoLog(shader, static_cast<GLsizei>(std::min<GLint>(logLength, sizeof(log))), nullptr, log);
            }
            glesLog(ANDROID_LOG_ERROR, "shader compile failed: %s", log);
            glDeleteShader(shader);
            return 0;
        }
        return shader;
    }

    static GLuint linkProgram(const char* vertexSource, const char* fragmentSource)
    {
        const GLuint vertexShader = compileShader(GL_VERTEX_SHADER, vertexSource);
        if (vertexShader == 0) {
            return 0;
        }
        const GLuint fragmentShader = compileShader(GL_FRAGMENT_SHADER, fragmentSource);
        if (fragmentShader == 0) {
            glDeleteShader(vertexShader);
            return 0;
        }
        const GLuint program = glCreateProgram();
        if (program == 0) {
            glDeleteShader(vertexShader);
            glDeleteShader(fragmentShader);
            return 0;
        }
        glAttachShader(program, vertexShader);
        glAttachShader(program, fragmentShader);
        glBindAttribLocation(program, 0, "aPos");
        glBindAttribLocation(program, 1, "aTex");
        glLinkProgram(program);
        glDeleteShader(vertexShader);
        glDeleteShader(fragmentShader);

        GLint linked = 0;
        glGetProgramiv(program, GL_LINK_STATUS, &linked);
        if (linked != GL_TRUE) {
            GLint logLength = 0;
            glGetProgramiv(program, GL_INFO_LOG_LENGTH, &logLength);
            char log[512]{};
            if (logLength > 1) {
                glGetProgramInfoLog(program, static_cast<GLsizei>(std::min<GLint>(logLength, sizeof(log))), nullptr, log);
            }
            glesLog(ANDROID_LOG_ERROR, "program link failed: %s", log);
            glDeleteProgram(program);
            return 0;
        }
        return program;
    }

    bool createPrograms()
    {
        drainGlErrors();
        static const char* kVertexShader = R"GLSL(
attribute vec4 aPos;
attribute vec2 aTex;
varying vec2 vTex;
void main() {
    gl_Position = aPos;
    vTex = aTex;
}
)GLSL";

        static const char* kPlanarFragmentShader = R"GLSL(
precision mediump float;
varying vec2 vTex;
uniform sampler2D uTexY;
uniform sampler2D uTexU;
uniform sampler2D uTexV;
uniform mat3 uColorMatrix;
uniform vec3 uYuvOffset;
void main() {
    vec3 yuv = vec3(texture2D(uTexY, vTex).r,
                    texture2D(uTexU, vTex).r,
                    texture2D(uTexV, vTex).r);
    vec3 rgb = uColorMatrix * (yuv - uYuvOffset);
    gl_FragColor = vec4(clamp(rgb, 0.0, 1.0), 1.0);
}
)GLSL";

        static const char* kNv12FragmentShader = R"GLSL(
precision mediump float;
varying vec2 vTex;
uniform sampler2D uTexY;
uniform sampler2D uTexUV;
uniform mat3 uColorMatrix;
uniform vec3 uYuvOffset;
void main() {
    vec2 uv = texture2D(uTexUV, vTex).ra;
    vec3 yuv = vec3(texture2D(uTexY, vTex).r, uv.x, uv.y);
    vec3 rgb = uColorMatrix * (yuv - uYuvOffset);
    gl_FragColor = vec4(clamp(rgb, 0.0, 1.0), 1.0);
}
)GLSL";

        static const char* kDebugFragmentShader = R"GLSL(
precision mediump float;
varying vec2 vTex;
uniform sampler2D uTex;
uniform int uMode;
uniform vec4 uColor;
void main() {
    if (uMode == 0) {
        gl_FragColor = uColor;
    } else {
        float v = texture2D(uTex, vTex).r;
        gl_FragColor = vec4(v, v, v, 1.0);
    }
}
)GLSL";

        planarProgram_ = linkProgram(kVertexShader, kPlanarFragmentShader);
        if (planarProgram_ == 0) {
            return false;
        }
        nv12Program_ = linkProgram(kVertexShader, kNv12FragmentShader);
        if (nv12Program_ == 0) {
            return false;
        }
        debugProgram_ = linkProgram(kVertexShader, kDebugFragmentShader);
        if (debugProgram_ == 0) {
            return false;
        }
        debugSampler_ = glGetUniformLocation(debugProgram_, "uTex");
        debugModeUniform_ = glGetUniformLocation(debugProgram_, "uMode");
        debugColor_ = glGetUniformLocation(debugProgram_, "uColor");

        auto resolve = [](GLuint program, const char* name) -> GLint {
            const GLint location = glGetUniformLocation(program, name);
            if (location < 0) {
                glesLog(ANDROID_LOG_ERROR, "missing uniform %s", name);
            }
            return location;
        };

        planar_.texY = resolve(planarProgram_, "uTexY");
        planar_.texU = resolve(planarProgram_, "uTexU");
        planar_.texV = resolve(planarProgram_, "uTexV");
        planar_.colorMatrix = resolve(planarProgram_, "uColorMatrix");
        planar_.yuvOffset = resolve(planarProgram_, "uYuvOffset");
        nv12_.texY = resolve(nv12Program_, "uTexY");
        nv12_.texUV = resolve(nv12Program_, "uTexUV");
        nv12_.colorMatrix = resolve(nv12Program_, "uColorMatrix");
        nv12_.yuvOffset = resolve(nv12Program_, "uYuvOffset");

        // Sampler bindings never change for the lifetime of the program.
        glUseProgram(planarProgram_);
        glUniform1i(planar_.texY, 0);
        glUniform1i(planar_.texU, 1);
        glUniform1i(planar_.texV, 2);
        glUseProgram(nv12Program_);
        glUniform1i(nv12_.texY, 0);
        glUniform1i(nv12_.texUV, 1);
        glUseProgram(0);
        return true;
    }

    bool createQuadBuffer()
    {
        // Two-triangle strip in NDC, texture coords with origin at the bottom
        // left of the uploaded image (v=0 is the first uploaded row). Orientation
        // versus GameMaker's surface convention is fixed up by flipY in
        // drawBoundFrame(), validated by the Android runner test.
        static const GLfloat kQuad[] = {
            -1.0f, -1.0f, 0.0f, 0.0f,
             1.0f, -1.0f, 1.0f, 0.0f,
            -1.0f,  1.0f, 0.0f, 1.0f,
             1.0f,  1.0f, 1.0f, 1.0f,
        };
        drainGlErrors();
        glGenBuffers(1, &quadBuffer_);
        if (quadBuffer_ == 0) {
            glesLog(ANDROID_LOG_ERROR, "createQuadBuffer: glGenBuffers failed (err=0x%04x)",
                static_cast<unsigned>(glGetError()));
            return false;
        }
        glBindBuffer(GL_ARRAY_BUFFER, quadBuffer_);
        glBufferData(GL_ARRAY_BUFFER, sizeof(kQuad), kQuad, GL_STATIC_DRAW);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        const GLenum error = glGetError();
        if (error != GL_NO_ERROR) {
            glesLog(ANDROID_LOG_ERROR, "createQuadBuffer: buffer setup failed (err=0x%04x)", static_cast<unsigned>(error));
            return false;
        }
        return true;
    }

    bool createPlaneTextures()
    {
        drainGlErrors();
        glActiveTexture(GL_TEXTURE0);
        glGenTextures(3, planeTextures_);
        if (planeTextures_[0] == 0 || planeTextures_[1] == 0 || planeTextures_[2] == 0) {
            glesLog(ANDROID_LOG_ERROR, "createPlaneTextures: glGenTextures failed (err=0x%04x)",
                static_cast<unsigned>(glGetError()));
            return false;
        }
        for (GLuint texture : planeTextures_) {
            glBindTexture(GL_TEXTURE_2D, texture);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
        glBindTexture(GL_TEXTURE_2D, 0);
        const GLenum error = glGetError();
        if (error != GL_NO_ERROR) {
            glesLog(ANDROID_LOG_ERROR, "createPlaneTextures: texture setup failed (err=0x%04x)",
                static_cast<unsigned>(error));
            return false;
        }
        return true;
    }

    bool createGlResources()
    {
        const bool ready = createPrograms() && createQuadBuffer() && createPlaneTextures();
        if (!ready) {
            destroyGlResources();
        }
        return ready;
    }

    void destroyGlResources()
    {
        const bool ownsContext = lastContext_ != EGL_NO_CONTEXT
            && eglGetCurrentContext() == lastContext_ && eglGetCurrentDisplay() == lastDisplay_;
        if (ownsContext) {
            if (planarProgram_ != 0) { glDeleteProgram(planarProgram_); }
            if (nv12Program_ != 0) { glDeleteProgram(nv12Program_); }
            if (debugProgram_ != 0) { glDeleteProgram(debugProgram_); }
            if (quadBuffer_ != 0) { glDeleteBuffers(1, &quadBuffer_); }
            glDeleteTextures(3, planeTextures_);
            for (auto& output : outputs_) {
                if (output.framebuffer != 0) {
                    glDeleteFramebuffers(1, &output.framebuffer);
                }
            }
        }
        planarProgram_ = 0;
        nv12Program_ = 0;
        debugProgram_ = 0;
        debugSampler_ = -1;
        debugModeUniform_ = -1;
        debugColor_ = -1;
        planar_ = {};
        nv12_ = {};
        quadBuffer_ = 0;
        for (GLuint& texture : planeTextures_) { texture = 0; }
        planeY_ = {};
        planeU_ = {};
        planeV_ = {};
        for (auto& output : outputs_) { output = {}; }
        glResourcesReady_ = false;
    }

    // -----------------------------------------------------------------------
    // Frame upload
    // -----------------------------------------------------------------------

    static FrameKind classifyFrame(const AVFrame* frame) noexcept
    {
        if (frame == nullptr || frame->width <= 0 || frame->height <= 0) {
            return FrameKind::Unsupported;
        }
        switch (frame->format) {
        case AV_PIX_FMT_YUV420P:
        case AV_PIX_FMT_YUVJ420P:
            return FrameKind::Yuv420Planar;
        case AV_PIX_FMT_NV12:
            return FrameKind::Yuv420Nv12;
        default:
            return FrameKind::Unsupported;
        }
    }

    static bool validPlane(const std::uint8_t* data, std::int32_t stride,
        std::size_t rowBytes, std::int32_t height) noexcept
    {
        const std::int64_t signedStride = stride;
        const auto magnitude = static_cast<std::uint64_t>(signedStride < 0 ? -signedStride : signedStride);
        return data != nullptr && stride != 0 && height > 0 && rowBytes > 0
            && magnitude >= rowBytes
            && rowBytes <= std::numeric_limits<std::size_t>::max() / static_cast<std::size_t>(height)
            && magnitude <= static_cast<std::uint64_t>(std::numeric_limits<std::ptrdiff_t>::max())
                / static_cast<std::uint64_t>(height);
    }

    static bool validFramePlanes(const AVFrame* frame, FrameKind kind) noexcept
    {
        const auto width = static_cast<std::size_t>(frame->width);
        const auto chromaWidth = width / 2 + width % 2;
        const auto chromaHeight = frame->height / 2 + frame->height % 2;
        if (!validPlane(frame->data[0], frame->linesize[0], width, frame->height)) {
            return false;
        }
        if (kind == FrameKind::Yuv420Planar) {
            return validPlane(frame->data[1], frame->linesize[1], chromaWidth, chromaHeight)
                && validPlane(frame->data[2], frame->linesize[2], chromaWidth, chromaHeight);
        }
        return validPlane(frame->data[1], frame->linesize[1], chromaWidth * 2, chromaHeight);
    }

    // Uploads rows into a tightly packed scratch buffer when the source stride
    // differs from the plane width; otherwise uploads directly. Scratch buffers
    // are persistent to avoid per-frame allocations.
    bool uploadPlane(GLuint texture, std::int32_t width, std::int32_t height, const std::uint8_t* data,
        std::int32_t stride, GLenum format, std::vector<std::uint8_t>& scratch, PlaneTexture& cached)
    {
        if (width <= 0 || height <= 0 || data == nullptr) {
            return false;
        }
        const std::size_t rowBytes = format == GL_LUMINANCE_ALPHA
            ? static_cast<std::size_t>(width) * 2
            : static_cast<std::size_t>(width);
        if (!validPlane(data, stride, rowBytes, height)) {
            return false;
        }
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        const bool needsRepack = static_cast<std::int64_t>(stride) != static_cast<std::int64_t>(rowBytes);
        const std::uint8_t* uploadData = data;
        if (needsRepack) {
            const std::size_t required = rowBytes * static_cast<std::size_t>(height);
            if (scratch.size() < required) {
                scratch.resize(required);
            }
            for (std::int32_t row = 0; row < height; ++row) {
                std::memcpy(scratch.data() + static_cast<std::size_t>(row) * rowBytes,
                    data + static_cast<std::ptrdiff_t>(row) * static_cast<std::ptrdiff_t>(stride), rowBytes);
            }
            uploadData = scratch.data();
        }
        const bool sizeChanged = cached.width != width || cached.height != height || cached.format != format;
        if (sizeChanged) {
            glTexImage2D(GL_TEXTURE_2D, 0, format, width, height, 0, format, GL_UNSIGNED_BYTE, uploadData);
            if (glGetError() != GL_NO_ERROR) {
                return false;
            }
            cached.width = width;
            cached.height = height;
            cached.format = format;
        } else {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, format, GL_UNSIGNED_BYTE, uploadData);
        }
        return glGetError() == GL_NO_ERROR;
    }

    bool uploadFrame(const AVFrame* frame, FrameKind kind)
    {
        const std::int32_t width = frame->width;
        const std::int32_t height = frame->height;
        const std::int32_t chromaWidth = width / 2 + width % 2;
        const std::int32_t chromaHeight = height / 2 + height % 2;

        // Bind plane textures on units 0..2 (restored by restoreState()).
        glActiveTexture(GL_TEXTURE0);
        // NOTE: do not pre-set planeY_.width/height here. uploadPlane() uses the
        // cached size to decide between glTexImage2D (allocate storage, first
        // upload or resize) and glTexSubImage2D (fast path). Pre-filling it made
        // the first Y upload take the glTexSubImage2D path on a texture without
        // storage, leaving the luma plane black.
        planeY_.texture = planeTextures_[0];
        planeU_.texture = planeTextures_[1];
        planeV_.texture = planeTextures_[2];

        if (!uploadPlane(planeTextures_[0], width, height, frame->data[0], frame->linesize[0],
                GL_LUMINANCE, scratchY_, planeY_)) {
            return false;
        }
        if (kind == FrameKind::Yuv420Planar) {
            if (!uploadPlane(planeTextures_[1], chromaWidth, chromaHeight, frame->data[1], frame->linesize[1],
                    GL_LUMINANCE, scratchU_, planeU_)) {
                return false;
            }
            if (!uploadPlane(planeTextures_[2], chromaWidth, chromaHeight, frame->data[2], frame->linesize[2],
                    GL_LUMINANCE, scratchV_, planeV_)) {
                return false;
            }
        } else {
            // NV12: U/V interleaved as LUMINANCE_ALPHA (L=U, A=V).
            if (!uploadPlane(planeTextures_[1], chromaWidth, chromaHeight, frame->data[1], frame->linesize[1],
                    GL_LUMINANCE_ALPHA, scratchU_, planeU_)) {
                return false;
            }
        }
        glBindTexture(GL_TEXTURE_2D, 0);
        return true;
    }

    // -----------------------------------------------------------------------
    // Colour conversion
    // -----------------------------------------------------------------------

    struct ColorTransform {
        float matrix[9]{};
        float offset[3]{};
    };

    static ColorTransform makeColorTransform(const AVFrame* frame) noexcept
    {
        // YUV -> RGB rows in column-major order for glUniformMatrix3fv, with the
        // per-channel offsets subtracted first (yuv - uYuvOffset).
        //
        //   rgb = M * (yuv - offset)
        //   M = [ KY | U | V ] columns, so m[0..2] is the Y column,
        //   m[3..5] the U column and m[6..8] the V column.
        //
        // BT.601/709/2020 matrices follow the standard limited/full-range
        // conversion:
        //   limited: yScale = 255/219, uvScale = 255/224
        //   full:    yScale = 1,       uvScale = 1
        //   Y' = (Y - 16/255) * yScale            (limited)
        //   U' = (U - 128/255) * uvScale
        //   R  = Y' + 2*(1-Kr)              * V'
        //   G  = Y' - 2*(1-Kr)*Kr/Kg        * V' - 2*(1-Kb)*Kb/Kg * U'
        //   B  = Y' + 2*(1-Kb)              * U'
        const bool jpeg = frame->format == AV_PIX_FMT_YUVJ420P;
        const bool fullRange = jpeg || frame->color_range == AVCOL_RANGE_JPEG;
        const int colorspace = frame->colorspace;
        const bool bt2020 = colorspace == AVCOL_SPC_BT2020_NCL || colorspace == AVCOL_SPC_BT2020_CL;
        const bool bt709 = colorspace == AVCOL_SPC_BT709
            || (colorspace == AVCOL_SPC_UNSPECIFIED && frame->height >= 720);

        float kr = 0.299f;
        float kb = 0.114f;
        if (bt2020) {
            kr = 0.2627f;
            kb = 0.0593f;
        } else if (bt709) {
            kr = 0.2126f;
            kb = 0.0722f;
        }
        const float kg = 1.0f - kr - kb;
        const float yScale = fullRange ? 1.0f : 255.0f / 219.0f;
        const float uvScale = fullRange ? 1.0f : 255.0f / 224.0f;
        const float uRed = 0.0f;
        const float vRed = 2.0f * (1.0f - kr) * uvScale;
        const float uGreen = -2.0f * (1.0f - kb) * kb / kg * uvScale;
        const float vGreen = -2.0f * (1.0f - kr) * kr / kg * uvScale;
        const float uBlue = 2.0f * (1.0f - kb) * uvScale;
        const float vBlue = 0.0f;

        ColorTransform transform{};
        transform.offset[0] = fullRange ? 0.0f : 16.0f / 255.0f;
        transform.offset[1] = 128.0f / 255.0f;
        transform.offset[2] = 128.0f / 255.0f;
        transform.matrix[0] = yScale;
        transform.matrix[1] = yScale;
        transform.matrix[2] = yScale;
        transform.matrix[3] = uRed;
        transform.matrix[4] = uGreen;
        transform.matrix[5] = uBlue;
        transform.matrix[6] = vRed;
        transform.matrix[7] = vGreen;
        transform.matrix[8] = vBlue;
        return transform;
    }

    // -----------------------------------------------------------------------
    // Draw
    // -----------------------------------------------------------------------

    bool drawBoundFrame(const OutputBinding& binding, const AVFrame* frame, FrameKind kind, const PresentRect& dest)
    {
        // The bound surface is already the final output size (the player applies
        // the output limit before presenting), so the quad covers the whole FBO.
        // dest is kept for the sub-rectangle case a future caller may use; it
        // currently matches the full output surface on every path.
        (void)dest;
        const bool nv12 = kind == FrameKind::Yuv420Nv12;
        const GLuint program = nv12 ? nv12Program_ : planarProgram_;
        const Uniforms& uniforms = nv12 ? nv12_ : planar_;
        if (program == 0) {
            return false;
        }

        glBindFramebuffer(GL_FRAMEBUFFER, binding.framebuffer);
        const GLenum fboStatus = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        GLint attachmentType = 0;
        GLint attachmentTexture = 0;
        glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
            GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &attachmentType);
        glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
            GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &attachmentTexture);
        if (fboStatus != GL_FRAMEBUFFER_COMPLETE || attachmentType != GL_TEXTURE
            || static_cast<GLuint>(attachmentTexture) != binding.texture || glGetError() != GL_NO_ERROR) {
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            return false;
        }
        glViewport(0, 0, binding.width, binding.height);
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_DITHER);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

        glUseProgram(program);

        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, planeTextures_[0]);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, planeTextures_[1]);
        if (!nv12) {
            glActiveTexture(GL_TEXTURE2);
            glBindTexture(GL_TEXTURE_2D, planeTextures_[2]);
        }
        glActiveTexture(GL_TEXTURE0);

        const ColorTransform transform = makeColorTransform(frame);
        glUniformMatrix3fv(uniforms.colorMatrix, 1, GL_FALSE, transform.matrix);
        glUniform3fv(uniforms.yuvOffset, 1, transform.offset);

        // Bring-up/diagnostic hook (adb setprop debug.ivideo.gles_debug N):
        //   1 = solid red quad, 2 = luma (Y) as grey, 3 = U plane as grey,
        //   4 = V plane as grey. Used to tell texture upload/orientation issues
        //   apart from colour-conversion issues via the runner test readback.
        const int debugMode = debugShaderMode();
        if (debugMode > 0 && debugProgram_ != 0) {
            glUseProgram(debugProgram_);
            glUniform1i(debugSampler_, debugMode == 2 ? 0 : (debugMode == 3 ? 1 : 2));
            glUniform1i(debugModeUniform_, debugMode == 1 ? 0 : 1);
            glUniform4f(debugColor_, 1.0f, 0.0f, 0.0f, 1.0f);
        }

        glBindBuffer(GL_ARRAY_BUFFER, quadBuffer_);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), nullptr);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat),
            reinterpret_cast<const void*>(2 * sizeof(GLfloat)));

        // The bound surface is already the final output size (the player applies
        // the output limit before presenting), so the quad covers the whole FBO.
        // If a future caller presents into a sub-rectangle, scale/offset the NDC
        // quad here; keeping the common path to a plain 4-vertex draw.
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

        glDisableVertexAttribArray(0);
        glDisableVertexAttribArray(1);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        return true;
    }

    // -----------------------------------------------------------------------
    // GL state save / restore. Only the state touched above is captured.
    // -----------------------------------------------------------------------

    static void saveState(SavedGlState& state)
    {
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &state.framebuffer);
        glGetIntegerv(GL_CURRENT_PROGRAM, &state.program);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &state.activeTexture);
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &state.arrayBuffer);
        glGetIntegerv(GL_VIEWPORT, state.viewport);
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &state.unpackAlignment);
        glGetIntegerv(GL_SCISSOR_BOX, state.scissorBox);
        glGetBooleanv(GL_COLOR_WRITEMASK, state.colorMask);
        state.blend = glIsEnabled(GL_BLEND);
        state.depthTest = glIsEnabled(GL_DEPTH_TEST);
        state.cullFace = glIsEnabled(GL_CULL_FACE);
        state.scissorTest = glIsEnabled(GL_SCISSOR_TEST);
        state.dither = glIsEnabled(GL_DITHER);

        for (int unit = 0; unit < 3; ++unit) {
            glActiveTexture(static_cast<GLenum>(GL_TEXTURE0 + unit));
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &state.units[unit].binding2d);
        }
        glActiveTexture(static_cast<GLenum>(state.activeTexture));

        for (int attrib = 0; attrib < 2; ++attrib) {
            auto& saved = state.attribs[attrib];
            glGetVertexAttribiv(static_cast<GLuint>(attrib), GL_VERTEX_ATTRIB_ARRAY_ENABLED, &saved.enabled);
            glGetVertexAttribiv(static_cast<GLuint>(attrib), GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &saved.buffer);
            glGetVertexAttribiv(static_cast<GLuint>(attrib), GL_VERTEX_ATTRIB_ARRAY_SIZE, &saved.size);
            glGetVertexAttribiv(static_cast<GLuint>(attrib), GL_VERTEX_ATTRIB_ARRAY_TYPE, &saved.type);
            glGetVertexAttribiv(static_cast<GLuint>(attrib), GL_VERTEX_ATTRIB_ARRAY_STRIDE, &saved.stride);
            glGetVertexAttribiv(static_cast<GLuint>(attrib), GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &saved.normalized);
            glGetVertexAttribPointerv(static_cast<GLuint>(attrib), GL_VERTEX_ATTRIB_ARRAY_POINTER, &saved.pointer);
        }
    }

    static void restoreState(const SavedGlState& state)
    {
        glUseProgram(static_cast<GLuint>(state.program));
        glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(state.framebuffer));
        glViewport(state.viewport[0], state.viewport[1], state.viewport[2], state.viewport[3]);
        glPixelStorei(GL_UNPACK_ALIGNMENT, state.unpackAlignment);
        glScissor(state.scissorBox[0], state.scissorBox[1], state.scissorBox[2], state.scissorBox[3]);
        glColorMask(state.colorMask[0], state.colorMask[1], state.colorMask[2], state.colorMask[3]);
        if (state.blend == GL_TRUE) { glEnable(GL_BLEND); } else { glDisable(GL_BLEND); }
        if (state.depthTest == GL_TRUE) { glEnable(GL_DEPTH_TEST); } else { glDisable(GL_DEPTH_TEST); }
        if (state.cullFace == GL_TRUE) { glEnable(GL_CULL_FACE); } else { glDisable(GL_CULL_FACE); }
        if (state.scissorTest == GL_TRUE) { glEnable(GL_SCISSOR_TEST); } else { glDisable(GL_SCISSOR_TEST); }
        if (state.dither == GL_TRUE) { glEnable(GL_DITHER); } else { glDisable(GL_DITHER); }

        // Vertex attribute state must be restored before the array buffer
        // binding, because glVertexAttribPointer resolves against it.
        for (int attrib = 0; attrib < 2; ++attrib) {
            const auto& saved = state.attribs[attrib];
            glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(saved.buffer));
            glVertexAttribPointer(static_cast<GLuint>(attrib), saved.size, static_cast<GLenum>(saved.type),
                static_cast<GLboolean>(saved.normalized), saved.stride, saved.pointer);
            if (saved.enabled == GL_TRUE) {
                glEnableVertexAttribArray(static_cast<GLuint>(attrib));
            } else {
                glDisableVertexAttribArray(static_cast<GLuint>(attrib));
            }
        }
        glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(state.arrayBuffer));

        for (int unit = 0; unit < 3; ++unit) {
            glActiveTexture(static_cast<GLenum>(GL_TEXTURE0 + unit));
            glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(state.units[unit].binding2d));
        }
        glActiveTexture(static_cast<GLenum>(state.activeTexture));
    }

    struct Uniforms {
        GLint texY = -1;
        GLint texU = -1;
        GLint texV = -1;
        GLint texUV = -1;
        GLint colorMatrix = -1;
        GLint yuvOffset = -1;
    };

    bool initialized_ = false;
    std::atomic<bool> available_{false};
    bool glResourcesReady_ = false;
    EGLDisplay lastDisplay_ = EGL_NO_DISPLAY;
    EGLContext lastContext_ = EGL_NO_CONTEXT;
    std::uint64_t contextGeneration_ = 0;
    int contextRebuildFailures_ = 0;
    EGLint eglConfigId_ = 0;

    GLuint planarProgram_ = 0;
    GLuint nv12Program_ = 0;
    GLuint debugProgram_ = 0;
    GLint debugSampler_ = -1;
    GLint debugModeUniform_ = -1;
    GLint debugColor_ = -1;
    Uniforms planar_{};
    Uniforms nv12_{};
    GLuint quadBuffer_ = 0;
    GLuint planeTextures_[3]{};

    PlaneTexture planeY_{};
    PlaneTexture planeU_{};
    PlaneTexture planeV_{};
    std::vector<std::uint8_t> scratchY_;
    std::vector<std::uint8_t> scratchU_;
    std::vector<std::uint8_t> scratchV_;

    OutputBinding outputs_[kMaxOutputs]{};
    inline static std::int32_t nextBindingId_ = 0;

    std::uint64_t uploadCount_ = 0;
    std::uint64_t failCount_ = 0;
    std::uint64_t presentTotalUs_ = 0;
    std::uint64_t presentMaxUs_ = 0;
    std::uint64_t perfSamples_ = 0;
    int presentLogCount_ = 0;
    int unsupportedLogCount_ = 0;
};

} // namespace

std::unique_ptr<IVideoGpuBackend> createVideoGpuBackend()
{
    return std::make_unique<GlesGpuBackend>();
}

} // namespace ivideo

#endif // defined(__ANDROID__)
