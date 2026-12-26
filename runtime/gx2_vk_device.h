#pragma once

#include <SDL3/SDL_video.h>
#include <vulkan/vulkan.h>
#include "latte_render.h"
#define VMA_VULKAN_VERSION 1003000
#include <vk_mem_alloc.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace gx2::vk {

struct SchedLockHooks {
    bool (*unlock_raw)() = nullptr;
    void (*relock_raw)(bool) = nullptr;
};
void set_sched_lock_hooks(SchedLockHooks hooks);
SchedLockHooks sched_lock_hooks();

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

class Device;
class PipelinePrefetch;

struct Options {
    static bool diagnostic_validation();
    bool validation = diagnostic_validation();
    bool disable_optional = false;
    bool gpu_timing = false;
    // A host that presents through its own swapchain on this device: the device enables VK_KHR_swapchain
    // and these instance extensions but creates no surface.
    std::vector<const char *> host_instance_extensions;
    bool host_swapchain = false;
    std::function<void(Device &)> on_device;
};

// RECOMP_VK_HIDE lists extensions, features and "Vulkan1.3" that device selection treats as absent, so
// the fallback paths of a capable driver can be tested.
bool hidden_by_environment(std::string_view name);

// Owns the surface (if any), logical device, allocator and queue timeline.
// The caller owns the SDL window and diagnostics until device destruction.
class Device {
    friend class PipelineArchive;
    std::atomic<std::shared_ptr<PipelinePrefetch>> prefetch;
    Device() = default;
    std::mutex queue_lock;
    std::atomic<uint64_t> submitted{0};
    // The highest timeline value seen complete. It can trail the GPU but never passes it.
    mutable std::atomic<uint64_t> known_completed{0};
    mutable std::atomic<uint64_t> timeline_calls{0};
    void advance_completed(uint64_t value) const noexcept;
    VkDebugUtilsMessengerEXT messenger{};
    PFN_vkDestroyDebugUtilsMessengerEXT destroy_messenger{};
    VkSemaphore timeline{};
    VkInstance instance{};
    struct Surface;
    std::unique_ptr<Surface> surface_owner;
    VkPhysicalDevice physical{};
    std::array<VkFormatFeatureFlags, VK_FORMAT_ASTC_12x12_SRGB_BLOCK + 1> optimal_formats{};
    std::array<VkFormatFeatureFlags2, VK_FORMAT_ASTC_12x12_SRGB_BLOCK + 1> optimal_formats2{};
    VkFormatFeatureFlags a4b4g4r4_features{};
    VkFormatFeatureFlags2 a4b4g4r4_features2{};
    VkFormatFeatureFlags a1b5g5r5_features{};
    VkFormatFeatureFlags2 a1b5g5r5_features2{};
    bool format_flags2 = false;
    VkDevice handle{};
    VkQueue graphics{}, present_queue{};
    VmaAllocator allocator{};
    VkPipelineCache pipelines_cache{};
    std::filesystem::path pipeline_cache_path;
    std::mutex pipeline_cache_lock;
    size_t last_saved_cache_size = 0;
    uint64_t last_saved_cache_hash = 0;
    std::unique_ptr<Bindings> bindings;
    void load_promoted_commands();
public:
    struct HardwareProfile {
        bool is_uma = false;

        static bool classify_uma(VkPhysicalDeviceType device_type,
                                 const VkPhysicalDeviceMemoryProperties &memory) noexcept;
    };
    HardwareProfile hardware{};
    // The selected GPU as device selection sees it, before optional features are enabled.
    struct Capabilities {
        uint32_t api = 0, max_color_attachments = 0;
        bool buffer_device_address = false, dynamic_rendering = false, synchronization2 = false;
        bool extended_dynamic_state = false, extended_dynamic_state2 = false, descriptor_indexing = false;
        bool depth_bias_control = false, depth_clip_enable = false, shader_clip_distance = false;
        bool d16_unorm = false, d24_unorm_s8_uint = false;
    };
    Capabilities capabilities() const;
    // The baseline requirements the selected GPU lacks, empty when it meets them.
    std::string missing() const;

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
        if (format == VK_FORMAT_A4B4G4R4_UNORM_PACK16) return a4b4g4r4_features;
        if (format == VK_FORMAT_A1B5G5R5_UNORM_PACK16_KHR) return a1b5g5r5_features;
        VkFormatProperties props{};
        vkGetPhysicalDeviceFormatProperties(physical, format, &props);
        return props.optimalTilingFeatures;
    }
    // Vulkan 1.0 implies comparison support for any sampled depth format.
    bool depth_comparison(VkFormat format) const {
        const auto index = static_cast<uint32_t>(format);
        if (!format_flags2 || index >= optimal_formats2.size())
            return (optimal_features(format) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT) != 0;
        return (optimal_formats2[index] & VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_DEPTH_COMPARISON_BIT) != 0;
    }
    bool host_transfer_supported(VkFormat format) const {
        if (!host_image_copy || !host_copy_dst_shader_read) return false;
        const auto index = static_cast<uint32_t>(format);
        if (index < optimal_formats2.size())
            return (optimal_formats2[index] & VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT_EXT) != 0;
        if (format == VK_FORMAT_A4B4G4R4_UNORM_PACK16)
            return (a4b4g4r4_features2 & VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT_EXT) != 0;
        if (format == VK_FORMAT_A1B5G5R5_UNORM_PACK16_KHR)
            return (a1b5g5r5_features2 & VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT_EXT) != 0;
        VkFormatProperties3 p3{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
        VkFormatProperties2 p2{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &p3};
        vkGetPhysicalDeviceFormatProperties2(physical, format, &p2);
        return (p3.optimalTilingFeatures & VK_FORMAT_FEATURE_2_HOST_IMAGE_TRANSFER_BIT_EXT) != 0;
    }
    VmaAllocator vma() const { return allocator; }
    VkPipelineCache pipeline_cache() const { return pipelines_cache; }
    void save_pipeline_cache();
    Bindings &descriptors() const { return *bindings; }
    VkSurfaceKHR surface() const;
    void replace_surface();
    uint32_t family{}, present_family{};
    // The device's Vulkan version as used: 1.2 drivers reach the 1.3 commands through their extensions.
    uint32_t api_version = VK_API_VERSION_1_3;
    bool present_fences = false;
    // VK_EXT_swapchain_colorspace for a window's surface, and VK_EXT_hdr_metadata when the device has it.
    bool swapchain_colorspace = false;
    PFN_vkSetHdrMetadataEXT set_hdr_metadata{};
    VkPhysicalDeviceFeatures enabled{};
    bool provoking_last = false;
    bool bresenham_lines = false;
    bool fast_pipeline_link = false;
    bool independent_interpolation = false;
    bool compatible_views = false;
    bool custom_border_color = false;
    bool depth_range_unrestricted = false;
    bool custom_border_color_without_format = false;
    bool border_color_swizzle_from_image = false;
    uint32_t max_custom_border_samplers = 0;
    bool eds3_blend = false;
    bool eds3_alpha_to_coverage = false;
    bool eds3_depth_clamp = false;
    bool eds3_provoking_vertex = false;
    bool eds3_logic_op = false;
    bool sampler_mirror_clamp = false;
    bool shader_demote = false;
    bool depth_clip_control = false;
    // VK_EXT_depth_clip_enable: pipelines state depth clipping instead of deriving it from depth clamp.
    bool depth_clip_enable = false;
    bool eds3_depth_clip_neg1_to_1 = false;
    bool linear_small_targets = false;
    bool push_registers = true;
    uint32_t graphics_push_constants_size{};
    bool host_image_copy = false;
    bool host_copy_dst_shader_read = false;
    bool format_a4b4g4r4 = false;
    bool maintenance5 = false;
    // Quad subgroup operations in the fragment stage.
    bool fragment_quad_ops = false;
    // Shaders may ask for IEEE NaN rules on single 32-bit instructions.
    bool float_controls2 = false;
    PFN_vkCmdSetColorBlendEnableEXT cmd_set_color_blend_enable{};
    PFN_vkCmdSetSampleMaskEXT cmd_set_sample_mask{};
    PFN_vkCmdSetColorBlendEquationEXT cmd_set_color_blend_equation{};
    PFN_vkCmdSetColorWriteMaskEXT cmd_set_color_write_mask{};
    PFN_vkCmdSetDepthClampEnableEXT cmd_set_depth_clamp_enable{};
    PFN_vkCmdSetDepthBias2EXT cmd_set_depth_bias2{};
    // How cmd_set_depth_bias2 reads its constant: as a depth, or in exact units of 2^-bits (2^-24 on D32F).
    VkDepthBiasRepresentationEXT depth_bias_representation = VK_DEPTH_BIAS_REPRESENTATION_FLOAT_EXT;
    PFN_vkCmdSetProvokingVertexModeEXT cmd_set_provoking_vertex_mode{};
    PFN_vkCmdSetAlphaToCoverageEnableEXT cmd_set_alpha_to_coverage_enable{};
    PFN_vkCmdSetLogicOpEnableEXT cmd_set_logic_op_enable{};
    PFN_vkCmdSetLogicOpEXT cmd_set_logic_op{};
    PFN_vkCmdSetDepthClipNegativeOneToOneEXT cmd_set_depth_clip_neg1_to_1{};
    PFN_vkCopyMemoryToImageEXT cmd_copy_memory_to_image{};
    PFN_vkTransitionImageLayoutEXT cmd_transition_image_layout{};
    PFN_vkCmdPushDescriptorSetKHR cmd_push_descriptor_set{};
    PFN_vkCmdBeginRendering cmd_begin_rendering{};
    PFN_vkCmdEndRendering cmd_end_rendering{};
    PFN_vkCmdPipelineBarrier2 cmd_pipeline_barrier2{};
    PFN_vkCmdWriteTimestamp2 cmd_write_timestamp2{};
    PFN_vkQueueSubmit2 queue_submit2{};
    PFN_vkCmdSetCullMode cmd_set_cull_mode{};
    PFN_vkCmdSetFrontFace cmd_set_front_face{};
    PFN_vkCmdSetPrimitiveTopology cmd_set_primitive_topology{};
    PFN_vkCmdSetPrimitiveRestartEnable cmd_set_primitive_restart_enable{};
    PFN_vkCmdSetDepthTestEnable cmd_set_depth_test_enable{};
    PFN_vkCmdSetDepthWriteEnable cmd_set_depth_write_enable{};
    PFN_vkCmdSetDepthCompareOp cmd_set_depth_compare_op{};
    PFN_vkCmdSetStencilTestEnable cmd_set_stencil_test_enable{};
    PFN_vkCmdSetStencilOp cmd_set_stencil_op{};
    PFN_vkCmdSetDepthBiasEnable cmd_set_depth_bias_enable{};
    uint32_t eds3_mask() const {
        return (eds3_blend ? 1u : 0u) | (eds3_depth_clamp ? 2u : 0u) |
               (eds3_provoking_vertex ? 4u : 0u) | (eds3_logic_op ? 8u : 0u) |
               (eds3_depth_clip_neg1_to_1 ? 16u : 0u) |
               (cmd_set_sample_mask ? 64u : 0u) |
               (eds3_alpha_to_coverage ? 128u : 0u);
    }
    uint32_t timestamp_bits = 0;
    VkPhysicalDeviceProperties properties{};

    uint64_t submit(VkCommandBuffer commands, VkSemaphore wait = {}, VkSemaphore finished = {}, uint64_t wait_value = 0,
                    VkPipelineStageFlags2 wait_stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    VkResult present(const VkPresentInfoKHR &info);
    void wait(uint64_t value) const;
    std::unique_ptr<latte::WorkWait> make_work_wait() const;
    uint64_t completed() const;
    // How often completed() and wait() had to ask the driver.
    uint64_t timeline_queries() const { return timeline_calls.load(std::memory_order_relaxed); }
    uint64_t last_submitted() const { return submitted.load(std::memory_order_acquire); }
    VkResult idle() noexcept;
};

std::filesystem::path latte_cache_directory();
std::string pipeline_cache_uuid_hex(const VkPhysicalDeviceProperties &properties);

} // namespace gx2::vk
