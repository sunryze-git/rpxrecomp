#include "gx2_vk_uma.h"
#include <cstdlib>

namespace gx2::vk {

bool uma_host_memory_enabled(const Device &device) {
    if (!device.hardware.has_external_memory_host || !device.hardware.min_imported_host_pointer_alignment ||
        !device.get_memory_host_pointer_properties) return false;
    if (const char *value = std::getenv("RECOMP_LATTE_UMA_HOST_MEMORY")) {
        if (std::string_view(value) == "0") return false;
        if (std::string_view(value) == "1") return true;
    }
    return device.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
}

struct HostMemoryImporter::Slab {
    VkDevice device{};
    void *base{};
    VkDeviceSize size{};
    VkBufferUsageFlags usage{};
    VkBuffer buffer{};
    VkDeviceMemory memory{};
    VkDeviceAddress address{};

    ~Slab() {
        if (buffer) vkDestroyBuffer(device, buffer, nullptr);
        if (memory) vkFreeMemory(device, memory, nullptr);
    }
};

std::optional<ImportedSlice> HostMemoryImporter::import_slice(const void *host_ptr, size_t size,
                                                             VkBufferUsageFlags usage) noexcept try {
    if (!host_ptr || !size || !usage || !uma_host_memory_enabled(device)) return std::nullopt;
    const uintptr_t mask = device.hardware.min_imported_host_pointer_alignment - 1;
    const auto ptr = reinterpret_cast<uintptr_t>(host_ptr);
    if (size > UINTPTR_MAX - ptr || ptr + size > UINTPTR_MAX - mask) return std::nullopt;
    auto base = reinterpret_cast<void *>(ptr & ~mask);
    const auto offset = ptr & mask;
    const auto length = (offset + size + mask) & ~mask;
    auto slice = [offset](const std::shared_ptr<Slab> &slab) {
        return ImportedSlice{slab->buffer, offset, slab->address ? slab->address + offset : 0, slab};
    };
    for (auto &entry : cache) {
        auto slab = entry.lock();
        if (slab && slab->base == base && slab->size >= length && slab->usage == usage)
            return slice(slab);
    }

    constexpr auto type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkPhysicalDeviceExternalBufferInfo query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO};
    query.usage = usage;
    query.handleType = type;
    VkExternalBufferProperties external{VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES};
    vkGetPhysicalDeviceExternalBufferProperties(device.gpu(), &query, &external);
    const auto features = external.externalMemoryProperties.externalMemoryFeatures;
    if (!(features & VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) ||
        (features & VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT)) return std::nullopt;

    const auto vk = device.logical();
    VkMemoryHostPointerPropertiesEXT host{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (device.get_memory_host_pointer_properties(vk, type, base, &host) != VK_SUCCESS) return std::nullopt;
    auto slab = std::make_shared<Slab>();
    slab->device = vk;
    slab->base = base;
    slab->size = length;
    slab->usage = usage;
    VkExternalMemoryBufferCreateInfo ext{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    ext.handleTypes = type;
    VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &ext};
    buffer.size = length;
    buffer.usage = usage;
    VkBuffer handle{};
    if (vkCreateBuffer(vk, &buffer, nullptr, &handle) != VK_SUCCESS) return std::nullopt;
    slab->buffer = handle;
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(vk, handle, &req);
    if (req.size > length) return std::nullopt;

    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(device.gpu(), &props);
    uint32_t index = UINT32_MAX;
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if (!(host.memoryTypeBits & req.memoryTypeBits & (1u << i))) continue;
        if (!(props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) continue;
        index = i;
        break;
    }
    if (index == UINT32_MAX) return std::nullopt;

    VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    const bool address = usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
    flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkImportMemoryHostPointerInfoEXT import{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                            address ? &flags : nullptr, type, base};
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &import, length, index};
    VkDeviceMemory memory{};
    if (vkAllocateMemory(vk, &alloc, nullptr, &memory) != VK_SUCCESS) return std::nullopt;
    slab->memory = memory;
    if (vkBindBufferMemory(vk, handle, memory, 0) != VK_SUCCESS) return std::nullopt;
    if (address) {
        VkBufferDeviceAddressInfo info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, handle};
        slab->address = vkGetBufferDeviceAddress(vk, &info);
        if (!slab->address) return std::nullopt;
    }
    cache[next++ % cache.size()] = slab;
    return slice(slab);
} catch (const std::bad_alloc &) {
    return std::nullopt;
}

} // namespace gx2::vk
