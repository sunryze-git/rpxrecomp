// The five workloads of tests/homebrew/gx2_bench.c drawn with plain Vulkan: the least a frame can cost on this
// driver, for comparison with the same frames through GX2. Every case prints
//   VKBENCH <case> frames=60 draws_per_frame=<n> cpu_ms=<record and submit> gpu_ms=<> wall_ms=<> us_per_draw=<wall>
//           crc=<main target> sheet_crc=<all offscreen targets>
// in ms per frame. As in the guest program, the checksums are of frames drawn before the timed ones. They equal
// those of the frames that RECOMP_GX2_SHOT captures there.
#include "bench.h"
#include "gx2_vk_device.h"
#include "ppc.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <shaderc/shaderc.hpp>
#include <zlib.h>

// The device's descriptor code can read guest memory. Nothing here has any.
__thread uint8_t *ppc_mem;
void ppc_no_process(const char *) { std::abort(); }

using namespace gx2::vk;

namespace {

constexpr uint32_t kShown = 4, kWarmup = 10, kFrames = 60, kInFlight = 3, kWidth = 1280, kHeight = 720, kTargets = 20,
                   kTargetSize = 256, kTextures = 16, kTextureSize = 32, kUnits = 8, kColumns = 40, kRows = 24,
                   kDraws = 1000, kLists = 20, kListDraws = kDraws / kLists, kMixedLists = 4;
constexpr VkFormat kFormat = VK_FORMAT_R8G8B8A8_UNORM;

constexpr char kVertexShader[] = R"(#version 450
layout(push_constant) uniform Constants { vec4 c0; };
layout(location = 0) in vec4 position;
layout(location = 1) in vec2 uv;
layout(location = 0) out vec2 out_uv;
layout(location = 1) out vec4 out_tint;
void main() {
    gl_Position = vec4(position.xy + c0.xy, position.zw);
    out_uv = uv;
    out_tint = vec4(c0.zw, 1, 1);
})";
constexpr char kPixelShader[] = R"(#version 450
layout(set = 0, binding = 0) uniform sampler2D textures[8];
layout(location = 0) in vec2 uv;
layout(location = 1) in vec4 tint;
layout(location = 0) out vec4 color;
void main() {
    vec4 a = texture(textures[0], uv) + texture(textures[1], uv);
    vec4 b = texture(textures[2], uv) + texture(textures[3], uv);
    vec4 c = texture(textures[4], uv) + texture(textures[5], uv);
    vec4 d = texture(textures[6], uv) + texture(textures[7], uv);
    color = ((a + b) + (c + d)) * 0.125 * tint;
})";

struct Vertex {
    float pos[4], uv[2];
};
struct Image {
    VkImage image{};
    VmaAllocation memory{};
    VkImageView view{};
    uint32_t width = 0, height = 0;
};
struct Buffer {
    VkBuffer buffer{};
    VmaAllocation memory{};
    uint8_t *data = nullptr;
};
using Units = std::array<VkImageView, kUnits>;

// One of the command buffers that take turns, with the descriptor sets its draws use.
struct Frame {
    VkCommandPool pool{};
    VkCommandBuffer commands{};
    VkDescriptorPool sets{};
    uint64_t submitted = 0;
};

struct Bench {
    Device &device;
    VkDevice vk = device.logical();
    VkDescriptorSetLayout set_layout{};
    VkPipelineLayout layout{};
    VkPipeline pipeline{};
    VkSampler sampler{};
    VkQueryPool queries{};
    Buffer geometry, readback;
    Image main_target, targets[kTargets], textures[kTextures];
    Frame frames[kInFlight];
    // For everything that lives as long as the program.
    Frame setup;
    VkCommandBuffer lists[kLists]{}, mixed_lists[kMixedLists]{};
    float offsets[kColumns * kRows][2], tints[256];

    // The frame that is being recorded.
    VkCommandBuffer cmd{};
    VkDescriptorPool sets{};
    Units units{};
    bool units_changed = true;
    uint32_t next_frame = 0;

    explicit Bench(Device &device) : device(device) {
        try {
            for (uint32_t i = 0; i < kColumns * kRows; i++) {
                offsets[i][0] = float(i % kColumns) * 2 / kColumns;
                offsets[i][1] = float(i / kColumns) * -2 / kRows;
            }
            for (uint32_t i = 0; i < 256; i++) tints[i] = float(i) / 255;
            make_pipeline();
            for (auto &frame : frames) make_frame(frame, kDraws + kTargets);
            make_frame(setup, kLists + kMixedLists);
            const VkQueryPoolCreateInfo info{.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                                             .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                             .queryCount = 2 * kFrames};
            check(vkCreateQueryPool(vk, &info, nullptr, &queries), "vkCreateQueryPool");
            make_resources();
            record_lists();
        } catch (...) {
            cleanup();
            throw;
        }
    }
    ~Bench() { cleanup(); }
    void cleanup() {
        device.idle();
        if (queries) vkDestroyQueryPool(vk, queries, nullptr);
        for (auto &frame : frames) destroy(frame);
        destroy(setup);
        for (Buffer *buffer : {&geometry, &readback})
            if (buffer->buffer || buffer->memory) vmaDestroyBuffer(device.vma(), buffer->buffer, buffer->memory);
        destroy(main_target);
        for (auto &image : targets) destroy(image);
        for (auto &image : textures) destroy(image);
        if (sampler) vkDestroySampler(vk, sampler, nullptr);
        if (pipeline) vkDestroyPipeline(vk, pipeline, nullptr);
        if (layout) vkDestroyPipelineLayout(vk, layout, nullptr);
        if (set_layout) vkDestroyDescriptorSetLayout(vk, set_layout, nullptr);
    }
    void destroy(Frame &frame) {
        if (frame.sets) vkDestroyDescriptorPool(vk, frame.sets, nullptr);
        if (frame.pool) vkDestroyCommandPool(vk, frame.pool, nullptr);
    }
    void destroy(Image &image) {
        if (image.view) vkDestroyImageView(vk, image.view, nullptr);
        if (image.image || image.memory) vmaDestroyImage(device.vma(), image.image, image.memory);
    }

    VkShaderModule make_shader(const char *source, shaderc_shader_kind kind) {
        shaderc::CompileOptions options;
        options.SetTargetEnvironment(shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
        options.SetOptimizationLevel(shaderc_optimization_level_performance);
        const auto code = shaderc::Compiler().CompileGlslToSpv(source, kind, "vk_native_bench", options);
        if (code.GetCompilationStatus() != shaderc_compilation_status_success)
            throw std::runtime_error(code.GetErrorMessage());
        const VkShaderModuleCreateInfo info{.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                            .codeSize = size_t(code.end() - code.begin()) * 4,
                                            .pCode = code.begin()};
        VkShaderModule shader;
        check(vkCreateShaderModule(vk, &info, nullptr, &shader), "vkCreateShaderModule");
        return shader;
    }

    void make_pipeline() {
        const VkDescriptorSetLayoutBinding binding{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kUnits,
                                                   VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        const VkDescriptorSetLayoutCreateInfo set_info{
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1, .pBindings = &binding};
        check(vkCreateDescriptorSetLayout(vk, &set_info, nullptr, &set_layout), "vkCreateDescriptorSetLayout");
        const VkPushConstantRange constants{VK_SHADER_STAGE_VERTEX_BIT, 0, 16};
        const VkPipelineLayoutCreateInfo layout_info{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                                     .setLayoutCount = 1,
                                                     .pSetLayouts = &set_layout,
                                                     .pushConstantRangeCount = 1,
                                                     .pPushConstantRanges = &constants};
        check(vkCreatePipelineLayout(vk, &layout_info, nullptr, &layout), "vkCreatePipelineLayout");

        struct ModuleGuard {
            VkDevice device;
            VkShaderModule handle{};
            ~ModuleGuard() {
                if (handle) vkDestroyShaderModule(device, handle, nullptr);
            }
        };
        ModuleGuard vertex{vk, make_shader(kVertexShader, shaderc_vertex_shader)};
        ModuleGuard pixel{vk, make_shader(kPixelShader, shaderc_fragment_shader)};
        VkPipelineShaderStageCreateInfo stages[2]{};
        for (auto &stage : stages) {
            stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stage.pName = "main";
        }
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vertex.handle;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = pixel.handle;
        const VkVertexInputBindingDescription stream{0, sizeof(Vertex), VK_VERTEX_INPUT_RATE_VERTEX};
        const VkVertexInputAttributeDescription attributes[] = {{0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, 0},
                                                                {1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, uv)}};
        const VkPipelineVertexInputStateCreateInfo input{.sType =
                                                             VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
                                                         .vertexBindingDescriptionCount = 1,
                                                         .pVertexBindingDescriptions = &stream,
                                                         .vertexAttributeDescriptionCount = 2,
                                                         .pVertexAttributeDescriptions = attributes};
        const VkPipelineInputAssemblyStateCreateInfo assembly{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
            .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
        const VkPipelineViewportStateCreateInfo viewport{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
        const VkPipelineRasterizationStateCreateInfo raster{
            .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1};
        const VkPipelineMultisampleStateCreateInfo samples{.sType =
                                                               VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                           .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
        const VkPipelineColorBlendAttachmentState write{.colorWriteMask = 15};
        const VkPipelineColorBlendStateCreateInfo blend{.sType =
                                                            VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                                        .attachmentCount = 1,
                                                        .pAttachments = &write};
        const VkDynamicState dynamic[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        const VkPipelineDynamicStateCreateInfo dynamics{.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
                                                        .dynamicStateCount = 2,
                                                        .pDynamicStates = dynamic};
        const VkPipelineRenderingCreateInfo rendering{.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                                      .colorAttachmentCount = 1,
                                                      .pColorAttachmentFormats = &kFormat};
        const VkGraphicsPipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                                                .pNext = &rendering,
                                                .stageCount = 2,
                                                .pStages = stages,
                                                .pVertexInputState = &input,
                                                .pInputAssemblyState = &assembly,
                                                .pViewportState = &viewport,
                                                .pRasterizationState = &raster,
                                                .pMultisampleState = &samples,
                                                .pColorBlendState = &blend,
                                                .pDynamicState = &dynamics,
                                                .layout = layout};
        check(vkCreateGraphicsPipelines(vk, {}, 1, &info, nullptr, &pipeline), "vkCreateGraphicsPipelines");

        const VkSamplerCreateInfo sampler_info{.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                               .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                               .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                               .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
        check(vkCreateSampler(vk, &sampler_info, nullptr, &sampler), "vkCreateSampler");
    }

    void make_frame(Frame &frame, uint32_t count) {
        const VkCommandPoolCreateInfo pool{.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                           .queueFamilyIndex = device.family};
        check(vkCreateCommandPool(vk, &pool, nullptr, &frame.pool), "vkCreateCommandPool");
        allocate_commands(frame.pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, &frame.commands, 1);
        const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, count * kUnits};
        const VkDescriptorPoolCreateInfo set_pool{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                                  .maxSets = count,
                                                  .poolSizeCount = 1,
                                                  .pPoolSizes = &size};
        check(vkCreateDescriptorPool(vk, &set_pool, nullptr, &frame.sets), "vkCreateDescriptorPool");
    }
    void allocate_commands(VkCommandPool pool, VkCommandBufferLevel level, VkCommandBuffer *out, uint32_t count) {
        const VkCommandBufferAllocateInfo info{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                               .commandPool = pool,
                                               .level = level,
                                               .commandBufferCount = count};
        check(vkAllocateCommandBuffers(vk, &info, out), "vkAllocateCommandBuffers");
    }

    Buffer make_buffer(VkDeviceSize size, VkBufferUsageFlags usage, VmaAllocationCreateFlags access) {
        const VkBufferCreateInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage};
        const VmaAllocationCreateInfo memory{.flags = access | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                                             .usage = VMA_MEMORY_USAGE_AUTO,
                                             .requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
        Buffer out;
        VmaAllocationInfo mapped;
        check(vmaCreateBuffer(device.vma(), &info, &memory, &out.buffer, &out.memory, &mapped), "vmaCreateBuffer");
        out.data = static_cast<uint8_t *>(mapped.pMappedData);
        return out;
    }
    Image make_image(uint32_t width, uint32_t height, VkImageUsageFlags usage) {
        const VkImageCreateInfo info{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                     .imageType = VK_IMAGE_TYPE_2D,
                                     .format = kFormat,
                                     .extent = {width, height, 1},
                                     .mipLevels = 1,
                                     .arrayLayers = 1,
                                     .samples = VK_SAMPLE_COUNT_1_BIT,
                                     .usage = usage | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
        const VmaAllocationCreateInfo memory{.usage = VMA_MEMORY_USAGE_AUTO};
        Image out;
        check(vmaCreateImage(device.vma(), &info, &memory, &out.image, &out.memory, nullptr), "vmaCreateImage");
        const VkImageViewCreateInfo view{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                         .image = out.image,
                                         .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                         .format = kFormat,
                                         .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        check(vkCreateImageView(vk, &view, nullptr, &out.view), "vkCreateImageView");
        out.width = width;
        out.height = height;
        return out;
    }

    void barrier(const Image &image, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 from_stage,
                 VkAccessFlags2 from_access, VkPipelineStageFlags2 to_stage, VkAccessFlags2 to_access) {
        const VkImageMemoryBarrier2 info{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                                         .srcStageMask = from_stage,
                                         .srcAccessMask = from_access,
                                         .dstStageMask = to_stage,
                                         .dstAccessMask = to_access,
                                         .oldLayout = from,
                                         .newLayout = to,
                                         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                         .image = image.image,
                                         .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        const VkDependencyInfo dependency{
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &info};
        device.cmd_pipeline_barrier2(cmd, &dependency);
    }
    static constexpr VkAccessFlags2 kColorAccess =
        VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    void sampled_to_target(const Image &image) {
        barrier(image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                kColorAccess);
    }
    void target_to_sampled(const Image &image) {
        barrier(image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    // The main target stays an attachment. Every pass over it follows the one before.
    void continue_main() {
        barrier(main_target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, kColorAccess);
    }

    void make_resources() {
        // Vertices of one cell, then its indices.
        geometry = make_buffer(4 * sizeof(Vertex) + 6 * 2,
                               VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
                               VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
        Vertex vertices[4];
        for (int i = 0; i < 4; i++) {
            const float x = float(i & 1), y = float(i >> 1);
            vertices[i] = {{-1 + x * 2 / kColumns, 1 - y * 2 / kRows, 0, 1}, {x, y}};
        }
        constexpr uint16_t quad[6] = {0, 1, 2, 2, 1, 3};
        std::memcpy(geometry.data, vertices, sizeof vertices);
        std::memcpy(geometry.data + sizeof vertices, quad, sizeof quad);
        readback = make_buffer(kWidth * kHeight * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                               VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT);

        constexpr uint32_t image_bytes = kTextureSize * kTextureSize * 4;
        Buffer upload = make_buffer(kTextures * image_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                    VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
        begin(setup);
        for (uint32_t t = 0; t < kTextures; t++) {
            uint8_t *texel = upload.data + t * image_bytes;
            for (uint32_t y = 0; y < kTextureSize; y++)
                for (uint32_t x = 0; x < kTextureSize; x++, texel += 4) {
                    const uint32_t light = ((x / 4 + y / 4) & 1) * 40;
                    const uint8_t color[4] = {uint8_t(40 + t * 11 + light), uint8_t(215 - t * 9 - light),
                                              uint8_t((t * 67 & 0x7f) + light + x), 255};
                    std::memcpy(texel, color, 4);
                }
            textures[t] = make_image(kTextureSize, kTextureSize, 0);
            barrier(textures[t], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, 0,
                    VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            const VkBufferImageCopy copy{.bufferOffset = t * image_bytes,
                                         .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                         .imageExtent = {kTextureSize, kTextureSize, 1}};
            vkCmdCopyBufferToImage(cmd, upload.buffer, textures[t].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
                                   &copy);
            barrier(textures[t], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
        const auto make_target = [&](uint32_t width, uint32_t height, VkImageLayout to) {
            const Image image =
                make_image(width, height, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
            barrier(image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, 0,
                    VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            const VkClearColorValue black{{0, 0, 0, 1}};
            const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(cmd, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
            barrier(image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, to, VK_PIPELINE_STAGE_2_CLEAR_BIT,
                    VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT);
            return image;
        };
        main_target = make_target(kWidth, kHeight, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        for (auto &target : targets)
            target = make_target(kTargetSize, kTargetSize, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        end(setup);
        device.wait(setup.submitted);
        vmaDestroyBuffer(device.vma(), upload.buffer, upload.memory);
    }

    static VkCommandBufferBeginInfo begin_info(VkCommandBufferUsageFlags flags) {
        return {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = flags};
    }
    void begin(Frame &frame) {
        cmd = frame.commands;
        sets = frame.sets;
        const auto info = begin_info(VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT);
        check(vkBeginCommandBuffer(cmd, &info), "vkBeginCommandBuffer");
    }
    void end(Frame &frame) {
        check(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
        frame.submitted = device.submit(cmd);
    }

    void set_unit(uint32_t unit, VkImageView view) {
        units[unit] = view;
        units_changed = true;
    }
    void bind_textures() {
        for (uint32_t i = 0; i < kUnits; i++) set_unit(i, textures[i].view);
    }
    // A set cannot change after a draw used it, so every change of texture takes a new one.
    void bind_units() {
        if (!units_changed) return;
        units_changed = false;
        const VkDescriptorSetAllocateInfo allocate{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                                   .descriptorPool = sets,
                                                   .descriptorSetCount = 1,
                                                   .pSetLayouts = &set_layout};
        VkDescriptorSet set;
        check(vkAllocateDescriptorSets(vk, &allocate, &set), "vkAllocateDescriptorSets");
        VkDescriptorImageInfo images[kUnits];
        for (uint32_t i = 0; i < kUnits; i++) images[i] = {sampler, units[i], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        const VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                         .dstSet = set,
                                         .descriptorCount = kUnits,
                                         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                         .pImageInfo = images};
        vkUpdateDescriptorSets(vk, 1, &write, 0, nullptr);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
    }

    void bind_state(uint32_t width, uint32_t height) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        const VkDeviceSize start = 0;
        vkCmdBindVertexBuffers(cmd, 0, 1, &geometry.buffer, &start);
        vkCmdBindIndexBuffer(cmd, geometry.buffer, 4 * sizeof(Vertex), VK_INDEX_TYPE_UINT16);
        const VkViewport viewport{0, float(height), float(width), -float(height), 0, 1};
        const VkRect2D scissor{{}, {width, height}};
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        units_changed = true;
    }
    void begin_pass(const Image &target, const float *clear, VkRenderingFlags flags = 0) {
        VkRenderingAttachmentInfo color{.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                                        .imageView = target.view,
                                        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                        .loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
                                        .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        if (clear) std::memcpy(color.clearValue.color.float32, clear, 16);
        const VkRenderingInfo info{.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
                                   .flags = flags,
                                   .renderArea = {{}, {target.width, target.height}},
                                   .layerCount = 1,
                                   .colorAttachmentCount = 1,
                                   .pColorAttachments = &color};
        device.cmd_begin_rendering(cmd, &info);
        if (!flags) bind_state(target.width, target.height);
    }
    void begin_main() {
        continue_main();
        begin_pass(main_target, nullptr);
    }
    void begin_target(uint32_t i, uint32_t frame) {
        sampled_to_target(targets[i]);
        const float clear[4] = {tints[(i * 12 + frame) & 255], 0.25f, 0.5f, 1};
        begin_pass(targets[i], clear);
    }
    void end_target(uint32_t i) {
        device.cmd_end_rendering(cmd);
        target_to_sampled(targets[i]);
    }

    void draw_cell(uint32_t cell, float red, float green) {
        bind_units();
        const float *offset = offsets[cell % (kColumns * kRows)];
        const float c0[4] = {offset[0], offset[1], red, green};
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof c0, c0);
        vkCmdDrawIndexed(cmd, 6, 1, 0, 0, 0);
    }
    void draw(uint32_t n, uint32_t frame) { draw_cell(n, tints[(n * 7 + frame) & 255], tints[(n + 128) & 255]); }
    void draw_new_texture(uint32_t n, uint32_t frame) {
        set_unit(n % kUnits, textures[(n / kUnits + n) % kTextures].view);
        draw(n, frame);
    }

    // A secondary command buffer has to bind its textures itself, so the lists of mixed_frame, which use those
    // of the draws before them, are other ones.
    void record_list(VkCommandBuffer commands, uint32_t list) {
        const VkCommandBufferInheritanceRenderingInfo rendering{
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO,
            .colorAttachmentCount = 1,
            .pColorAttachmentFormats = &kFormat,
            .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
        const VkCommandBufferInheritanceInfo inherit{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO,
                                                     .pNext = &rendering};
        auto info =
            begin_info(VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT | VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT);
        info.pInheritanceInfo = &inherit;
        cmd = commands;
        sets = setup.sets;
        check(vkBeginCommandBuffer(cmd, &info), "vkBeginCommandBuffer");
        bind_state(kWidth, kHeight);
        for (uint32_t n = 0; n < kListDraws; n++) draw(list * kListDraws + n, 0);
        check(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
    }
    void record_lists() {
        // No list is replaced, so the pool that holds them is never reset.
        allocate_commands(setup.pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY, lists, kLists);
        allocate_commands(setup.pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY, mixed_lists, kMixedLists);
        bind_textures();
        for (uint32_t i = 0; i < kLists; i++) record_list(lists[i], i);
    }
    void call_lists(const VkCommandBuffer *commands, uint32_t count) {
        continue_main();
        begin_pass(main_target, nullptr, VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT);
        vkCmdExecuteCommands(cmd, count, commands);
        device.cmd_end_rendering(cmd);
    }

    void steady_draws(uint32_t frame) {
        begin_main();
        for (uint32_t n = 0; n < kDraws; n++) draw(n, frame);
        device.cmd_end_rendering(cmd);
    }
    void tex_1of8(uint32_t frame) {
        begin_main();
        for (uint32_t n = 0; n < kDraws; n++) draw_new_texture(n, frame);
        device.cmd_end_rendering(cmd);
    }
    void target_switches(uint32_t frame) {
        for (uint32_t i = 0; i < kTargets; i++) {
            begin_target(i, frame);
            set_unit(0, targets[(i + kTargets - 1) % kTargets].view);
            for (uint32_t n = 0; n < 10; n++) draw(i * 10 + n * 41, frame);
            end_target(i);
        }
    }
    void display_lists(uint32_t) { call_lists(lists, kLists); }
    void mixed_frame(uint32_t frame) {
        for (uint32_t i = 0; i < 5; i++) {
            begin_target(i, frame);
            for (uint32_t n = 0; n < 40; n++) draw_new_texture(i * 40 + n, frame);
            end_target(i);
        }
        begin_main();
        set_unit(0, targets[4].view);
        for (uint32_t n = 0; n < 300; n++) draw(n, frame);
        device.cmd_end_rendering(cmd);
        call_lists(mixed_lists, kMixedLists);
        begin_main();
        for (uint32_t n = 300; n < 600; n++) draw_new_texture(n, frame);
        device.cmd_end_rendering(cmd);
    }
    // The textures of the last eight offscreen draws, and target 4.
    void record_mixed_lists() {
        for (uint32_t n = 192; n < 200; n++) set_unit(n % kUnits, textures[(n / kUnits + n) % kTextures].view);
        set_unit(0, targets[4].view);
        for (uint32_t i = 0; i < kMixedLists; i++) record_list(mixed_lists[i], i * 5);
    }

    // Every cell shows one offscreen target.
    void contact_sheet(uint32_t) {
        begin_main();
        for (uint32_t i = 0; i < kTargets; i++) {
            for (uint32_t unit = 0; unit < kUnits; unit++) set_unit(unit, targets[i].view);
            for (uint32_t n = i; n < kColumns * kRows; n += kTargets) draw_cell(n, 1, 1);
        }
        device.cmd_end_rendering(cmd);
    }
    using Work = void (Bench::*)(uint32_t);

    // Records and submits a frame, and returns the CPU time that took. query is the timed frame's number.
    uint64_t run(Work work, uint32_t n, int query = -1) {
        Frame &frame = frames[next_frame++ % kInFlight];
        if (frame.submitted) device.wait(frame.submitted);
        const uint64_t start = cpu_ns();
        check(vkResetCommandPool(vk, frame.pool, 0), "vkResetCommandPool");
        check(vkResetDescriptorPool(vk, frame.sets, 0), "vkResetDescriptorPool");
        begin(frame);
        if (query >= 0) {
            vkCmdResetQueryPool(cmd, queries, uint32_t(query) * 2, 2);
            device.cmd_write_timestamp2(cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, queries, uint32_t(query) * 2);
        }
        (this->*work)(n);
        if (query >= 0)
            device.cmd_write_timestamp2(cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, queries, uint32_t(query) * 2 + 1);
        end(frame);
        return cpu_ns() - start;
    }
    static uint64_t cpu_ns() {
        timespec t;
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
        return uint64_t(t.tv_sec) * 1'000'000'000 + uint64_t(t.tv_nsec);
    }

    void read_main(uint32_t) {
        barrier(main_target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        const VkBufferImageCopy copy{.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                     .imageExtent = {kWidth, kHeight, 1}};
        vkCmdCopyImageToBuffer(cmd, main_target.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.buffer, 1, &copy);
        barrier(main_target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_PIPELINE_STAGE_2_COPY_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, kColorAccess);
        const VkMemoryBarrier2 host{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                                    .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT,
                                    .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                    .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                                    .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
        const VkDependencyInfo dependency{
            .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &host};
        device.cmd_pipeline_barrier2(cmd, &dependency);
    }
    uint32_t main_crc() {
        run(&Bench::read_main, 0);
        device.wait(device.last_submitted());
        return uint32_t(crc32(0, readback.data, kWidth * kHeight * 4));
    }

    struct Case {
        const char *name;
        uint32_t draws;
        Work work;
        uint32_t crc = 0, sheet_crc = 0;
    };

    void show(Case &c) {
        bind_textures();
        for (uint32_t frame = 0; frame < kShown; frame++) run(c.work, frame);
        c.crc = main_crc();
        run(&Bench::contact_sheet, 0);
        c.sheet_crc = main_crc();
    }

    void time(const Case &c) {
        bind_textures();
        for (uint32_t frame = 0; frame < kWarmup; frame++) run(c.work, frame);
        device.wait(device.last_submitted());
        uint64_t cpu = 0;
        const uint64_t start = bench::now_ns();
        for (uint32_t frame = 0; frame < kFrames; frame++) cpu += run(c.work, kWarmup + frame, int(frame));
        device.wait(device.last_submitted());
        const double wall_ms = double(bench::now_ns() - start) / 1e6 / kFrames;

        uint64_t stamps[2 * kFrames];
        check(vkGetQueryPoolResults(vk, queries, 0, 2 * kFrames, sizeof stamps, stamps, 8,
                                    VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT),
              "vkGetQueryPoolResults");
        const uint64_t mask = device.timestamp_bits >= 64 ? ~uint64_t{0} : (uint64_t{1} << device.timestamp_bits) - 1;
        double gpu = 0;
        for (uint32_t i = 0; i < kFrames; i++) gpu += double((stamps[2 * i + 1] - stamps[2 * i]) & mask);
        std::printf("VKBENCH %s frames=%u draws_per_frame=%u cpu_ms=%.4f gpu_ms=%.4f wall_ms=%.4f us_per_draw=%.4f "
                    "crc=0x%08x sheet_crc=0x%08x\n",
                    c.name, kFrames, c.draws, double(cpu) / 1e6 / kFrames,
                    gpu * device.properties.limits.timestampPeriod / 1e6 / kFrames, wall_ms, wall_ms * 1000 / c.draws,
                    c.crc, c.sheet_crc);
    }

    void run_all() {
        record_mixed_lists();
        Case cases[] = {{"steady_draws", kDraws, &Bench::steady_draws},
                        {"tex_1of8", kDraws, &Bench::tex_1of8},
                        {"target_switches", kTargets * 10, &Bench::target_switches},
                        {"display_lists", kDraws, &Bench::display_lists},
                        {"mixed_frame", kDraws, &Bench::mixed_frame}};
        for (Case &c : cases) show(c);
        for (const Case &c : cases) time(c);
    }
};

} // namespace

int main() try {
    Diagnostics diagnostics;
    {
        Options options;
        options.gpu_timing = true;
        Device device(options, diagnostics);
        if (!device.timestamp_bits) throw std::runtime_error("no timestamps on this device");
        std::printf("VKBENCH device=%s\n", device.properties.deviceName);
        Bench(device).run_all();
    }
    std::puts("VKBENCH DONE");
    if (!diagnostics.clean()) diagnostics.print();
    return !diagnostics.clean();
} catch (const std::exception &error) {
    std::fprintf(stderr, "vk_native_bench: %s\n", error.what());
    return 1;
}
