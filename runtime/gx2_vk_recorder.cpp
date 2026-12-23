#include "gx2_vk_recorder.h"
#include "gx2_frame_arena.h"
#include "gx2_vk_scale.h"
#include "gx2_frame_stats.h"
#include <cassert>
#include "gx2_shader_abi.h"
#include <SDL3/SDL_timer.h>
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>
#include <map>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>

namespace gx2::vk {
namespace {

constexpr VkImageSubresourceRange color{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
constexpr VkImageSubresourceLayers layer{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
constexpr auto transfer = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
constexpr auto src = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
// Contiguous uploads at or above 64 KiB stream directly into write-combined VRAM chunks
// without a RAM bounce buffer; smaller and piecemeal writes stay batched in RAM.
constexpr size_t kBulkUploadBytes = 64u << 10;

size_t rgba_size(uint32_t pitch, uint32_t height) {
    if (!pitch || !height || size_t(pitch) > std::numeric_limits<size_t>::max() / height / 4)
        throw std::invalid_argument("invalid RGBA8 buffer size");
    return size_t(pitch) * height * 4;
}

struct Chunk {
    Device &device;
    VkBuffer buffer{};
    VmaAllocation memory{};
    uint8_t *mapped{};
    VkDeviceSize size{}, used{};
    VkDeviceAddress address{};
    bool coherent{};
    std::unique_ptr<uint8_t[]> write_combining;

    Chunk(Device &device, VkDeviceSize size, bool read, bool batch_writes = false) : device(device), size(size) {
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = size;
        info.usage = read ? VK_BUFFER_USAGE_TRANSFER_DST_BIT : VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
            VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
        VmaAllocationCreateInfo alloc{};
        alloc.usage = VMA_MEMORY_USAGE_AUTO;
        const bool cached = read || (batch_writes && device.hardware.is_uma);
        if (batch_writes && device.hardware.is_uma) alloc.preferredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        alloc.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                      (cached ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
        VmaAllocationInfo mapping{};
        check(vmaCreateBufferWithAlignment(device.vma(), &info, &alloc, 16, &buffer, &memory, &mapping), "allocate staging buffer");
        mapped = static_cast<uint8_t *>(mapping.pMappedData);
        VkMemoryPropertyFlags properties;
        vmaGetAllocationMemoryProperties(device.vma(),memory,&properties);
        coherent = properties & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        // For uncached mappings, assemble small records in RAM and copy once per submitted chunk.
        if (batch_writes && !(properties & VK_MEMORY_PROPERTY_HOST_CACHED_BIT))
            write_combining.reset(new (std::nothrow) uint8_t[size]);
        if (!read) {
            VkBufferDeviceAddressInfo ai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
            ai.buffer = buffer;
            address = vkGetBufferDeviceAddress(device.logical(), &ai);
        }
    }
    uint8_t *staging() const { return write_combining ? write_combining.get() : mapped; }
    ~Chunk() { vmaDestroyBuffer(device.vma(), buffer, memory); }
};

struct Slice { Chunk &chunk; VkDeviceSize offset; };

void make_host_visible(const Device &device, VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize bytes) {
    VkBufferMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
    barrier.srcStageMask = transfer;
    barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.buffer = buffer;
    barrier.offset = offset;
    barrier.size = bytes;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.bufferMemoryBarrierCount = 1;
    dep.pBufferMemoryBarriers = &barrier;
    device.cmd_pipeline_barrier2(cmd, &dep);
}

} // namespace

struct Recorder::ImmutablePage : Chunk {
    using Chunk::Chunk;
};

TransferBuffer::TransferBuffer(Device &device, VkDeviceSize bytes, VkBufferUsageFlags extra_usage) : device(device), size(bytes) {
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = bytes;
    ci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
               VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | extra_usage;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (extra_usage & VK_BUFFER_USAGE_INDEX_BUFFER_BIT) ai.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    check(vmaCreateBuffer(device.vma(), &ci, &ai, &handle, &allocation, nullptr), "allocate transfer buffer");
}

VkDeviceAddress TransferBuffer::address() const {
    VkBufferDeviceAddressInfo info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    info.buffer = handle;
    return vkGetBufferDeviceAddress(device.logical(),&info);
}

TransferBuffer::~TransferBuffer() { vmaDestroyBuffer(device.vma(), handle, allocation); }

Image::Image(Device &device, VkExtent2D size, VkFormat fmt, VkImage borrowed)
    : device(device), committed(1), handle(borrowed), extent(size), format(fmt), info{{size.width,size.height,1},fmt,0},
      writes(1) {}

Image::Image(Device &device, VkExtent2D size, VkFormat fmt) : Image(device, size, fmt, VkImageUsageFlags{}) {}

Image::Image(Device &device, VkExtent2D size, VkFormat fmt, VkImageUsageFlags extra_usage)
    : Image(device, ImageInfo{{size.width, size.height, 1}, fmt, VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | extra_usage}) {}

Image::Image(Device &device, const ImageInfo &desc)
    : Image(device, VkExtent2D{desc.extent.width, desc.extent.height}, desc.format, VkImage{}) {
    info = desc;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = info.type == VK_IMAGE_VIEW_TYPE_3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    ci.format = format;
    ci.extent = info.extent;
    ci.mipLevels = info.mips;
    ci.arrayLayers = info.layers;
    ci.samples = info.samples;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = info.usage;
    if (info.type == VK_IMAGE_VIEW_TYPE_CUBE || info.type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY)
        ci.flags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    std::array<VkFormat,3> formats{format};
    VkImageFormatListCreateInfo list{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
    list.viewFormatCount = 1;
    if (info.alternate != VK_FORMAT_UNDEFINED && info.alternate != format) formats[list.viewFormatCount++] = info.alternate;
    if (info.block_view != VK_FORMAT_UNDEFINED) {
        ci.flags |= VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT;
        formats[list.viewFormatCount++] = info.block_view;
    }
    if (list.viewFormatCount > 1) {
        list.pViewFormats = formats.data();
        ci.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        ci.pNext = &list;
    }
    VkPhysicalDeviceImageFormatInfo2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2,ci.pNext};
    query.format = ci.format;
    query.type = ci.imageType;
    query.tiling = ci.tiling;
    query.usage = ci.usage;
    query.flags = ci.flags;
    VkImageFormatProperties2 properties{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
    check(vkGetPhysicalDeviceImageFormatProperties2(device.gpu(),&query,&properties),"query guest image format/usage");
    auto fits = [&](const VkImageFormatProperties &limits) {
        return extent.width <= limits.maxExtent.width && extent.height <= limits.maxExtent.height &&
               info.extent.depth <= limits.maxExtent.depth && info.mips <= limits.maxMipLevels &&
               info.layers <= limits.maxArrayLayers && (limits.sampleCounts & ci.samples);
    };
    if (!extent.width || !extent.height || !info.extent.depth || !info.mips || !info.layers ||
        !fits(properties.imageFormatProperties))
        throw std::invalid_argument("unsupported guest image dimensions or sample count");
    // On ANV each compressed color target can add a private buffer to every queue submission.
    if (device.linear_small_targets && (ci.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) &&
        info.type == VK_IMAGE_VIEW_TYPE_2D && info.samples == VK_SAMPLE_COUNT_1_BIT &&
        info.layers == 1 && info.block_view == VK_FORMAT_UNDEFINED && uint64_t(extent.width) * extent.height <= 128 * 128) {
        auto same_features = [&](VkFormat fmt) {
            VkFormatProperties caps;
            vkGetPhysicalDeviceFormatProperties(device.gpu(), fmt, &caps);
            return (caps.linearTilingFeatures & caps.optimalTilingFeatures) == caps.optimalTilingFeatures;
        };
        query.tiling = VK_IMAGE_TILING_LINEAR;
        if (std::all_of(formats.begin(), formats.begin() + list.viewFormatCount, same_features) &&
            vkGetPhysicalDeviceImageFormatProperties2(device.gpu(),&query,&properties) == VK_SUCCESS &&
            fits(properties.imageFormatProperties))
            ci.tiling = VK_IMAGE_TILING_LINEAR;
    }
    committed.resize(size_t(info.mips) * info.layers);
    writes.resize(committed.size());
    VmaAllocationCreateInfo alloc{};
    alloc.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    // Turnip copies through the mapping its memory had when the image was bound, and forgets the image when
    // that memory is unmapped. Buffers share the block, so the image holds a mapping of its own.
    if (device.hardware.is_uma && (info.usage & VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT))
        alloc.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                      VMA_ALLOCATION_CREATE_HOST_ACCESS_ALLOW_TRANSFER_INSTEAD_BIT;
    VkResult result = vmaCreateImage(device.vma(), &ci, &alloc, &handle, &memory, nullptr);
    if (ci.tiling == VK_IMAGE_TILING_LINEAR && (result == VK_ERROR_OUT_OF_DEVICE_MEMORY ||
        result == VK_ERROR_FORMAT_NOT_SUPPORTED || result == VK_ERROR_FEATURE_NOT_PRESENT)) {
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        result = vmaCreateImage(device.vma(), &ci, &alloc, &handle, &memory, nullptr);
    }
    check(result, "allocate guest image");
    view = subview(format, info.type, {info.aspects, 0, info.mips, 0, info.layers}, 0, 0x00010203u, &primary_slots);
}

Bindings::Handle &Image::ViewSlots::for_layout(VkImageLayout layout) {
    switch (layout) {
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL: return read;
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL: return depth;
    case VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT: return feedback;
    case VK_IMAGE_LAYOUT_GENERAL: return general;
    default: throw std::invalid_argument("unsupported sampled image layout");
    }
}

VkImageView Image::subview(VkFormat fmt, VkImageViewType type, VkImageSubresourceRange range,
                           VkImageUsageFlags usage, uint32_t swizzle, ViewSlots **slots) {
    if (view && swizzle == 0x00010203u && (!usage || usage == info.usage) && fmt == format && type == info.type &&
        range.aspectMask == info.aspects && !range.baseMipLevel && range.levelCount == info.mips &&
        !range.baseArrayLayer && range.layerCount == info.layers) {
        if (slots) *slots = primary_slots;
        return view;
    }
    std::lock_guard guard(lock);
    const ViewKey key{fmt, type, range.aspectMask, range.baseMipLevel, range.levelCount, range.baseArrayLayer,
                      range.layerCount, usage, swizzle};
    for (auto &v : views)
        if (v.key == key) {
            if (slots) *slots = &v.slots;
            return v.handle;
        }
    VkImageView result{};
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = handle;
    vi.viewType = type;
    vi.format = fmt;
    vi.subresourceRange = range;
    if (swizzle != 0x00010203u) {
        static constexpr VkComponentSwizzle kSwz[6] = {
            VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G, VK_COMPONENT_SWIZZLE_B,
            VK_COMPONENT_SWIZZLE_A, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ONE};
        vi.components = {kSwz[(swizzle >> 24) & 7u], kSwz[(swizzle >> 16) & 7u],
                         kSwz[(swizzle >> 8) & 7u], kSwz[swizzle & 7u]};
    }
    VkImageViewUsageCreateInfo restricted{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    if (usage) {
        restricted.usage = usage;
        vi.pNext = &restricted;
    }
    check(vkCreateImageView(device.logical(), &vi, nullptr, &result), "create guest image view");
    auto &v = views.emplace_back(key, result);
    if (slots) *slots = &v.slots;
    return result;
}

void Image::initialize_clear(const VkClearValue &value, size_t discard) {
    for (size_t i = 0; i < committed.size(); ++i) {
        if (i == discard) continue;
        committed[i].clear_aspects = info.aspects;
        committed[i].clear = value;
        ++writes[i];
    }
}

Image::~Image() {
    for (auto &v : views) {
        for (auto *slot : {&v.slots.read, &v.slots.depth, &v.slots.feedback, &v.slots.general})
            if (slot->index() != Bindings::kInvalidSlot) device.descriptors().release_image_slot(*slot);
        vkDestroyImageView(device.logical(), v.handle, nullptr);
    }
    if (memory) vmaDestroyImage(device.vma(), handle, memory);
}

struct Recorder::Slot {
    Device &device;
    VkCommandPool pool{};
    VkCommandBuffer commands{};
    VkSemaphore acquired{};
    VkQueryPool timestamps{};
    std::unique_ptr<Chunk> timing_results;
    bool timing_recorded{};
    uint64_t submitted{};
    struct Use { Image::State state; bool changed{}, loaded{}; };
    struct SlotImage {
        ImagePtr image;
        explicit SlotImage(const ImagePtr &owner) : image(owner) { ++image->active_slots; }
        ~SlotImage() { if (image) --image->active_slots; }
        SlotImage(SlotImage &&) noexcept = default;
        SlotImage(const SlotImage &) = delete;
        SlotImage &operator=(const SlotImage &) = delete;
        Use single{};
        std::span<Use> states;
        bool dirty{};
        Use &load(FrameArena &arena, size_t idx) {
            const size_t total = image->committed.size();
            if (total > 1 && states.empty()) states = arena.span<Use>(total);
            auto &use = total == 1 ? single : states[idx];
            if (!use.loaded) {
                std::lock_guard guard(image->lock);
                use.state = image->committed[idx];
                use.loaded = true;
            }
            return use;
        }
    };
    FrameArena arena;
    FlatMap<Image *,SlotImage> images;
    struct ScaleBackup {
        ImagePtr native;
        std::shared_ptr<ScaledCopy> copy;
        std::span<uint64_t> writes, synced;
        std::span<uint8_t> newer;
        bool pending{};
    };
    std::vector<ScaleBackup> scaled;
    std::vector<std::shared_ptr<void>> resources;
    FlatSet<const void *> retained;
    std::vector<VkImageMemoryBarrier2> pending_barriers;
    bool graphics_bindless_bound{};
    bool compute_bindless_bound{};
    std::shared_ptr<uint64_t> receipt;
    Bindings::Batches descriptors;
    std::vector<std::unique_ptr<Chunk>> uploads, bulk_uploads, downloads;
    size_t upload_cursor{}, bulk_upload_cursor{};
    explicit Slot(Device &device) : device(device) {
        images.reserve(32);
        resources.reserve(32);
        retained.reserve(32);
        pending_barriers.reserve(16);
        scaled.reserve(8);
    }
    void release_resources() {
        resources.clear();
        retained.clear();
        images.clear();
        arena.reset();
    }
    void init(bool want_timings) {
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.queueFamilyIndex = device.family;
        pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        check(vkCreateCommandPool(device.logical(), &pi, nullptr, &pool), "create command pool");
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        check(vkAllocateCommandBuffers(device.logical(), &ai, &commands), "allocate command buffer");
        if (want_timings && device.timestamp_bits) init_timings();
    }
    void init_timings() {
        if (timestamps || !device.timestamp_bits) return;
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = 2;
        check(vkCreateQueryPool(device.logical(), &qi, nullptr, &timestamps), "create command timestamps");
        timing_results = std::make_unique<Chunk>(device, 2 * sizeof(uint64_t), true);
    }
    ~Slot() {
        if (pool) vkDestroyCommandPool(device.logical(), pool, nullptr);
        if (timestamps) vkDestroyQueryPool(device.logical(), timestamps, nullptr);
        if (acquired) vkDestroySemaphore(device.logical(), acquired, nullptr);
    }
    Slice allocate(size_t bytes, bool read, VkDeviceSize alignment = 0, bool batch_writes = true) {
        const bool bulk = !read && !batch_writes && !device.hardware.is_uma;
        auto &chunks = read ? downloads : bulk ? bulk_uploads : uploads;
        size_t *cursor = read ? nullptr : bulk ? &bulk_upload_cursor : &upload_cursor;
        if (!alignment) alignment = std::max<VkDeviceSize>(16, device.properties.limits.optimalBufferCopyOffsetAlignment);
        for (size_t n = cursor ? *cursor : 0; n < chunks.size(); ++n) {
            auto &chunk = chunks[n];
            const auto offset = (chunk->used + alignment - 1) & ~(alignment - 1);
            if (offset <= chunk->size && chunk->size - offset >= bytes) {
                if (cursor) *cursor = n;
                chunk->used = offset + bytes;
                return {*chunk, offset};
            }
        }
        auto &chunk = chunks.emplace_back(std::make_unique<Chunk>(device, std::max<size_t>(1 << 20, bytes), read, !read && !bulk));
        if (cursor) *cursor = chunks.size() - 1;
        chunk->used = bytes;
        return {*chunk, 0};
    }
};

Recorder::Recorder(Device &device)
    : device(device), owner(std::this_thread::get_id()),
      desc_image_epoch(device.descriptors().capacity.images),
      desc_sampler_epoch(device.descriptors().capacity.samplers) {
    slot_draw[0].resize(desc_image_epoch.size());
    slot_draw[1].resize(desc_sampler_epoch.size());
    used_slots.reserve(desc_image_epoch.size() + desc_sampler_epoch.size());
    for (auto &frame : frames) {
        frame = std::make_unique<Slot>(device);
        frame->init(collect_timings);
    }
}

void Recorder::enable_timings() {
    if (collect_timings) return;
    collect_timings = true;
    for (auto &slot : frames) slot->init_timings();
    for (auto &[thread, state] : parked)
        for (auto &slot : state.first) slot->init_timings();
}

Recorder::~Recorder() {
    device.descriptors().finish_slots(*this,0);
    uint64_t last = 0;
    for (auto &slot : frames) last = std::max(last, slot->submitted);
    for (auto &[thread, state] : parked)
        for (auto &slot : state.first) last = std::max(last, slot->submitted);
    try { device.wait(last); }
    catch (...) { device.idle(); }
    device.descriptors().collect(last);
}

void Recorder::harvest_timing(Slot &slot) {
    if (!slot.timestamps || !slot.submitted || !slot.timing_recorded) return;
    uint64_t ticks[2];
    check(vmaInvalidateAllocation(device.vma(), slot.timing_results->memory, 0, sizeof(ticks)), "invalidate timestamps");
    std::memcpy(ticks, slot.timing_results->mapped, sizeof(ticks));
    auto mask = UINT64_MAX >> (64 - device.timestamp_bits);
    const double ms = ((ticks[1] - ticks[0]) & mask) * double(device.properties.limits.timestampPeriod) / 1e6;
    last_timing = Timing{slot.submitted, ms};
    activity.gpu_ms += ms;
    ++activity.gpu_batches;
    slot.timing_recorded = false;
}

void Recorder::reclaim_completed(uint64_t completed) {
    if (!completed) return;
    for (size_t i = 0; i < frames.size(); ++i) {
        if (prepared && i == index) continue;
        auto &slot = *frames[i];
        if (slot.submitted && slot.submitted <= completed) {
            harvest_timing(slot);
            slot.release_resources();
        }
    }
}

Recorder::Activity Recorder::take_activity() {
    if (collect_timings) {
        const auto completed = device.completed();
        reclaim_completed(completed);
        for (auto &[thread,state] : parked)
            for (auto &slot : state.first)
                if (slot->submitted <= completed) harvest_timing(*slot);
    }
    return std::exchange(activity, {});
}

uint64_t Recorder::finish(bool wait) {
    if (wait && before_wait && before_wait()) return last_submission;
    if (recording) submit();
    if (wait) wait_for(last_submission,activity.wait_ns);
    return last_submission;
}

// Other guest threads keep running while this one waits for the GPU.
static void wait_unlocked(Device &device, uint64_t value) {
    if (device.completed() >= value) return;
    const auto hooks = sched_lock_hooks();
    const bool had = hooks.unlock_raw ? hooks.unlock_raw() : false;
    try {
        device.wait(value);
    } catch (...) {
        if (had && hooks.relock_raw) hooks.relock_raw(true);
        throw;
    }
    if (had && hooks.relock_raw) hooks.relock_raw(true);
}

void Recorder::wait_for(uint64_t value, uint64_t &elapsed_ns) {
    if (!value) return;
    const uint64_t start = profile || frame_stats.enabled.load(std::memory_order_relaxed) ? SDL_GetTicksNS() : 0;
    wait_unlocked(device, value);
    reclaim_completed(value);
    if (start) elapsed_ns += SDL_GetTicksNS()-start;
}

void Recorder::enter_guest_thread(const std::function<void()> &finish) {
    const auto thread = std::this_thread::get_id();
    if (owner == thread) return;
    auto it = parked.find(thread);
    Slots fresh;
    if (it == parked.end()) {
        for (auto &slot : fresh) {
            slot = std::make_unique<Slot>(device);
            slot->init(collect_timings);
        }
    }
    auto previous = owner;
    owner = thread;
    try {
        finish();
        if (recording) submit();
    } catch (...) {
        owner = previous;
        throw;
    }
    auto &old = parked[previous];
    old = {std::move(frames), index};
    if (it != parked.end()) {
        frames = std::move(it->second.first);
        index = it->second.second;
        parked.erase(it);
    } else {
        frames = std::move(fresh);
        index = 0;
    }
}

void Recorder::preserve_scaled(const ImagePtr &image) {
    auto &slot = prepare();
    auto &saved = slot.scaled;
    if (std::ranges::find(saved,image,&Slot::ScaleBackup::native) != saved.end()) return;
    // The images themselves stay unchanged until submission. Only their bookkeeping needs rollback.
    auto backup = [&]<class T>(const std::vector<T> &values) {
        auto data = slot.arena.span<T>(values.size());
        std::ranges::copy(values,data.begin());
        return data;
    };
    Slot::ScaleBackup state{image,image->scaled,backup(image->writes)};
    if (state.copy) {
        state.synced = backup(state.copy->synced);
        state.newer = backup(state.copy->newer);
        state.pending = state.copy->pending;
    }
    saved.push_back(std::move(state));
}

void Recorder::discard() noexcept {
    device.descriptors().finish_slots(*this,0);
    if (prepared) {
        recording = prepared = false;
        for (auto &saved : frames[index]->scaled) {
            if (saved.copy) {
                std::ranges::copy(saved.synced,saved.copy->synced.begin());
                std::ranges::copy(saved.newer,saved.copy->newer.begin());
                saved.copy->pending = saved.pending;
            }
            saved.native->scaled = std::move(saved.copy);
            std::ranges::copy(saved.writes,saved.native->writes.begin());
        }
        frames[index]->scaled.clear();
        // TexelPipe recognizes discarded work when only its ring ranges own a zero receipt.
        if (frames[index]->receipt) std::erase(receipts,frames[index]->receipt);
        frames[index]->receipt.reset();
        frames[index]->descriptors.clear();
        frames[index]->pending_barriers.clear();
        frames[index]->release_resources();
        ++gfx_state_epoch;
        if (discard_draws) discard_draws();
        if (finish_resources) finish_resources(false);
    }
}

Recorder::Slot &Recorder::prepare() {
    if (owner != std::this_thread::get_id()) throw std::logic_error("Vulkan recorder used on another thread");
    // Reuse completed upload storage before growing into another slot of the recording ring.
    if (!prepared && last_submission && !frames[index]->submitted) {
        const auto completed = device.completed();
        for (size_t i = 0; i < frames.size(); ++i) {
            if (frames[i]->submitted && frames[i]->submitted <= completed &&
                (!frames[i]->uploads.empty() || !frames[i]->bulk_uploads.empty())) {
                index = i;
                break;
            }
        }
    }
    Slot &slot = *frames[index];
    if (!prepared) {
        wait_for(slot.submitted,activity.wait_ns);
        if (slot.submitted) device.descriptors().collect(slot.submitted);
        harvest_timing(slot);
        check(vkResetCommandPool(device.logical(), slot.pool, 0), "reset command pool");
        slot.submitted = 0;
        slot.release_resources();
        slot.pending_barriers.clear();
        slot.graphics_bindless_bound = false;
        slot.compute_bindless_bound = false;
        slot.descriptors.clear();
        for (auto &chunk : slot.uploads) chunk->used = 0;
        slot.upload_cursor = 0;
        for (auto &chunk : slot.bulk_uploads) chunk->used = 0;
        slot.bulk_upload_cursor = 0;
        for (auto &chunk : slot.downloads) chunk->used = 0;
        if (!++desc_epoch) {
            std::ranges::fill(desc_image_epoch, 0);
            std::ranges::fill(desc_sampler_epoch, 0);
            ++desc_epoch;
        }
        ++gfx_state_epoch;
        prepared = true;
    }
    return slot;
}

Recorder::Slot &Recorder::begin() {
    auto &slot = prepare();
    if (!recording) {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(slot.commands, &bi), "begin commands");
        if (slot.timestamps) {
            vkCmdResetQueryPool(slot.commands, slot.timestamps, 0, 2);
            device.cmd_write_timestamp2(slot.commands, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, slot.timestamps, 0);
            slot.timing_recorded = true;
        }
        recording = true;
    }
    return slot;
}

void Recorder::validate(const ImagePtr &image) const {
    if (!image || &image->device != &device) throw std::invalid_argument("invalid Vulkan image owner");
}

bool Recorder::transition(const ImagePtr &image, VkImageLayout layout, VkPipelineStageFlags2 stage,
                          VkAccessFlags2 access, VkImageMemoryBarrier2 &barrier, uint32_t mip, uint32_t layer_index) {
    Slot &slot = begin();
    auto &entry = slot.images.try_emplace(image.get(),image).first->second;
    const size_t idx = size_t(layer_index) * image->info.mips + mip;
    auto &use = entry.load(slot.arena, idx);
    const auto clear = use.state.clear_aspects;
    // Track read stages/accesses without over-scoping to ALL_COMMANDS / MEMORY_READ.
    // On the first read after a write, make the write available and visible to the exact consumer
    // stage/access, recording avail_stage. A later read by another stage in the same layout emits a
    // layout-preserving visibility barrier chaining off avail_stage with srcAccessMask = 0.
    constexpr VkAccessFlags2 reads = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT |
        VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT | VK_ACCESS_2_MEMORY_READ_BIT;
    auto expand_stages = [](VkPipelineStageFlags2 s) {
        if (s & VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT)
            s |= VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_BLIT_BIT |
                 VK_PIPELINE_STAGE_2_RESOLVE_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT;
        return s;
    };
    const bool read = access && !(access & ~reads);
    if (access && !read) {
        if (image->scaled) [[unlikely]] preserve_scaled(image);
        ++image->writes[idx];
    }
    const bool prev_read = use.state.access && !(use.state.access & ~reads);
    if (use.state.layout == layout && read && prev_read && !clear) {
        const bool stage_new = (stage & ~expand_stages(use.state.stage)) != 0;
        const bool access_new = (access & ~use.state.access) != 0;
        if (!stage_new && !access_new) return false;
        barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        barrier.srcStageMask = use.state.avail_stage ? use.state.avail_stage : use.state.stage;
        barrier.srcAccessMask = 0;
        barrier.dstStageMask = stage;
        barrier.dstAccessMask = access;
        barrier.oldLayout = layout;
        barrier.newLayout = layout;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image->handle;
        barrier.subresourceRange = {image->info.aspects, mip, 1, layer_index, 1};
        use.state.stage |= stage;
        use.state.access |= access;
        use.changed = true;
        entry.dirty = true;
        return true;
    }
    barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    barrier.srcStageMask = use.state.stage;
    barrier.srcAccessMask = use.state.access & ~reads;
    barrier.dstStageMask = stage;
    barrier.dstAccessMask = access;
    barrier.oldLayout = use.state.layout;
    barrier.newLayout = layout;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image->handle;
    barrier.subresourceRange = {image->info.aspects, mip, 1, layer_index, 1};
    if (clear) {
        flush_barriers();
        auto prepare = barrier;
        prepare.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        prepare.dstStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
        prepare.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = 1;
        dep.pImageMemoryBarriers = &prepare;
        device.cmd_pipeline_barrier2(slot.commands, &dep);
        auto range = prepare.subresourceRange;
        range.aspectMask = clear;
        if (clear & VK_IMAGE_ASPECT_COLOR_BIT)
            vkCmdClearColorImage(slot.commands, image->handle, prepare.newLayout, &use.state.clear.color, 1, &range);
        else
            vkCmdClearDepthStencilImage(slot.commands, image->handle, prepare.newLayout, &use.state.clear.depthStencil, 1, &range);
        barrier.oldLayout = prepare.newLayout;
        barrier.srcStageMask = prepare.dstStageMask;
        barrier.srcAccessMask = prepare.dstAccessMask;
    }
    use.state = {.layout = layout, .stage = stage, .access = access, .avail_stage = stage};
    use.changed = true;
    entry.dirty = true;
    return true;
}

void Recorder::use(const ImagePtr &image, VkImageLayout layout, VkPipelineStageFlags2 stage, VkAccessFlags2 access) {
    if (image->scaled) [[unlikely]] settle_scaled(*this, image);
    VkImageMemoryBarrier2 barrier;
    if (!transition(image, layout, stage, access, barrier)) return;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers = &barrier;
    device.cmd_pipeline_barrier2(begin().commands, &dep);
}

void Recorder::transfer_pair(const ImagePtr &from, const ImagePtr &to) {
    if (from->scaled) [[unlikely]] settle_scaled(*this, from);
    if (to->scaled) [[unlikely]] settle_scaled(*this, to);
    std::array<VkImageMemoryBarrier2, 2> barriers;
    unsigned count = transition(from, src, transfer, VK_ACCESS_2_TRANSFER_READ_BIT, barriers[0]);
    count += transition(to, dst, transfer, VK_ACCESS_2_TRANSFER_WRITE_BIT, barriers[count]);
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = count;
    dep.pImageMemoryBarriers = barriers.data();
    device.cmd_pipeline_barrier2(begin().commands, &dep);
}

void Recorder::clear(const ImagePtr &image, const std::array<float, 4> &rgba) try {
    validate(image);
    use(image, dst, transfer, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkClearColorValue value{};
    std::ranges::copy(rgba, value.float32);
    vkCmdClearColorImage(begin().commands, image->handle, dst, &value, 1, &color);
} catch (const Error &) {
    discard();
    throw;
}

static void validate_range(const ImageInfo &i, VkImageSubresourceRange range) {
    if (!range.aspectMask || (range.aspectMask & ~i.aspects) || !range.levelCount || !range.layerCount ||
        range.baseMipLevel >= i.mips || range.levelCount > i.mips - range.baseMipLevel ||
        range.baseArrayLayer >= i.layers || range.layerCount > i.layers - range.baseArrayLayer)
        throw std::invalid_argument("invalid guest image subresource range");
}

void Recorder::clear_image(const ImagePtr &image, VkImageSubresourceRange range, const VkClearValue &value) try {
    validate(image);
    validate_range(image->info, range);
    if (image->scaled) {
        settle_scaled(*this, image);
        preserve_scaled(image);
    }
    auto &slot = begin();
    auto &entry = slot.images.try_emplace(image.get(),image).first->second;
    for (uint32_t n = 0; n < range.layerCount; ++n) {
        for (uint32_t m = 0; m < range.levelCount; ++m) {
            const size_t idx = size_t(range.baseArrayLayer + n) * image->info.mips + range.baseMipLevel + m;
            auto &use = entry.load(slot.arena, idx);
            auto &clear = use.state.clear;
            if (range.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) clear.color = value.color;
            if (range.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) clear.depthStencil.depth = value.depthStencil.depth;
            if (range.aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) clear.depthStencil.stencil = value.depthStencil.stencil;
            use.state.clear_aspects |= range.aspectMask;
            use.changed = entry.dirty = true;
            ++image->writes[idx];
        }
    }
} catch (const Error &) {
    discard();
    throw;
}

void Recorder::discard_plane(const ImagePtr &image, uint32_t mip, uint32_t layer) try {
    validate(image);
    validate_range(image->info, {image->info.aspects, mip, 1, layer, 1});
    const size_t idx = size_t(layer) * image->info.mips + mip;
    if (image->scaled) {
        preserve_scaled(image);
        image->scaled->newer[idx] = 0;
    }
    auto &slot = begin();
    auto &entry = slot.images.try_emplace(image.get(),image).first->second;
    auto &use = entry.load(slot.arena, idx);
    // Discard contents, but still order the next access after previous users.
    use.state.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    use.state.clear_aspects = 0;
    use.changed = entry.dirty = true;
    ++image->writes[idx];
} catch (const Error &) {
    discard();
    throw;
}

std::optional<VkClearValue> Recorder::pending_clear(const ImagePtr &image, uint32_t mip, uint32_t layer) try {
    validate(image);
    validate_range(image->info, {image->info.aspects, mip, 1, layer, 1});
    auto &slot = begin();
    auto &entry = slot.images.try_emplace(image.get(),image).first->second;
    const auto &state = entry.load(slot.arena, size_t(layer) * image->info.mips + mip).state;
    if (state.clear_aspects == image->info.aspects) return state.clear;
    return {};
} catch (const Error &) {
    discard();
    throw;
}

void Recorder::queue_attachment(const ImagePtr &image, VkImageSubresourceRange range, VkExtent2D area,
                                VkFormat format, VkRenderingAttachmentInfo &attachment,
                                VkRenderingAttachmentInfo *stencil, VkPipelineStageFlags2 feedback) try {
    validate(image);
    validate_range(image->info, range);
    assert(range.levelCount == 1 && range.layerCount == 1 && range.aspectMask == image->info.aspects);
    if (image->scaled) settle_scaled(*this, image);
    auto &slot = begin();
    auto &entry = slot.images.try_emplace(image.get(),image).first->second;
    const auto mip = range.baseMipLevel;
    auto &state = entry.load(slot.arena, size_t(range.baseArrayLayer) * image->info.mips + mip).state;
    const bool color = range.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT;
    const bool full = area.width == std::max(1u, image->extent.width >> mip) &&
                      area.height == std::max(1u, image->extent.height >> mip);
    // Transfer clears interpret floats in the base format. Only the RGB endpoints are invariant under sRGB.
    const auto compatible = [&] {
        if (format == image->format) return true;
        if (!color || !((format == VK_FORMAT_R8G8B8A8_SRGB && image->format == VK_FORMAT_R8G8B8A8_UNORM) ||
                        (format == VK_FORMAT_R8G8B8A8_UNORM && image->format == VK_FORMAT_R8G8B8A8_SRGB)))
            return false;
        for (unsigned i = 0; i < 3; ++i) {
            const auto c = state.clear.color.float32[i];
            if (c != 0.f && c != 1.f) return false;
        }
        return true;
    };
    // Feedback shaders must see the clear before the rendering scope starts.
    const bool absorb = state.clear_aspects && full && !feedback && compatible();
    const auto load = [&](VkRenderingAttachmentInfo &a, VkImageAspectFlagBits aspect) {
        if (absorb && (state.clear_aspects & aspect)) {
            a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            a.clearValue = state.clear;
            if (a.storeOp == VK_ATTACHMENT_STORE_OP_NONE) a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        } else if (state.layout == VK_IMAGE_LAYOUT_UNDEFINED && !(state.clear_aspects & aspect)) {
            a.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        } else {
            a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        }
    };
    load(attachment, color ? VK_IMAGE_ASPECT_COLOR_BIT : VK_IMAGE_ASPECT_DEPTH_BIT);
    if (stencil) load(*stencil, VK_IMAGE_ASPECT_STENCIL_BIT);
    if (absorb) {
        if (state.clear_aspects == range.aspectMask) state.layout = VK_IMAGE_LAYOUT_UNDEFINED;
        state.clear_aspects = 0;
    }
    if (color) {
        attachment.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        return queue_image_access(image, range, attachment.imageLayout, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                  VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    }
    const auto read_only = [](const VkRenderingAttachmentInfo &a) {
        return a.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD && a.storeOp == VK_ATTACHMENT_STORE_OP_NONE;
    };
    const bool depth_write = !read_only(attachment), stencil_write = stencil && !read_only(*stencil);
    const bool writes = depth_write || stencil_write;
    if (feedback) attachment.imageLayout = VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT;
    else if (!writes) attachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    else if (!depth_write) attachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL;
    else if (stencil && !stencil_write) attachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_STENCIL_READ_ONLY_OPTIMAL;
    else attachment.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    if (stencil) stencil->imageLayout = attachment.imageLayout;
    queue_image_access(image, range, attachment.imageLayout,
        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | feedback,
        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | (writes ? VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : 0) |
        (feedback ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT : 0));
} catch (const Error &) {
    discard();
    throw;
}

void Recorder::upload(const ImagePtr &image, std::span<const uint8_t> rgba, uint32_t pitch_pixels) try {
    validate(image);
    if (image->format != VK_FORMAT_R8G8B8A8_UNORM || pitch_pixels < image->extent.width)
        throw std::invalid_argument("invalid RGBA upload format or pitch");
    size_t bytes = rgba_size(pitch_pixels, image->extent.height) - size_t(pitch_pixels - image->extent.width) * 4;
    if (rgba.size() < bytes) throw std::invalid_argument("short RGBA upload");
    auto [chunk, offset] = begin().allocate(bytes, false, 0, bytes < kBulkUploadBytes);
    std::memcpy(chunk.staging() + offset, rgba.data(), bytes);
    use(image, dst, transfer, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkBufferImageCopy region{};
    region.bufferOffset = offset;
    region.bufferRowLength = pitch_pixels;
    region.imageSubresource = layer;
    region.imageExtent = {image->extent.width, image->extent.height, 1};
    vkCmdCopyBufferToImage(begin().commands, chunk.buffer, image->handle, dst, 1, &region);
} catch (const Error &) {
    discard();
    throw;
}

void Recorder::copy(const ImagePtr &from, const ImagePtr &to) try {
    validate(from);
    validate(to);
    if (from == to || from->extent.width != to->extent.width || from->extent.height != to->extent.height)
        throw std::invalid_argument("incompatible scan copy");
    if (from->format != to->format &&
        !(from->format == VK_FORMAT_R8G8B8A8_UNORM && to->format == VK_FORMAT_R8G8B8A8_SRGB) &&
        !(from->format == VK_FORMAT_B8G8R8A8_UNORM && to->format == VK_FORMAT_B8G8R8A8_SRGB))
        throw std::invalid_argument("incompatible scan copy formats");
    transfer_pair(from, to);
    VkImageCopy region{};
    region.srcSubresource = region.dstSubresource = layer;
    region.extent = {from->extent.width, from->extent.height, 1};
    vkCmdCopyImage(begin().commands, from->handle, src, to->handle, dst, 1, &region);
} catch (const Error &) {
    discard();
    throw;
}

void Recorder::resolve_color(const ImagePtr &from, const ImagePtr &to, VkExtent2D size, uint32_t layers) {
    validate(from);
    validate(to);
    if (from->format != to->format || from->info.samples == VK_SAMPLE_COUNT_1_BIT ||
        to->info.samples != VK_SAMPLE_COUNT_1_BIT || !size.width || !size.height ||
        size.width > std::min(from->extent.width,to->extent.width) ||
        size.height > std::min(from->extent.height,to->extent.height))
        throw std::invalid_argument("incompatible color resolve");
    VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,layers};
    queue_image_access(from,range,src,VK_PIPELINE_STAGE_2_RESOLVE_BIT,VK_ACCESS_2_TRANSFER_READ_BIT);
    image_access(to,range,dst,VK_PIPELINE_STAGE_2_RESOLVE_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkImageSubresourceLayers sub{VK_IMAGE_ASPECT_COLOR_BIT,0,0,layers};
    VkImageResolve region{sub,{},sub,{},{size.width,size.height,1}};
    vkCmdResolveImage(commands(),from->handle,src,to->handle,dst,1,&region);
}

void Recorder::blit(const ImagePtr &from, const ImagePtr &to, VkRect2D rect, VkFilter filter) try {
    validate(from);
    validate(to);
    if (!rect.extent.width || !rect.extent.height) return;
    if (from == to || rect.offset.x < 0 || rect.offset.y < 0 ||
        uint64_t(rect.offset.x) + rect.extent.width > to->extent.width ||
        uint64_t(rect.offset.y) + rect.extent.height > to->extent.height) throw std::invalid_argument("invalid scan blit");
    transfer_pair(from, to);
    VkImageBlit region{};
    region.srcSubresource = region.dstSubresource = layer;
    region.srcOffsets[1] = {int32_t(from->extent.width), int32_t(from->extent.height), 1};
    region.dstOffsets[0] = {rect.offset.x, rect.offset.y, 0};
    region.dstOffsets[1] = {rect.offset.x + int32_t(rect.extent.width), rect.offset.y + int32_t(rect.extent.height), 1};
    vkCmdBlitImage(begin().commands, from->handle, src, to->handle, dst, 1, &region, filter);
} catch (const Error &) {
    discard();
    throw;
}

const char *readback_reason_name(ReadbackReason reason) {
    switch (reason) {
    case ReadbackReason::Export: return "export";
    case ReadbackReason::ProcessSave: return "process_save";
    case ReadbackReason::StreamAlias: return "stream_alias";
    case ReadbackReason::StreamOut: return "stream_out";
    case ReadbackReason::ForegroundScan: return "foreground_scan";
    case ReadbackReason::Capture: return "capture";
    case ReadbackReason::ReadImage: return "read_image";
    case ReadbackReason::UiPixels: return "ui_pixels";
    case ReadbackReason::CopyDepth: return "copy_depth";
    case ReadbackReason::Reinterpret: return "reinterpret";
    case ReadbackReason::ReloadReconciled: return "reload_reconciled";
    case ReadbackReason::Internal: return "internal";
    }
    return "internal";
}

ReadbackReason readback_reason_from(const char *label) {
    static constexpr std::pair<std::string_view, ReadbackReason> labels[] = {
        {"store_surface", ReadbackReason::Export},
        {"store_surfaces", ReadbackReason::ProcessSave},
        {"stream_alias", ReadbackReason::StreamAlias},
        {"copy_depth", ReadbackReason::CopyDepth},
        {"copy_depth_stencil", ReadbackReason::CopyDepth},
        {"copy_depth_preserve", ReadbackReason::CopyDepth},
        {"reinterpret", ReadbackReason::Reinterpret},
        {"reload_reconciled", ReadbackReason::ReloadReconciled},
    };
    if (!label) return ReadbackReason::Internal;
    for (const auto &[name, reason] : labels)
        if (name == label) return reason;
    return ReadbackReason::Internal;
}

static thread_local const NoReadbackScope *active_no_readback{};

NoReadbackScope::NoReadbackScope(std::span<const ReadbackReason> allowed)
    : outer(active_no_readback), allowed(allowed) {
    active_no_readback = this;
}

NoReadbackScope::~NoReadbackScope() { active_no_readback = outer; }

void NoReadbackScope::check(ReadbackReason reason) {
    const auto *scope = active_no_readback;
    if (!scope || std::ranges::find(scope->allowed, reason) != scope->allowed.end()) return;
    const char *strict = std::getenv("RECOMP_VK_READBACK_STRICT");
    if (strict && std::strcmp(strict,"1") == 0)
        throw std::logic_error(std::string("readback inside NoReadbackScope: ") + readback_reason_name(reason));
    static std::array<std::atomic<bool>, readback_reason_count> logged{};
    if (!logged[size_t(reason)].exchange(true,std::memory_order_relaxed))
        std::fprintf(stderr,"Vulkan warning: readback inside NoReadbackScope reason=%s\n",readback_reason_name(reason));
}

std::vector<uint8_t> Recorder::readback(const ImagePtr &image, ReadbackReason reason) {
    validate(image);
    if (image->format != VK_FORMAT_R8G8B8A8_UNORM) throw std::invalid_argument("expected RGBA8 capture");
    return readback_plane(image,VK_IMAGE_ASPECT_COLOR_BIT,0,0,4,reason);
}

std::vector<uint8_t> Recorder::readback(const ImagePtr &image, const char *label) {
    validate(image);
    if (image->format != VK_FORMAT_R8G8B8A8_UNORM) throw std::invalid_argument("expected RGBA8 capture");
    return readback_plane(image,VK_IMAGE_ASPECT_COLOR_BIT,0,0,4,readback_reason_from(label),label ? label : "readback");
}

struct ReadbackBuffer {
    Chunk chunk;
    ReadbackBuffer(Device &device, size_t bytes) : chunk(device, bytes, true) {}
};

PendingReadback::PendingReadback(Device &device, std::shared_ptr<ReadbackBuffer> buffer, uint64_t submission, size_t bytes)
    : device(device), buffer(std::move(buffer)), submission(submission), bytes(bytes) {}

PendingReadback::~PendingReadback() = default;

bool PendingReadback::ready() const { return device.completed() >= submission; }

std::vector<uint8_t> PendingReadback::take() {
    wait_unlocked(device, submission);
    auto &chunk = buffer->chunk;
    check(vmaInvalidateAllocation(device.vma(), chunk.memory, 0, bytes), "invalidate readback");
    return {chunk.mapped, chunk.mapped + bytes};
}

std::shared_ptr<PendingReadback> Recorder::readback_async(const ImagePtr &image, ReadbackReason reason) try {
    validate(image);
    NoReadbackScope::check(reason);
    if (image->format != VK_FORMAT_R8G8B8A8_UNORM || image->info.samples != VK_SAMPLE_COUNT_1_BIT ||
        image->info.type == VK_IMAGE_VIEW_TYPE_3D) throw std::invalid_argument("expected RGBA8 capture");
    if (drain_draws) drain_draws();
    const size_t bytes = size_t(image->extent.width) * image->extent.height * 4;
    auto buffer = std::make_shared<ReadbackBuffer>(device, bytes);
    // The submission keeps the buffer alive even when the caller drops the readback first.
    retain(buffer);
    image_access(image, {image->info.aspects,0,1,0,1}, src, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource = layer;
    region.imageExtent = {image->extent.width, image->extent.height, 1};
    vkCmdCopyImageToBuffer(commands(), image->handle, src, buffer->chunk.buffer, 1, &region);
    make_host_visible(device, commands(), buffer->chunk.buffer, 0, bytes);
    activity.readback_bytes += bytes;
    activity.readback_reason_bytes[size_t(reason)] += bytes;
    const uint64_t submission = submit();
    return std::shared_ptr<PendingReadback>(new PendingReadback(device, std::move(buffer), submission, bytes));
} catch (const Error &) {
    discard();
    throw;
}

static void warn_readback(size_t bytes, const char *reason, uint32_t width, uint32_t height,
                          VkFormat format, uint32_t mip, uint32_t layer_index) {
    if (bytes <= 64 * 1024) return;
    const char *log = std::getenv("RECOMP_LATTE_LOG_READBACKS");
    if (!log || std::strcmp(log,"1") != 0) {
        if (bytes <= 256 * 1024) return;
        using Key = std::tuple<std::string,uint32_t,uint32_t,VkFormat>;
        static std::map<Key,Uint64> warnings;
        static std::mutex mutex;
        std::lock_guard lock(mutex);
        const auto now = SDL_GetTicks();
        auto [it, inserted] = warnings.try_emplace(Key{reason,width,height,format},now);
        if (!inserted && now - it->second < 1000) return;
        it->second = now;
    }
    std::fprintf(stderr,"Vulkan warning: large CPU readback (%zu KiB) reason=%s %ux%u fmt=%d mip=%u layer=%u\n",
                 bytes / 1024,reason,width,height,int(format),mip,layer_index);
}

std::vector<uint8_t> Recorder::readback_plane(const ImagePtr &image, VkImageAspectFlagBits aspect,
                                               uint32_t mip, uint32_t layer_index, uint32_t texel_bytes,
                                               ReadbackReason reason, const char *label) {
    const PlaneRead read{image,aspect,mip,layer_index,texel_bytes};
    return std::move(readback_planes(std::span(&read,1),reason,label).front());
}

std::vector<std::vector<uint8_t>> Recorder::readback_planes(std::span<const PlaneRead> reads, ReadbackReason reason,
                                                            const char *label) try {
    NoReadbackScope::check(reason);
    for (const auto &[image,aspect,mip,layer_index,texel_bytes] : reads) {
        validate(image);
        if (!(image->info.aspects & aspect) || mip >= image->info.mips || layer_index >= image->info.layers ||
            image->info.samples != VK_SAMPLE_COUNT_1_BIT || image->info.type == VK_IMAGE_VIEW_TYPE_3D)
            throw std::invalid_argument("invalid image plane readback");
    }
    if (drain_draws) drain_draws();
    std::vector<std::pair<Slice,size_t>> copies;
    copies.reserve(reads.size());
    for (const auto &[image,aspect,mip,layer_index,texel_bytes] : reads) {
        const uint32_t width = std::max(1u,image->extent.width >> mip), height = std::max(1u,image->extent.height >> mip);
        const size_t bytes = size_t(width) * height * texel_bytes;
        warn_readback(bytes,label ? label : readback_reason_name(reason),width,height,image->format,mip,layer_index);
        const auto &[chunk, offset] = copies.emplace_back(begin().allocate(bytes,true),bytes).first;
        image_access(image,{image->info.aspects,mip,1,layer_index,1},src,VK_PIPELINE_STAGE_2_COPY_BIT,VK_ACCESS_2_TRANSFER_READ_BIT);
        VkBufferImageCopy region{};
        region.bufferOffset = offset;
        region.imageSubresource = {aspect,mip,layer_index,1};
        region.imageExtent = {width,height,1};
        vkCmdCopyImageToBuffer(begin().commands, image->handle, src, chunk.buffer, 1, &region);
        make_host_visible(device, begin().commands, chunk.buffer, offset, bytes);
        activity.readback_bytes += bytes;
        activity.readback_reason_bytes[size_t(reason)] += bytes;
    }
    if (reason != ReadbackReason::ReadImage || !before_wait || !before_wait())
        wait_for(submit(),activity.readback_wait_ns);
    std::vector<std::vector<uint8_t>> planes;
    planes.reserve(copies.size());
    for (const auto &[slice,bytes] : copies) {
        const auto &[chunk, offset] = slice;
        check(vmaInvalidateAllocation(device.vma(), chunk.memory, offset, bytes), "invalidate readback");
        planes.emplace_back(chunk.mapped + offset, chunk.mapped + offset + bytes);
    }
    return planes;
} catch (const Error &) {
    discard();
    throw;
}

std::optional<Recorder::BufferSlice> Recorder::try_import_host_bytes(
    std::span<const std::byte> bytes, VkBufferUsageFlags usage, std::shared_ptr<const void> host_owner) {
    if (!host_owner || bytes.empty()) return std::nullopt;
    auto imported = importer.import_slice(bytes.data(), bytes.size(), usage);
    if (!imported) return std::nullopt;
    // Release the Vulkan allocation before its backing storage, regardless of slot destruction order.
    struct ImportLifetime {
        std::shared_ptr<const void> host;
        std::shared_ptr<void> slab;
    };
    auto lifetime = std::make_shared<ImportLifetime>(std::move(host_owner), std::move(imported->owner));
    retain(lifetime);
    return BufferSlice{imported->buffer, imported->offset, imported->address};
}

void Recorder::upload_plane(const ImagePtr &image, VkImageAspectFlagBits aspect,
                            uint32_t mip, uint32_t layer_index, std::span<const uint8_t> data,
                            std::shared_ptr<const void> host_owner) {
    validate(image);
    if (!(image->info.aspects & aspect) || mip >= image->info.mips || layer_index >= image->info.layers ||
        image->info.samples != VK_SAMPLE_COUNT_1_BIT || image->info.type == VK_IMAGE_VIEW_TYPE_3D)
        throw std::invalid_argument("invalid image plane upload");
    std::optional<BufferSlice> imported;
    if (host_owner && !(reinterpret_cast<uintptr_t>(data.data()) & 15u))
        imported = try_import_host_bytes(std::as_bytes(data), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, host_owner);
    auto upload = imported ? *imported : upload_copy_data(std::as_bytes(data));
    image_access(image,{image->info.aspects,mip,1,layer_index,1},dst,VK_PIPELINE_STAGE_2_COPY_BIT,VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkBufferImageCopy region{};
    region.bufferOffset = upload.offset;
    region.imageSubresource = {aspect,mip,layer_index,1};
    region.imageExtent = {std::max(1u,image->extent.width >> mip),std::max(1u,image->extent.height >> mip),1};
    vkCmdCopyBufferToImage(commands(),upload.buffer,image->handle,dst,1,&region);
}

void Recorder::host_visible(VkBuffer buffer, VkDeviceSize offset, VkDeviceSize bytes) {
    make_host_visible(device,commands(),buffer,offset,bytes);
}

void Recorder::copy_buffers_async(std::span<const BufferRead> reads, std::shared_ptr<ReadbackBuffer> &staging) {
    size_t bytes = 0;
    for (const auto &read : reads) bytes += read.size;
    if (!staging || staging->chunk.size < bytes) staging = std::make_shared<ReadbackBuffer>(device,bytes);
    retain(staging);
    VkDeviceSize offset = 0;
    for (const auto &read : reads) {
        VkBufferCopy copy{read.offset,offset,read.size};
        vkCmdCopyBuffer(commands(),read.buffer,staging->chunk.buffer,1,&copy);
        offset += read.size;
    }
    host_visible(staging->chunk.buffer,0,bytes);
}

const uint8_t *Recorder::completed_copy(const ReadbackBuffer &staging, size_t bytes) {
    check(vmaInvalidateAllocation(device.vma(),staging.chunk.memory,0,bytes),"invalidate stream copy");
    return staging.chunk.mapped;
}

std::span<const uint8_t> Recorder::readback_buffers(std::span<const BufferRead> reads, ReadbackReason reason) try {
    NoReadbackScope::check(reason);
    if (drain_draws) drain_draws();
    size_t bytes = 0;
    for (const auto &read : reads) bytes += read.size;
    auto [chunk,offset] = begin().allocate(bytes,true);
    auto cmd = commands();
    auto cursor = offset;
    for (const auto &read : reads) {
        VkBufferCopy copy{read.offset,cursor,read.size};
        vkCmdCopyBuffer(cmd,read.buffer,chunk.buffer,1,&copy);
        cursor += read.size;
    }
    make_host_visible(device,cmd,chunk.buffer,offset,bytes);
    wait_for(submit(),activity.readback_wait_ns);
    activity.readback_bytes += bytes;
    activity.readback_reason_bytes[size_t(reason)] += bytes;
    check(vmaInvalidateAllocation(device.vma(),chunk.memory,offset,bytes),"invalidate buffer readback");
    return {chunk.mapped+offset,bytes};
} catch (const Error &) {
    discard();
    throw;
}

std::vector<uint8_t> Recorder::readback_storage(BufferSlice input, size_t bytes, ReadbackReason reason) try {
    NoReadbackScope::check(reason);
    auto [chunk,offset] = begin().allocate(bytes,true);
    auto cmd = commands();
    VkBufferMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    barrier.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    // Geometry ring consumers can read the same result in later submissions.
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
                           VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
    barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.buffer = input.buffer;
    barrier.offset = input.offset;
    barrier.size = bytes;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.bufferMemoryBarrierCount = 1;
    dep.pBufferMemoryBarriers = &barrier;
    device.cmd_pipeline_barrier2(cmd,&dep);
    VkBufferCopy copy{input.offset,offset,bytes};
    vkCmdCopyBuffer(cmd,input.buffer,chunk.buffer,1,&copy);
    make_host_visible(device,cmd,chunk.buffer,offset,bytes);
    wait_for(submit(),activity.readback_wait_ns);
    activity.readback_bytes += bytes;
    activity.readback_reason_bytes[size_t(reason)] += bytes;
    check(vmaInvalidateAllocation(device.vma(),chunk.memory,offset,bytes),"invalidate shader storage readback");
    return {chunk.mapped+offset,chunk.mapped+offset+bytes};
} catch (const Error &) {
    discard();
    throw;
}

VkSemaphore Recorder::acquire_semaphore() try {
    auto &slot = prepare();
    if (recording) throw std::logic_error("presentation needs a fresh recording");
    if (!slot.acquired) {
        VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        check(vkCreateSemaphore(device.logical(), &info, nullptr, &slot.acquired), "create acquire semaphore");
    }
    return slot.acquired;
} catch (const Error &) {
    discard();
    throw;
}

VkSemaphore Recorder::abandon_acquire() noexcept {
    discard();
    return std::exchange(frames[index]->acquired, {});
}

void Recorder::acquired_image(const ImagePtr &image, VkPipelineStageFlags2 wait_stage) try {
    validate(image);
    if (!wait_stage) throw std::invalid_argument("empty acquire wait stage");
    auto &slot = begin();
    std::lock_guard guard(image->lock);
    auto state = image->committed[0];
    state.stage = wait_stage;
    state.access = 0;
    state.avail_stage = 0;
    auto &entry = slot.images.try_emplace(image.get(),image).first->second;
    entry.single = Slot::Use{state, false, true};
} catch (const Error &) {
    discard();
    throw;
}

void Recorder::to_present(const ImagePtr &image) try {
    validate(image);
    use(image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, 0, 0);
} catch (const Error &) {
    discard();
    throw;
}

void Recorder::scan_source(const ImagePtr &image) try {
    validate(image);
    use(image, src, transfer, VK_ACCESS_2_TRANSFER_READ_BIT);
} catch (const Error &) {
    discard();
    throw;
}

std::shared_ptr<const uint64_t> Recorder::submission_receipt() try {
    auto &slot = begin();
    if (!slot.receipt) {
        auto it = std::ranges::find_if(receipts,[](const auto &p) { return p.use_count() == 1; });
        if (it == receipts.end()) slot.receipt = receipts.emplace_back(std::make_shared<uint64_t>());
        else slot.receipt = *it;
        *slot.receipt = 0;
    }
    return slot.receipt;
} catch (const Error &) {
    discard();
    throw;
}

void Recorder::sampled(const ImagePtr &image, VkPipelineStageFlags2 stage) try {
    validate(image);
    if (!stage) throw std::invalid_argument("empty sampling stage");
    use(image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, stage, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
} catch (const Error &) {
    discard();
    throw;
}

Recorder::BufferSlice Recorder::upload_data(std::span<const std::byte> bytes, VkDeviceSize alignment) {
    if (!std::has_single_bit(alignment) || alignment < 4 || alignment > 16)
        throw std::invalid_argument("invalid GPU data span or alignment");
    return upload_bytes(bytes,alignment);
}
Recorder::BufferSlice Recorder::upload_copy_data(std::span<const std::byte> bytes) {
    return upload_bytes(bytes,std::max<VkDeviceSize>(16,device.properties.limits.optimalBufferCopyOffsetAlignment));
}
Recorder::StageUpload Recorder::reserve_stage(size_t bytes) try {
    if (!bytes || (bytes & 15)) throw std::invalid_argument("unaligned stage upload");
    auto [chunk,offset] = begin().allocate(bytes,false,16);
    return {chunk.address+offset,reinterpret_cast<std::byte *>(chunk.staging()+offset)};
} catch (const Error &) {
    discard();
    throw;
}

Recorder::ImmutableSlice Recorder::immutable_data(std::span<const std::byte> bytes, VkDeviceSize alignment) {
    if (bytes.empty() || bytes.size() > SIZE_MAX - 3) throw std::invalid_argument("invalid immutable upload");
    const auto padded = (bytes.size() + 3) & ~size_t(3);
    activity.upload_bytes += padded;
    VkDeviceSize offset = 0;
    if (immutable_page) {
        if (!immutable_page->coherent) alignment = std::max(alignment,device.properties.limits.nonCoherentAtomSize);
        offset = (immutable_page->used + alignment - 1) & ~(alignment - 1);
    }
    if (!immutable_page || offset > immutable_page->size || padded > immutable_page->size - offset) {
        immutable_page = std::make_shared<ImmutablePage>(device,std::max<size_t>(64u << 10,padded),false);
        offset = 0;
    }
    auto &page = *immutable_page;
    page.used = offset + padded;
    std::memcpy(page.mapped + offset,bytes.data(),bytes.size());
    if (padded != bytes.size()) std::memset(page.mapped + offset + bytes.size(),0,padded - bytes.size());
    if (!page.coherent) check(vmaFlushAllocation(device.vma(),page.memory,offset,padded),"flush immutable geometry");
    return {{page.buffer,offset,page.address + offset},immutable_page};
}
Recorder::BufferSlice Recorder::upload_bytes(std::span<const std::byte> bytes, VkDeviceSize alignment, size_t padding) try {
    if (bytes.empty() || bytes.size() > SIZE_MAX - (padding - 1)) throw std::invalid_argument("invalid GPU upload size");
    const auto padded = (bytes.size() + padding - 1) & ~(padding - 1);
    auto [chunk, offset] = begin().allocate(padded, false, alignment, padded < kBulkUploadBytes);
    auto *target = chunk.staging() + offset;
    std::memcpy(target, bytes.data(), bytes.size());
    if (padded != bytes.size()) std::memset(target + bytes.size(), 0, padded - bytes.size());
    return {chunk.buffer, offset, chunk.address + offset};
} catch (const Error &) {
    discard();
    throw;
}

VkCommandBuffer Recorder::commands() try {
    return begin().commands;
} catch (const Error &) {
    discard();
    throw;
}

std::shared_ptr<void> *Recorder::retain_slot(const void *ptr) {
    if (!ptr) throw std::invalid_argument("missing GPU resource");
    auto &slot = begin();
    if (!slot.retained.insert(ptr).second) return nullptr;
    return &slot.resources.emplace_back();
}

namespace {
bool coalesce_barrier(VkImageMemoryBarrier2 &prev, const VkImageMemoryBarrier2 &next) {
    if (prev.image != next.image || prev.oldLayout != next.oldLayout || prev.newLayout != next.newLayout ||
        prev.srcStageMask != next.srcStageMask || prev.srcAccessMask != next.srcAccessMask ||
        prev.dstStageMask != next.dstStageMask || prev.dstAccessMask != next.dstAccessMask ||
        prev.subresourceRange.aspectMask != next.subresourceRange.aspectMask)
        return false;
    auto &a = prev.subresourceRange;
    const auto &b = next.subresourceRange;
    if (a.baseArrayLayer == b.baseArrayLayer && a.layerCount == b.layerCount &&
        a.baseMipLevel + a.levelCount == b.baseMipLevel) {
        a.levelCount += b.levelCount;
        return true;
    }
    if (a.baseMipLevel == b.baseMipLevel && a.levelCount == b.levelCount &&
        a.baseArrayLayer + a.layerCount == b.baseArrayLayer) {
        a.layerCount += b.layerCount;
        return true;
    }
    return false;
}
} // namespace

void Recorder::queue_image_access(const ImagePtr &image, VkImageSubresourceRange range, VkImageLayout layout,
                                  VkPipelineStageFlags2 stages, VkAccessFlags2 access) try {
    validate(image);
    if (image->scaled) [[unlikely]] settle_scaled(*this, image);
    validate_range(image->info, range);
    auto &slot = begin();
    const size_t start_idx = slot.pending_barriers.size();
    for (uint32_t n = 0; n < range.layerCount; ++n) {
        const size_t layer_start = slot.pending_barriers.size();
        for (uint32_t m = 0; m < range.levelCount; ++m) {
            VkImageMemoryBarrier2 barrier;
            if (!transition(image, layout, stages, access, barrier, range.baseMipLevel + m, range.baseArrayLayer + n))
                continue;
            if (slot.pending_barriers.size() > layer_start &&
                coalesce_barrier(slot.pending_barriers.back(), barrier))
                continue;
            slot.pending_barriers.push_back(barrier);
        }
        if (slot.pending_barriers.size() == layer_start + 1 && layer_start > start_idx &&
            coalesce_barrier(slot.pending_barriers[layer_start - 1], slot.pending_barriers.back()))
            slot.pending_barriers.pop_back();
    }
} catch (const Error &) {
    discard();
    throw;
}

void Recorder::flush_barriers() try {
    auto &slot = begin();
    if (slot.pending_barriers.empty()) return;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.imageMemoryBarrierCount = uint32_t(slot.pending_barriers.size());
    dep.pImageMemoryBarriers = slot.pending_barriers.data();
    device.cmd_pipeline_barrier2(slot.commands, &dep);
    slot.pending_barriers.clear();
} catch (const Error &) {
    discard();
    throw;
}

void Recorder::image_access(const ImagePtr &image, VkImageSubresourceRange range, VkImageLayout layout,
                            VkPipelineStageFlags2 stages, VkAccessFlags2 access) try {
    validate(image);
    if (image->scaled) [[unlikely]] settle_scaled(*this, image);
    validate_range(image->info, range);
    // Combined depth/stencil images use a shared layout on devices without separate layouts.
    VkImageMemoryBarrier2 local[16];
    uint32_t local_count = 0;
    auto &slot = begin();
    const bool has_queued = !slot.pending_barriers.empty();
    if (has_queued) {
        queue_image_access(image, range, layout, stages, access);
        flush_barriers();
        return;
    }
    for (uint32_t n = 0; n < range.layerCount; ++n) {
        const uint32_t layer_start = local_count;
        for (uint32_t m = 0; m < range.levelCount; ++m) {
            VkImageMemoryBarrier2 barrier;
            if (!transition(image, layout, stages, access, barrier, range.baseMipLevel + m, range.baseArrayLayer + n))
                continue;
            if (slot.pending_barriers.empty()) {
                if (local_count > layer_start && coalesce_barrier(local[local_count - 1], barrier)) continue;
                if (local_count < 16) {
                    local[local_count++] = barrier;
                    continue;
                }
                slot.pending_barriers.insert(slot.pending_barriers.end(), local, local + local_count);
                local_count = 0;
            }
            if (!slot.pending_barriers.empty() && coalesce_barrier(slot.pending_barriers.back(), barrier)) continue;
            slot.pending_barriers.push_back(barrier);
        }
        if (slot.pending_barriers.empty() && local_count == layer_start + 1 && layer_start > 0 &&
            coalesce_barrier(local[layer_start - 1], local[layer_start]))
            --local_count;
    }
    if (!slot.pending_barriers.empty()) {
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = uint32_t(slot.pending_barriers.size());
        dep.pImageMemoryBarriers = slot.pending_barriers.data();
        device.cmd_pipeline_barrier2(slot.commands, &dep);
        slot.pending_barriers.clear();
    } else if (local_count) {
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = local_count;
        dep.pImageMemoryBarriers = local;
        device.cmd_pipeline_barrier2(slot.commands, &dep);
    }
} catch (const Error &) {
    discard();
    throw;
}

void Recorder::storage_output(const ImagePtr &image) try {
    validate(image);
    use(image, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
} catch (const Error &) {
    discard();
    throw;
}

VkCommandBuffer Recorder::bind(VkPipelineBindPoint point, VkPipelineLayout layout, std::span<const Bindings::Ref> resources) try {
    for (const auto &ref : resources)
        if (!ref || !ref->belongs_to(device.descriptors())) throw std::invalid_argument("invalid GPU descriptor");
    auto &slot = begin();
    if (!resources.empty()) {
        if (slot.descriptors.empty()) slot.descriptors.emplace_back();
        auto &refs = slot.descriptors.front().refs;
        for (const auto &ref : resources) {
            auto &epochs = ref->binding_kind() == abi::kBindlessImageBinding ? desc_image_epoch : desc_sampler_epoch;
            if (std::exchange(epochs[ref->index], desc_epoch) != desc_epoch)
                refs.push_back(ref);
        }
    }
    bool &bound = point == VK_PIPELINE_BIND_POINT_GRAPHICS ? slot.graphics_bindless_bound : slot.compute_bindless_bound;
    if (!bound) {
        vkCmdBindDescriptorSets(slot.commands, point, layout,
                                abi::kBindlessSet, 1, &device.descriptors().set, 0, nullptr);
        bound = true;
    }
    return slot.commands;
} catch (const Error &) {
    discard();
    throw;
}

VkCommandBuffer Recorder::bind_compute(std::span<const Bindings::Ref> resources) {
    ++compute_epoch;
    return bind(VK_PIPELINE_BIND_POINT_COMPUTE, device.descriptors().compute, resources);
}

void Recorder::bind_graphics(std::span<const Bindings::Ref> resources) {
    bind(VK_PIPELINE_BIND_POINT_GRAPHICS, device.descriptors().graphics, resources);
}

void Recorder::track_slot(uint32_t binding, uint32_t index) {
    slot_draw[binding][index] = draw_serial;
    used_slots.push_back({binding,index});
}

void Recorder::flush_descriptors() {
    if (owner != std::this_thread::get_id()) throw std::logic_error("descriptor pressure on another thread's recorder");
    if (drain_draws) drain_draws();
    if (recording && (!frames[index]->descriptors.empty() || !used_slots.empty())) submit();
}

uint64_t Recorder::submit(VkSemaphore acquired, VkSemaphore finished, uint64_t wait_value, VkPipelineStageFlags2 wait_stage) try {
    assert(!has_draws || !has_draws());
    if ((acquired && !wait_stage) || (!acquired && wait_value) || (finished && finished == acquired))
        throw std::invalid_argument("invalid submission semaphores");
    auto &slot = begin();
    const uint64_t start = profile ? SDL_GetTicksNS() : 0;
    if (slot.timestamps && slot.timing_recorded) {
        device.cmd_write_timestamp2(slot.commands, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, slot.timestamps, 1);
        vkCmdCopyQueryPoolResults(slot.commands, slot.timestamps, 0, 2, slot.timing_results->buffer, 0,
                                  sizeof(uint64_t), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        make_host_visible(device, slot.commands, slot.timing_results->buffer, 0, slot.timing_results->size);
    }
    if (before_submit) before_submit();
    check(vkEndCommandBuffer(slot.commands), "end commands");
    // All mapped writes to this slot are contiguous in each chunk. Make them
    // visible together before the queue can consume the first BDA or copy.
    auto flush_uploads = [&](const std::vector<std::unique_ptr<Chunk>> &chunks) {
        for (const auto &chunk : chunks) {
            if (!chunk->used) continue;
            activity.upload_bytes += chunk->used;
            if (chunk->write_combining) {
                std::memcpy(chunk->mapped,chunk->write_combining.get(),chunk->used);
                activity.wc_bounce_bytes += chunk->used;
            }
            if (!chunk->coherent)
                check(vmaFlushAllocation(device.vma(),chunk->memory,0,chunk->used),"flush submission uploads");
        }
    };
    flush_uploads(slot.uploads);
    flush_uploads(slot.bulk_uploads);
    slot.submitted = device.submit(slot.commands, acquired, finished, wait_value, wait_stage);
    slot.scaled.clear();
    last_submission = slot.submitted;
    device.descriptors().finish_slots(*this,slot.submitted);
    device.descriptors().submitted(slot.descriptors, slot.submitted);
    for (const auto &[raw, entry] : slot.images) {
        if (!entry.dirty) continue;
        std::lock_guard guard(entry.image->lock);
        if (entry.states.empty()) {
            if (entry.single.changed) entry.image->committed[0] = entry.single.state;
        } else {
            for (size_t i = 0; i < entry.states.size(); ++i)
                if (entry.states[i].changed) entry.image->committed[i] = entry.states[i].state;
        }
    }
    if (slot.receipt) {
        *slot.receipt = slot.submitted;
        slot.receipt.reset();
    }
    index = (index + 1) % frames.size();
    recording = prepared = false;
    if (finish_resources) finish_resources(true);
    ++activity.submissions;
    if (start) activity.submit_ns += SDL_GetTicksNS()-start;
    return slot.submitted;
} catch (const Error &) {
    discard();
    throw;
}

} // namespace gx2::vk
