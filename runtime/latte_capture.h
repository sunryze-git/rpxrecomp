// Recorded Latte command streams: a window of submissions with the guest memory they read.
// A file is a checksummed list of records in host (little-endian) byte order.
#pragma once
#include "avm.h"
#include "latte_cp.h"
#include "latte_render.h"
#include "runtime.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace latte {

inline constexpr uint32_t kCaptureVersion = 3;

enum class CaptureKind : uint32_t {
    End,
    Map,        // guest memory committed: address, size
    Memory,     // guest memory changed: address, bytes
    State,      // the processor at the start; what precedes it is the initial memory
    Submission, // flags, command bytes
    Register,   // a direct register write: offset, value
    Clock,      // the next value the processor read from its clock
    Frame,      // the end of a frame and the buffers it showed, or before State what was on screen
    Wait,       // the processor got past a WAIT_REG_MEM: whether it had blocked
    Target,     // a render target drawn before the start, in drawing order
};

struct CaptureFrame {
    // A buffer with no flips was not shown again by this frame.
    avm::ScanBuffer scans[2];
    uint64_t draws = 0, retired = 0; // the processor's totals
};

struct CaptureEvent {
    CaptureKind kind;
    uint32_t address = 0;
    uint32_t value = 0; // Map: size, Submission: flags, Register: value, Frame: index in frames,
                        // Wait: blocked
    std::span<const uint8_t> bytes{};
};

struct CaptureFile {
    uint64_t title_id = 0;
    ProcessorState state{};
    std::vector<CaptureEvent> initial, events; // their bytes point into storage
    std::vector<SavedTarget> targets;
    CaptureFrame shown; // the buffers on screen at the start
    std::vector<CaptureFrame> frames;
    std::vector<uint64_t> clocks;
    std::vector<uint8_t> storage;
};

// Throws std::runtime_error for a file that is damaged, malformed or from another format version.
// Every address and length in the result is in range, and all memory is mapped before it is written.
CaptureFile read_capture(const std::string &path);

struct CaptureChecksum {
    uint64_t value = 0x9E3779B97F4A7C15ull;
    // size is a multiple of 8.
    void add(const void *data, size_t size);
};

// Writes to a temporary name until finish(). Throws std::runtime_error when the file cannot be written.
class CaptureWriter {
public:
    CaptureWriter(const std::string &path, uint64_t title_id);
    ~CaptureWriter();
    CaptureWriter(const CaptureWriter &) = delete;
    CaptureWriter &operator=(const CaptureWriter &) = delete;
    void map(uint32_t address, uint32_t size);
    void memory(uint32_t address, std::span<const uint8_t> bytes);
    void target(const SavedTarget &target);
    void state(const ProcessorState &state);
    void submission(uint32_t flags, std::span<const uint8_t> bytes);
    void write_register(uint32_t offset, uint32_t value);
    void clock(uint64_t value);
    void frame(const CaptureFrame &frame);
    void wait(bool blocked);
    void finish();

private:
    template<class T>
    void record(CaptureKind kind, const T &head, std::span<const uint8_t> bytes = {});
    void put(std::span<const uint8_t> bytes); // padded to 8 bytes
    void discard();
    std::string path, partial;
    std::FILE *file;
    uint64_t title_id, payload = 0;
    CaptureChecksum checksum;
};

// Calls found(address, bytes) for each run of 64-byte pieces in the page-aligned range where now
// differs from before. The bytes are a copy: another thread can change now during the scan.
template<class Found>
void changed_pieces(const uint8_t *now, const uint8_t *before, MappedRange range, Found &&found) {
    constexpr uint32_t kPiece = 64, kPage = 4096, kBlock = 1u << 20;
    alignas(kPiece) uint8_t copy[kPage];
    for (uint64_t block = range.begin; block < range.end; block += kBlock) {
        const uint64_t end = std::min<uint64_t>(block + kBlock, range.end);
        if (!std::memcmp(now + block, before + block, end - block)) continue;
        for (uint64_t page = block; page < end; page += kPage) {
            if (!std::memcmp(now + page, before + page, kPage)) continue;
            std::memcpy(copy, now + page, kPage);
            auto same = [&](uint32_t at) { return !std::memcmp(copy + at, before + page + at, kPiece); };
            for (uint32_t at = 0; at < kPage;) {
                if (same(at)) {
                    at += kPiece;
                    continue;
                }
                const uint32_t first = at;
                while (at < kPage && !same(at)) at += kPiece;
                found(uint32_t(page + first), std::span<const uint8_t>(copy + first, at - first));
            }
        }
    }
}

// Records one window of the calling process's command processor. The caller holds the processor's
// lock. A write error or fail() ends the capture and removes its file.
class Capture {
public:
    // RECOMP_LATTE_CAPTURE=<file>, RECOMP_LATTE_CAPTURE_START=<frames to skip> (0) and
    // RECOMP_LATTE_CAPTURE_FRAMES=<frames to record> (300). Null without a file.
    static std::unique_ptr<Capture> from_environment();
    ~Capture();
    bool due() const { return state == State::Waiting && shown >= first_frame; }
    bool recording() const { return state == State::Recording; }
    // The processor is idle, its GPU work is finished, and the targets are stored in guest memory.
    void start(const Processor &cp, std::span<const SavedTarget> targets = {});
    // Records what changed in guest memory since the last call. Finish the GPU work first, or a
    // writeback that is still pending is recorded with its old value.
    void memory();
    void submission(uint32_t flags, std::span<const uint8_t> bytes);
    void write_register(uint32_t offset, uint32_t value);
    void clock(uint64_t value);
    // A wait is ending. Records the memory that the commands after it read.
    void wait(bool blocked);
    // A frame was shown. Finishes the file after the last one.
    void frame(const avm::ScanBuffer (&scans)[2], const Processor &cp);
    void fail(const char *reason);

private:
    enum class State { Waiting, Recording, Done } state = State::Waiting;
    template<class Write>
    void write(Write &&body);
    void release();
    std::string path;
    uint32_t first_frame = 0, frame_count = 300, shown = 0, recorded = 0;
    avm::ScanBuffer last[2]; // the buffers that the outputs last showed
    std::unique_ptr<CaptureWriter> writer;
    // The recorded contents of guest memory, at guest addresses.
    uint8_t *shadow = nullptr;
    std::vector<MappedRange> mapped;
};

}
