#pragma once
#include "gx2_vk_pipeline.h"

namespace gx2::vk {
class BcDecoder {
    struct Kernel;
    struct Sets;
    Device &device;
    Recorder &recorder;
    std::map<VkFormat, std::shared_ptr<Kernel>> kernels;
    std::shared_ptr<Sets> sets;

public:
    BcDecoder(Device &device, Recorder &recorder) : device(device), recorder(recorder) {}
    void decode(uint32_t guest_format, VkDeviceAddress blocks, uint32_t block_pitch, uint32_t bytes,
                const ImagePtr &output, uint32_t mip, uint32_t slice);
};
}
