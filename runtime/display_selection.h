#pragma once
#include <cstdint>

struct Process;

namespace display {

enum Output : unsigned { kTv, kDrc };

// Whose front scan buffers the window shows: the display owner's from its first flip as owner that
// copied a frame to a scan buffer. Until then the window keeps the frame it showed, as the
// console's scan-out keeps the last frame while the next title loads. Until an owner is set, the
// first process that flips owns the display.
class Selection {
    uint64_t owner = 0, held = 0;

public:
    void set_owner(uint64_t process) {
        if (process == owner) return;
        if (!held) held = owner;
        owner = process;
    }
    // A process flipped, with a new frame in a scan buffer or not. Returns whether the window shows
    // the process's frames.
    bool flipped(uint64_t process, bool copied) {
        if (!owner) owner = process;
        if (process == owner && copied) held = 0;
        return process == shown();
    }
    uint64_t shown() const { return held ? held : owner; }
};

} // namespace display
