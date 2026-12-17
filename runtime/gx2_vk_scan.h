#pragma once
#include "gx2_vk_display.h"

namespace gx2 {
struct Surface;
namespace vk {

// The root color buffer and the two foreground-bucket images hold display-coded RGBA8 bytes.
ImagePtr upload_scan(Device &device, Recorder &recorder, const Surface &surface, VkExtent2D visible);
void upload_scan(Device &device, Recorder &recorder, const Surface &surface, VkExtent2D visible,
                 ImagePtr &image, std::vector<uint8_t> &rows);
void save_foreground_scan(Recorder &recorder, const ImagePtr &source, const Surface &surface);

} // namespace vk
} // namespace gx2
