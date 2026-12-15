#include "gx2_vk_bindings.h"
#include "gx2_shader_abi.h"
#include "gx2_vk_recorder.h"
#include <algorithm>
#include <cstdio>

namespace gx2::vk {

Capacity descriptor_capacity(const VkPhysicalDeviceVulkan12Properties &l) {
    // Vulkan Limits includes framebuffer colors and excludes standalone samplers
    // from per-stage resources. Eight fragment colors exceed compute set 1's two images.
    const auto total = l.maxUpdateAfterBindDescriptorsInAllPools;
    const auto stage_images = l.maxPerStageUpdateAfterBindResources > abi::kMaxColorOutputs ?
        l.maxPerStageUpdateAfterBindResources - abi::kMaxColorOutputs : 0;
    const auto images = std::min(l.maxPerStageDescriptorUpdateAfterBindSampledImages, l.maxDescriptorSetUpdateAfterBindSampledImages);
    const auto samplers = std::min(l.maxPerStageDescriptorUpdateAfterBindSamplers, l.maxDescriptorSetUpdateAfterBindSamplers);
    Capacity c{std::min(images ? images - 1 : 0, abi::kTargetBindlessImages), std::min(samplers, abi::kTargetBindlessSamplers)};
    c.images = std::min(c.images, stage_images);
    c.images = std::min(c.images, total > abi::kMinBindlessSlots ? total - abi::kMinBindlessSlots : 0);
    c.samplers = std::min(c.samplers, total - c.images);
    return c;
}

bool prefer_push_descriptors(VkDriverId driver, std::string_view mode) {
    if (mode == "0") return false;
    if (mode == "1") return true;
    return driver != VK_DRIVER_ID_MESA_RADV && driver != VK_DRIVER_ID_MESA_TURNIP;
}

bool fits_push_textures(const VkPhysicalDeviceVulkan12Properties &l, Capacity capacity) {
    // The graphics layout counts both sets against the update-after-bind limits.
    constexpr auto count = abi::kPushTextureCount;
    static_assert(count*2 <= 32); // Minimum maxPushDescriptors.
    return capacity.images+count <= std::min(l.maxPerStageDescriptorUpdateAfterBindSampledImages,
                                            l.maxDescriptorSetUpdateAfterBindSampledImages) &&
           capacity.samplers+count <= std::min(l.maxPerStageDescriptorUpdateAfterBindSamplers,
                                              l.maxDescriptorSetUpdateAfterBindSamplers) &&
           capacity.images+count+abi::kMaxColorOutputs <= l.maxPerStageUpdateAfterBindResources;
}

Bindings::Bindings(Device &dev, Capacity target) : Bindings(dev) {
    std::array<VkDescriptorBindingFlags, 2> flags{image_flags, sampler_flags};
    VkDescriptorSetLayoutBindingFlagsCreateInfo bf{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
    bf.bindingCount = flags.size();
    bf.pBindingFlags = flags.data();
    std::array<VkDescriptorSetLayoutBinding, 2> entries{{
        {abi::kBindlessImageBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, target.images, stages, nullptr},
        {abi::kBindlessSamplerBinding, VK_DESCRIPTOR_TYPE_SAMPLER, target.samplers, stages, nullptr}
    }};
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, &bf};
    li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
    li.bindingCount = entries.size();
    li.pBindings = entries.data();
    for (;;) {
        VkDescriptorSetVariableDescriptorCountLayoutSupport variable{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_LAYOUT_SUPPORT};
        VkDescriptorSetLayoutSupport support{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_SUPPORT, &variable};
        vkGetDescriptorSetLayoutSupport(dev.logical(), &li, &support);
        if (support.supported && variable.maxVariableDescriptorCount >= entries[1].descriptorCount) break;
        if (support.supported && variable.maxVariableDescriptorCount >= abi::kMinBindlessSlots) {
            entries[1].descriptorCount = variable.maxVariableDescriptorCount;
            continue;
        }
        if (entries[0].descriptorCount == abi::kMinBindlessSlots && entries[1].descriptorCount == abi::kMinBindlessSlots)
            throw std::runtime_error("device cannot allocate 64 bindless images and samplers");
        entries[0].descriptorCount = std::max(abi::kMinBindlessSlots, entries[0].descriptorCount / 2);
        entries[1].descriptorCount = std::max(abi::kMinBindlessSlots, entries[1].descriptorCount / 2);
    }
    capacity = {entries[0].descriptorCount, entries[1].descriptorCount};
    check(vkCreateDescriptorSetLayout(dev.logical(), &li, nullptr, &bindless), "create persistent bindless layout");
    std::array<VkDescriptorPoolSize, 2> sizes{{
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, capacity.images}, {VK_DESCRIPTOR_TYPE_SAMPLER, capacity.samplers}
    }};
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
    pi.maxSets = 1;
    pi.poolSizeCount = sizes.size();
    pi.pPoolSizes = sizes.data();
    check(vkCreateDescriptorPool(dev.logical(), &pi, nullptr, &pool), "create bindless pool");
    VkDescriptorSetVariableDescriptorCountAllocateInfo variable{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_VARIABLE_DESCRIPTOR_COUNT_ALLOCATE_INFO};
    variable.descriptorSetCount = 1;
    variable.pDescriptorCounts = &capacity.samplers;
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, &variable};
    ai.descriptorPool = pool;
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &bindless;
    check(vkAllocateDescriptorSets(dev.logical(), &ai, &set), "allocate bindless set");
    for (size_t i = 0; i < entries.size(); ++i) {
        unused[i].reserve(entries[i].descriptorCount);
        for (uint32_t n = entries[i].descriptorCount; n; --n) unused[i].push_back(n - 1);
    }
    entries[0] = {abi::kConversionSourceBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    entries[1] = {abi::kConversionDestBinding, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    li.flags = 0;
    li.pNext = nullptr;
    check(vkCreateDescriptorSetLayout(dev.logical(), &li, nullptr, &conversion), "create conversion layout");
    if (dev.cmd_push_descriptor_set) {
        entries[0] = {abi::kBindlessImageBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, abi::kPushTextureCount, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        entries[1] = {abi::kBindlessSamplerBinding, VK_DESCRIPTOR_TYPE_SAMPLER, abi::kPushTextureCount, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
        flags.fill(VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT);
        li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        li.pNext = &bf;
        check(vkCreateDescriptorSetLayout(dev.logical(), &li, nullptr, &fragment), "create fragment texture layout");
    }
    std::array layouts{bindless, fragment};
    VkPushConstantRange push{stages, 0, sizeof(abi::PushConstants)};
    VkPipelineLayoutCreateInfo pli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = fragment ? 2 : 1;
    pli.pSetLayouts = layouts.data();
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &push;
    check(vkCreatePipelineLayout(dev.logical(), &pli, nullptr, &graphics), "create graphics pipeline layout");
    layouts[1] = conversion;
    pli.setLayoutCount = 2;
    check(vkCreatePipelineLayout(dev.logical(), &pli, nullptr, &compute), "create compute pipeline layout");
}

Bindings::~Bindings() {
    // Device teardown waits idle before releasing the layouts. Any other owner
    // surviving here would also outlive the Vulkan device backing its resource.
    pending.clear();
    if (std::ranges::any_of(cache, [](const auto &item) { return !item.second.expired(); })) {
        std::fputs("Vulkan descriptor references survived their device\n", stderr);
        std::terminate();
    }
    if (graphics) vkDestroyPipelineLayout(device.logical(), graphics, nullptr);
    if (compute) vkDestroyPipelineLayout(device.logical(), compute, nullptr);
    if (pool) vkDestroyDescriptorPool(device.logical(), pool, nullptr);
    if (conversion) vkDestroyDescriptorSetLayout(device.logical(), conversion, nullptr);
    if (fragment) vkDestroyDescriptorSetLayout(device.logical(), fragment, nullptr);
    if (bindless) vkDestroyDescriptorSetLayout(device.logical(), bindless, nullptr);
}

Bindings::Slot::Slot(Bindings &owner, uint32_t binding, Key key, uint32_t index, std::shared_ptr<void> resource)
    : owner(owner), binding(binding), key(key), resource(std::move(resource)), index(index) {}

Bindings::Slot::~Slot() {
    std::lock_guard guard(owner.lock);
    owner.unused[binding].push_back(index);
    auto it = owner.cache.find(key);
    if (it != owner.cache.end() && it->second.expired()) owner.cache.erase(it);
}

void Bindings::submitted(Batches &batch, uint64_t timeline) {
    if (batch.empty()) return;
    batch.front().timeline = timeline;
    std::lock_guard guard(lock);
    pending.splice(pending.end(), batch);
}

void Bindings::collect(uint64_t completed) {
    Batches retired;
    std::lock_guard guard(lock);
    for (auto i = pending.begin(); i != pending.end();) {
        auto batch = i++;
        if (batch->timeline <= completed) retired.splice(retired.end(), pending, batch);
    }
    // The guard releases before retired destroys its slot references.
}

Bindings::Ref Bindings::write(uint32_t binding, VkDescriptorImageInfo info, std::shared_ptr<void> owner, Recorder &recorder) {
    if (!owner) throw std::invalid_argument("descriptor needs its resource owner");
    Key key{info.imageView, info.imageLayout, info.sampler};
    std::unique_lock guard(lock);
    auto &free = unused[binding];
    bool flushed = false;
    for (;;) {
        auto cached = cache.find(key);
        if (cached != cache.end())
            if (auto slot = cached->second.lock()) return slot;
        if (!free.empty()) break;
        uint64_t oldest = UINT64_MAX;
        for (const auto &batch : pending) oldest = std::min(oldest, batch.timeline);
        guard.unlock();
        if (oldest != UINT64_MAX) {
            device.wait(oldest);
            collect(device.completed());
        } else if (!flushed) {
            recorder.flush_descriptors();
            flushed = true;
        } else {
            throw std::runtime_error("all bindless slots held outside submitted work");
        }
        guard.lock();
    }
    uint32_t index = free.back();
    // Allocate the control block before arming the slot's return-to-pool destructor.
    struct Token : Slot {
        Token(Bindings &b, uint32_t k, Key key, uint32_t i, std::shared_ptr<void> r) : Slot(b, k, key, i, std::move(r)) {}
    };
    auto &cached = cache[key];
    auto token = std::make_shared<Token>(*this, binding, key, index, std::move(owner));
    cached = token;
    free.pop_back();
    VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    write.dstSet = set;
    write.dstBinding = binding;
    write.dstArrayElement = index;
    write.descriptorType = binding == abi::kBindlessImageBinding ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER;
    write.descriptorCount = 1;
    write.pImageInfo = &info;
    vkUpdateDescriptorSets(device.logical(), 1, &write, 0, nullptr);
    return token;
}

Bindings::Ref Bindings::image(VkImageView view, VkImageLayout layout, std::shared_ptr<void> owner, Recorder &recorder) {
    if (!view) throw std::invalid_argument("missing bindless image view");
    return write(abi::kBindlessImageBinding, {{}, view, layout}, std::move(owner), recorder);
}

Bindings::Ref Bindings::sampler(VkSampler handle, std::shared_ptr<void> owner, Recorder &recorder) {
    if (!handle) throw std::invalid_argument("missing bindless sampler");
    return write(abi::kBindlessSamplerBinding, {handle, {}, VK_IMAGE_LAYOUT_UNDEFINED}, std::move(owner), recorder);
}

} // namespace gx2::vk
