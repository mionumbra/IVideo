// Standalone native micro-benchmark for the IVideo v2 native core.
#include "IVideo_core.h"
#include "IVideo_ffmpeg_decoder.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

using SteadyClock = std::chrono::steady_clock;

double toMs(SteadyClock::duration duration)
{
    return std::chrono::duration<double, std::milli>(duration).count();
}

double toUs(SteadyClock::duration duration)
{
    return std::chrono::duration<double, std::micro>(duration).count();
}

struct Stats {
    double avg = 0.0;
    double p50 = 0.0;
    double p95 = 0.0;
    double p99 = 0.0;
    double min = 0.0;
    double max = 0.0;
};

Stats summarize(std::vector<double> samples)
{
    Stats stats;
    if (samples.empty()) {
        return stats;
    }
    std::sort(samples.begin(), samples.end());
    const auto percentile = [&samples](double fraction) {
        const std::size_t index = static_cast<std::size_t>(std::min<double>(
            static_cast<double>(samples.size()) - 1.0, std::floor(fraction * static_cast<double>(samples.size()))));
        return samples[index];
    };
    double sum = 0.0;
    for (const double value : samples) {
        sum += value;
    }
    stats.avg = sum / static_cast<double>(samples.size());
    stats.p50 = percentile(0.50);
    stats.p95 = percentile(0.95);
    stats.p99 = percentile(0.99);
    stats.min = samples.front();
    stats.max = samples.back();
    return stats;
}

double processCpuMs()
{
#ifdef _WIN32
    FILETIME creation{};
    FILETIME exit{};
    FILETIME kernel{};
    FILETIME user{};
    if (!GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user)) {
        return 0.0;
    }
    const auto fileTimeToU64 = [](const FILETIME& value) {
        ULARGE_INTEGER converted{};
        converted.LowPart = value.dwLowDateTime;
        converted.HighPart = value.dwHighDateTime;
        return converted.QuadPart;
    };
    const std::uint64_t total = fileTimeToU64(kernel) + fileTimeToU64(user);
    return static_cast<double>(total) / 10'000.0; // 100ns -> ms
#else
    return 0.0;
#endif
}

void printJson(const std::string& body)
{
    std::printf("IVIDEO_NATIVE_BENCH {%s}\n", body.c_str());
}

std::string jsonValue(double value)
{
    char buffer[64]{};
    std::snprintf(buffer, sizeof(buffer), "%.3f", value);
    return std::string(buffer);
}

std::string jsonInt(std::int64_t value)
{
    char buffer[32]{};
    std::snprintf(buffer, sizeof(buffer), "%lld", static_cast<long long>(value));
    return std::string(buffer);
}

bool fileExists(const std::string& path)
{
    FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        return false;
    }
    std::fclose(file);
    return true;
}

// ---------------------------------------------------------------------------
// Decoder-level: software decode throughput + conversion cost.
// ---------------------------------------------------------------------------

struct DecodeBench {
    std::int64_t frames = 0;
    double decodeFps = 0.0;
    double convertFps = 0.0;
    double decodeFrameMs = 0.0;
    double convertFrameMs = 0.0;
    double openMs = 0.0;
    double demuxMs = 0.0;
    double streamInfoMs = 0.0;
    double codecMs = 0.0;
    double firstFrameMs = 0.0;
    bool skippedStreamInfo = false;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::int32_t frameBytes = 0;
};

bool runDecoderBench(const std::string& path, DecodeBench& result, std::string& error)
{
    // Pass 1: decode only (no conversion) to isolate codec throughput.
    {
        FFmpegDecoder decoder;
        const auto openStart = SteadyClock::now();
        if (!decoder.open(path, OutputLimit{}, error)) {
            return false;
        }
        result.openMs = toMs(SteadyClock::now() - openStart);
        result.demuxMs = decoder.openTimings().demuxMs;
        result.streamInfoMs = decoder.openTimings().streamInfoMs;
        result.codecMs = decoder.openTimings().codecMs;
        result.firstFrameMs = decoder.openTimings().firstFrameMs;
        result.skippedStreamInfo = decoder.openTimings().skippedStreamInfo;
        result.width = decoder.sourceWidth();
        result.height = decoder.sourceHeight();
        result.frameBytes = decoder.frameBytes();
        const auto start = SteadyClock::now();
        std::int64_t frames = 0;
        for (;;) {
            AVFrame* frame = nullptr;
            const auto status = decoder.readFrame(frame, error);
            if (status == FFmpegDecoder::ReadStatus::EndOfStream) {
                break;
            }
            if (status == FFmpegDecoder::ReadStatus::Error) {
                return false;
            }
            ++frames;
            static_cast<void>(frame);
        }
        const double seconds = std::chrono::duration<double>(SteadyClock::now() - start).count();
        result.frames = frames;
        result.decodeFps = seconds > 0.0 ? static_cast<double>(frames) / seconds : 0.0;
        result.decodeFrameMs = frames > 0 ? seconds * 1000.0 / static_cast<double>(frames) : 0.0;
    }
    // Pass 2: decode + RGBA conversion into one reusable buffer.
    {
        FFmpegDecoder decoder;
        if (!decoder.open(path, OutputLimit{}, error)) {
            return false;
        }
        std::vector<std::uint8_t> buffer(static_cast<std::size_t>(std::max<std::int32_t>(decoder.frameBytes(), 1)));
        const auto start = SteadyClock::now();
        std::int64_t frames = 0;
        for (;;) {
            AVFrame* frame = nullptr;
            const auto status = decoder.readFrame(frame, error);
            if (status == FFmpegDecoder::ReadStatus::EndOfStream) {
                break;
            }
            if (status == FFmpegDecoder::ReadStatus::Error) {
                return false;
            }
            if (decoder.convertInto(frame, buffer.data(), error) != FFmpegDecoder::ConvertStatus::Ok) {
                return false;
            }
            ++frames;
        }
        const double seconds = std::chrono::duration<double>(SteadyClock::now() - start).count();
        result.convertFps = seconds > 0.0 ? static_cast<double>(frames) / seconds : 0.0;
        result.convertFrameMs = frames > 0 ? seconds * 1000.0 / static_cast<double>(frames) : 0.0;
    }
    return true;
}

void reportDecoderBench(const std::string& label, const DecodeBench& result)
{
    std::printf("[decode:%s] %ux%u frames=%lld open=%.2fms (demux=%.2f info=%.2f codec=%.2f first=%.2f skipInfo=%d) "
                "decode=%.2ffps (%.3fms/frame) decode+convert=%.2ffps (%.3fms/frame)\n",
        label.c_str(), result.width, result.height, static_cast<long long>(result.frames), result.openMs,
        result.demuxMs, result.streamInfoMs, result.codecMs, result.firstFrameMs, result.skippedStreamInfo ? 1 : 0,
        result.decodeFps, result.decodeFrameMs, result.convertFps, result.convertFrameMs);
    std::string body = "\"bench\":\"decode_" + label + "\",\"width\":" + jsonInt(result.width)
        + ",\"height\":" + jsonInt(result.height) + ",\"frames\":" + jsonInt(result.frames)
        + ",\"open_ms\":" + jsonValue(result.openMs)
        + ",\"streaminfo_skipped\":" + std::string(result.skippedStreamInfo ? "true" : "false")
        + ",\"decode_fps\":" + jsonValue(result.decodeFps)
        + ",\"decode_ms\":" + jsonValue(result.decodeFrameMs)
        + ",\"convert_fps\":" + jsonValue(result.convertFps)
        + ",\"convert_ms\":" + jsonValue(result.convertFrameMs);
    printJson(body);
}

// ---------------------------------------------------------------------------
// Player-level: update() overhead, realtime playback, seek latency, open.
// ---------------------------------------------------------------------------

struct PlayerBench {
    std::int32_t frameBytes = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    double openMs = 0.0;
    Stats pausedUpdateUs;
    Stats playbackUpdateUs;
    std::int64_t presentedFrames = 0;
    std::int64_t playbackTicks = 0;
    double playbackSeconds = 0.0;
    double cpuMs = 0.0;
    double fps = 0.0;
    Stats seekMs;
    std::int64_t seeks = 0;
};

bool waitForReady(VideoPlayerCore& player, double timeoutSeconds, double& firstFrameMs)
{
    const auto start = SteadyClock::now();
    for (;;) {
        const auto result = player.update(0.0, true);
        static_cast<void>(result);
        if (player.formatGeneration() > 0 && player.frameBytes() > 0) {
            firstFrameMs = toMs(SteadyClock::now() - start);
            return true;
        }
        if (toMs(SteadyClock::now() - start) > timeoutSeconds * 1000.0) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
}

bool runPlayerBench(const std::string& path, double playbackSeconds, PlayerBench& bench, std::string& error)
{
    // Bound storage must outlive the player, including every early return.
    PlayerStatusBuffer status{};
    std::vector<std::uint8_t> upload;
    const auto openStart = SteadyClock::now();
    auto player = std::make_unique<VideoPlayerCore>(path, OutputLimit{});
    double firstFrameMs = 0.0;
    player->start();
    if (!waitForReady(*player, 10.0, firstFrameMs)) {
        error = "player did not become ready";
        return false;
    }
    bench.openMs = toMs(SteadyClock::now() - openStart);
    bench.frameBytes = player->frameBytes();
    bench.width = static_cast<std::uint32_t>(player->width());
    bench.height = static_cast<std::uint32_t>(player->height());
    if (bench.frameBytes <= 0) {
        error = "player reported no frame bytes";
        return false;
    }
    upload.resize(static_cast<std::size_t>(bench.frameBytes) * 3);
    player->bindStatusBuffer(&status, sizeof(status));
    const auto slots = player->bindUploadBuffer(upload.data(), upload.size());
    if (slots <= 0) {
        error = "bindUploadBuffer failed";
        return false;
    }

    // Paused update overhead (pure per-call cost, no new frames should appear).
    {
        std::vector<double> samples;
        samples.reserve(20000);
        for (int index = 0; index < 20000; ++index) {
            const auto start = SteadyClock::now();
            const auto result = player->update(0.0, true);
            samples.push_back(toUs(SteadyClock::now() - start));
            static_cast<void>(result);
        }
        bench.pausedUpdateUs = summarize(samples);
    }

    // Realtime playback: one update per 1/60 s tick like a GameMaker Step event.
    {
        const auto start = SteadyClock::now();
        const double cpuStart = processCpuMs();
        const auto tick = std::chrono::duration<double>(1.0 / 60.0);
        std::vector<double> samples;
        samples.reserve(static_cast<std::size_t>(playbackSeconds * 60.0) + 16);
        auto nextTick = start;
        std::int64_t ticks = 0;
        std::int64_t presented = 0;
        for (;;) {
            const double elapsed = std::chrono::duration<double>(SteadyClock::now() - start).count();
            if (elapsed >= playbackSeconds) {
                break;
            }
            const auto updateStart = SteadyClock::now();
            const auto result = player->update(elapsed, false);
            samples.push_back(toUs(SteadyClock::now() - updateStart));
            if (result.newFrame) {
                ++presented;
            }
            ++ticks;
            nextTick += std::chrono::duration_cast<SteadyClock::duration>(tick);
            std::this_thread::sleep_until(nextTick);
        }
        bench.playbackSeconds = std::chrono::duration<double>(SteadyClock::now() - start).count();
        bench.cpuMs = processCpuMs() - cpuStart;
        bench.playbackUpdateUs = summarize(samples);
        bench.presentedFrames = presented;
        bench.playbackTicks = ticks;
        bench.fps = bench.playbackSeconds > 0.0 ? static_cast<double>(presented) / bench.playbackSeconds : 0.0;
    }

    // Seek latency: request a target, poll update until a frame at/after it appears.
    {
        std::vector<double> samples;
        const double duration = player->duration() > 0.0 ? player->duration() : 2.0;
        for (int seekIndex = 0; seekIndex < 10; ++seekIndex) {
            const double fraction = static_cast<double>(seekIndex + 1) / 11.0;
            const double target = std::min(duration * 0.95, duration * fraction);
            const auto start = SteadyClock::now();
            if (!player->seek(target)) {
                error = "seek failed";
                return false;
            }
            bool presented = false;
            const auto deadline = start + std::chrono::seconds(3);
            while (SteadyClock::now() < deadline) {
                const auto result = player->update(target, true);
                if (result.newFrame) {
                    presented = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::microseconds(500));
            }
            if (!presented) {
                error = "seek did not present a frame";
                return false;
            }
            samples.push_back(toMs(SteadyClock::now() - start));
            ++bench.seeks;
        }
        bench.seekMs = summarize(samples);
    }

    player->close();
    return true;
}

void reportPlayerBench(const std::string& label, const PlayerBench& bench)
{
    std::printf(
        "[player:%s] %ux%u bytes=%d open=%.2fms update(paused): avg=%.2fus p95=%.2fus | realtime: %.1ffps "
        "%.3fms/tick avg p99=%.3fms cpu=%.0fms | seek: avg=%.2fms p50=%.2fms p95=%.2fms\n",
        label.c_str(), bench.width, bench.height, bench.frameBytes, bench.openMs, bench.pausedUpdateUs.avg,
        bench.pausedUpdateUs.p95, bench.fps, bench.playbackUpdateUs.avg / 1000.0, bench.playbackUpdateUs.p99 / 1000.0,
        bench.cpuMs, bench.seekMs.avg, bench.seekMs.p50, bench.seekMs.p95);
    std::string body = "\"bench\":\"player_" + label + "\",\"width\":" + jsonInt(bench.width)
        + ",\"height\":" + jsonInt(bench.height) + ",\"frame_bytes\":" + jsonInt(bench.frameBytes)
        + ",\"open_ms\":" + jsonValue(bench.openMs)
        + ",\"paused_update_us\":" + jsonValue(bench.pausedUpdateUs.avg)
        + ",\"paused_update_p99_us\":" + jsonValue(bench.pausedUpdateUs.p99)
        + ",\"playback_update_us\":" + jsonValue(bench.playbackUpdateUs.avg)
        + ",\"playback_update_p99_us\":" + jsonValue(bench.playbackUpdateUs.p99)
        + ",\"playback_fps\":" + jsonValue(bench.fps)
        + ",\"presented_frames\":" + jsonInt(bench.presentedFrames)
        + ",\"ticks\":" + jsonInt(bench.playbackTicks)
        + ",\"playback_seconds\":" + jsonValue(bench.playbackSeconds)
        + ",\"process_cpu_ms\":" + jsonValue(bench.cpuMs)
        + ",\"seek_avg_ms\":" + jsonValue(bench.seekMs.avg)
        + ",\"seek_p50_ms\":" + jsonValue(bench.seekMs.p50)
        + ",\"seek_p95_ms\":" + jsonValue(bench.seekMs.p95)
        + ",\"seeks\":" + jsonInt(bench.seeks);
    printJson(body);
}

} // namespace

int main(int argc, char** argv)
{
    std::string mediaDir = "bench/media";
    if (argc > 1) {
        mediaDir = argv[1];
    }
    std::printf("IVideo native bench: media=%s\n", mediaDir.c_str());

    const std::string hd = mediaDir + "/1080p60.mp4";
    const std::string uhd = mediaDir + "/2160p60_hevc.mp4";

    bool anyFailure = false;
    if (fileExists(hd)) {
        for (const char* label : {"1080p60_sw"}) {
            DecodeBench decodeBench;
            std::string error;
            if (runDecoderBench(hd, decodeBench, error)) {
                reportDecoderBench(label, decodeBench);
            } else {
                std::printf("[decode:%s] FAILED: %s\n", label, error.c_str());
                anyFailure = true;
            }
        }
        for (const char* label : {"1080p60_player"}) {
            PlayerBench playerBench;
            std::string error;
            if (runPlayerBench(hd, 5.0, playerBench, error)) {
                reportPlayerBench(label, playerBench);
            } else {
                std::printf("[player:%s] FAILED: %s\n", label, error.c_str());
                anyFailure = true;
            }
        }
    } else {
        std::printf("skipping 1080p60: %s missing\n", hd.c_str());
    }
    if (fileExists(uhd)) {
        DecodeBench decodeBench;
        std::string error;
        if (runDecoderBench(uhd, decodeBench, error)) {
            reportDecoderBench("2160p60_sw", decodeBench);
        } else {
            std::printf("[decode:2160p60_sw] FAILED: %s\n", error.c_str());
            anyFailure = true;
        }
    } else {
        std::printf("skipping 2160p60: %s missing\n", uhd.c_str());
    }

    std::printf(anyFailure ? "IVIDEO_NATIVE_BENCH_RESULT: FAIL\n" : "IVIDEO_NATIVE_BENCH_RESULT: PASS\n");
    return anyFailure ? 1 : 0;
}
