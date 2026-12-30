#include "gx2_vk_bc.h"
#include "clock.h"

namespace gx2::vk {
struct BcDecoder::Kernel {
    VkDevice device;
    VkPipeline pipeline{};
    Kernel(Device &dev, VkFormat storage_format) : device(dev.logical()) {
        auto recipe = build_conversion_kernel(abi::KernelId::BcDecode, {}, storage_format);
        if (!recipe.error.empty()) throw std::runtime_error(recipe.error);
        std::optional<Module> module;
        VkShaderModuleCreateInfo mod_ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        VkComputePipelineCreateInfo info{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        info.layout = dev.descriptors().compute;
        info.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        info.stage.pName = "main";
        if (dev.maintenance5) {
            mod_ci.codeSize = recipe.spirv.size() * sizeof(uint32_t);
            mod_ci.pCode = recipe.spirv.data();
            info.stage.pNext = &mod_ci;
        } else {
            module.emplace(device, recipe.spirv);
            info.stage.module = module->handle;
        }
        check(vkCreateComputePipelines(device, dev.pipeline_cache(), 1, &info, nullptr, &pipeline),
              "create BC decoder");
    }
    ~Kernel() { vkDestroyPipeline(device, pipeline, nullptr); }
};

struct BcDecoder::Sets {
    static constexpr unsigned capacity = 32;
    VkDevice device;
    VkDescriptorPool pool{};
    unsigned used{};
    explicit Sets(VkDevice dev) : device(dev) {
        VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, capacity},
                                        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, capacity}};
        VkDescriptorPoolCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.poolSizeCount = 2;
        ci.pPoolSizes = sizes;
        ci.maxSets = capacity;
        check(vkCreateDescriptorPool(device, &ci, nullptr, &pool), "create BC descriptor pool");
    }
    ~Sets() { vkDestroyDescriptorPool(device, pool, nullptr); }
};

void BcDecoder::decode(uint32_t format, VkDeviceAddress blocks, uint32_t pitch, uint32_t bytes, const ImagePtr &output,
                       uint32_t mip, uint32_t slice) {
    const VkExtent2D extent{std::max(1u, output->extent.width >> mip), std::max(1u, output->extent.height >> mip)};
    const auto storage_format = output->format == VK_FORMAT_R8G8B8A8_SRGB ? VK_FORMAT_R8G8B8A8_UNORM : output->format;
    auto dispatch =
        pack_conversion_dispatch(abi::KernelId::BcDecode, extent.width, extent.height, 0, format, 0, 0, pitch,
                                 extent.width, 0, 0, extent.height, 0, bytes, 0, blocks, 0, {}, storage_format);
    if (!dispatch.recipe.error.empty()) throw std::invalid_argument(dispatch.recipe.error);
    auto &kernel = kernels[storage_format];
    if (!kernel) {
        guest_clock::CompileHold hold;
        kernel = std::make_shared<Kernel>(device, storage_format);
    }
    if (!sets || sets->used == Sets::capacity) sets = std::make_shared<Sets>(device.logical());
    auto &bindings = device.descriptors();
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &bindings.conversion;
    ai.descriptorPool = sets->pool;
    VkDescriptorSet set;
    check(vkAllocateDescriptorSets(device.logical(), &ai, &set), "allocate BC output binding");
    ++sets->used;
    // A 2D storage image also supports destinations that cannot expose a 2D
    // storage view, including individual z slices of a 3D mip and sRGB images.
    auto plane = std::make_shared<Image>(device, extent, storage_format, VkImageUsageFlags(VK_IMAGE_USAGE_STORAGE_BIT));
    VkDescriptorImageInfo image{{}, plane->view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = set;
    write.dstBinding = abi::kConversionDestBinding;
    write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    write.descriptorCount = 1;
    write.pImageInfo = &image;
    vkUpdateDescriptorSets(device.logical(), 1, &write, 0, nullptr);
    auto job = recorder.upload_data(std::as_bytes(std::span(&dispatch.job, 1)), alignof(abi::ConversionJobRecord));
    recorder.storage_output(plane);
    recorder.retain(kernel);
    recorder.retain(sets);
    auto cmd = recorder.bind_compute({});
    auto ptr = abi::make_bda(job.address);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, kernel->pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bindings.compute, abi::kConversionSet, 1, &set, 0,
                            nullptr);
    vkCmdPushConstants(cmd, bindings.compute, Bindings::stages, offsetof(abi::PushConstants, job_records), sizeof(ptr),
                       &ptr);
    const auto &count = dispatch.recipe.group_count;
    vkCmdDispatch(cmd, count[0], count[1], count[2]);
    const bool volume = output->info.type == VK_IMAGE_VIEW_TYPE_3D;
    const uint32_t layer = volume ? 0 : slice;
    const auto src = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    recorder.image_access(plane, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, src, VK_PIPELINE_STAGE_2_COPY_BIT,
                          VK_ACCESS_2_TRANSFER_READ_BIT);
    recorder.image_access(output, {VK_IMAGE_ASPECT_COLOR_BIT, mip, 1, layer, 1}, dst, VK_PIPELINE_STAGE_2_COPY_BIT,
                          VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkImageCopy copy{};
    copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, layer, 1};
    copy.extent = {extent.width, extent.height, 1};
    if (volume) copy.dstOffset.z = slice;
    vkCmdCopyImage(cmd, plane->handle, src, output->handle, dst, 1, &copy);
}
}
