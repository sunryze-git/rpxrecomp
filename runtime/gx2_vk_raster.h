#pragma once
#include "gx2_vk_resources.h"

namespace gx2::vk {
class Raster {
    struct Impl;
    std::unique_ptr<Impl> impl;

public:
    struct Counts {
        uint64_t programs{}, pipelines{}, stages{}, deferred{}, stopgaps{}, flushes{}, flush_ns{}, cached{},
            shader_wait_ns{};
        // Searches that a draw skips when the last one already had the answer.
        uint64_t program_lookups{}, stage_lookups{}, index_lookups{}, pipeline_lookups{}, sampler_lookups{};
        // Draws that reused the previous draw's setup.
        uint64_t repeated{};
    };
    Raster(Device &, Recorder &, Resources &, uint64_t title = 0);
    ~Raster();
    void draw(const State &, uint32_t mode, uint32_t count, uint32_t type, uint32_t indices, uint32_t offset,
              uint32_t instances, bool mask_colors = false, std::span<const uint8_t> immediate = {});
    void flush();
    // Clears and resolves wait in the draw batch when they can, so the scopes around them can load the
    // clear, drop stores nobody reads and resolve as they end.
    void clear_color(const Surface &, uint32_t mip, uint32_t layer, const float rgba[4]);
    void clear_depth(const Surface &, uint32_t layer, float depth, uint32_t stencil, uint32_t mode);
    bool resolve_color(const Surface &from, const Surface &to, VkExtent2D size);
    void maybe_save_caches();
    std::optional<uint64_t> sample_occlusion(bool begin);
    std::optional<OcclusionSample> queue_occlusion(bool begin);
    void reset_occlusion();
    bool has_open_queries() const;
    Counts take_counts();
};
}
