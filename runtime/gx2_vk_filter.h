#pragma once

#include "display_geometry.h"
#include "gx2_vk_recorder.h"
#include <vector>

namespace gx2::vk {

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
    std::shared_ptr<Kernel> kernel;
    std::shared_ptr<Sets> sets;
    std::vector<Scratch> scratch;
    uint64_t draws = 0;
    ImagePtr image(VkExtent2D, unsigned role);
    void dispatch(Recorder &, const ImagePtr &from, const ImagePtr &to, uint32_t mode, const display::Picture & = {});
public:
    explicit OutputFilter(Device &device) : device(device) {}
    void draw(Recorder &, const ImagePtr &from, const ImagePtr &to, VkRect2D dest, display::Filter filter,
              const display::Picture &picture = {});
};

} // namespace gx2::vk
