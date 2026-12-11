// Stand-in for the runtime's Vulkan device and a guest renderer, to test sharing the device with Qt.
#pragma once
#include <vulkan/vulkan.h>
#include <atomic>
#include <cstdint>
#include <mutex>

namespace spike {

constexpr uint32_t kWidth = 1280, kHeight = 720, kImages = 4;

struct Gpu {
    VkInstance instance{};
    VkPhysicalDevice physical{};
    VkDevice device{};
    uint32_t family = 0;
    VkQueue queue{};
    // The runtime's Device::queue_lock. Qt cannot take it per call, so the window holds it for
    // the length of each frame.
    std::mutex queue_lock;

    VkImage images[kImages]{};
    std::atomic<uint32_t> newest{0};
    std::atomic<uint64_t> produced{0};
};

Gpu &gpu();
void create_instance();
void create_device();
void start_producer();
void stop_producer();

} // namespace spike
