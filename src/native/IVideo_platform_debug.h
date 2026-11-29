#pragma once

// Opt-in diagnostics for the native ABI / GPU bring-up.
//
// Enable with the environment variable IVIDEO_DEBUG_LOG (any value). Output is
// appended to %TEMP%\ivideo-abi.log (or /tmp/ivideo-abi.log). Disabled by
// default and gated behind a single cached bool so it has no cost on the hot
// path beyond one predictable branch in the few instrumented sites.
//
// This is intentionally tiny and easy to strip: every call site is a single
// ivideo::debug::log(...) line.

#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#ifdef __ANDROID__
#include <android/log.h>
#include <sys/system_properties.h>
#endif

namespace ivideo::debug {

inline bool enabled() noexcept
{
#ifdef __ANDROID__
    // Android has no practical way to set process environment variables before
    // the runner starts, and adb-set system properties are not reliably
    // readable from an app sandbox on every device. During bring-up the ABI
    // diagnostics therefore go to logcat unconditionally (tag IVideoDBG); they
    // only fire on cold paths (open/format change/bind), not per frame.
    return true;
#else
    static const bool value = std::getenv("IVIDEO_DEBUG_LOG") != nullptr;
    return value;
#endif
}

#ifndef __ANDROID__
inline std::string logPath()
{
    std::string path;
#ifdef _WIN32
    const char* temp = std::getenv("TEMP");
    if (temp == nullptr || *temp == '\0') {
        temp = std::getenv("TMP");
    }
    if (temp != nullptr && *temp != '\0') {
        path = temp;
        path += "\\ivideo-abi.log";
        return path;
    }
    path = "ivideo-abi.log";
#else
    path = "/tmp/ivideo-abi.log";
#endif
    return path;
}

inline std::FILE* file() noexcept
{
    static std::FILE* handle = []() -> std::FILE* {
        if (!enabled()) {
            return nullptr;
        }
        std::string path = logPath();
        std::FILE* opened = std::fopen(path.c_str(), "a");
        return opened;
    }();
    return handle;
}
#endif // !__ANDROID__

inline std::mutex& logMutex() noexcept
{
    static std::mutex mutex;
    return mutex;
}

inline void write(const char* format, ...) noexcept
{
    if (!enabled()) {
        return;
    }
#ifdef __ANDROID__
    va_list arguments;
    va_start(arguments, format);
    __android_log_vprint(ANDROID_LOG_INFO, "IVideoDBG", format, arguments);
    va_end(arguments);
    return;
#else
    std::lock_guard lock(logMutex());
    std::FILE* output = file();
    if (output == nullptr) {
        return;
    }
    const auto now = std::chrono::system_clock::now();
    const auto sinceEpoch = now.time_since_epoch();
    const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(sinceEpoch).count();
    const std::size_t threadId = std::hash<std::thread::id>{}(std::this_thread::get_id());
    std::fprintf(output, "[%lld.%03lld][tid=%zu] ", static_cast<long long>(milliseconds / 1000),
        static_cast<long long>(milliseconds % 1000), threadId);
    va_list arguments;
    va_start(arguments, format);
    std::vfprintf(output, format, arguments);
    va_end(arguments);
    std::fputc('\n', output);
    std::fflush(output);
#endif
}

inline void error(const char* format, ...) noexcept
{
    if (!enabled()) {
        return;
    }
#ifdef __ANDROID__
    va_list arguments;
    va_start(arguments, format);
    __android_log_vprint(ANDROID_LOG_ERROR, "IVideoDBG", format, arguments);
    va_end(arguments);
    return;
#else
    std::lock_guard lock(logMutex());
    std::FILE* output = file();
    if (output == nullptr) {
        return;
    }
    const auto now = std::chrono::system_clock::now();
    const auto sinceEpoch = now.time_since_epoch();
    const auto milliseconds = std::chrono::duration_cast<std::chrono::milliseconds>(sinceEpoch).count();
    const std::size_t threadId = std::hash<std::thread::id>{}(std::this_thread::get_id());
    std::fprintf(output, "[%lld.%03lld][tid=%zu][error] ", static_cast<long long>(milliseconds / 1000),
        static_cast<long long>(milliseconds % 1000), threadId);
    va_list arguments;
    va_start(arguments, format);
    std::vfprintf(output, format, arguments);
    va_end(arguments);
    std::fputc('\n', output);
    std::fflush(output);
#endif
}

} // namespace ivideo::debug
