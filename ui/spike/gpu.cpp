#include "gpu.h"
#include <QGuiApplication>
#include <QQuickGraphicsConfiguration>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace spike {
namespace {

void check(VkResult result, const char *what) {
    if (result != VK_SUCCESS) throw std::runtime_error(std::string(what) + ": VkResult " + std::to_string(result));
}

std::thread producer;
std::atomic<bool> running{false};
VkDeviceMemory memory{};
VkImageView views[kImages]{};

uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags wanted) {
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(gpu().physical, &props);
    for (uint32_t i = 0; i < props.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & wanted) == wanted) return i;
    throw std::runtime_error("no memory type");
}

void create_images() {
    Gpu &g = gpu();
    VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = VK_FORMAT_R8G8B8A8_UNORM;
    info.extent = {kWidth, kHeight, 1};
    info.mipLevels = info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    VkMemoryRequirements req{};
    VkDeviceSize total = 0;
    for (auto &image : g.images) {
        check(vkCreateImage(g.device, &info, nullptr, &image), "vkCreateImage");
        vkGetImageMemoryRequirements(g.device, image, &req);
        total = (total + req.alignment - 1) / req.alignment * req.alignment + req.size;
    }
    VkMemoryAllocateInfo alloc{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    alloc.allocationSize = total;
    alloc.memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    check(vkAllocateMemory(g.device, &alloc, nullptr, &memory), "vkAllocateMemory");
    VkDeviceSize offset = 0;
    for (uint32_t i = 0; i < kImages; ++i) {
        vkGetImageMemoryRequirements(g.device, g.images[i], &req);
        offset = (offset + req.alignment - 1) / req.alignment * req.alignment;
        check(vkBindImageMemory(g.device, g.images[i], memory, offset), "vkBindImageMemory");
        offset += req.size;
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = g.images[i];
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = info.format;
        view.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        check(vkCreateImageView(g.device, &view, nullptr, &views[i]), "vkCreateImageView");
    }
}

void barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to,
             VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
             VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access) {
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = src_stage;
    b.srcAccessMask = src_access;
    b.dstStageMask = dst_stage;
    b.dstAccessMask = dst_access;
    b.oldLayout = from;
    b.newLayout = to;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &dep);
}

void clear(VkCommandBuffer cmd, VkImageView view, VkRect2D area, VkClearColorValue color) {
    VkRenderingAttachmentInfo attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    attachment.imageView = view;
    attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.clearValue.color = color;
    VkRenderingInfo info{VK_STRUCTURE_TYPE_RENDERING_INFO};
    info.renderArea = area;
    info.layerCount = 1;
    info.colorAttachmentCount = 1;
    info.pColorAttachments = &attachment;
    vkCmdBeginRendering(cmd, &info);
    vkCmdEndRendering(cmd);
}

// Draws a square that moves across the image, 60 times a second.
void produce() {
    Gpu &g = gpu();
    VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool_info.queueFamilyIndex = g.family;
    VkCommandPool pool;
    check(vkCreateCommandPool(g.device, &pool_info, nullptr, &pool), "vkCreateCommandPool");
    VkCommandBufferAllocateInfo cb_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cb_info.commandPool = pool;
    cb_info.commandBufferCount = 1;
    VkCommandBuffer cmd;
    check(vkAllocateCommandBuffers(g.device, &cb_info, &cmd), "vkAllocateCommandBuffers");
    VkFenceCreateInfo fence_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence fence;
    check(vkCreateFence(g.device, &fence_info, nullptr, &fence), "vkCreateFence");

    const bool white = std::getenv("SPIKE_WHITE") != nullptr;
    using clock = std::chrono::steady_clock;
    auto next = clock::now();
    uint32_t target = 0;
    for (uint64_t frame = 0; running; ++frame) {
        next += std::chrono::microseconds(16667);
        std::this_thread::sleep_until(next);
        // Skip the newest image and the one before it: the window may still sample either.
        const uint32_t newest = g.newest;
        do target = (target + 1) % kImages;
        while (target == newest || target == (newest + kImages - 1) % kImages);
        VkImage image = g.images[target];

        vkResetCommandBuffer(cmd, 0);
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(cmd, &begin), "vkBeginCommandBuffer");
        barrier(cmd, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        clear(cmd, views[target], {{0, 0}, {kWidth, kHeight}},
              white ? VkClearColorValue{{1.f, 1.f, 1.f, 1.f}} : VkClearColorValue{{0.07f, 0.08f, 0.11f, 1.f}});
        const VkClearColorValue bars[] = {{{0.20f, 0.45f, 0.95f, 1.f}}, {{0.25f, 0.75f, 0.50f, 1.f}},
                                          {{0.90f, 0.75f, 0.20f, 1.f}}, {{0.85f, 0.30f, 0.55f, 1.f}}};
        for (int i = 0; i < 4; ++i)
            clear(cmd, views[target], {{80 + i * 290, 70}, {200, 120}}, bars[i]);
        for (int i = 0; i < 4; ++i)
            clear(cmd, views[target], {{80 + i * 290, 530}, {200, 120}}, bars[3 - i]);
        const int size = 160;
        const int x = int(frame * 6 % (kWidth - size)), y = int((kHeight - size) / 2);
        clear(cmd, views[target], {{x, y}, {size, size}}, {{0.95f, 0.45f, 0.25f, 1.f}});
        barrier(cmd, image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        check(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");

        VkCommandBufferSubmitInfo cmd_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        cmd_info.commandBuffer = cmd;
        VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        submit.commandBufferInfoCount = 1;
        submit.pCommandBufferInfos = &cmd_info;
        {
            std::lock_guard lock(g.queue_lock);
            check(vkQueueSubmit2(g.queue, 1, &submit, fence), "vkQueueSubmit2");
        }
        check(vkWaitForFences(g.device, 1, &fence, VK_TRUE, UINT64_MAX), "vkWaitForFences");
        vkResetFences(g.device, 1, &fence);
        g.newest = target;
        ++g.produced;
    }
    vkDeviceWaitIdle(g.device);
    vkDestroyFence(g.device, fence, nullptr);
    vkDestroyCommandPool(g.device, pool, nullptr);
}

} // namespace

Gpu &gpu() {
    static Gpu instance;
    return instance;
}

void create_instance() {
    uint32_t count = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &count, nullptr);
    std::vector<VkExtensionProperties> available(count);
    vkEnumerateInstanceExtensionProperties(nullptr, &count, available.data());
    std::vector<const char *> extensions;
    auto want = [&](const char *name) {
        for (auto &e : available)
            if (!std::strcmp(e.extensionName, name)) {
                if (std::ranges::none_of(extensions, [&](auto *have) { return !std::strcmp(have, name); }))
                    extensions.push_back(name);
                return;
            }
    };
    static const QByteArrayList preferred = QQuickGraphicsConfiguration::preferredInstanceExtensions();
    for (auto &name : preferred) want(name.constData());
    for (auto *name : {VK_KHR_SURFACE_EXTENSION_NAME, "VK_KHR_xcb_surface", "VK_KHR_xlib_surface",
                       "VK_KHR_wayland_surface"})
        want(name);

    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    info.pApplicationInfo = &app;
    info.enabledExtensionCount = uint32_t(extensions.size());
    info.ppEnabledExtensionNames = extensions.data();
    check(vkCreateInstance(&info, nullptr, &gpu().instance), "vkCreateInstance");
}

void create_device() {
    Gpu &g = gpu();
    uint32_t count = 0;
    vkEnumeratePhysicalDevices(g.instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(g.instance, &count, devices.data());
    if (devices.empty()) throw std::runtime_error("no Vulkan device");
    g.physical = devices[0];
    for (auto d : devices) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(d, &p);
        if (p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            g.physical = d;
            break;
        }
    }
    uint32_t n = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g.physical, &n, nullptr);
    std::vector<VkQueueFamilyProperties> families(n);
    vkGetPhysicalDeviceQueueFamilyProperties(g.physical, &n, families.data());
    for (uint32_t i = 0; i < n; ++i)
        if (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            g.family = i;
            break;
        }

    float priority = 1.f;
    VkDeviceQueueCreateInfo queue{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queue.queueFamilyIndex = g.family;
    queue.queueCount = 1;
    queue.pQueuePriorities = &priority;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.dynamicRendering = f13.synchronization2 = VK_TRUE;
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &f13};
    vkGetPhysicalDeviceFeatures(g.physical, &features.features);
    const char *extensions[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &features};
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &queue;
    info.enabledExtensionCount = 1;
    info.ppEnabledExtensionNames = extensions;
    check(vkCreateDevice(g.physical, &info, nullptr, &g.device), "vkCreateDevice");
    vkGetDeviceQueue(g.device, g.family, 0, &g.queue);
    std::fprintf(stderr, "queue family %u has %u queue(s); Qt shares queue 0\n", g.family,
                 families[g.family].queueCount);
    create_images();
}

void start_producer() {
    running = true;
    producer = std::thread(produce);
}

void stop_producer() {
    running = false;
    if (producer.joinable()) producer.join();
}

} // namespace spike
