#pragma once
// Saves the GamePad samples a program reads and feeds them back in the same order. Counting reads, not
// time, keeps each sample on the same step of the program when frames take longer or shorter.
#include "pad_input.h"
#include "runtime.h"
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <type_traits>

namespace input_recording {

struct Sample {
    uint32_t buttons = 0;
    float left_x = 0, left_y = 0, right_x = 0, right_y = 0;
    uint32_t touched = 0, touch_x = 0, touch_y = 0;
    display::pad::Motion motion;
};
static_assert(std::is_trivially_copyable_v<Sample> && sizeof(Sample) == 26 * 4);

class Recording {
    struct Close {
        void operator()(FILE *file) const { fclose(file); }
    };
    static constexpr char kMagic[8] = {'C', 'A', 'F', 'E', 'P', 'A', 'D', '1'};
    std::unique_ptr<FILE, Close> out, in;
    uint32_t replayed = 0;

public:
    // Either path may be null or empty.
    Recording(const char *record, const char *replay) {
        if (replay && *replay) {
            in.reset(fopen(replay, "rb"));
            char magic[sizeof kMagic];
            if (!in) log_line("cannot open the input replay %s", replay);
            else if (fread(magic, sizeof magic, 1, in.get()) != 1 || memcmp(magic, kMagic, sizeof magic)) {
                log_line("%s is not an input recording", replay);
                in.reset();
            }
        }
        if (record && *record) {
            out.reset(fopen(record, "wbx"));
            if (!out) log_line("cannot create the input recording %s", record);
            else if (fwrite(kMagic, sizeof kMagic, 1, out.get()) != 1) out.reset();
        }
    }
    bool active() const { return in || out; }

    // Replaces the live sample while the replay lasts, then saves what the program will see.
    void apply(Sample &sample) {
        if (in) {
            Sample saved;
            const size_t bytes = fread(&saved, 1, sizeof saved, in.get());
            if (bytes == sizeof saved) {
                sample = saved;
                ++replayed;
            } else {
                log_line("the input replay ended after %u reads%s", replayed,
                         ferror(in.get()) ? ": cannot read the file"
                         : bytes          ? ": the last sample is cut off"
                                          : "");
                in.reset();
            }
        }
        // Flushed each time, so a recording survives however the run ends.
        if (out && (fwrite(&sample, sizeof sample, 1, out.get()) != 1 || fflush(out.get()))) {
            log_line("cannot write the input recording");
            out.reset();
        }
    }
};

} // namespace input_recording
