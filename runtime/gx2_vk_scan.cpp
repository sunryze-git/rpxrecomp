#include "gx2_vk_scan.h"
#include "gx2.h"

namespace gx2::vk {
namespace {
void validate_rgba(const Surface &s, VkExtent2D extent) {
    const uint32_t format = s.format;
    if (!s.image || !extent.width || !extent.height || extent.width > s.width || extent.height > s.height ||
        (format != 0x1a && format != 0x41a) || s.aa || s.depth != 1)
        throw std::invalid_argument("incompatible guest scan surface");
}
}

ImagePtr upload_scan(Device &device, Recorder &recorder, const Surface &surface, VkExtent2D visible) {
    ImagePtr image;
    std::vector<uint8_t> rows;
    upload_scan(device,recorder,surface,visible,image,rows);
    return image;
}

void upload_scan(Device &device, Recorder &recorder, const Surface &surface, VkExtent2D visible,
                 ImagePtr &image, std::vector<uint8_t> &rows) {
    validate_rgba(surface, visible);
    uint32_t width, height;
    read_level_into(rows,surface,0,0,width,height);
    if (!image || image->extent.width != visible.width || image->extent.height != visible.height)
        image = std::make_shared<Image>(device,visible);
    recorder.upload(image, rows, width);
}

void save_foreground_scan(Recorder &recorder, const ImagePtr &source, const Surface &surface) {
    if (!source) throw std::invalid_argument("missing foreground scan");
    validate_rgba(surface, source->extent);
    if (surface.width != source->extent.width || surface.height != source->extent.height)
        throw std::invalid_argument("foreground target extent differs from guest image");
    // readback submits and waits before write_level publishes bytes that the next process can sample.
    write_level(surface, 0, 0, recorder.readback(source, ReadbackReason::ForegroundScan));
}
}
