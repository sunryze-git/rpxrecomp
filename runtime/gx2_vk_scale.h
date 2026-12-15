#pragma once

#include "gx2_vk_pipeline.h"
#include "gx2_vk_recorder.h"
#include <vector>

// Internal resolution: render, sample and display scaled copies. Guest transfers use the native image.
namespace gx2::vk {

struct ScaledCopy {
    ImagePtr image;
    float scale;
    // Native to copy, and back.
    VkFilter up, down;
    bool compute_depth{};
    // Native writes the copy has taken in, and whether the copy holds draws the native image lacks, per
    // subresource.
    std::vector<uint64_t> synced;
    std::vector<uint8_t> newer;
    bool pending = false;
};

// The scale of draws from now on: a valid RECOMP_LATTE_RENDER_SCALE, else the last set_render_scale
// (1 at start). Any thread.
float render_scale();
// The host's graphics.scale setting, rounded to a step of 0.5 within 0.5 to 4.
void set_render_scale(double value);
// 0.5 to 4 in steps of 0.5; 1 when unset or invalid.
float parse_render_scale(const char *text);

// The anisotropy of mipmapped linear minification: 1 (off), 2, 4, 8 or 16. A valid RECOMP_LATTE_ANISOTROPY,
// else the last set_anisotropy. Any thread; samplers resolved from then on take it up.
uint32_t anisotropy();
// The host's graphics.anisotropy setting, rounded down to a power of two within 1 to 16.
void set_anisotropy(double level);
// 1, 2, 4, 8 or 16; 1 when unset or invalid.
uint32_t parse_anisotropy(const char *text);

// The scaled size of a native extent; never zero.
VkExtent2D scale_extent(VkExtent2D extent, float scale);
bool scale_size(VkExtent2D extent, float scale);

// Viewport, scissor, line width and slope bias of a draw to scaled attachments of a native extent.
void scale_draw_state(const Device &device, DrawState &d, float scale, VkExtent2D extent);

// Whether a single-sample 2D attachment other than a shadow map can be resampled within device limits.
bool scales(const Device &device, const Image &image, float scale);

// Preserve native writes unless a clear will replace the whole subresource.
const ImagePtr &scaled_target(Device &, Recorder &, const ImagePtr &, const VkImageSubresourceRange &, float scale,
                              bool discard = false);
// Returns a scaled copy only if every requested subresource is current.
ImagePtr scaled_source(const ImagePtr &, const VkImageSubresourceRange &);
// Records that the copy holds draws to these subresources.
void scaled_drawn(const ImagePtr &native, const VkImageSubresourceRange &range);
// Blits back and drops a copy made at a scale other than this one.
void retire_scaled(Recorder &r, const ImagePtr &native, float scale);
// Blits newer subresources of the copy back into the native image. The recorder calls this before any
// other use of an image with a copy.
void settle_scaled(Recorder &r, const ImagePtr &native);

} // namespace gx2::vk
