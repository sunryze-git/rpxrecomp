#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>

namespace gx2::vk {
struct FrameStats {
    std::atomic<bool> enabled{};
    std::mutex lock;
    struct Sample {
        uint64_t frames{}, elapsed{}, longest{}, draws{}, draw_cpu{}, draw_time{};
        uint64_t waits{}, readback{}, submits{}, stages{}, pipelines{}, deferred{};
    } sample;
    bool primed{};

    void record(uint64_t interval, uint32_t draws, uint64_t cpu, uint64_t draw,
                uint64_t waits, uint64_t readback, uint64_t submits,
                uint64_t stages, uint64_t pipelines, uint64_t deferred) {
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
        sample.stages += stages;
        sample.pipelines += pipelines;
        sample.deferred += deferred;
    }

    void poll(bool show, char *out, size_t size) {
        Sample s;
        {
            std::lock_guard guard(lock);
            enabled = show;
            if (!show) primed = false;
            s = sample;
            sample = {};
        }
        if (!s.elapsed) {
            std::snprintf(out, size, "GX2   Waiting for frames");
            return;
        }
        const double frames = s.frames, ms = frames * 1e6;
        std::snprintf(out, size,
            "GX2   %.1f FPS   %.1f ms   max %.1f ms\n"
            "Draws %.0f   CPU %.1f ms   wall %.1f ms\n"
            "Wait %.1f ms   readback %.1f ms   submits %.1f\n"
            "New stages %llu   pipelines %llu   deferred %llu",
            frames * 1e9 / s.elapsed, s.elapsed / ms, s.longest / 1e6,
            s.draws / frames, s.draw_cpu / ms, s.draw_time / ms,
            s.waits / ms, s.readback / ms, s.submits / frames,
            (unsigned long long)s.stages, (unsigned long long)s.pipelines, (unsigned long long)s.deferred);
    }
};
inline FrameStats frame_stats;
}
