#pragma once

#include "gx2_vk_pipeline.h"
#include "gx2_vk_recorder.h"
#include <vector>

// Internal resolution: draws go to a copy of each guest render target scaled by a fixed factor. The guest
// sees only the native image; the copy is blitted back into it before anything else uses it, so sizes,
// readbacks, copies and sampling stay native.
namespace gx2::vk {

struct ScaledCopy {
    ImagePtr image;
    float scale;
    // Native to copy, and back.
    VkFilter up, down;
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

// The scaled size of a native extent; never zero.
VkExtent2D scale_extent(VkExtent2D extent, float scale);

// Viewport, scissor, line width and slope bias of a draw to scaled attachments of a native extent.
void scale_draw_state(const Device &device, DrawState &d, float scale, VkExtent2D extent);

// Whether draws to this attachment can go to a scaled copy: single-sample 2D images whose format blits
// and whose scaled size and mip count the device allows.
bool scales(const Device &device, const Image &image, float scale);

// A view of the scaled copy of an attachment subresource, first brought up to date with any native
// writes.
VkImageView scaled_target(Device &device, Recorder &r, const ImagePtr &native, const VkImageSubresourceRange &range,
                         VkFormat format, float scale);
// Records that the copy holds draws to these subresources.
void scaled_drawn(const ImagePtr &native, const VkImageSubresourceRange &range);
// Blits back and drops a copy made at a scale other than this one.
void retire_scaled(Recorder &r, const ImagePtr &native, float scale);
// Blits newer subresources of the copy back into the native image. The recorder calls this before any
// other use of an image with a copy.
void settle_scaled(Recorder &r, const ImagePtr &native);

} // namespace gx2::vk
