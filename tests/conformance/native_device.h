#pragma once
#include <algorithm>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <shaderc/shaderc.hpp>
#include <vulkan/vulkan.hpp>

namespace native_probe {
using namespace vk;
using namespace std;

static uint32_t memory_type(PhysicalDevice gpu, MemoryRequirements req, MemoryPropertyFlags flags) {
    auto memory = gpu.getMemoryProperties();
    for (uint32_t i = 0; i < memory.memoryTypeCount; ++i)
        if ((req.memoryTypeBits & (1u << i)) && (memory.memoryTypes[i].propertyFlags & flags) == flags) return i;
    throw runtime_error("no suitable memory type");
}

struct BufferStorage {
    UniqueDeviceMemory memory;
    UniqueBuffer buffer;
    void *data;
    BufferStorage(Device device, PhysicalDevice gpu, DeviceSize size, BufferUsageFlags usage) {
        buffer = device.createBufferUnique({{}, size, usage});
        auto req = device.getBufferMemoryRequirements(*buffer);
        auto flags = MemoryPropertyFlagBits::eHostVisible | MemoryPropertyFlagBits::eHostCoherent;
        memory = device.allocateMemoryUnique({req.size, memory_type(gpu, req, flags)});
        device.bindBufferMemory(*buffer, *memory, 0);
        data = device.mapMemory(*memory, 0, size);
    }
};

struct Context {
    UniqueInstance instance;
    PhysicalDevice gpu;
    UniqueDevice device;
    Queue queue;
    UniqueCommandPool pool;
    CommandBuffer cmd;

    explicit Context(bool draws) {
        ApplicationInfo app("GX2 native probe", 1, nullptr, 0, VK_API_VERSION_1_3);
        instance = createInstanceUnique({{}, &app});
        gpu = instance->enumeratePhysicalDevices().at(0);
        cerr << gpu.getProperties().deviceName.data() << '\n';
        auto families = gpu.getQueueFamilyProperties();
        uint32_t family = 0;
        while (family < families.size() && !(families[family].queueFlags & QueueFlagBits::eGraphics)) ++family;
        if (family == families.size()) throw runtime_error("no graphics queue");
        float priority = 1;
        DeviceQueueCreateInfo queue_info({}, family, 1, &priority);
        PhysicalDeviceFeatures features;
        features.vertexPipelineStoresAndAtomics = true;
        features.textureCompressionBC = gpu.getFeatures().textureCompressionBC;
        // The format sweep includes A1B5G5R5_UNORM_PACK16_KHR.
        PhysicalDeviceMaintenance5FeaturesKHR maint(true);
        PhysicalDeviceDynamicRenderingFeatures dynamic(true, &maint);
        const char *extension = VK_KHR_MAINTENANCE_5_EXTENSION_NAME;
        DeviceCreateInfo di;
        di.setQueueCreateInfos(queue_info)
            .setPEnabledFeatures(&features)
            .setPNext(&dynamic)
            .setPEnabledExtensionNames(extension);
        PhysicalDeviceTransformFeedbackFeaturesEXT xfb(true);
        PhysicalDeviceProvokingVertexFeaturesEXT last(true);
        const char *extensions[] = {VK_EXT_TRANSFORM_FEEDBACK_EXTENSION_NAME, VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME};
        if (draws) {
            features.largePoints = features.shaderClipDistance = features.shaderCullDistance = true;
            dynamic.pNext = &xfb;
            xfb.pNext = &last;
            di.setPEnabledExtensionNames(extensions);
        }
        device = gpu.createDeviceUnique(di);
        queue = device->getQueue(family, 0);
        pool = device->createCommandPoolUnique({CommandPoolCreateFlagBits::eResetCommandBuffer, family});
        cmd = device->allocateCommandBuffers({*pool, CommandBufferLevel::ePrimary, 1}).front();
    }
};
} // namespace native_probe
