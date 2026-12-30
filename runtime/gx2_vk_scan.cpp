#include "gx2_vk_scan.h"
#include "gx2.h"

namespace gx2::vk {
namespace {
void validate_rgba(const Surface &s, VkExtent2D extent) {
    // Stored MSAA color targets already contain resolved rows in guest memory.
    const uint32_t format = s.format;
    if (!s.image || !extent.width || !extent.height || extent.width > s.width || extent.height > s.height ||
        (format != 0x1a && format != 0x41a) || s.aa > 3 || s.depth != 1)
        throw std::invalid_argument("incompatible guest scan surface");
}
}

void upload_scan(Device &device, Recorder &recorder, const Surface &surface, VkExtent2D visible, ImagePtr &image,
                 std::vector<uint8_t> &rows) {
    validate_rgba(surface, visible);
    uint32_t width, height;
    read_level_into(rows, surface, 0, 0, width, height);
    if (!image || image->extent.width != visible.width || image->extent.height != visible.height)
        image = std::make_shared<Image>(device, visible);
    recorder.upload(image, rows, width);
}
}
