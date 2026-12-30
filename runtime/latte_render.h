#pragma once
#include <array>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace avm {
struct ScanBuffer;
}

namespace latte {
class Processor;
struct OcclusionSample;
struct StreamCallbacks;
// Rendering is enabled by default for real GX2 bundles; set RECOMP_LATTE_RENDER=0 to record CP packets only.
inline bool render_enabled() {
    const char *value = std::getenv("RECOMP_LATTE_RENDER");
    return !value || value[0] != '0' || value[1] != '\0';
}
inline uint8_t texture_cache_slot(const uint32_t *words) {
    uint32_t hash = (words[0] * 0x9E3779B1u) ^ (words[1] * 0x85EBCA6Bu) ^ (words[2] * 0xC2B2AE35u) ^ words[3] ^
                    (words[4] * 0x27D4EB2Fu) ^ (words[5] * 0x165667B1u) ^ (words[6] * 0xD3A2646Du);
    hash ^= hash >> 16;
    hash *= 0x85EBCA6Bu;
    return uint8_t(hash ^ (hash >> 13));
}
void render_draw(Processor &cp);
void prepare_renderer();
void bind_display_lists(Processor &cp);
void invalidate_textures(uint32_t address, uint32_t size);
void invalidate_host_range(uint32_t address, uint32_t size);
void invalidate_texture_cache();
uint64_t submit_work(bool wait = false);
uint64_t completed_work();
uint64_t submitted_work();
// Per-worker interrupt timeline. The caller arms it under the inbox lock, then drops
// the lock before waiting for either GPU progress or the corresponding host wake.
struct WorkWait {
    virtual ~WorkWait() = default;
    virtual bool wait(uint64_t work, uint64_t interrupt, uint64_t timeout_ns) = 0;
    virtual void signal(uint64_t interrupt) = 0;
};
std::unique_ptr<WorkWait> make_work_wait();
void request_stream_publish();
bool has_pending_stream_publishes();
void publish_completed_stream_outputs(uint64_t done);
StreamCallbacks stream_callbacks();
void wait_work();
// Lets the CP retire pure GPU submissions a bounded distance ahead of the GPU.
bool speculative_retirement();
// Whether a busy CP polls through the waits inside a frame so that its core keeps a high clock.
bool keep_awake();
std::optional<uint64_t> sample_occlusion(bool begin);
std::optional<OcclusionSample> queue_occlusion(bool begin);
void reset_occlusion();
// What a recorded stream needs to know about the targets drawn before it. Their pixels are in guest memory.
struct SavedTarget {
    enum Kind : uint32_t {
        Color,
        Depth,            // an image of the renderer
        Described,        // the layout that a scan-out or resolve of this address uses
        MultisampleDepth, // an address without a layout
        Count
    } kind;
    uint32_t address;
    std::array<uint32_t, 29> surface;                  // a gx2::Surface
    std::vector<std::pair<uint32_t, uint32_t>> planes; // the drawn mips and layers of an image
    uint64_t reload = 0;                               // the planes of an image that the CPU has written over since
};
// Writes what the GPU has drawn to guest memory.
std::vector<SavedTarget> store_targets();
// Replaces every render target with these, loaded from guest memory, and forgets the shown buffers.
void load_targets(std::span<const SavedTarget>);
void set_work_publisher(void (*)());
void set_cp_lock(void (*lock)(), void (*unlock)());
bool present_scans(Processor &);
bool present_scans(Processor &, const avm::ScanBuffer (&scans)[2]);
void swap_frame();
void present(Processor &);
void present_osscreen(uint32_t page);
void release_bucket();
void acquire_bucket();
}
