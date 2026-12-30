// Replays a recorded command stream through the real command processor and renderer.
#pragma once
#include "latte_capture.h"
#include <array>
#include <atomic>
#include <functional>

namespace latte {

struct ReplayOptions {
    uint32_t passes = 3; // measured passes
    bool hash = false;   // hash the images each frame shows
    // Unmeasured passes first. The first pass fills the caches, and the next can still cost a few
    // percent more than the ones after it.
    uint32_t warmups = 3;
};

struct ReplayFrame {
    // CPU time of this thread in the command processor and renderer.
    uint64_t cp_ns = 0;
    // User-mode instructions in the same work, 0 without a hardware counter.
    uint64_t instructions = 0;
    // GPU batches that finished since the previous frame.
    uint64_t gpu_ns = 0;
    uint64_t draws = 0, flushes = 0, submits = 0;
    bool shown = false;               // false if the images it shows were drawn before the recording
    std::array<uint64_t, 2> images{}; // by display::Output, 0 without an image
};

struct ReplayPass {
    std::vector<ReplayFrame> frames;
    uint64_t draws = 0, retired = 0; // the processor's totals, as in CaptureFrame
};

// Runs in the calling thread's process, whose guest memory holds nothing else. The warm-ups come first.
// Throws std::runtime_error when the processor faults or cannot get past a wait.
void replay(const CaptureFile &file, const ReplayOptions &options, const std::atomic<bool> &stop,
            const std::function<void(unsigned pass, const ReplayPass &)> &report);
// replay() with a report on stdout.
void replay_and_print(const CaptureFile &file, const ReplayOptions &options, const std::atomic<bool> &stop);

// Hashes of the images the calling thread's process shows on the TV and the GamePad.
std::array<uint64_t, 2> shown_images();

}
