#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <string_view>
#include "performance.h"
#include <mutex>

namespace gx2::vk {
// The UI can create its Vulkan device before the title opens the trace directory.
inline bool frame_profiling_requested() {
    const char *async = std::getenv("RECOMP_TRACE_ASYNC");
    return std::getenv("RECOMP_LATTE_FRAME_STATS") || std::getenv("RECOMP_TRACE_DIR") ||
           (async && std::string_view(async) == "1");
}

struct FrameStats {
    std::atomic<bool> enabled{};
    std::mutex lock;
    CafeUiPerformance sample{};
    uint32_t next{};
    bool primed{};

    void record(uint64_t interval, uint32_t draws, uint64_t cpu, uint64_t draw,
                uint64_t waits, uint64_t readback, uint64_t submits, uint64_t flushes,
                uint64_t stages, uint64_t pipelines, uint64_t deferred,
                uint64_t uploaded, uint64_t downloaded, uint64_t cached,
                uint64_t gpu_time) {
        std::lock_guard guard(lock);
        if (!enabled) return;
        // The first flip can include work from before profiling started.
        if (!primed) {
            primed = true;
            return;
        }
        ++sample.frames;
        sample.elapsed += interval;
        sample.longest = std::max(sample.longest, interval);
        sample.draws += draws;
        sample.draw_cpu += cpu;
        sample.draw_time += draw;
        sample.waits += waits;
        sample.readback += readback;
        sample.submits += submits;
        sample.flushes += flushes;
        sample.stages += stages;
        sample.pipelines += pipelines;
        sample.deferred += deferred;
        sample.uploaded += uploaded;
        sample.downloaded += downloaded;
        sample.cached += cached;
        sample.gpu_time += gpu_time;
        sample.intervals[next] = interval;
        next = (next + 1) % CafeUiPerformance::capacity;
        if (sample.count < CafeUiPerformance::capacity) ++sample.count;
    }

    void poll(bool show, CafeUiPerformance &out) {
        std::lock_guard guard(lock);
        enabled = show;
        if (!show) {
            primed = false;
            next = 0;
            sample = {};
        }
        out = sample;
        if (out.count == CafeUiPerformance::capacity)
            std::rotate(out.intervals, out.intervals + next, out.intervals + out.count);
        static_cast<CafeUiFrameTotals &>(sample) = {};
    }
};
inline FrameStats frame_stats;
}
