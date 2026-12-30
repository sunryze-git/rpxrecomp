#include "gx2_shader.h"
#include "gx2_shader_abi.h"
#include "gx2_vk_recorder.h"
#include <array>
#include <chrono>
#include <cstring>
#include <fstream>
#include <shaderc/shaderc.hpp>
#include <thread>

using namespace gx2::vk;

static_assert(Bindings::image_flags ==
              (VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
               VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT));
static_assert(Bindings::sampler_flags == (Bindings::image_flags | VK_DESCRIPTOR_BINDING_VARIABLE_DESCRIPTOR_COUNT_BIT));

namespace {

// A small ABI-shaped compute consumer independent of the guest translator.
// Job contains two indices and a GPU-written packed RGBA result.
constexpr char kernel[] = R"(
#version 460
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_buffer_reference_uvec2 : require
layout(local_size_x = 2) in;
layout(set=0, binding=0) uniform texture2D images[];
layout(set=0, binding=1) uniform sampler samplers[];
struct Lane { uint image, samp, result, padding; };
layout(buffer_reference, std430, buffer_reference_align=4) buffer Job { Lane lanes[2]; };
layout(push_constant, std430) uniform Push { layout(offset=32) uvec2 job; } pc;
void main() {
    Job j = Job(pc.job);
    uint i = gl_LocalInvocationIndex;
    j.lanes[i].result = packUnorm4x8(texelFetch(nonuniformEXT(
        sampler2D(images[j.lanes[i].image], samplers[j.lanes[i].samp])), ivec2(0), 0));
}
)";

struct Sampler {
    VkDevice device;
    VkSampler handle{};
    explicit Sampler(VkDevice dev, float max_lod = 0) : device(dev) {
        VkSamplerCreateInfo ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        ci.maxLod = max_lod;
        check(vkCreateSampler(device, &ci, nullptr, &handle), "probe sampler");
    }
    ~Sampler() { vkDestroySampler(device, handle, nullptr); }
};

struct Probe {
    Device &device;
    VkShaderModule module{};
    VkPipeline pipeline{};
    VkDescriptorPool conversion_pool{};
    VkSemaphore gate{};
    VkBuffer buffer{};
    VmaAllocation memory{};
    bool signaled = false;
    uint32_t *words{};
    VkDeviceAddress address{};
    explicit Probe(Device &device) : device(device) {}
    void init(std::span<const uint32_t> code = {}) {
        VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type};
        check(vkCreateSemaphore(device.logical(), &si, nullptr, &gate), "probe host gate");
        std::vector<uint32_t> probe_code;
        if (code.empty()) {
            shaderc::Compiler compiler;
            shaderc::CompileOptions options;
            options.SetTargetEnvironment(shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
            options.SetTargetSpirv(shaderc_spirv_version_1_5);
            auto result = compiler.CompileGlslToSpv(kernel, shaderc_compute_shader, "bindless_probe.comp", options);
            if (result.GetCompilationStatus() != shaderc_compilation_status_success)
                throw std::runtime_error(result.GetErrorMessage());
            probe_code.assign(result.cbegin(), result.cend());
            code = probe_code;
        }
        VkShaderModuleCreateInfo sm{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        sm.codeSize = code.size_bytes();
        sm.pCode = code.data();
        check(vkCreateShaderModule(device.logical(), &sm, nullptr, &module), "probe shader module");
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.layout = device.descriptors().compute;
        ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.module = module;
        ci.stage.pName = "main";
        check(vkCreateComputePipelines(device.logical(), {}, 1, &ci, nullptr, &pipeline), "probe compute pipeline");
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size = std::max<size_t>(64, sizeof(gx2::abi::ConversionJobRecord));
        bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        VmaAllocationCreateInfo ai{};
        ai.usage = VMA_MEMORY_USAGE_AUTO;
        ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo map;
        check(vmaCreateBuffer(device.vma(), &bi, &ai, &buffer, &memory, &map), "probe job buffer");
        words = static_cast<uint32_t *>(map.pMappedData);
        VkBufferDeviceAddressInfo address_info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        address_info.buffer = buffer;
        address = vkGetBufferDeviceAddress(device.logical(), &address_info);
    }
    void release() {
        if (!gate || signaled) return;
        VkSemaphoreSignalInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
        info.semaphore = gate;
        info.value = 1;
        check(vkSignalSemaphore(device.logical(), &info), "release blocked probe");
        signaled = true;
    }
    ~Probe() {
        // Also release the queue when an assertion fails with work pending.
        try {
            release();
            device.idle();
        } catch (...) {}
        if (conversion_pool) vkDestroyDescriptorPool(device.logical(), conversion_pool, nullptr);
        if (buffer) vmaDestroyBuffer(device.vma(), buffer, memory);
        if (pipeline) vkDestroyPipeline(device.logical(), pipeline, nullptr);
        if (module) vkDestroyShaderModule(device.logical(), module, nullptr);
        if (gate) vkDestroySemaphore(device.logical(), gate, nullptr);
    }

    void record(Recorder &recorder, unsigned job, const std::array<Bindings::Ref, 2> &first,
                const std::array<Bindings::Ref, 2> &second) {
        std::array slots{first[0], first[1], second[0], second[1]};
        for (unsigned lane = 0; lane < 2; ++lane) {
            auto *entry = words + job * 8 + lane * 4;
            entry[0] = slots[lane * 2]->index;
            entry[1] = slots[lane * 2 + 1]->index;
            entry[2] = 0;
        }
        VkDeviceSize offset = job * 32;
        check(vmaFlushAllocation(device.vma(), memory, offset, 32), "flush probe job");
        auto cmd = recorder.bind_compute(slots);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        auto ptr = gx2::abi::make_bda(address + offset);
        vkCmdPushConstants(cmd, device.descriptors().compute, Bindings::stages,
                           offsetof(gx2::abi::PushConstants, job_records), sizeof(ptr), &ptr);
        vkCmdDispatch(cmd, 1, 1, 1);
        VkBufferMemoryBarrier2 bar{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
        bar.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        bar.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        bar.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        bar.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        bar.srcQueueFamilyIndex = bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bar.buffer = buffer;
        bar.offset = offset;
        bar.size = 32;
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.bufferMemoryBarrierCount = 1;
        dep.pBufferMemoryBarriers = &bar;
        device.cmd_pipeline_barrier2(cmd, &dep);
    }
};

std::vector<uint8_t> convert(Device &device, Recorder &recorder, const ImagePtr &from) {
    constexpr auto fmt = VK_FORMAT_R8G8B8A8_UNORM;
    constexpr auto kernel_id = gx2::abi::KernelId::ColorConvert;
    gx2::abi::ViewClass view{gx2::abi::ViewDim::D2, gx2::abi::NumericClass::Float, gx2::abi::ViewAspect::Color, false};
    auto recipe = gx2::build_conversion_kernel(kernel_id, view, fmt);
    if (recipe.spirv.empty()) throw std::runtime_error(recipe.error);
    Probe probe(device);
    probe.init(recipe.spirv);
    auto extent = from->extent;
    auto to = std::make_shared<Image>(device, extent, fmt, VkImageUsageFlags(VK_IMAGE_USAGE_STORAGE_BIT));
    recorder.sampled(from, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    recorder.storage_output(to);
    VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}};
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets = 1;
    pi.poolSizeCount = 2;
    pi.pPoolSizes = sizes;
    check(vkCreateDescriptorPool(device.logical(), &pi, nullptr, &probe.conversion_pool),
          "create conversion probe pool");
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = probe.conversion_pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &device.descriptors().conversion;
    VkDescriptorSet set;
    check(vkAllocateDescriptorSets(device.logical(), &ai, &set), "allocate conversion probe set");
    VkDescriptorImageInfo images[] = {{{}, from->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                      {{}, to->view, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet writes[2]{};
    for (unsigned i = 0; i < 2; ++i) {
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = recipe.set1_bindings[i].binding;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = sizes[i].type;
        writes[i].pImageInfo = images + i;
    }
    vkUpdateDescriptorSets(device.logical(), 2, writes, 0, nullptr);
    auto dispatch =
        gx2::pack_conversion_dispatch(kernel_id, extent.width, extent.height, 0, 0x1a, 0x1a, 0, extent.width,
                                      extent.width, 0, 0, extent.height, 0, 0, 0, 0, 0, view, fmt);
    if (!dispatch.recipe.error.empty()) throw std::runtime_error(dispatch.recipe.error);
    std::memcpy(probe.words, &dispatch.job, sizeof(dispatch.job));
    check(vmaFlushAllocation(device.vma(), probe.memory, 0, sizeof(dispatch.job)), "flush conversion probe job");
    auto cmd = recorder.bind_compute({});
    auto layout = device.descriptors().compute;
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, gx2::abi::kConversionSet, 1, &set, 0, nullptr);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, probe.pipeline);
    auto ptr = gx2::abi::make_bda(probe.address);
    vkCmdPushConstants(cmd, layout, Bindings::stages, offsetof(gx2::abi::PushConstants, job_records), sizeof(ptr),
                       &ptr);
    auto groups = dispatch.recipe.group_count;
    vkCmdDispatch(cmd, groups[0], groups[1], groups[2]);
    return recorder.readback(to);
}

void descriptor_pressure(Device &device, Recorder &recorder) {
    auto &bindings = device.descriptors();
    std::vector<Bindings::Ref> slots;
    for (uint32_t i = 0; i < bindings.capacity.samplers; ++i) {
        auto sampler = std::make_shared<Sampler>(device.logical(), float(i + 1));
        slots.push_back(bindings.sampler(sampler->handle, sampler, recorder));
    }
    recorder.bind_compute(std::span(slots).first(slots.size() - 1));
    auto queued = std::move(slots.back());
    auto receipt = recorder.submission_receipt();
    slots.clear();
    recorder.on_descriptor_pressure([&] {
        recorder.bind_compute(std::span(&queued, 1));
        queued.reset();
    });
    auto extra = std::make_shared<Sampler>(device.logical());
    auto slot = bindings.sampler(extra->handle, extra, recorder);
    recorder.on_descriptor_pressure({});
    if (queued || !*receipt || device.completed() < *receipt || slot->index >= bindings.capacity.samplers)
        throw std::runtime_error("descriptor pressure failed to flush and retire oldest batch");
}

// A read of a whole mip chain is remembered. Clearing or writing one level has to make the next read wait again.
void repeated_reads(Device &device, Recorder &recorder) {
    constexpr auto color = VK_IMAGE_ASPECT_COLOR_BIT;
    constexpr auto from = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    ImageInfo info{{4, 4, 1},
                   VK_FORMAT_R8G8B8A8_UNORM,
                   VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT};
    info.mips = 2;
    auto chain = std::make_shared<Image>(device, info);
    auto level = std::make_shared<Image>(device, VkExtent2D{2, 2});
    recorder.upload_plane(chain, color, 0, 0, std::vector<uint8_t>(4 * 4 * 4, 10));
    recorder.upload_plane(chain, color, 1, 0, std::vector<uint8_t>(2 * 2 * 4, 20));
    const auto copy_level = [&] {
        for (unsigned repeat = 0; repeat < 2; ++repeat)
            recorder.queue_image_access(chain, {color, 0, 2, 0, 1}, from, VK_PIPELINE_STAGE_2_COPY_BIT,
                                        VK_ACCESS_2_TRANSFER_READ_BIT);
        recorder.queue_image_access(level, {color, 0, 1, 0, 1}, to, VK_PIPELINE_STAGE_2_COPY_BIT,
                                    VK_ACCESS_2_TRANSFER_WRITE_BIT);
        recorder.flush_barriers();
        const VkImageCopy copy{{color, 1, 0, 1}, {}, {color, 0, 0, 1}, {}, {2, 2, 1}};
        vkCmdCopyImage(recorder.commands(), chain->handle, from, level->handle, to, 1, &copy);
    };
    const auto expect = [&](uint8_t expected) {
        if (recorder.readback(level) != std::vector<uint8_t>(2 * 2 * 4, expected))
            throw std::runtime_error("a repeated read missed a change to one level");
    };
    copy_level();
    recorder.clear_image(chain, {color, 1, 1, 0, 1}, {.color = {.float32 = {1, 1, 1, 1}}});
    copy_level();
    expect(255);
    copy_level();
    recorder.upload_plane(chain, color, 1, 0, std::vector<uint8_t>(2 * 2 * 4, 30));
    copy_level();
    expect(30);
}

void completion_tracking() {
    Diagnostics diagnostics;
    {
        Device device(Options{true}, diagnostics);
        Probe probe(device);
        probe.init();
        const auto expect = [](bool ok, const char *message) {
            if (!ok) throw std::runtime_error(message);
        };
        const auto known = [&](uint64_t value) {
            const auto before = device.timeline_queries();
            for (unsigned i = 0; i < 3; ++i) {
                if (device.completed() != value) return false;
                device.wait(value);
            }
            return device.timeline_queries() == before;
        };
        expect(known(0) && device.timeline_queries() == 0, "idle device queried its timeline before any work");
        const auto first = device.submit({});
        device.wait(first);
        expect(known(first), "timeline queried again after a wait");

        const auto second = device.submit({}, probe.gate, 1);
        const auto before = device.timeline_queries();
        expect(device.completed() == first && device.completed() == first && device.timeline_queries() == before + 2,
               "pending work was not queried");
        device.wait(first);
        expect(device.timeline_queries() == before + 2, "waited for work already known to be done");
        probe.release();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (device.completed() < second) {
            expect(std::chrono::steady_clock::now() < deadline, "timed out waiting for released submission");
            std::this_thread::yield();
        }
        expect(known(second), "timeline queried again after a query saw all work done");

        const auto third = device.submit({});
        check(device.idle(), "idle completion probe");
        expect(known(third), "timeline queried again after the device went idle");
    }
    if (!diagnostics.clean()) {
        diagnostics.print();
        throw std::runtime_error("Vulkan validation diagnostics during completion tracking");
    }
}

} // namespace

std::vector<uint8_t> sample_scan(Device &device, Recorder &recorder, const ImagePtr &image) {
    return convert(device, recorder, image);
}

void check_graphics_layout(Device &device) {
    // The fixture exports float CB0 and uint CB2, leaving location 1 empty.
    struct Modules {
        VkDevice dev;
        std::array<VkShaderModule, 2> modules{};
        VkPipeline pipeline{};
        ~Modules() {
            if (pipeline) vkDestroyPipeline(dev, pipeline, nullptr);
            for (auto m : modules)
                if (m) vkDestroyShaderModule(dev, m, nullptr);
        }
    } handles{device.logical()};
    VkPipelineShaderStageCreateInfo stages[2]{};
    const char *files[] = {GX2_ABI_FIXTURES "/sample_vs.spv", GX2_ABI_FIXTURES "/sample_ps.spv"};
    for (unsigned i = 0; i < 2; ++i) {
        std::ifstream stream(files[i], std::ios::binary | std::ios::ate);
        auto length = stream.tellg();
        if (length <= 0 || length % 4) throw std::runtime_error("missing or truncated sample shader");
        std::vector<uint32_t> words(length / 4);
        stream.seekg(0);
        if (!stream.read(reinterpret_cast<char *>(words.data()), length))
            throw std::runtime_error("short sample shader");
        VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        ci.codeSize = length;
        ci.pCode = words.data();
        check(vkCreateShaderModule(device.logical(), &ci, nullptr, &handles.modules[i]), "sample ABI shader");
        stages[i].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[i].stage = i ? VK_SHADER_STAGE_FRAGMENT_BIT : VK_SHADER_STAGE_VERTEX_BIT;
        stages[i].module = handles.modules[i];
        stages[i].pName = "main";
    }
    std::array formats{VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_UNDEFINED, VK_FORMAT_R8G8B8A8_UINT};
    std::array<VkSpecializationMapEntry, 2> entries{{{gx2::abi::kSpecIdZRemap, 0, sizeof(VkBool32)},
                                                     {gx2::abi::kSpecIdZClamp, sizeof(VkBool32), sizeof(VkBool32)}}};
    std::array<VkBool32, 2> values{VK_TRUE, VK_TRUE};
    VkSpecializationInfo specialization{uint32_t(entries.size()), entries.data(), sizeof(values), values.data()};
    stages[0].pSpecializationInfo = &specialization;
    VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rendering.colorAttachmentCount = formats.size();
    rendering.pColorAttachmentFormats = formats.data();
    rendering.depthAttachmentFormat = VK_FORMAT_D32_SFLOAT;
    VkPipelineVertexInputStateCreateInfo vertex{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkViewport viewport{0, 0, 1, 1, 0, 1};
    VkRect2D scissor{{}, {1, 1}};
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    vp.pViewports = &viewport;
    vp.pScissors = &scissor;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo samples{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    samples.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo depth{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    std::array<VkPipelineColorBlendAttachmentState, 3> attachments{};
    attachments[0].colorWriteMask = attachments[2].colorWriteMask = 15;
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = attachments.size();
    blend.pAttachments = attachments.data();
    VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rendering};
    ci.stageCount = 2;
    ci.pStages = stages;
    ci.pVertexInputState = &vertex;
    ci.pInputAssemblyState = &assembly;
    ci.pViewportState = &vp;
    ci.pRasterizationState = &raster;
    ci.pMultisampleState = &samples;
    ci.pDepthStencilState = &depth;
    ci.pColorBlendState = &blend;
    ci.layout = device.descriptors().graphics;
    check(vkCreateGraphicsPipelines(device.logical(), {}, 1, &ci, nullptr, &handles.pipeline), "link ABI sample VS/PS");
}

void check_bindless(Device &device, Recorder &recorder) {
    completion_tracking();
    std::array<uint8_t, 24> expected;
    for (unsigned i = 0; i < expected.size(); ++i) expected[i] = 11 + 7 * i;
    auto source = std::make_shared<Image>(device, VkExtent2D{3, 2});
    recorder.upload(source, expected, 3);
    if (!std::ranges::equal(convert(device, recorder, source), expected))
        throw std::runtime_error("conversion kernel pixel mismatch");
    repeated_reads(device, recorder);
    descriptor_pressure(device, recorder);
    Probe probe(device);
    probe.init();
    auto sampler = std::make_shared<Sampler>(device.logical());
    auto make_slots = [&](std::array<float, 4> rgba) {
        auto image = std::make_shared<Image>(device, VkExtent2D{1, 1});
        recorder.clear(image, rgba);
        recorder.sampled(image, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
        auto slot = device.descriptors().image(image->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, image, recorder);
        if (slot !=
                device.descriptors().image(image->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, image, recorder) ||
            slot == device.descriptors().image(image->view, VK_IMAGE_LAYOUT_GENERAL, image, recorder))
            throw std::runtime_error("bindless image key lost view or layout");
        return std::array{slot, device.descriptors().sampler(sampler->handle, sampler, recorder)};
    };
    auto old = make_slots({1, 0, 0, 1});
    auto blue = make_slots({0, 0, 1, 1});
    auto &heap = device.descriptors();
    const auto layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    const auto raw = heap.acquire_image_slot(source->view, layout, recorder);
    probe.record(recorder, 0, old, blue);
    auto held = recorder.submit(probe.gate, 1);
    heap.mark_image_slot_used(raw, held);
    heap.release_image_slot(raw);
    heap.collect(device.completed());
    const auto next = heap.acquire_image_slot(source->view, layout, recorder);
    if (next == raw) throw std::runtime_error("persistent image slot retired before its timeline");
    heap.release_image_slot(next);
    auto old_image = old[0]->index, old_sampler = old[1]->index;
    old = {};
    auto newer = make_slots({0, 1, 0, 1});
    if (newer[0]->index == old_image || newer[1]->index != old_sampler || device.completed() >= held)
        throw std::runtime_error("bindless slot reused before completion");
    probe.record(recorder, 1, newer, blue);
    auto last = recorder.submit();
    probe.release();
    device.wait(last);
    check(vmaInvalidateAllocation(device.vma(), probe.memory, 0, 64), "invalidate probe results");
    if (probe.words[2] != 0xff0000ff || probe.words[10] != 0xff00ff00 || probe.words[6] != 0xffff0000 ||
        probe.words[14] != 0xffff0000)
        throw std::runtime_error("in-flight descriptor update changed a sampled color");
    for (size_t i = 0; i < recorder.frame_count(); ++i) recorder.submit();
    auto recycled = make_slots({0, 0, 1, 1});
    if (recycled[0]->index != old_image || recycled[1]->index != old_sampler)
        throw std::runtime_error("completed descriptor slots were not reused");
    recorder.submit();
}
