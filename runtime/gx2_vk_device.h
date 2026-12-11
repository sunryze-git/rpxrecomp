#pragma once

#include <SDL3/SDL_video.h>
#include <vulkan/vulkan.h>
#define VMA_VULKAN_VERSION 1003000
#include <vk_mem_alloc.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <vector>

namespace gx2::vk {

class Bindings;
struct Error : std::runtime_error {
    VkResult result;
    Error(VkResult result, const char *operation);
};
void check(VkResult result, const char *operation);
VkSurfaceFormatKHR display_format(VkPhysicalDevice gpu, VkSurfaceKHR surface);

template<class T, class Query>
std::vector<T> enumerate(Query query, const char *operation) {
    uint32_t count = 0;
    VkResult status;
    std::vector<T> values;
    do {
        check(query(&count, nullptr), operation);
        values.resize(count);
        status = query(&count, values.data());
    } while (status == VK_INCOMPLETE);
    check(status, operation);
    values.resize(count);
    return values;
}

struct Diagnostics {
    std::atomic<unsigned> warnings{0}, errors{0}, unused_exports{0};
    void record(VkDebugUtilsMessageSeverityFlagBitsEXT severity, const VkDebugUtilsMessengerCallbackDataEXT &message);
    bool clean() const { return warnings == 0 && errors == 0; }
    void print() const;
};

struct Options {
    static bool diagnostic_validation();
    bool validation = diagnostic_validation();
    bool disable_optional = false;
    bool gpu_timing = false;
    // A host that presents through its own swapchain on this device: the device enables VK_KHR_swapchain
    // and these instance extensions but creates no surface.
    std::vector<const char *> host_instance_extensions;
    bool host_swapchain = false;
};

// Owns the surface (if any), logical device, allocator and queue timeline.
// The caller owns the SDL window and diagnostics until device destruction.
class Device {
    Device() = default;
    std::mutex queue_lock;
    uint64_t submitted = 0;
    VkDebugUtilsMessengerEXT messenger{};
    PFN_vkDestroyDebugUtilsMessengerEXT destroy_messenger{};
    VkSemaphore timeline{};
    VkInstance instance{};
    struct Surface;
    std::unique_ptr<Surface> surface_owner;
    VkPhysicalDevice physical{};
    std::array<VkFormatFeatureFlags, VK_FORMAT_ASTC_12x12_SRGB_BLOCK + 1> optimal_formats{};
    VkDevice handle{};
    VkQueue graphics{}, present_queue{};
    VmaAllocator allocator{};
    VkPipelineCache pipelines_cache{};
    std::filesystem::path pipeline_cache_path;
    std::mutex pipeline_cache_lock;
    size_t last_saved_cache_size = 0;
    uint64_t last_saved_cache_hash = 0;
    std::unique_ptr<Bindings> bindings;
public:
    Device(SDL_Window *window, Options options, Diagnostics &diagnostics);
    ~Device();
    Device(const Device &) = delete;
    Device &operator=(const Device &) = delete;
    VkInstance vulkan_instance() const { return instance; }
    VkQueue graphics_queue() const { return graphics; }
    // A host that submits to the graphics queue itself holds this around its use of the queue.
    void lock_queue() { queue_lock.lock(); }
    void unlock_queue() { queue_lock.unlock(); }
    VkDevice logical() const { return handle; }
    VkPhysicalDevice gpu() const { return physical; }
    VkFormatFeatureFlags optimal_features(VkFormat format) const {
        const auto index = static_cast<uint32_t>(format);
        if (index < optimal_formats.size()) return optimal_formats[index];
        VkFormatProperties props{};
        vkGetPhysicalDeviceFormatProperties(physical, format, &props);
        return props.optimalTilingFeatures;
    }
    VmaAllocator vma() const { return allocator; }
    VkPipelineCache pipeline_cache() const { return pipelines_cache; }
    void save_pipeline_cache();
    Bindings &descriptors() const { return *bindings; }
    VkSurfaceKHR surface() const;
    void replace_surface();
    uint32_t family{}, present_family{};
    bool present_fences = false;
    VkPhysicalDeviceFeatures enabled{};
    bool provoking_last = false;
    bool fast_pipeline_link = false;
    bool independent_interpolation = false;
    bool compatible_views = false;
    bool eds3_blend = false;
    bool eds3_depth_clamp = false;
    bool eds3_provoking_vertex = false;
    bool eds3_logic_op = false;
    PFN_vkCmdSetColorBlendEnableEXT cmd_set_color_blend_enable{};
    PFN_vkCmdSetColorBlendEquationEXT cmd_set_color_blend_equation{};
    PFN_vkCmdSetColorWriteMaskEXT cmd_set_color_write_mask{};
    PFN_vkCmdSetDepthClampEnableEXT cmd_set_depth_clamp_enable{};
    PFN_vkCmdSetProvokingVertexModeEXT cmd_set_provoking_vertex_mode{};
    PFN_vkCmdSetLogicOpEnableEXT cmd_set_logic_op_enable{};
    PFN_vkCmdSetLogicOpEXT cmd_set_logic_op{};
    uint32_t eds3_mask() const {
        return (eds3_blend ? 1u : 0u) | (eds3_depth_clamp ? 2u : 0u) |
               (eds3_provoking_vertex ? 4u : 0u) | (eds3_logic_op ? 8u : 0u);
    }
    uint32_t timestamp_bits = 0;
    VkPhysicalDeviceProperties properties{};

    uint64_t submit(VkCommandBuffer commands, VkSemaphore wait = {}, VkSemaphore finished = {}, uint64_t wait_value = 0,
                    VkPipelineStageFlags2 wait_stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    VkResult present(const VkPresentInfoKHR &info);
    void wait(uint64_t value) const;
    uint64_t completed() const;
    VkResult idle() noexcept;
};

} // namespace gx2::vk
