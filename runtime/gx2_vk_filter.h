#pragma once

#include "display_geometry.h"
#include "gx2_vk_recorder.h"
#include <vector>

namespace gx2::vk {

// An SDR picture on an HDR swapchain. Decoded from sRGB, SDR white sits at paper_white nits and the
// brightest parts rise to (1 + highlights) times that. Then PQ in BT.2020 (HDR10) or scRGB.
struct HdrOutput {
    bool pq = true;
    float paper_white = 203, highlights = 0;
    bool operator==(const HdrOutput &) const = default;
};

// Scales a display image into a rect of another. Nearest and Bilinear blit, as does FSR unless it
// upscales. The other filters and the picture effects run compute passes into scratch images and
// blit the result 1:1, so the target needs no storage support.
class OutputFilter {
    struct Kernel;
    struct Sets;
    struct Scratch {
        ImagePtr image;
        unsigned role;
        uint64_t used;
    };
    Device &device;
    std::shared_ptr<Kernel> kernel, hdr_kernel;
    std::shared_ptr<Sets> sets;
    std::vector<Scratch> scratch;
    uint64_t draws = 0;
    ImagePtr image(VkExtent2D, unsigned role, VkFormat = VK_FORMAT_R8G8B8A8_UNORM);
    void dispatch(Recorder &, const ImagePtr &from, const ImagePtr &to, uint32_t mode, const display::Picture & = {});
    void run(Recorder &, const ImagePtr &from, const ImagePtr &to, const std::shared_ptr<Kernel> &, const void *push,
             uint32_t size);
public:
    explicit OutputFilter(Device &device) : device(device) {}
    void draw(Recorder &, const ImagePtr &from, const ImagePtr &to, VkRect2D dest, display::Filter filter,
              const display::Picture &picture = {});
    // Converts a whole composed RGBA8 picture into a same-size image that takes a blit, such as an HDR swapchain's.
    void encode_hdr(Recorder &, const ImagePtr &from, const ImagePtr &to, const HdrOutput &);
};

} // namespace gx2::vk
