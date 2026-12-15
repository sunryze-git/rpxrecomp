#pragma once
#include <cstdint>
#include <cstdlib>
#include <optional>

namespace latte {
class Processor;
struct OcclusionSample;
// Rendering is enabled by default for real GX2 bundles; set RECOMP_LATTE_RENDER=0 to record CP packets only.
inline bool render_enabled() {
    const char *value = std::getenv("RECOMP_LATTE_RENDER");
    return !value || value[0] != '0' || value[1] != '\0';
}
void render_draw(Processor &cp);
void prepare_renderer();
void invalidate_textures(uint32_t address, uint32_t size);
void invalidate_texture_cache();
uint64_t submit_work(bool wait = false);
uint64_t completed_work();
void wait_work();
// Lets the CP retire pure GPU submissions a bounded distance ahead of the GPU.
bool speculative_retirement();
std::optional<uint64_t> sample_occlusion(bool begin);
std::optional<OcclusionSample> queue_occlusion(bool begin);
void reset_occlusion();
void set_work_publisher(void (*)());
void set_cp_lock(void (*lock)(), void (*unlock)());
bool present_scans();
void swap_frame();
void present();
void present_osscreen(uint32_t page);
void release_bucket();
void acquire_bucket();
}
