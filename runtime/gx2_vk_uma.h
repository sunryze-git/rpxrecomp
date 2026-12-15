#pragma once

#include "gx2_vk_device.h"
#include <optional>

namespace gx2::vk {

bool uma_host_memory_enabled(const Device &device);

struct ImportedSlice {
    VkBuffer buffer{};
    VkDeviceSize offset{};
    VkDeviceAddress address{};
    std::shared_ptr<void> owner;
};

class HostMemoryImporter {
    struct Slab;
    Device &device;
    std::array<std::weak_ptr<Slab>, 32> cache;
    size_t next{};
public:
    explicit HostMemoryImporter(Device &device) : device(device) {}
    // The entire outward-aligned allocation must stay valid until the last slice is released.
    std::optional<ImportedSlice> import_slice(const void *host_ptr, size_t size, VkBufferUsageFlags usage) noexcept;
};

} // namespace gx2::vk
