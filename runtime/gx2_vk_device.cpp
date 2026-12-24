#include "gx2_vk_device.h"
#include "gx2_vk_bindings.h"
#include "gx2_shader_abi.h"
#include "platform.h"
#include <SDL3/SDL_vulkan.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <unistd.h>

namespace gx2::vk {
namespace {
std::atomic<bool (*)()> g_sched_unlock_raw{nullptr};
std::atomic<void (*)(bool)> g_sched_relock_raw{nullptr};
} // namespace

bool Device::HardwareProfile::classify_uma(VkPhysicalDeviceType device_type,
                                           const VkPhysicalDeviceMemoryProperties &memory) noexcept {
    if (device_type == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ||
        device_type == VK_PHYSICAL_DEVICE_TYPE_CPU)
        return true;
    if (!memory.memoryHeapCount) return false;
    for (uint32_t i = 0; i < memory.memoryHeapCount; ++i)
        if (!(memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) return false;
    return true;
}

void set_sched_lock_hooks(SchedLockHooks hooks) {
    g_sched_relock_raw.store(hooks.relock_raw, std::memory_order_release);
    g_sched_unlock_raw.store(hooks.unlock_raw, std::memory_order_release);
}
SchedLockHooks sched_lock_hooks() {
    return {g_sched_unlock_raw.load(std::memory_order_acquire),
            g_sched_relock_raw.load(std::memory_order_acquire)};
}

bool Options::diagnostic_validation() {
    auto *value = std::getenv("RECOMP_VK_VALIDATION");
    return value && !std::strcmp(value, "1");
}

bool hidden_by_environment(std::string_view name) {
    static const std::vector<std::string> names = [] {
        std::vector<std::string> list;
        const char *value = std::getenv("RECOMP_VK_HIDE");
        for (std::string_view rest = value ? value : ""; !rest.empty();) {
            const auto end = rest.find_first_of(", ");
            if (end) list.emplace_back(rest.substr(0, end));
            rest.remove_prefix(end == rest.npos ? rest.size() : end + 1);
        }
        return list;
    }();
    return std::ranges::find(names, name) != names.end();
}

Error::Error(VkResult result, const char *operation)
    : std::runtime_error(std::string(operation) + " returned VkResult " + std::to_string(result)), result(result) {}

void check(VkResult result, const char *operation) {
    if (result != VK_SUCCESS) throw Error(result, operation);
}

void Diagnostics::record(VkDebugUtilsMessageSeverityFlagBitsEXT severity, const VkDebugUtilsMessengerCallbackDataEXT &message) {
    const std::string_view id = message.pMessageIdName ? message.pMessageIdName : "";
    const std::string_view body = message.pMessage ? message.pMessage : "";
    if (severity == VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT &&
        id == "Undefined-Value-ShaderOutputNotConsumed-DynamicRendering" &&
        body.find("there is no VkRenderingInfo::pColorAttachments[") != body.npos &&
        body.find("] (imageView is VK_NULL_HANDLE) and this write is unused.") != body.npos) {
        ++unused_exports;
        return;
    }
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) ++errors;
    else ++warnings;
    std::fprintf(stderr, "Vulkan validation [%s]: %s\n", id.data(), body.data());
}

void Diagnostics::print() const {
    std::fprintf(stderr, "Vulkan validation totals: %u warnings, %u errors, %u allowed unused fragment outputs\n",
                 warnings.load(), errors.load(), unused_exports.load());
}

VkSurfaceFormatKHR display_format(VkPhysicalDevice gpu, VkSurfaceKHR surface) {
    auto formats = enumerate<VkSurfaceFormatKHR>([&](auto n, auto p) {
        return vkGetPhysicalDeviceSurfaceFormatsKHR(gpu, surface, n, p);
    }, "enumerate surface formats");
    for (auto preferred : {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM,
                           VK_FORMAT_B8G8R8A8_SRGB, VK_FORMAT_R8G8B8A8_SRGB}) {
        auto linear = preferred == VK_FORMAT_B8G8R8A8_SRGB ? VK_FORMAT_B8G8R8A8_UNORM :
                      preferred == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM : preferred;
        VkFormatProperties props;
        vkGetPhysicalDeviceFormatProperties(gpu, linear, &props);
        if (!(props.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) continue;
        for (auto f : formats)
            if ((f.format == preferred || f.format == VK_FORMAT_UNDEFINED) && f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
                return {preferred, f.colorSpace};
    }
    return {};
}

namespace {

bool extension(const std::vector<VkExtensionProperties> &list, const char *name) {
    return std::ranges::any_of(list, [&](const auto &ext) { return !std::strcmp(ext.extensionName, name); });
}

VKAPI_ATTR VkBool32 VKAPI_CALL report(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
        VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT *message, void *user) {
    static_cast<Diagnostics *>(user)->record(severity, *message);
    return VK_FALSE;
}

bool core13(uint32_t api) { return api >= VK_API_VERSION_1_3; }

struct Candidate {
    VkPhysicalDeviceDepthBiasControlFeaturesEXT bias{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_BIAS_CONTROL_FEATURES_EXT};
    VkPhysicalDeviceDepthClipEnableFeaturesEXT clip_enable{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT};
    VkPhysicalDevice physical{};
    VkPhysicalDeviceProperties2 props{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    VkPhysicalDeviceVulkan12Properties limits{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
    VkPhysicalDeviceGraphicsPipelineLibraryPropertiesEXT gpl_props{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_PROPERTIES_EXT};
    VkPhysicalDeviceCustomBorderColorPropertiesEXT border_props{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_PROPERTIES_EXT};
    VkPhysicalDeviceSubgroupProperties subgroup{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceDynamicRenderingFeatures dynamic_rendering{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES};
    VkPhysicalDeviceSynchronization2Features sync2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES};
    VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures demote{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES};
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds1{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
    VkPhysicalDeviceProvokingVertexFeaturesEXT provoking{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT};
    VkPhysicalDeviceLineRasterizationFeaturesEXT lines{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_EXT};
    VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT maintenance{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT};
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT eds2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT};
    VkPhysicalDeviceHostImageCopyFeaturesEXT hic{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_FEATURES_EXT};
    VkPhysicalDeviceCustomBorderColorFeaturesEXT border_features{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    VkPhysicalDeviceBorderColorSwizzleFeaturesEXT border_swizzle{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BORDER_COLOR_SWIZZLE_FEATURES_EXT};
    VkPhysicalDeviceDepthClipControlFeaturesEXT depth_clip_ctl{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT};
    VkPhysicalDevice4444FormatsFeaturesEXT formats_4444{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_4444_FORMATS_FEATURES_EXT};
    VkPhysicalDeviceMaintenance5FeaturesKHR maint5{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR};
    VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT feedback_layout{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT};
    VkPhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT feedback_dyn{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_FEATURES_EXT};
    VkPhysicalDeviceShaderFloatControls2FeaturesKHR float_controls2{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT_CONTROLS_2_FEATURES_KHR};
    std::vector<VkExtensionProperties> extensions;
    uint32_t api = 0, graphics = UINT32_MAX, present = UINT32_MAX, timestamp_bits = 0;

    Candidate(VkPhysicalDevice gpu, VkSurfaceKHR surface) : physical(gpu) {
        extensions = enumerate<VkExtensionProperties>([&](auto n, auto p) {
            return vkEnumerateDeviceExtensionProperties(gpu, nullptr, n, p);
        }, "enumerate device extensions");
        std::erase_if(extensions, [](const auto &ext) { return hidden_by_environment(ext.extensionName); });
        vkGetPhysicalDeviceProperties(gpu, &props.properties);
        api = props.properties.apiVersion;
        if (core13(api) && hidden_by_environment("Vulkan1.3")) api = VK_API_VERSION_1_2;
        // Vulkan 1.2 structures are only valid in the chains of a 1.2 device, which missing() requires.
        const bool vulkan12 = api >= VK_API_VERSION_1_2;
        props.pNext = vulkan12 ? static_cast<void *>(&limits) : &gpl_props;
        limits.pNext = &gpl_props;
        gpl_props.pNext = &border_props;
        border_props.pNext = &subgroup;
        vkGetPhysicalDeviceProperties2(gpu, &props);
        features.pNext = vulkan12 ? static_cast<void *>(&f12) : &dynamic_rendering;
        f12.pNext = &dynamic_rendering;
        dynamic_rendering.pNext = &sync2;
        sync2.pNext = &demote;
        demote.pNext = &eds1;
        eds1.pNext = &provoking;
        provoking.pNext = &lines;
        lines.pNext = &maintenance;
        maintenance.pNext = &gpl;
        gpl.pNext = &eds;
        eds.pNext = &eds2;
        eds2.pNext = &hic;
        hic.pNext = &border_features;
        border_features.pNext = &border_swizzle;
        border_swizzle.pNext = &depth_clip_ctl;
        depth_clip_ctl.pNext = &formats_4444;
        formats_4444.pNext = &maint5;
        maint5.pNext = &feedback_layout;
        feedback_layout.pNext = &feedback_dyn;
        feedback_dyn.pNext = &bias;
        bias.pNext = &clip_enable;
        clip_enable.pNext = &float_controls2;
        vkGetPhysicalDeviceFeatures2(gpu, &features);
        hide_features();
        uint32_t n = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(gpu, &n, nullptr);
        std::vector<VkQueueFamilyProperties> families(n);
        vkGetPhysicalDeviceQueueFamilyProperties(gpu, &n, families.data());
        for (uint32_t i = 0; i < n; ++i) {
            VkBool32 can_present = false;
            if (surface) check(vkGetPhysicalDeviceSurfaceSupportKHR(gpu, i, surface, &can_present), "surface support");
            if (can_present && present == UINT32_MAX) present = i;
            constexpr auto both = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
            if ((families[i].queueFlags & both) == both && (graphics == UINT32_MAX || can_present)) {
                graphics = i;
                timestamp_bits = families[i].timestampValidBits;
                if (can_present) { present = i; break; }
            }
        }
        if (!surface) present = graphics;
    }

    void hide_features() {
        auto &core = features.features;
        const std::pair<const char *, VkBool32 *> named[] = {
            {"independentBlend", &core.independentBlend},
            {"imageCubeArray", &core.imageCubeArray},
            {"textureCompressionBC", &core.textureCompressionBC},
            {"depthClamp", &core.depthClamp},
            {"depthBiasClamp", &core.depthBiasClamp},
            {"dualSrcBlend", &core.dualSrcBlend},
            {"logicOp", &core.logicOp},
            {"fillModeNonSolid", &core.fillModeNonSolid},
            {"wideLines", &core.wideLines},
            {"samplerAnisotropy", &core.samplerAnisotropy},
            {"shaderClipDistance", &core.shaderClipDistance},
            {"shaderCullDistance", &core.shaderCullDistance},
            {"sampleRateShading", &core.sampleRateShading},
            {"occlusionQueryPrecise", &core.occlusionQueryPrecise},
            {"shaderStorageImageExtendedFormats", &core.shaderStorageImageExtendedFormats},
            {"shaderSampledImageArrayDynamicIndexing", &core.shaderSampledImageArrayDynamicIndexing},
            {"timelineSemaphore", &f12.timelineSemaphore},
            {"bufferDeviceAddress", &f12.bufferDeviceAddress},
            {"descriptorIndexing", &f12.descriptorIndexing},
            {"descriptorBindingSampledImageUpdateAfterBind", &f12.descriptorBindingSampledImageUpdateAfterBind},
            {"samplerMirrorClampToEdge", &f12.samplerMirrorClampToEdge},
            {"dynamicRendering", &dynamic_rendering.dynamicRendering},
            {"synchronization2", &sync2.synchronization2},
            {"shaderDemoteToHelperInvocation", &demote.shaderDemoteToHelperInvocation},
            {"extendedDynamicState", &eds1.extendedDynamicState},
            {"extendedDynamicState2", &eds2.extendedDynamicState2},
            {"depthClipEnable", &clip_enable.depthClipEnable},
            {"depthBiasControl", &bias.depthBiasControl},
            {"bresenhamLines", &lines.bresenhamLines},
            {"shaderFloatControls2", &float_controls2.shaderFloatControls2},
            {"customBorderColorWithoutFormat", &border_features.customBorderColorWithoutFormat},
        };
        for (auto [name, value] : named)
            if (hidden_by_environment(name)) *value = VK_FALSE;
    }

    // A feature that Vulkan 1.3 made core, reached on 1.2 through its extension.
    bool promoted(VkBool32 feature, const char *name) const {
        return feature && (core13(api) || extension(extensions, name));
    }

    std::string missing(VkSurfaceKHR surface) const {
        std::string result;
        auto need = [&](bool ok, const char *name) {
            if (!ok) { if (!result.empty()) result += ", "; result += name; }
        };
        need(api >= VK_API_VERSION_1_2, "Vulkan 1.2");
        if (!result.empty()) return result;
        need(graphics != UINT32_MAX, "graphics+compute queue");
        need(present != UINT32_MAX, "present queue");
        need(!surface || extension(extensions, VK_KHR_SWAPCHAIN_EXTENSION_NAME), "VK_KHR_swapchain");
        if (surface && present != UINT32_MAX) {
            VkSurfaceCapabilitiesKHR caps;
            check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps), "query candidate surface");
            need(caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_DST_BIT, "transfer destination swapchain");
            need(display_format(physical, surface).format != VK_FORMAT_UNDEFINED, "SDR display format");
        }
        need(promoted(dynamic_rendering.dynamicRendering, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME), "dynamicRendering");
        need(promoted(sync2.synchronization2, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME), "synchronization2");
        need(core13(api) || promoted(eds1.extendedDynamicState, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME),
             "extendedDynamicState");
        need(core13(api) || promoted(eds2.extendedDynamicState2, VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME),
             "extendedDynamicState2");
        need(f12.timelineSemaphore, "timelineSemaphore");
        need(f12.bufferDeviceAddress, "bufferDeviceAddress");
        need(f12.descriptorIndexing, "descriptorIndexing");
        need(f12.runtimeDescriptorArray, "runtimeDescriptorArray");
        need(f12.descriptorBindingSampledImageUpdateAfterBind, "descriptorBindingSampledImageUpdateAfterBind");
        need(f12.descriptorBindingUpdateUnusedWhilePending, "descriptorBindingUpdateUnusedWhilePending");
        need(f12.descriptorBindingVariableDescriptorCount, "descriptorBindingVariableDescriptorCount");
        need(features.features.shaderSampledImageArrayDynamicIndexing, "shaderSampledImageArrayDynamicIndexing");
        need(f12.descriptorBindingPartiallyBound, "descriptorBindingPartiallyBound");
        need(f12.shaderSampledImageArrayNonUniformIndexing, "shaderSampledImageArrayNonUniformIndexing");
        need(features.features.independentBlend, "independentBlend");
        auto capacity = descriptor_capacity(limits);
        need(capacity.images >= abi::kMinBindlessSlots && capacity.samplers >= abi::kMinBindlessSlots, "64 update-after-bind image/sampler slots");
        need(props.properties.limits.maxColorAttachments >= abi::kMaxColorOutputs &&
             props.properties.limits.maxFragmentOutputAttachments >= abi::kMaxColorOutputs,
             "eight color attachments and fragment outputs");
        need(props.properties.limits.maxPushConstantsSize >= sizeof(abi::PushConstants), "64-byte push constants");
        VkImageFormatProperties image{};
        constexpr auto usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        need(vkGetPhysicalDeviceImageFormatProperties(physical, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_TYPE_2D,
                 VK_IMAGE_TILING_OPTIMAL, usage, 0, &image) == VK_SUCCESS, "RGBA8 transfer image");
        VkFormatProperties format;
        vkGetPhysicalDeviceFormatProperties(physical, VK_FORMAT_R8G8B8A8_UNORM, &format);
        constexpr auto blit = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
                              VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        need((format.optimalTilingFeatures & blit) == blit, "RGBA8 linear blit");
        return result;
    }
};

std::filesystem::path resolve_pipeline_cache_path(const VkPhysicalDeviceProperties &properties) {
    std::filesystem::path base = latte_cache_directory();
    if (base.empty()) return {};
    char suffix[32];
    std::snprintf(suffix, sizeof(suffix), "-%04x-%04x.vkcache", properties.vendorID, properties.deviceID);
    return base / "vulkan" / (pipeline_cache_uuid_hex(properties) + suffix);
}

uint64_t hash_cache_bytes(const std::vector<uint8_t> &bytes) {
    uint64_t h = 14695981039346656037ull;
    for (uint8_t b : bytes) {
        h ^= b;
        h *= 1099511628211ull;
    }
    return h;
}

std::vector<uint8_t> load_pipeline_cache_file(const std::filesystem::path &path) {
    if (path.empty()) return {};
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) return {};
    const auto bytes = file.tellg();
    // The file only grows, across titles and shader emitters. Past this size start an empty cache, which
    // the next save writes over it.
    static const std::streamoff max_bytes = std::getenv("RECOMP_VK_TEST_SMALL_DRIVER_CACHE") ? 16 : 128ll << 20;
    if (bytes > max_bytes) {
        std::fprintf(stderr, "Vulkan driver cache is full, starting a new one\n");
        return {};
    }
    if (bytes < 16) return {};
    std::vector<uint8_t> data(static_cast<size_t>(bytes));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char *>(data.data()), bytes)) return {};
    return data;
}

} // namespace

struct Device::Surface {
    VkInstance instance;
    SDL_Window *window;
    VkSurfaceKHR value{};
    Surface(VkInstance instance, SDL_Window *window) : instance(instance), window(window) {
        if (!SDL_Vulkan_CreateSurface(window, instance, nullptr, &value)) throw std::runtime_error(SDL_GetError());
    }
    ~Surface() { SDL_Vulkan_DestroySurface(instance, value, nullptr); }
};

VkSurfaceKHR Device::surface() const { return surface_owner ? surface_owner->value : VK_NULL_HANDLE; }

Device::Capabilities Device::capabilities() const {
    const Candidate selected(physical, surface());
    const auto depth_attachment = [&](VkFormat format) {
        return (optimal_features(format) & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0;
    };
    return {
        .api = selected.api,
        .max_color_attachments = selected.props.properties.limits.maxColorAttachments,
        .buffer_device_address = selected.f12.bufferDeviceAddress != VK_FALSE,
        .dynamic_rendering = selected.promoted(selected.dynamic_rendering.dynamicRendering,
                                               VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME),
        .synchronization2 = selected.promoted(selected.sync2.synchronization2, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME),
        .extended_dynamic_state = core13(selected.api) ||
            selected.promoted(selected.eds1.extendedDynamicState, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME),
        .extended_dynamic_state2 = core13(selected.api) ||
            selected.promoted(selected.eds2.extendedDynamicState2, VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME),
        .descriptor_indexing = selected.f12.descriptorIndexing != VK_FALSE,
        .depth_bias_control = selected.bias.depthBiasControl && selected.bias.floatRepresentation &&
            extension(selected.extensions, VK_EXT_DEPTH_BIAS_CONTROL_EXTENSION_NAME),
        .depth_clip_enable = selected.clip_enable.depthClipEnable &&
            extension(selected.extensions, VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME),
        .shader_clip_distance = selected.features.features.shaderClipDistance != VK_FALSE,
        .d16_unorm = depth_attachment(VK_FORMAT_D16_UNORM),
        .d24_unorm_s8_uint = depth_attachment(VK_FORMAT_D24_UNORM_S8_UINT),
    };
}

std::string Device::missing() const { return Candidate(physical, surface()).missing(surface()); }

void Device::replace_surface() {
    if (!surface_owner) throw std::logic_error("cannot replace an offscreen surface");
    SDL_Window *window = surface_owner->window;
    surface_owner.reset();
    surface_owner = std::make_unique<Surface>(instance, window);
}

Device::Device(SDL_Window *window, Options options, Diagnostics &diagnostics) : Device() {
    auto available = enumerate<VkExtensionProperties>([](auto n, auto p) {
        return vkEnumerateInstanceExtensionProperties(nullptr, n, p);
    }, "enumerate instance extensions");
    std::vector<const char *> extensions;
    if (window) {
        uint32_t count;
        auto names = SDL_Vulkan_GetInstanceExtensions(&count);
        if (!names) throw std::runtime_error(SDL_GetError());
        extensions.assign(names, names + count);
    }
    auto enable = [&](const char *name) {
        if (!extension(available, name)) return false;
        if (!std::ranges::any_of(extensions, [&](const char *s) { return !std::strcmp(name, s); }))
            extensions.push_back(name);
        return true;
    };
    for (auto *name : options.host_instance_extensions) enable(name);
    const bool portability = enable(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
    const bool caps2 = window && !options.disable_optional && enable(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
    const bool khr_maintenance = caps2 && enable(VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME);
    const bool ext_maintenance = caps2 && enable(VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME);
    swapchain_colorspace = window && !options.disable_optional && enable(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.pApplicationName = "rpxrecomp";
    app.apiVersion = hidden_by_environment("Vulkan1.3") ? VK_API_VERSION_1_2 : VK_API_VERSION_1_3;
    VkInstanceCreateInfo ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ci.pApplicationInfo = &app;
    if (portability) ci.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    const char *layer = "VK_LAYER_KHRONOS_validation";
    VkValidationFeatureEnableEXT sync = VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT;
    VkValidationFeaturesEXT validation{VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT};
    VkDebugUtilsMessengerCreateInfoEXT debug{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
    if (options.validation) {
        if (!enable(VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) throw std::runtime_error("missing VK_EXT_debug_utils");
        auto layer_ext = enumerate<VkExtensionProperties>([&](auto n, auto p) {
            return vkEnumerateInstanceExtensionProperties(layer, n, p);
        }, "load VK_LAYER_KHRONOS_validation");
        if (!extension(layer_ext, VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME))
            throw std::runtime_error("missing VK_EXT_validation_features for sync validation");
        extensions.push_back(VK_EXT_VALIDATION_FEATURES_EXTENSION_NAME);
        ci.enabledLayerCount = 1;
        ci.ppEnabledLayerNames = &layer;
        debug.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        debug.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        debug.pfnUserCallback = report;
        debug.pUserData = &diagnostics;
        validation.enabledValidationFeatureCount = 1;
        validation.pEnabledValidationFeatures = &sync;
        validation.pNext = &debug;
        ci.pNext = &validation;
    }
    ci.enabledExtensionCount = extensions.size();
    ci.ppEnabledExtensionNames = extensions.data();
    check(vkCreateInstance(&ci, nullptr, &instance), "create Vulkan instance");
    if (options.validation) {
        auto create = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
        destroy_messenger = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
        if (!create || !destroy_messenger) throw std::runtime_error("missing Vulkan debug messenger entry point");
        check(create(instance, &debug, nullptr, &messenger), "create debug messenger");
    }
    if (window) surface_owner = std::make_unique<Surface>(instance, window);
    auto devices = enumerate<VkPhysicalDevice>([&](auto n, auto p) {
        return vkEnumeratePhysicalDevices(instance, n, p);
    }, "enumerate physical devices");
    int best = -1;
    std::string rejected;
    std::unique_ptr<Candidate> winner; // Feature query chains point into their Candidate.
    for (auto gpu : devices) {
        auto storage = std::make_unique<Candidate>(gpu, surface());
        auto &candidate = *storage;
        auto reasons = candidate.missing(surface());
        auto &p = candidate.props.properties;
        if (!reasons.empty()) {
            std::fprintf(stderr, "Vulkan rejecting %s: %s\n", p.deviceName, reasons.c_str());
            rejected += std::string(rejected.empty() ? "" : "; ") + p.deviceName + " lacks " + reasons;
            continue;
        }
        int score = (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 4 :
                     p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 0) + (candidate.present == candidate.graphics);
        if (score > best) { best = score; winner = std::move(storage); }
    }
    if (!winner) throw std::runtime_error(rejected.empty() ? "no Vulkan device found" : rejected);
    const auto &selected = *winner;
    physical = selected.physical;
    api_version = core13(selected.api) ? VK_API_VERSION_1_3 : VK_API_VERSION_1_2;
    format_flags2 = core13(api_version) ||
        extension(selected.extensions, VK_KHR_FORMAT_FEATURE_FLAGS_2_EXTENSION_NAME);
    auto query_format = [&](VkFormat format, VkFormatFeatureFlags &features, VkFormatFeatureFlags2 &features2) {
        VkFormatProperties3 p3{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3};
        VkFormatProperties2 p2{VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, format_flags2 ? &p3 : nullptr};
        vkGetPhysicalDeviceFormatProperties2(physical, format, &p2);
        features = p2.formatProperties.optimalTilingFeatures;
        features2 = p3.optimalTilingFeatures;
    };
    for (uint32_t i = 1; i < optimal_formats.size(); ++i)
        query_format(static_cast<VkFormat>(i), optimal_formats[i], optimal_formats2[i]);
    if (core13(api_version) || extension(selected.extensions, VK_EXT_4444_FORMATS_EXTENSION_NAME))
        query_format(VK_FORMAT_A4B4G4R4_UNORM_PACK16, a4b4g4r4_features, a4b4g4r4_features2);
    if (extension(selected.extensions, VK_KHR_MAINTENANCE_5_EXTENSION_NAME))
        query_format(VK_FORMAT_A1B5G5R5_UNORM_PACK16_KHR, a1b5g5r5_features, a1b5g5r5_features2);
    // RECOMP_VK_HIDE takes the packed formats that hold guest formats natively by name.
    if (hidden_by_environment("VK_FORMAT_B5G6R5_UNORM_PACK16"))
        optimal_formats[VK_FORMAT_B5G6R5_UNORM_PACK16] = 0, optimal_formats2[VK_FORMAT_B5G6R5_UNORM_PACK16] = 0;
    if (hidden_by_environment("VK_FORMAT_A4B4G4R4_UNORM_PACK16")) a4b4g4r4_features = 0, a4b4g4r4_features2 = 0;
    if (hidden_by_environment("VK_FORMAT_A1B5G5R5_UNORM_PACK16_KHR")) a1b5g5r5_features = 0, a1b5g5r5_features2 = 0;
    properties = selected.props.properties;
    fragment_quad_ops = !hidden_by_environment("fragmentQuadOperations") &&
        (selected.subgroup.supportedStages & VK_SHADER_STAGE_FRAGMENT_BIT) &&
        (selected.subgroup.supportedOperations & VK_SUBGROUP_FEATURE_QUAD_BIT);
    linear_small_targets = !options.disable_optional && selected.limits.driverID == VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA &&
                           properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
    family = selected.graphics;
    present_family = selected.present;
    timestamp_bits = options.gpu_timing && !options.disable_optional ? selected.timestamp_bits : 0;
    const char *maintenance_ext = nullptr;
    if (khr_maintenance && extension(selected.extensions, VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME))
        maintenance_ext = VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME;
    else if (ext_maintenance && extension(selected.extensions, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME))
        maintenance_ext = VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME;
    present_fences = maintenance_ext && selected.maintenance.swapchainMaintenance1;
    std::fprintf(stderr, "Vulkan %s (%s), API %u.%u, queues %u/%u, timestamp bits %u, present fences %u; "
        "available GPL/fast-link %u/%u, EDS3 blend enable %u, host image copy %u\n",
        properties.deviceName, selected.limits.driverInfo, VK_API_VERSION_MAJOR(api_version),
        VK_API_VERSION_MINOR(api_version), family, present_family, selected.timestamp_bits, present_fences,
        selected.gpl.graphicsPipelineLibrary, selected.gpl_props.graphicsPipelineLibraryFastLinking,
        selected.eds.extendedDynamicState3ColorBlendEnable, selected.hic.hostImageCopy);

    auto &available_features = selected.features.features;
    std::fprintf(stderr, "Vulkan optional BC %u, depth clamp/bias %u/%u, provoking last %u, dual source/logic %u/%u, "
        "non-solid/wide lines/aniso %u/%u/%u, clip distance/sample shading %u/%u, storage formats/separate DS %u/%u, "
        "push descriptors %u, list restart extension %u\n",
        available_features.textureCompressionBC, available_features.depthClamp, available_features.depthBiasClamp,
        selected.provoking.provokingVertexLast, available_features.dualSrcBlend, available_features.logicOp,
        available_features.fillModeNonSolid, available_features.wideLines, available_features.samplerAnisotropy,
        available_features.shaderClipDistance, available_features.sampleRateShading,
        available_features.shaderStorageImageExtendedFormats, selected.f12.separateDepthStencilLayouts,
        extension(selected.extensions, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME),
        extension(selected.extensions, VK_EXT_PRIMITIVE_TOPOLOGY_LIST_RESTART_EXTENSION_NAME));
    extensions.clear();
    auto capacity = descriptor_capacity(selected.limits);
    if (hidden_by_environment("largeBindlessHeap")) capacity = {abi::kMinBindlessSlots,abi::kMinBindlessSlots};
    const char *descriptors = std::getenv("RECOMP_VK_PUSH_DESCRIPTORS");
    const char *registers = std::getenv("RECOMP_VK_PUSH_REGISTERS");
    const bool expanded = properties.limits.maxPushConstantsSize >= abi::kGraphicsPushConstantsSize &&
                          !hidden_by_environment("graphicsPushConstants");
    graphics_push_constants_size = expanded ? abi::kGraphicsPushConstantsSize : abi::kPushConstantsSize;
    push_registers = expanded && (!registers || std::string_view(registers) != "0");
    const bool push_textures = !options.disable_optional && extension(selected.extensions, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME) &&
                               fits_push_textures(selected.limits, capacity) &&
                               prefer_push_descriptors(selected.limits.driverID, descriptors ? descriptors : "");
    if (push_textures) extensions.push_back(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);
    if (window || options.host_swapchain) extensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    if (present_fences) extensions.push_back(maintenance_ext);
    const bool hdr_metadata = swapchain_colorspace && extension(selected.extensions, VK_EXT_HDR_METADATA_EXTENSION_NAME);
    if (hdr_metadata) extensions.push_back(VK_EXT_HDR_METADATA_EXTENSION_NAME);
    if (extension(selected.extensions, "VK_KHR_portability_subset")) extensions.push_back("VK_KHR_portability_subset");
    float priority = 1;
    VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    q.queueFamilyIndex = family;
    q.queueCount = 1;
    q.pQueuePriorities = &priority;
    std::array queues{q, q};
    queues[1].queueFamilyIndex = present_family;
    VkPhysicalDeviceVulkan12Features f12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    f12.bufferDeviceAddress = f12.timelineSemaphore = VK_TRUE;
    f12.descriptorIndexing = f12.runtimeDescriptorArray = VK_TRUE;
    f12.descriptorBindingSampledImageUpdateAfterBind = f12.descriptorBindingUpdateUnusedWhilePending = VK_TRUE;
    f12.descriptorBindingVariableDescriptorCount = VK_TRUE;
    f12.shaderSampledImageArrayNonUniformIndexing = f12.descriptorBindingPartiallyBound = VK_TRUE;
    VkPhysicalDeviceDynamicRenderingFeatures rendering{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_FEATURES};
    rendering.dynamicRendering = VK_TRUE;
    VkPhysicalDeviceSynchronization2Features sync2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES};
    sync2.synchronization2 = VK_TRUE;
    VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT maintenance{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT};
    maintenance.swapchainMaintenance1 = present_fences;
    sync2.pNext = present_fences ? &maintenance : nullptr;
    rendering.pNext = &sync2;
    f12.pNext = &rendering;
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT eds1_features{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT};
    VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures demote{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES};
    enabled.independentBlend = enabled.shaderSampledImageArrayDynamicIndexing = VK_TRUE;
    VkPhysicalDeviceProvokingVertexFeaturesEXT provoking{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROVOKING_VERTEX_FEATURES_EXT};
    VkPhysicalDeviceLineRasterizationFeaturesEXT lines{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_LINE_RASTERIZATION_FEATURES_EXT};
    VkPhysicalDeviceGraphicsPipelineLibraryFeaturesEXT gpl{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_GRAPHICS_PIPELINE_LIBRARY_FEATURES_EXT};
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3_features{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT};
    VkPhysicalDeviceExtendedDynamicState2FeaturesEXT eds2_features{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_2_FEATURES_EXT};
    VkPhysicalDeviceCustomBorderColorFeaturesEXT border_features{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_CUSTOM_BORDER_COLOR_FEATURES_EXT};
    VkPhysicalDeviceBorderColorSwizzleFeaturesEXT border_swizzle{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BORDER_COLOR_SWIZZLE_FEATURES_EXT};
    VkPhysicalDeviceDepthClipControlFeaturesEXT depth_clip_ctl{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_CONTROL_FEATURES_EXT};
    VkPhysicalDeviceHostImageCopyFeaturesEXT hic_features{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_FEATURES_EXT};
    VkPhysicalDevice4444FormatsFeaturesEXT formats_4444{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_4444_FORMATS_FEATURES_EXT};
    VkPhysicalDeviceMaintenance5FeaturesKHR maint5{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES_KHR};
    VkPhysicalDeviceAttachmentFeedbackLoopLayoutFeaturesEXT feedback_layout{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_FEATURES_EXT};
    VkPhysicalDeviceAttachmentFeedbackLoopDynamicStateFeaturesEXT feedback_dyn{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_FEATURES_EXT};
    VkPhysicalDeviceDepthBiasControlFeaturesEXT bias{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_BIAS_CONTROL_FEATURES_EXT};
    VkPhysicalDeviceDepthClipEnableFeaturesEXT clip_enable{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEPTH_CLIP_ENABLE_FEATURES_EXT};
    VkPhysicalDeviceShaderFloatControls2FeaturesKHR float_controls{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT_CONTROLS_2_FEATURES_KHR};
    if (!core13(api_version)) {
        // KHR_dynamic_rendering also provides STORE_OP_NONE on 1.2, even with optional extensions disabled.
        for (auto *name : {VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME, VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
                           VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME, VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME})
            extensions.push_back(name);
        eds1_features.extendedDynamicState = eds2_features.extendedDynamicState2 = VK_TRUE;
        eds2_features.pNext = sync2.pNext;
        eds1_features.pNext = &eds2_features;
        sync2.pNext = &eds1_features;
    }
    if (!options.disable_optional) {
        if (extension(selected.extensions, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME)) {
            extensions.push_back(VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME);
            VkPhysicalDeviceExternalMemoryHostPropertiesEXT host{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
            VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &host};
            vkGetPhysicalDeviceProperties2(physical, &p2);
            hardware.min_imported_host_pointer_alignment = host.minImportedHostPointerAlignment;
            hardware.has_external_memory_host = true;
        }
        if (selected.bias.depthBiasControl && selected.bias.floatRepresentation &&
            extension(selected.extensions,VK_EXT_DEPTH_BIAS_CONTROL_EXTENSION_NAME)) {
            extensions.push_back(VK_EXT_DEPTH_BIAS_CONTROL_EXTENSION_NAME);
            bias.depthBiasControl = bias.floatRepresentation = VK_TRUE;
            bias.pNext = sync2.pNext;
            sync2.pNext = &bias;
        }
        // Guest D32F textures hold depths outside [0, 1], which compares read unclamped.
        if (extension(selected.extensions, VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME)) {
            extensions.push_back(VK_EXT_DEPTH_RANGE_UNRESTRICTED_EXTENSION_NAME);
            depth_range_unrestricted = true;
        }
        const char *disable_compatible = std::getenv("RECOMP_VK_DISABLE_COMPATIBLE_VIEWS");
        compatible_views = !(disable_compatible && std::strcmp(disable_compatible, "1") == 0);
        enabled.textureCompressionBC = available_features.textureCompressionBC;
        enabled.imageCubeArray = available_features.imageCubeArray;
        enabled.depthClamp = available_features.depthClamp;
        enabled.depthBiasClamp = available_features.depthBiasClamp;
        enabled.dualSrcBlend = available_features.dualSrcBlend;
        enabled.logicOp = available_features.logicOp;
        enabled.fillModeNonSolid = available_features.fillModeNonSolid;
        enabled.wideLines = available_features.wideLines;
        enabled.largePoints = available_features.largePoints;
        enabled.samplerAnisotropy = available_features.samplerAnisotropy;
        enabled.shaderClipDistance = available_features.shaderClipDistance;
        enabled.shaderCullDistance = available_features.shaderCullDistance;
        enabled.sampleRateShading = available_features.sampleRateShading;
        enabled.occlusionQueryPrecise = available_features.occlusionQueryPrecise;
        enabled.shaderStorageImageExtendedFormats = available_features.shaderStorageImageExtendedFormats;
        if (selected.f12.samplerMirrorClampToEdge) {
            f12.samplerMirrorClampToEdge = VK_TRUE;
            sampler_mirror_clamp = true;
        }
        if (selected.promoted(selected.demote.shaderDemoteToHelperInvocation,
                              VK_EXT_SHADER_DEMOTE_TO_HELPER_INVOCATION_EXTENSION_NAME)) {
            if (!core13(api_version)) extensions.push_back(VK_EXT_SHADER_DEMOTE_TO_HELPER_INVOCATION_EXTENSION_NAME);
            demote.shaderDemoteToHelperInvocation = VK_TRUE;
            demote.pNext = sync2.pNext;
            sync2.pNext = &demote;
            shader_demote = true;
        }
        if (selected.float_controls2.shaderFloatControls2 && selected.limits.shaderSignedZeroInfNanPreserveFloat32 &&
            extension(selected.extensions, VK_KHR_SHADER_FLOAT_CONTROLS_2_EXTENSION_NAME)) {
            extensions.push_back(VK_KHR_SHADER_FLOAT_CONTROLS_2_EXTENSION_NAME);
            float_controls.shaderFloatControls2 = VK_TRUE;
            float_controls.pNext = sync2.pNext;
            sync2.pNext = &float_controls;
            float_controls2 = true;
        }
        if (selected.provoking.provokingVertexLast && extension(selected.extensions, VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME)) {
            extensions.push_back(VK_EXT_PROVOKING_VERTEX_EXTENSION_NAME);
            provoking.provokingVertexLast = VK_TRUE;
            provoking.pNext = sync2.pNext;
            sync2.pNext = &provoking;
            provoking_last = true;
        }
        if (properties.limits.strictLines && selected.lines.bresenhamLines &&
            extension(selected.extensions, VK_EXT_LINE_RASTERIZATION_EXTENSION_NAME)) {
            extensions.push_back(VK_EXT_LINE_RASTERIZATION_EXTENSION_NAME);
            lines.bresenhamLines = VK_TRUE;
            lines.pNext = sync2.pNext;
            sync2.pNext = &lines;
            bresenham_lines = true;
        }
        if (enabled.depthClamp && selected.depth_clip_ctl.depthClipControl &&
            extension(selected.extensions, VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME)) {
            extensions.push_back(VK_EXT_DEPTH_CLIP_CONTROL_EXTENSION_NAME);
            depth_clip_ctl.depthClipControl = VK_TRUE;
            depth_clip_ctl.pNext = sync2.pNext;
            sync2.pNext = &depth_clip_ctl;
            depth_clip_control = true;
        }
        if (enabled.depthClamp && selected.clip_enable.depthClipEnable &&
            extension(selected.extensions, VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME)) {
            extensions.push_back(VK_EXT_DEPTH_CLIP_ENABLE_EXTENSION_NAME);
            clip_enable.depthClipEnable = VK_TRUE;
            clip_enable.pNext = sync2.pNext;
            sync2.pNext = &clip_enable;
            depth_clip_enable = true;
        }
        if (selected.gpl.graphicsPipelineLibrary && selected.gpl_props.graphicsPipelineLibraryFastLinking &&
            extension(selected.extensions,VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME) &&
            extension(selected.extensions,VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME)) {
            extensions.push_back(VK_EXT_GRAPHICS_PIPELINE_LIBRARY_EXTENSION_NAME);
            extensions.push_back(VK_KHR_PIPELINE_LIBRARY_EXTENSION_NAME);
            gpl.graphicsPipelineLibrary = VK_TRUE;
            gpl.pNext = sync2.pNext;
            sync2.pNext = &gpl;
            fast_pipeline_link = true;
            independent_interpolation = selected.gpl_props.graphicsPipelineLibraryIndependentInterpolationDecoration;
        }
        const char *disable_eds3 = std::getenv("RECOMP_VK_DISABLE_EDS3");
        const bool allow_eds3 = !(disable_eds3 && std::strcmp(disable_eds3, "1") == 0);
        if (allow_eds3 && extension(selected.extensions, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME)) {
            eds3_features.extendedDynamicState3AlphaToCoverageEnable = selected.eds.extendedDynamicState3AlphaToCoverageEnable;
            eds3_features.extendedDynamicState3SampleMask = selected.eds.extendedDynamicState3SampleMask;
            if (selected.eds.extendedDynamicState3ColorBlendEnable &&
                selected.eds.extendedDynamicState3ColorBlendEquation &&
                selected.eds.extendedDynamicState3ColorWriteMask) {
                eds3_features.extendedDynamicState3ColorBlendEnable = VK_TRUE;
                eds3_features.extendedDynamicState3ColorBlendEquation = VK_TRUE;
                eds3_features.extendedDynamicState3ColorWriteMask = VK_TRUE;
                eds3_blend = true;
            }
            if (enabled.depthClamp && selected.eds.extendedDynamicState3DepthClampEnable) {
                eds3_features.extendedDynamicState3DepthClampEnable = VK_TRUE;
                eds3_depth_clamp = true;
            }
            if (provoking_last && selected.eds.extendedDynamicState3ProvokingVertexMode) {
                eds3_features.extendedDynamicState3ProvokingVertexMode = VK_TRUE;
                eds3_provoking_vertex = true;
            }
            if (enabled.logicOp && selected.eds.extendedDynamicState3LogicOpEnable &&
                selected.eds2.extendedDynamicState2LogicOp &&
                extension(selected.extensions, VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME)) {
                eds3_features.extendedDynamicState3LogicOpEnable = VK_TRUE;
                eds2_features.extendedDynamicState2 = VK_TRUE;
                eds2_features.extendedDynamicState2LogicOp = VK_TRUE;
                eds3_logic_op = true;
            }
            if (depth_clip_control && selected.eds.extendedDynamicState3DepthClipNegativeOneToOne) {
                eds3_features.extendedDynamicState3DepthClipNegativeOneToOne = VK_TRUE;
                eds3_depth_clip_neg1_to_1 = true;
            }
            if (eds3_blend || eds3_depth_clamp || eds3_provoking_vertex || eds3_logic_op || eds3_depth_clip_neg1_to_1 ||
                eds3_features.extendedDynamicState3SampleMask || eds3_features.extendedDynamicState3AlphaToCoverageEnable) {
                extensions.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
                eds3_features.pNext = sync2.pNext;
                sync2.pNext = &eds3_features;
            }
            if (eds3_logic_op && core13(api_version)) {
                extensions.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_2_EXTENSION_NAME);
                eds2_features.pNext = sync2.pNext;
                sync2.pNext = &eds2_features;
            }
        }
        if (selected.border_features.customBorderColors &&
            extension(selected.extensions, VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME)) {
            extensions.push_back(VK_EXT_CUSTOM_BORDER_COLOR_EXTENSION_NAME);
            border_features.customBorderColors = VK_TRUE;
            border_features.customBorderColorWithoutFormat = selected.border_features.customBorderColorWithoutFormat;
            border_features.pNext = sync2.pNext;
            sync2.pNext = &border_features;
            custom_border_color = true;
            custom_border_color_without_format = selected.border_features.customBorderColorWithoutFormat;
            max_custom_border_samplers = selected.border_props.maxCustomBorderColorSamplers;
        }
        if (selected.border_swizzle.borderColorSwizzle &&
            extension(selected.extensions, VK_EXT_BORDER_COLOR_SWIZZLE_EXTENSION_NAME)) {
            extensions.push_back(VK_EXT_BORDER_COLOR_SWIZZLE_EXTENSION_NAME);
            border_swizzle.borderColorSwizzle = VK_TRUE;
            border_swizzle.borderColorSwizzleFromImage = selected.border_swizzle.borderColorSwizzleFromImage;
            border_swizzle.pNext = sync2.pNext;
            sync2.pNext = &border_swizzle;
            border_color_swizzle_from_image = selected.border_swizzle.borderColorSwizzleFromImage;
        }
        const bool copy_commands2 = core13(api_version) ||
            extension(selected.extensions, VK_KHR_COPY_COMMANDS_2_EXTENSION_NAME);
        if (selected.hic.hostImageCopy && format_flags2 && copy_commands2 &&
            extension(selected.extensions, VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME)) {
            VkPhysicalDeviceHostImageCopyPropertiesEXT hic_props{
                VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_HOST_IMAGE_COPY_PROPERTIES_EXT};
            VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &hic_props};
            vkGetPhysicalDeviceProperties2(physical, &p2);
            std::vector<VkImageLayout> dst_layouts(hic_props.copyDstLayoutCount);
            if (!dst_layouts.empty()) {
                hic_props.pCopyDstLayouts = dst_layouts.data();
                vkGetPhysicalDeviceProperties2(physical, &p2);
                host_copy_dst_shader_read = std::ranges::any_of(dst_layouts, [](VkImageLayout l) {
                    return l == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                });
            }
            if (host_copy_dst_shader_read) {
                extensions.push_back(VK_EXT_HOST_IMAGE_COPY_EXTENSION_NAME);
                if (!core13(api_version)) {
                    extensions.push_back(VK_KHR_COPY_COMMANDS_2_EXTENSION_NAME);
                    extensions.push_back(VK_KHR_FORMAT_FEATURE_FLAGS_2_EXTENSION_NAME);
                }
                hic_features.hostImageCopy = VK_TRUE;
                hic_features.pNext = sync2.pNext;
                sync2.pNext = &hic_features;
                host_image_copy = true;
            }
        }
        if (selected.formats_4444.formatA4B4G4R4 &&
            extension(selected.extensions, VK_EXT_4444_FORMATS_EXTENSION_NAME) &&
            (a4b4g4r4_features & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
            extensions.push_back(VK_EXT_4444_FORMATS_EXTENSION_NAME);
            formats_4444.formatA4B4G4R4 = VK_TRUE;
            formats_4444.pNext = sync2.pNext;
            sync2.pNext = &formats_4444;
            format_a4b4g4r4 = true;
        }
        if (selected.maint5.maintenance5 &&
            extension(selected.extensions, VK_KHR_MAINTENANCE_5_EXTENSION_NAME)) {
            extensions.push_back(VK_KHR_MAINTENANCE_5_EXTENSION_NAME);
            maint5.maintenance5 = VK_TRUE;
            maint5.pNext = sync2.pNext;
            sync2.pNext = &maint5;
            maintenance5 = true;
        }
        if (selected.feedback_layout.attachmentFeedbackLoopLayout &&
            selected.feedback_dyn.attachmentFeedbackLoopDynamicState &&
            extension(selected.extensions, VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME) &&
            extension(selected.extensions, VK_EXT_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_EXTENSION_NAME)) {
            extensions.push_back(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_LAYOUT_EXTENSION_NAME);
            extensions.push_back(VK_EXT_ATTACHMENT_FEEDBACK_LOOP_DYNAMIC_STATE_EXTENSION_NAME);
            feedback_layout.attachmentFeedbackLoopLayout = VK_TRUE;
            feedback_layout.pNext = sync2.pNext;
            sync2.pNext = &feedback_layout;
            feedback_dyn.attachmentFeedbackLoopDynamicState = VK_TRUE;
            feedback_dyn.pNext = sync2.pNext;
            sync2.pNext = &feedback_dyn;
            attachment_feedback_loop = true;
            attachment_feedback_loop_dynamic = true;
        }
    }
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    di.pEnabledFeatures = &enabled;
    di.pNext = &f12;
    di.queueCreateInfoCount = family == present_family ? 1 : 2;
    di.pQueueCreateInfos = queues.data();
    di.enabledExtensionCount = extensions.size();
    di.ppEnabledExtensionNames = extensions.data();
    check(vkCreateDevice(physical, &di, nullptr, &handle), "create logical device");
    load_promoted_commands();
    if (hardware.has_external_memory_host) {
        get_memory_host_pointer_properties = reinterpret_cast<PFN_vkGetMemoryHostPointerPropertiesEXT>(
            vkGetDeviceProcAddr(handle, "vkGetMemoryHostPointerPropertiesEXT"));
        hardware.has_external_memory_host = get_memory_host_pointer_properties != nullptr;
        if (!hardware.has_external_memory_host) hardware.min_imported_host_pointer_alignment = 0;
    }
    if (push_textures)
        cmd_push_descriptor_set = reinterpret_cast<PFN_vkCmdPushDescriptorSetKHR>(vkGetDeviceProcAddr(handle, "vkCmdPushDescriptorSetKHR"));
    if (hdr_metadata)
        set_hdr_metadata = reinterpret_cast<PFN_vkSetHdrMetadataEXT>(vkGetDeviceProcAddr(handle, "vkSetHdrMetadataEXT"));
    if (eds3_features.extendedDynamicState3AlphaToCoverageEnable) {
        cmd_set_alpha_to_coverage_enable = reinterpret_cast<PFN_vkCmdSetAlphaToCoverageEnableEXT>(
            vkGetDeviceProcAddr(handle, "vkCmdSetAlphaToCoverageEnableEXT"));
        eds3_alpha_to_coverage = cmd_set_alpha_to_coverage_enable != nullptr;
    }
    if (eds3_features.extendedDynamicState3SampleMask)
        cmd_set_sample_mask = reinterpret_cast<PFN_vkCmdSetSampleMaskEXT>(vkGetDeviceProcAddr(handle, "vkCmdSetSampleMaskEXT"));
    if (eds3_blend) {
        cmd_set_color_blend_enable = reinterpret_cast<PFN_vkCmdSetColorBlendEnableEXT>(
            vkGetDeviceProcAddr(handle, "vkCmdSetColorBlendEnableEXT"));
        cmd_set_color_blend_equation = reinterpret_cast<PFN_vkCmdSetColorBlendEquationEXT>(
            vkGetDeviceProcAddr(handle, "vkCmdSetColorBlendEquationEXT"));
        cmd_set_color_write_mask = reinterpret_cast<PFN_vkCmdSetColorWriteMaskEXT>(
            vkGetDeviceProcAddr(handle, "vkCmdSetColorWriteMaskEXT"));
        if (!cmd_set_color_blend_enable || !cmd_set_color_blend_equation || !cmd_set_color_write_mask) eds3_blend = false;
    }
    if (eds3_depth_clamp) {
        cmd_set_depth_clamp_enable = reinterpret_cast<PFN_vkCmdSetDepthClampEnableEXT>(
            vkGetDeviceProcAddr(handle, "vkCmdSetDepthClampEnableEXT"));
        if (!cmd_set_depth_clamp_enable) eds3_depth_clamp = false;
    }
    if (eds3_provoking_vertex) {
        cmd_set_provoking_vertex_mode = reinterpret_cast<PFN_vkCmdSetProvokingVertexModeEXT>(
            vkGetDeviceProcAddr(handle, "vkCmdSetProvokingVertexModeEXT"));
        if (!cmd_set_provoking_vertex_mode) eds3_provoking_vertex = false;
    }
    if (eds3_logic_op) {
        cmd_set_logic_op_enable = reinterpret_cast<PFN_vkCmdSetLogicOpEnableEXT>(
            vkGetDeviceProcAddr(handle, "vkCmdSetLogicOpEnableEXT"));
        cmd_set_logic_op = reinterpret_cast<PFN_vkCmdSetLogicOpEXT>(
            vkGetDeviceProcAddr(handle, "vkCmdSetLogicOpEXT"));
        if (!cmd_set_logic_op_enable || !cmd_set_logic_op) eds3_logic_op = false;
    }
    if (bias.depthBiasControl)
        cmd_set_depth_bias2 = reinterpret_cast<PFN_vkCmdSetDepthBias2EXT>(vkGetDeviceProcAddr(handle,"vkCmdSetDepthBias2EXT"));
    if (eds3_depth_clip_neg1_to_1) {
        cmd_set_depth_clip_neg1_to_1 = reinterpret_cast<PFN_vkCmdSetDepthClipNegativeOneToOneEXT>(
            vkGetDeviceProcAddr(handle, "vkCmdSetDepthClipNegativeOneToOneEXT"));
        if (!cmd_set_depth_clip_neg1_to_1) eds3_depth_clip_neg1_to_1 = false;
    }
    if (host_image_copy) {
        cmd_copy_memory_to_image = reinterpret_cast<PFN_vkCopyMemoryToImageEXT>(
            vkGetDeviceProcAddr(handle, "vkCopyMemoryToImageEXT"));
        cmd_transition_image_layout = reinterpret_cast<PFN_vkTransitionImageLayoutEXT>(
            vkGetDeviceProcAddr(handle, "vkTransitionImageLayoutEXT"));
        if (!cmd_copy_memory_to_image || !cmd_transition_image_layout) {
            host_image_copy = false;
            host_copy_dst_shader_read = false;
        }
    }
    if (attachment_feedback_loop_dynamic) {
        cmd_set_attachment_feedback_loop_enable = reinterpret_cast<PFN_vkCmdSetAttachmentFeedbackLoopEnableEXT>(
            vkGetDeviceProcAddr(handle, "vkCmdSetAttachmentFeedbackLoopEnableEXT"));
        if (!cmd_set_attachment_feedback_loop_enable) attachment_feedback_loop_dynamic = false;
    }
    VkPhysicalDeviceMemoryProperties memory{};
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    hardware.is_uma = HardwareProfile::classify_uma(properties.deviceType, memory);
    using Model = HardwareProfile::MemoryModel;
    if (hardware.is_uma)
        hardware.memory_model = hardware.has_external_memory_host && hardware.min_imported_host_pointer_alignment
            ? Model::UmaExternalHost : Model::UmaCoherent;
    {
        const char *model = hardware.memory_model == Model::Discrete ? "Discrete" :
                            hardware.memory_model == Model::UmaExternalHost ? "UmaExternalHost" : "UmaCoherent";
        std::string alignment;
        if (hardware.has_external_memory_host)
            alignment = " minImportedHostPointerAlignment=" + std::to_string(hardware.min_imported_host_pointer_alignment);
        std::fprintf(stderr, "Vulkan memory=%s%s push_descriptors=%d feedback_loop=%d host_image_copy=%d\n",
                     model, alignment.c_str(), cmd_push_descriptor_set != nullptr, attachment_feedback_loop,
                     host_image_copy);
    }
    vkGetDeviceQueue(handle, family, 0, &graphics);
    vkGetDeviceQueue(handle, present_family, 0, &present_queue);
    VmaAllocatorCreateInfo ai{};
    ai.flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
    ai.instance = instance;
    ai.physicalDevice = physical;
    ai.device = handle;
    ai.vulkanApiVersion = api_version;
    check(vmaCreateAllocator(&ai, &allocator), "create VMA allocator");
    VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type};
    check(vkCreateSemaphore(handle, &si, nullptr, &timeline), "create queue timeline");
    // The archive key now has the final device features and pipeline cache UUID.
    if (options.on_device) options.on_device(*this);
    pipeline_cache_path = resolve_pipeline_cache_path(properties);
    std::vector<uint8_t> initial_cache = load_pipeline_cache_file(pipeline_cache_path);
    VkPipelineCacheCreateInfo pci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    pci.initialDataSize = initial_cache.size();
    pci.pInitialData = initial_cache.empty() ? nullptr : initial_cache.data();
    if (vkCreatePipelineCache(handle, &pci, nullptr, &pipelines_cache) != VK_SUCCESS) {
        pci.initialDataSize = 0;
        pci.pInitialData = nullptr;
        initial_cache.clear();
        check(vkCreatePipelineCache(handle, &pci, nullptr, &pipelines_cache), "create pipeline cache");
    }
    // Drivers can write the same entries in another order than the file has them, so compare later saves
    // with this. Cafe's window outlives its titles and must not put its older copy over theirs.
    size_t size = 0;
    if (vkGetPipelineCacheData(handle, pipelines_cache, &size, nullptr) != VK_SUCCESS) size = 0;
    initial_cache.resize(size);
    if (size && vkGetPipelineCacheData(handle, pipelines_cache, &size, initial_cache.data()) != VK_SUCCESS) size = 0;
    initial_cache.resize(size);
    last_saved_cache_size = initial_cache.size();
    last_saved_cache_hash = hash_cache_bytes(initial_cache);
    bindings = std::make_unique<Bindings>(*this, capacity);
    std::fprintf(stderr, "Vulkan bindless capacity %u images, %u samplers; present retirement %s\n",
                 bindings->capacity.images, bindings->capacity.samplers, present_fences ? maintenance_ext : "core");
    std::fprintf(stderr, "Vulkan active extensions: depth_clip_ctl=%u(dyn=%u) depth_clip_enable=%u demote=%u host_copy=%u 4444=%u "
                 "mirror_clamp=%u maint5=%u feedback_loop=%u custom_border=%u\n",
                 depth_clip_control, eds3_depth_clip_neg1_to_1, depth_clip_enable, shader_demote, host_image_copy,
                 format_a4b4g4r4, sampler_mirror_clamp, maintenance5, attachment_feedback_loop_dynamic,
                 custom_border_color);
}

void Device::load_promoted_commands() {
    // The linked core entry points on 1.3; a 1.2 device answers only to the extension names.
    auto load = [&]<class F>(F &slot, F core, const char *name) {
        slot = core13(api_version) ? core : reinterpret_cast<F>(vkGetDeviceProcAddr(handle, name));
        if (!slot) throw std::runtime_error(std::string("missing Vulkan command ") + name);
    };
    load(cmd_begin_rendering, vkCmdBeginRendering, "vkCmdBeginRenderingKHR");
    load(cmd_end_rendering, vkCmdEndRendering, "vkCmdEndRenderingKHR");
    load(cmd_pipeline_barrier2, vkCmdPipelineBarrier2, "vkCmdPipelineBarrier2KHR");
    load(cmd_write_timestamp2, vkCmdWriteTimestamp2, "vkCmdWriteTimestamp2KHR");
    load(queue_submit2, vkQueueSubmit2, "vkQueueSubmit2KHR");
    load(cmd_set_cull_mode, vkCmdSetCullMode, "vkCmdSetCullModeEXT");
    load(cmd_set_front_face, vkCmdSetFrontFace, "vkCmdSetFrontFaceEXT");
    load(cmd_set_primitive_topology, vkCmdSetPrimitiveTopology, "vkCmdSetPrimitiveTopologyEXT");
    load(cmd_set_primitive_restart_enable, vkCmdSetPrimitiveRestartEnable, "vkCmdSetPrimitiveRestartEnableEXT");
    load(cmd_set_depth_test_enable, vkCmdSetDepthTestEnable, "vkCmdSetDepthTestEnableEXT");
    load(cmd_set_depth_write_enable, vkCmdSetDepthWriteEnable, "vkCmdSetDepthWriteEnableEXT");
    load(cmd_set_depth_compare_op, vkCmdSetDepthCompareOp, "vkCmdSetDepthCompareOpEXT");
    load(cmd_set_stencil_test_enable, vkCmdSetStencilTestEnable, "vkCmdSetStencilTestEnableEXT");
    load(cmd_set_stencil_op, vkCmdSetStencilOp, "vkCmdSetStencilOpEXT");
    load(cmd_set_depth_bias_enable, vkCmdSetDepthBiasEnable, "vkCmdSetDepthBiasEnableEXT");
}

void Device::save_pipeline_cache() {
    std::lock_guard lock(pipeline_cache_lock);
    if (!handle || !pipelines_cache || pipeline_cache_path.empty()) return;
    size_t size = 0;
    if (vkGetPipelineCacheData(handle, pipelines_cache, &size, nullptr) != VK_SUCCESS || size == 0) return;
    std::vector<uint8_t> data(size);
    if (vkGetPipelineCacheData(handle, pipelines_cache, &size, data.data()) != VK_SUCCESS || size == 0) return;
    data.resize(size);
    const uint64_t digest = hash_cache_bytes(data);
    if (data.size() == last_saved_cache_size && digest == last_saved_cache_hash) return;
    std::error_code ec;
    std::filesystem::create_directories(pipeline_cache_path.parent_path(), ec);
    if (ec) return;
    std::string tmp = pipeline_cache_path.string() + ".XXXXXX";
    int fd = mkstemp(tmp.data());
    if (fd < 0) return;
    if (auto *file = fdopen(fd, "wb")) {
        const bool wrote = std::fwrite(data.data(), 1, data.size(), file) == data.size();
        if (std::fclose(file) == 0 && wrote && platform::replace_file(tmp.c_str(), pipeline_cache_path.string().c_str())) {
            last_saved_cache_size = data.size();
            last_saved_cache_hash = digest;
            return;
        }
    } else {
        close(fd);
    }
    std::remove(tmp.c_str());
}

Device::~Device() {
    if (handle) idle();
    // A legacy reference can own an image that also returns persistent view slots.
    if (bindings) bindings->collect(UINT64_MAX);
    bindings.reset();
    try { save_pipeline_cache(); } catch (...) {}
    if (pipelines_cache) vkDestroyPipelineCache(handle, pipelines_cache, nullptr);
    if (timeline) vkDestroySemaphore(handle, timeline, nullptr);
    if (allocator) vmaDestroyAllocator(allocator);
    if (handle) vkDestroyDevice(handle, nullptr);
    surface_owner.reset();
    if (messenger) destroy_messenger(instance, messenger, nullptr);
    if (instance) vkDestroyInstance(instance, nullptr);
}

uint64_t Device::submit(VkCommandBuffer commands, VkSemaphore acquired, VkSemaphore finished, uint64_t wait_value,
                        VkPipelineStageFlags2 wait_stage) {
    std::lock_guard lock(queue_lock);
    VkCommandBufferSubmitInfo cmd{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cmd.commandBuffer = commands;
    VkSemaphoreSubmitInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    semaphore.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    std::array signals{semaphore, semaphore};
    signals[0].semaphore = timeline;
    signals[0].value = submitted.load(std::memory_order_relaxed) + 1;
    signals[1].semaphore = finished;
    semaphore.semaphore = acquired;
    semaphore.value = wait_value;
    semaphore.stageMask = wait_stage;
    VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    submit.commandBufferInfoCount = commands ? 1 : 0;
    submit.pCommandBufferInfos = commands ? &cmd : nullptr;
    submit.waitSemaphoreInfoCount = acquired ? 1 : 0;
    submit.pWaitSemaphoreInfos = &semaphore;
    submit.signalSemaphoreInfoCount = finished ? 2 : 1;
    submit.pSignalSemaphoreInfos = signals.data();
    check(queue_submit2(graphics, 1, &submit, {}), "submit commands");
    return submitted.fetch_add(1, std::memory_order_release) + 1;
}

VkResult Device::present(const VkPresentInfoKHR &info) {
    std::lock_guard lock(queue_lock);
    return vkQueuePresentKHR(present_queue, &info);
}

VkResult Device::idle() noexcept {
    std::lock_guard lock(queue_lock);
    return vkDeviceWaitIdle(handle);
}

void Device::wait(uint64_t value) const {
    if (!value) return;
    VkSemaphoreWaitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wait.semaphoreCount = 1;
    wait.pSemaphores = &timeline;
    wait.pValues = &value;
    check(vkWaitSemaphores(handle, &wait, UINT64_MAX), "wait for queue timeline");
}

std::unique_ptr<latte::WorkWait> Device::make_work_wait() const {
    struct Wait final : latte::WorkWait {
        VkDevice device;
        VkSemaphore semaphores[2];
        Wait(VkDevice device, VkSemaphore gpu) : device(device), semaphores{gpu, {}} {
            VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
            type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
            VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type};
            check(vkCreateSemaphore(device, &info, nullptr, &semaphores[1]), "create CP wake timeline");
        }
        ~Wait() override { vkDestroySemaphore(device, semaphores[1], nullptr); }
        bool wait(uint64_t work, uint64_t interrupt, uint64_t timeout_ns) override {
            const uint64_t values[] = {work, interrupt};
            VkSemaphoreWaitInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
            info.flags = VK_SEMAPHORE_WAIT_ANY_BIT;
            info.semaphoreCount = 2;
            info.pSemaphores = semaphores;
            info.pValues = values;
            const VkResult result = vkWaitSemaphores(device, &info, timeout_ns);
            if (result == VK_TIMEOUT) return false;
            check(result, "wait for GPU progress or CP wake");
            return true;
        }
        void signal(uint64_t interrupt) override {
            VkSemaphoreSignalInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
            info.semaphore = semaphores[1];
            info.value = interrupt;
            check(vkSignalSemaphore(device, &info), "wake CP");
        }
    };
    return std::make_unique<Wait>(handle, timeline);
}

uint64_t Device::completed() const {
    uint64_t value;
    check(vkGetSemaphoreCounterValue(handle, timeline, &value), "read queue timeline");
    return value;
}

std::filesystem::path latte_cache_directory() {
    if (const char *override_dir = std::getenv("RECOMP_LATTE_CACHE_DIR")) return override_dir;
    if (std::string cache = platform::user_directory(platform::UserDirectory::Cache); !cache.empty())
        return std::filesystem::path(cache) / "rpxrecomp" / "latte";
    return {};
}

std::string pipeline_cache_uuid_hex(const VkPhysicalDeviceProperties &properties) {
    std::string id;
    constexpr char hex[] = "0123456789abcdef";
    for (auto byte : properties.pipelineCacheUUID) {
        id += hex[byte >> 4];
        id += hex[byte & 15];
    }
    return id;
}

} // namespace gx2::vk
