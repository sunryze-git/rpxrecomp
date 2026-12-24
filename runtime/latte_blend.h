// Experiment: draws a recorded frame with its shader constants blended between two frames, to see
// what an in-between frame would look like. Replay only. See docs/plans/high-refresh.md.
#pragma once
#include "gx2.h"
#include "gx2_shader_abi.h"
#include <cstdint>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <vector>

namespace latte::blend {

// constant = a + t * (b - a), where b is the frame being drawn and a is the one `gap` frames before it.
struct Mode {
    unsigned gap = 1;
    float t = 1;
};

struct Options {
    std::vector<Mode> modes; // one replay pass each, after a pass that records and one that saves the originals
    unsigned first = 8, step = 8, count = 8; // frames to draw blended; the frames between them stay as recorded
    std::string directory;
    // RECOMP_LATTE_BLEND=<gap>:<t>[,...], RECOMP_LATTE_BLEND_FRAMES=<first>:<step>:<count> and
    // RECOMP_LATTE_BLEND_DIR=<directory>. Empty modes without the first.
    static Options from_environment();
};

class Session {
public:
    explicit Session(Options options);
    ~Session();
    unsigned passes() const;
    void begin_pass(unsigned pass);
    // Buffers that the outputs show, over the whole recording. A title's frame ends with its draws to them.
    void set_scan_buffers(std::set<uint32_t> addresses);
    // Writes the shown TV image, from this buffer, when the pass wants it.
    void shown(uint32_t address);
    void end_pass();
    // Changes the state's constant bindings, or returns the state as it is.
    const gx2::State &before_draw(const gx2::State &s, uint32_t mode, uint32_t count, uint32_t index, uint32_t instances);
    void after_draw();
    void note_buffer(uint32_t address, std::span<const uint8_t> bytes);
    void note_stage(bool vertex, const gx2::abi::StageCapabilities &caps, std::span<const gx2::abi::TextureUseDesc> textures);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

// Set only while a replay blends.
extern Session *session;

}
