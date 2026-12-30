#include "gx2_vk_texel.h"
#include "clock.h"
#include "latte_formats.h"
#include <algorithm>
#include <bit>
#include <cstring>

namespace gx2::vk {
namespace {

#ifdef GX2_PRECOMPILED_TEXELS
#include "gx2_texel_spv.inc"
static_assert(std::size(texel_shaders) == kTexelShaderCount);
#endif

constexpr VkDeviceSize kRingAlign = 256;
// Macro tiles swizzle a slice's bytes within 2 KiB groups, so a slice's elements can sit up to that
// far outside its pitch * height bytes.
constexpr VkDeviceSize kSliceGroup = 2048;

VkDeviceSize align_up(VkDeviceSize value, VkDeviceSize alignment) {
    return (value + alignment - 1) / alignment * alignment;
}

// Guest depth formats with a stencil byte.
bool depth_stencil(uint32_t base) { return base == 0x11 || base == 0x12 || base == 0x1c; }

uint32_t out_bytes(TexelConversion conversion, uint32_t bpp) {
    switch (conversion) {
    case TexelConversion::Raw: return bpp / 8;
    case TexelConversion::DepthStencil:
    case TexelConversion::DepthStencilUint: return 8;
    case TexelConversion::Rgba32f: return 16;
    default: return 4;
    }
}

// The guest bytes a slice's elements can occupy, from the level's base. Kernels address the bytes
// through 4-byte aligned references, so the range covers whole words.
std::pair<VkDeviceSize, VkDeviceSize> slice_range(const TexelLevel &level, uint32_t slice) {
    const auto [first, end] = level.slice_bounds(slice);
    if (level.tile_mode <= 3 || level.tile_mode == 16) return {first & ~VkDeviceSize(3), align_up(end, 4)};
    return {first / kSliceGroup * kSliceGroup, align_up(end, kSliceGroup)};
}

std::array<uint32_t, 3> pixel_groups(uint32_t width, uint32_t height) { return {(width + 7) / 8, (height + 7) / 8, 1}; }

} // namespace

std::optional<TexelLevel> TexelLevel::of(const Surface &s, uint32_t mip, bool depth_order) {
    if (s.aa || is_block_compressed(s.format) || s.dim == 2) return std::nullopt;
    auto info = surface_level_info(s, mip);
    if (info.bpp != 8 && info.bpp != 16 && info.bpp != 32 && info.bpp != 64 && info.bpp != 128) return std::nullopt;
    // read_level's linear-aligned pitch override.
    if (!mip && info.tile_mode == 1 && s.pitch >= s.width &&
        uint64_t(s.pitch) * info.height * info.depth * (info.bpp / 8) <= s.image_size)
        info.pitch = s.pitch;
    TexelLevel level;
    level.format = s.format & 63;
    level.scaled_d24s8 = s.format == 0x811;
    level.bpp = info.bpp;
    level.width = std::max<uint32_t>(s.width >> mip, 1);
    level.height = std::max<uint32_t>(s.height >> mip, 1);
    level.pitch = info.pitch;
    level.padded_height = info.height;
    level.tile_mode = info.tile_mode;
    level.swizzle = s.swizzle;
    level.depth_order = depth_order;
    const uint64_t slice_bytes = uint64_t(info.pitch) * info.height * (info.bpp / 8);
    if (!slice_bytes || slice_bytes * info.depth > UINT32_MAX || level.pitch < level.width) return std::nullopt;
    level.slice_bytes = uint32_t(slice_bytes);
    level.slices = info.depth;
    return level;
}

struct TexelPipe::Kernel {
    Device &device;
    VkPipeline pipeline{};
    Kernel(Device &device, std::span<const uint32_t> spirv) : device(device) {
        VkShaderModuleCreateInfo module_info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        module_info.codeSize = spirv.size_bytes();
        module_info.pCode = spirv.data();
        VkShaderModule module{};
        if (!device.maintenance5)
            check(vkCreateShaderModule(device.logical(), &module_info, nullptr, &module), "create texel module");
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.layout = device.descriptors().compute;
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.pName = "main";
        if (module) ci.stage.module = module;
        else ci.stage.pNext = &module_info;
        const auto result =
            vkCreateComputePipelines(device.logical(), device.pipeline_cache(), 1, &ci, nullptr, &pipeline);
        if (module) vkDestroyShaderModule(device.logical(), module, nullptr);
        check(result, "create texel pipeline");
    }
    ~Kernel() { vkDestroyPipeline(device.logical(), pipeline, nullptr); }
};

TexelPipe::TexelPipe(Device &device, Recorder &recorder, VkDeviceSize ring_bytes)
    : device(device), recorder(recorder), ring_capacity(align_up(ring_bytes, kRingAlign)) {}

TexelPipe::~TexelPipe() = default;

std::optional<TexelConversion> TexelPipe::conversion(const TexelLevel &level, VkFormat image_format,
                                                     VkImageAspectFlags aspect) {
    const uint32_t base = level.format;
    const bool packed = latte::packed_widths(base)[0] != 0;
    if (aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
        if (base == 0x1b &&
            (image_format == VK_FORMAT_A2R10G10B10_UNORM_PACK32 || image_format == VK_FORMAT_A2B10G10R10_UINT_PACK32))
            return TexelConversion::RotateA2;
        if (packed) {
            if (native_packed(base, image_format)) return TexelConversion::Raw;
            if (image_format == VK_FORMAT_R8G8B8A8_UNORM || image_format == VK_FORMAT_R8G8B8A8_SRGB)
                return TexelConversion::Rgba8;
            if (image_format == VK_FORMAT_R32G32B32A32_SFLOAT) return TexelConversion::Rgba32f;
            return std::nullopt;
        }
        if (base == 0x13) {
            if (image_format == VK_FORMAT_R32G32_SFLOAT) return TexelConversion::DepthStencil;
            return std::nullopt;
        }
        if (depth_stencil(base)) {
            if (base == 0x11 && image_format == VK_FORMAT_R32G32_UINT) return TexelConversion::DepthStencilUint;
            if (base == 0x1c && image_format == VK_FORMAT_R32_UINT) return TexelConversion::StencilUint;
            if (image_format == VK_FORMAT_R32G32_SFLOAT) return TexelConversion::DepthStencil;
            if (image_format == VK_FORMAT_R32_SFLOAT) return TexelConversion::DepthFloat;
            return std::nullopt;
        }
        return TexelConversion::Raw;
    }
    if (aspect != VK_IMAGE_ASPECT_DEPTH_BIT || packed || (!depth_stencil(base) && base != 5 && base != 0x0e))
        return std::nullopt;
    if (image_format == VK_FORMAT_D16_UNORM) return base == 5 ? std::optional(TexelConversion::Raw) : std::nullopt;
    if (image_format == VK_FORMAT_D32_SFLOAT || image_format == VK_FORMAT_D32_SFLOAT_S8_UINT)
        return TexelConversion::DepthFloat;
    if (image_format == VK_FORMAT_D24_UNORM_S8_UINT) return TexelConversion::DepthUnorm24;
    return std::nullopt;
}

void TexelPipe::retire() {
    if (live.empty()) return;
    const uint64_t done = device.completed();
    size_t first = 0;
    while (first < live.size()) {
        const auto &receipt = live[first].receipt;
        // One recording's allocations are adjacent. A receipt still at zero that only they hold
        // belongs to a discarded recording.
        size_t end = first + 1;
        while (end < live.size() && live[end].receipt == receipt) ++end;
        const bool finished = *receipt ? *receipt <= done : receipt.use_count() == long(end - first);
        if (!finished) break;
        first = end;
    }
    if (first) live.erase(live.begin(), live.begin() + first);
    if (live.empty()) head = 0;
}

TexelPipe::Scratch TexelPipe::scratch(VkDeviceSize bytes) {
    bytes = align_up(std::max<VkDeviceSize>(bytes, 4), kRingAlign);
    retire();
    std::optional<VkDeviceSize> offset;
    if (bytes <= ring_capacity) {
        if (!ring) {
            ring = std::make_shared<TransferBuffer>(device, ring_capacity);
            VkBufferDeviceAddressInfo info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
            info.buffer = ring->handle;
            ring_address = vkGetBufferDeviceAddress(device.logical(), &info);
        }
        if (live.empty()) {
            offset = 0;
        } else if (const VkDeviceSize tail = live.front().offset; head > tail) {
            if (head + bytes <= ring_capacity) offset = head;
            else if (bytes <= tail) offset = 0;
        } else if (head < tail && head + bytes <= tail) {
            offset = head;
        }
    }
    if (offset) {
        live.push_back({*offset, bytes, recorder.submission_receipt()});
        head = *offset + bytes;
        recorder.retain(ring);
        stats.ring_bytes += bytes;
        return {{ring->handle, *offset, ring_address + *offset}, bytes};
    }
    // Larger than the ring, or the ring holds only work the GPU has not finished.
    auto buffer = std::make_shared<TransferBuffer>(device, bytes);
    recorder.retain(buffer);
    VkBufferDeviceAddressInfo info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    info.buffer = buffer->handle;
    stats.overflow_bytes += bytes;
    return {{buffer->handle, 0, vkGetBufferDeviceAddress(device.logical(), &info)}, bytes};
}

const TexelPipe::Kernel &TexelPipe::kernel(size_t index) {
    auto &entry = kernels[index];
    if (!entry) {
        guest_clock::CompileHold hold;
#ifdef GX2_PRECOMPILED_TEXELS
        entry = std::make_shared<Kernel>(device, texel_shaders[index]);
#else
        const auto recipe = build_texel_shader(index);
        if (!recipe.error.empty()) throw std::invalid_argument(recipe.error);
        entry = std::make_shared<Kernel>(device, recipe.spirv);
#endif
    }
    recorder.retain(entry);
    return *entry;
}

void TexelPipe::dispatch(size_t index, const abi::ConversionJobRecord &job, std::array<uint32_t, 3> groups) {
    const auto &k = kernel(index);
    const auto record = recorder.upload_data(std::as_bytes(std::span(&job, 1)), alignof(abi::ConversionJobRecord));
    VkCommandBuffer cmd = recorder.bind_compute({});
    const auto address = abi::make_bda(record.address);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, k.pipeline);
    vkCmdPushConstants(cmd, device.descriptors().compute, Bindings::stages, offsetof(abi::PushConstants, job_records),
                       sizeof(address), &address);
    vkCmdDispatch(cmd, groups[0], groups[1], groups[2]);
    ++stats.dispatches;
}

void TexelPipe::barrier(VkPipelineStageFlags2 src, VkAccessFlags2 src_access, VkPipelineStageFlags2 dst,
                        VkAccessFlags2 dst_access) {
    VkMemoryBarrier2 memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    memory.srcStageMask = src;
    memory.srcAccessMask = src_access;
    memory.dstStageMask = dst;
    memory.dstAccessMask = dst_access;
    VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.memoryBarrierCount = 1;
    dependency.pMemoryBarriers = &memory;
    device.cmd_pipeline_barrier2(recorder.commands(), &dependency);
}

void TexelPipe::detile_into(const TexelLevel &level, uint32_t slice, VkDeviceAddress tiled, VkDeviceSize tiled_bytes,
                            const Scratch &linear, uint32_t linear_pitch) {
    const auto flags = level.bpp | (level.depth_order ? abi::kConvFlagDepthOrder : 0u);
    const auto d = pack_conversion_dispatch(abi::KernelId::DetileToLinear, level.width, level.height, slice,
                                            level.format, level.format, flags, level.pitch, linear_pitch,
                                            level.tile_mode, level.swizzle, level.padded_height, level.slice_bytes,
                                            uint32_t(tiled_bytes), uint32_t(linear.size), tiled, linear.slice.address);
    dispatch(kDetile, d.job, d.recipe.group_count);
}

bool TexelPipe::loads(const TexelLevel &level, uint32_t slice, VkDeviceSize tiled_bytes, TexelConversion conversion,
                      const ImagePtr &image, VkImageAspectFlagBits aspect, uint32_t mip, uint32_t layer) const {
    const auto &info = image->info;
    const bool depth = conversion == TexelConversion::DepthStencil || conversion == TexelConversion::DepthFloat ||
                       conversion == TexelConversion::DepthUnorm24 || conversion == TexelConversion::DepthStencilUint ||
                       conversion == TexelConversion::StencilUint;
    return (info.aspects & aspect) && mip < info.mips && layer < info.layers && slice < level.slices &&
           info.samples == VK_SAMPLE_COUNT_1_BIT && info.type != VK_IMAGE_VIEW_TYPE_3D &&
           std::max(1u, image->extent.width >> mip) == level.width &&
           std::max(1u, image->extent.height >> mip) == level.height &&
           ((conversion != TexelConversion::Rgba8 && conversion != TexelConversion::Rgba32f) || level.bpp <= 16) &&
           (!depth || depth_stencil(level.format) || level.format == 5 || level.format == 0x0e ||
            (level.format == 0x13 && conversion == TexelConversion::DepthStencil &&
             aspect == VK_IMAGE_ASPECT_COLOR_BIT)) &&
           level.slice_bounds(slice).second <= tiled_bytes && tiled_bytes <= UINT32_MAX;
}

void TexelPipe::load(const TexelLevel &level, uint32_t slice, VkDeviceAddress tiled, VkDeviceSize tiled_bytes,
                     TexelConversion conversion, const ImagePtr &image, VkImageAspectFlagBits aspect, uint32_t mip,
                     uint32_t layer, bool stencil) {
    const auto &info = image->info;
    // A shadow upload copies X8_D24. The guest stencil byte already occupies the ignored high bits.
    if (conversion == TexelConversion::DepthUnorm24 && level.format == 0x11 &&
        !(info.usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))
        conversion = TexelConversion::Raw;
    stencil = stencil && aspect == VK_IMAGE_ASPECT_DEPTH_BIT && depth_stencil(level.format) &&
              conversion != TexelConversion::Raw && (info.aspects & VK_IMAGE_ASPECT_STENCIL_BIT);
    const VkDeviceSize hi = std::min(slice_range(level, slice).second, tiled_bytes);
    // A multiple of 4 elements keeps every row, and the stencil plane, word aligned.
    const uint32_t pitch = uint32_t(align_up(level.width, 4));
    const VkDeviceSize texels = VkDeviceSize(pitch) * level.height;
    const VkDeviceSize plane = texels * out_bytes(conversion, level.bpp);
    const auto linear = scratch(plane + (stencil ? align_up(texels, 4) : 0));
    switch (conversion) {
    case TexelConversion::Raw: detile_into(level, slice, tiled, hi, linear, pitch); break;
    case TexelConversion::RotateA2:
    case TexelConversion::Rgba8:
    case TexelConversion::Rgba32f: {
        const uint32_t flags = (level.depth_order ? abi::kConvFlagDepthOrder : 0u) |
                               (conversion == TexelConversion::Rgba32f ? abi::kConvFlagFloatOut : 0u);
        const auto job =
            pack_conversion_job(abi::KernelId::DetileToLinear, level.width, level.height, slice, level.format, 0, flags,
                                level.pitch, pitch, level.tile_mode, level.swizzle, level.padded_height,
                                level.slice_bytes, uint32_t(hi), uint32_t(linear.size), tiled, linear.slice.address);
        dispatch(kUnpackPacked, job, pixel_groups(level.width, level.height));
        break;
    }
    default: {
        const auto out = conversion == TexelConversion::DepthStencil       ? TexelDepthOut::DepthStencilFloats
                         : conversion == TexelConversion::DepthStencilUint ? TexelDepthOut::DepthStencilUint
                         : conversion == TexelConversion::StencilUint      ? TexelDepthOut::StencilUint
                         : conversion == TexelConversion::DepthFloat       ? TexelDepthOut::Float
                                                                           : TexelDepthOut::Unorm24;
        const uint32_t flags =
            (level.depth_order ? abi::kConvFlagDepthOrder : 0u) | (stencil ? abi::kConvFlagWriteStencil : 0u);
        const uint32_t src_format =
            level.scaled_d24s8 && conversion == TexelConversion::DepthStencil ? 0x811u : level.format;
        const auto job = pack_conversion_job(abi::KernelId::DetileToLinear, level.width, level.height, slice,
                                             src_format, uint32_t(out), flags, level.pitch, pitch, level.tile_mode,
                                             level.swizzle, level.padded_height, level.slice_bytes, uint32_t(hi),
                                             uint32_t(linear.size), tiled, linear.slice.address);
        dispatch(kUnpackDepth, job, pixel_groups((level.width + 3) / 4, level.height));
        break;
    }
    }
    barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT);
    constexpr auto dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    recorder.image_access(image, {info.aspects, mip, 1, layer, 1}, dst, VK_PIPELINE_STAGE_2_COPY_BIT,
                          VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkBufferImageCopy regions[2]{};
    regions[0].bufferOffset = linear.slice.offset;
    regions[0].bufferRowLength = pitch;
    regions[0].imageSubresource = {VkImageAspectFlags(aspect), mip, layer, 1};
    regions[0].imageExtent = {level.width, level.height, 1};
    regions[1] = regions[0];
    regions[1].bufferOffset = linear.slice.offset + plane;
    regions[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
    vkCmdCopyBufferToImage(recorder.commands(), linear.slice.buffer, image->handle, dst, stencil ? 2 : 1, regions);
}

bool TexelPipe::upload(const TexelLevel &level, uint32_t slice, std::span<const uint8_t> level_bytes,
                       TexelConversion conversion, const ImagePtr &image, VkImageAspectFlagBits aspect, uint32_t mip,
                       uint32_t layer, bool stencil) {
    if (!loads(level, slice, level_bytes.size(), conversion, image, aspect, mip, layer)) return false;
    auto [lo, hi] = slice_range(level, slice);
    hi = std::min<VkDeviceSize>(hi, level_bytes.size());
    const auto source = recorder.upload_data(std::as_bytes(level_bytes.subspan(lo, hi - lo)), 4);
    load(level, slice, source.address - lo, hi, conversion, image, aspect, mip, layer, stencil);
    return true;
}

bool TexelPipe::tiles(const ImagePtr &image, uint32_t mip, uint32_t layer, const TexelLevel &level, uint32_t slice,
                      VkDeviceSize tiled_bytes) const {
    const auto &info = image->info;
    // D16 depth texels are the guest's elements, like raw color.
    const bool d16 = image->format == VK_FORMAT_D16_UNORM && level.format == 5;
    return (info.aspects == VK_IMAGE_ASPECT_COLOR_BIT || (d16 && info.aspects == VK_IMAGE_ASPECT_DEPTH_BIT)) &&
           mip < info.mips && layer < info.layers && slice < level.slices && info.samples == VK_SAMPLE_COUNT_1_BIT &&
           info.type != VK_IMAGE_VIEW_TYPE_3D && std::max(1u, image->extent.width >> mip) == level.width &&
           std::max(1u, image->extent.height >> mip) == level.height &&
           level.slice_bounds(slice).second <= tiled_bytes && tiled_bytes <= UINT32_MAX;
}

bool TexelPipe::tile(const ImagePtr &image, uint32_t mip, uint32_t layer, const TexelLevel &level, uint32_t slice,
                     Recorder::BufferSlice tiled, VkDeviceSize tiled_bytes) {
    if (!tiles(image, mip, layer, level, slice, tiled_bytes)) return false;
    const auto &info = image->info;
    const uint32_t pitch = uint32_t(align_up(level.width, 4));
    const auto linear = scratch(VkDeviceSize(pitch) * level.height * (level.bpp / 8));
    constexpr auto src = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    recorder.image_access(image, {info.aspects, mip, 1, layer, 1}, src, VK_PIPELINE_STAGE_2_COPY_BIT,
                          VK_ACCESS_2_TRANSFER_READ_BIT);
    VkBufferImageCopy region{};
    region.bufferOffset = linear.slice.offset;
    region.bufferRowLength = pitch;
    region.imageSubresource = {info.aspects, mip, layer, 1};
    region.imageExtent = {level.width, level.height, 1};
    vkCmdCopyImageToBuffer(recorder.commands(), image->handle, src, linear.slice.buffer, 1, &region);
    barrier(VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    const auto flags = level.bpp | (level.depth_order ? abi::kConvFlagDepthOrder : 0u) |
                       (level.format == 0x1b ? abi::kConvFlagRotateA2 : 0u);
    const auto d = pack_conversion_dispatch(
        abi::KernelId::TileFromLinear, level.width, level.height, slice, level.format, level.format, flags, pitch,
        level.pitch, level.tile_mode, level.swizzle, level.padded_height, level.slice_bytes, uint32_t(linear.size),
        uint32_t(tiled_bytes), linear.slice.address, tiled.address);
    dispatch(kTile, d.job, d.recipe.group_count);
    barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    return true;
}

bool TexelPipe::tiles_depth(VkFormat image_format, uint32_t base) {
    if (image_format == VK_FORMAT_D16_UNORM) return base == 5;
    return (image_format == VK_FORMAT_D24_UNORM_S8_UINT || image_format == VK_FORMAT_D32_SFLOAT ||
            image_format == VK_FORMAT_D32_SFLOAT_S8_UINT) &&
           (depth_stencil(base) || base == 5 || base == 0x0e);
}

bool TexelPipe::tile_depth(const ImagePtr &image, uint32_t layer, const TexelLevel &level, uint32_t slice,
                           Recorder::BufferSlice tiled, VkDeviceSize tiled_bytes, bool depth, bool stencil) {
    const auto &info = image->info;
    const uint32_t base = level.format;
    if (image->format == VK_FORMAT_D16_UNORM)
        return depth && image->extent.width == level.width && image->extent.height == level.height &&
               tile(image, 0, layer, level, slice, tiled, tiled_bytes);
    stencil = stencil && depth_stencil(base) && (info.aspects & VK_IMAGE_ASPECT_STENCIL_BIT);
    const bool unorm = image->format == VK_FORMAT_D24_UNORM_S8_UINT;
    if (!(info.aspects & VK_IMAGE_ASPECT_DEPTH_BIT) || (!depth && !stencil) || layer >= info.layers ||
        slice >= level.slices || info.samples != VK_SAMPLE_COUNT_1_BIT || info.type == VK_IMAGE_VIEW_TYPE_3D ||
        !tiles_depth(image->format, base) || image->extent.width != level.width ||
        image->extent.height != level.height || level.slice_bounds(slice).second > tiled_bytes ||
        tiled_bytes > UINT32_MAX)
        return false;
    const uint32_t pitch = uint32_t(align_up(level.width, 4));
    const VkDeviceSize texels = VkDeviceSize(pitch) * level.height;
    const auto values = scratch(texels * 4 + align_up(texels, 4));
    const auto elements = scratch(texels * (level.bpp / 8));
    constexpr auto src = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    recorder.image_access(image, {info.aspects, 0, 1, layer, 1}, src, VK_PIPELINE_STAGE_2_COPY_BIT,
                          VK_ACCESS_2_TRANSFER_READ_BIT);
    VkBufferImageCopy regions[2]{};
    regions[0].bufferOffset = values.slice.offset;
    regions[0].bufferRowLength = pitch;
    regions[0].imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, layer, 1};
    regions[0].imageExtent = {level.width, level.height, 1};
    regions[1] = regions[0];
    regions[1].bufferOffset = values.slice.offset + texels * 4;
    regions[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
    vkCmdCopyImageToBuffer(recorder.commands(), image->handle, src, values.slice.buffer, stencil ? 2 : 1, regions);
    barrier(VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    // Channels the copy leaves keep the guest's bytes, as do the three bytes after 0x1c's stencil.
    if (!depth || (depth_stencil(base) && !stencil) || base == 0x1c) {
        detile_into(level, slice, tiled.address, tiled_bytes, elements, pitch);
        barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    }
    const uint32_t flags = (depth ? abi::kConvFlagWriteDepth : 0u) | (stencil ? abi::kConvFlagWriteStencil : 0u);
    const auto job = pack_conversion_job(abi::KernelId::TileFromLinear, level.width, level.height, 0, unorm ? 1u : 0u,
                                         base, flags, pitch, pitch, 0, 0, level.height, 0, uint32_t(values.size),
                                         uint32_t(elements.size), values.slice.address, elements.slice.address);
    dispatch(kPackDepth, job, pixel_groups((level.width + 3) / 4, level.height));
    barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    const auto flags_tile = level.bpp | (level.depth_order ? abi::kConvFlagDepthOrder : 0u);
    const auto d = pack_conversion_dispatch(abi::KernelId::TileFromLinear, level.width, level.height, slice, base, base,
                                            flags_tile, pitch, level.pitch, level.tile_mode, level.swizzle,
                                            level.padded_height, level.slice_bytes, uint32_t(elements.size),
                                            uint32_t(tiled_bytes), elements.slice.address, tiled.address);
    dispatch(kTile, d.job, d.recipe.group_count);
    barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    return true;
}

TexelPipe::Scratch TexelPipe::stage(std::span<const uint8_t> bytes) {
    const auto copy = scratch(bytes.size());
    const auto staged = recorder.upload_data(std::as_bytes(bytes), 4);
    const VkBufferCopy region{staged.offset, copy.slice.offset, bytes.size()};
    vkCmdCopyBuffer(recorder.commands(), staged.buffer, copy.slice.buffer, 1, &region);
    barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    return copy;
}

void TexelPipe::tile_any(const ImagePtr &image, uint32_t mip, uint32_t layer, const TexelLevel &level, uint32_t slice,
                         Recorder::BufferSlice tiled, VkDeviceSize tiled_bytes) {
    const bool covered = (image->info.aspects & VK_IMAGE_ASPECT_DEPTH_BIT)
                             ? !mip && tile_depth(image, layer, level, slice, tiled, tiled_bytes, true, true)
                             : tile(image, mip, layer, level, slice, tiled, tiled_bytes);
    if (!covered) throw std::logic_error("texel pipe rejected a checked tile");
}

bool TexelPipe::merge(const ImagePtr &image, uint32_t mip, uint32_t layer, const TexelLevel &level, uint32_t slice,
                      std::span<const Patch> patches) {
    const auto [lo, hi] = slice_range(level, slice);
    const auto [first, end] = level.slice_bounds(slice);
    size_t patched = 0;
    for (const auto &patch : patches) {
        if (patch.offset < first || patch.offset + VkDeviceSize(patch.bytes.size()) > end) return false;
        patched += patch.bytes.size();
    }
    const bool depth = image->info.aspects & VK_IMAGE_ASPECT_DEPTH_BIT;
    const auto aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    const auto conversion =
        depth || level.format == 0x1b ? TexelPipe::conversion(level, image->format, aspect) : TexelConversion::Raw;
    const bool tiled_ok = depth ? !mip && level.depth_order && tiles_depth(image->format, level.format) &&
                                      layer < image->info.layers && slice < level.slices &&
                                      image->info.samples == VK_SAMPLE_COUNT_1_BIT &&
                                      image->extent.width == level.width && image->extent.height == level.height &&
                                      end <= hi && hi <= UINT32_MAX
                                : tiles(image, mip, layer, level, slice, hi);
    if (!tiled_ok || !conversion || !loads(level, slice, hi, *conversion, image, aspect, mip, layer)) return false;
    const auto tiled = scratch(hi - lo);
    Recorder::BufferSlice at_base{tiled.slice.buffer, tiled.slice.offset, tiled.slice.address - lo};
    tile_any(image, mip, layer, level, slice, at_base, hi);
    if (patched) {
        auto &bytes = patch_bytes;
        bytes.clear();
        bytes.reserve(patched);
        auto &copies = patch_copies;
        copies.clear();
        for (const auto &patch : patches) {
            if (patch.bytes.empty()) continue;
            copies.push_back({bytes.size(), tiled.slice.offset + (patch.offset - lo), patch.bytes.size()});
            bytes.insert(bytes.end(), patch.bytes.begin(), patch.bytes.end());
        }
        const auto staged = recorder.upload_data(std::as_bytes(std::span(bytes)), 4);
        for (auto &copy : copies) copy.srcOffset += staged.offset;
        vkCmdCopyBuffer(recorder.commands(), staged.buffer, tiled.slice.buffer, uint32_t(copies.size()), copies.data());
        barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    }
    load(level, slice, at_base.address, hi, *conversion, image, aspect, mip, layer, true);
    return true;
}

// Whether every texel of the slices read as to_level is the drawn depth texel at the same place, bit for bit.
bool TexelPipe::same_texels(const ImagePtr &from, const TexelLevel &from_level, uint64_t from_layers,
                            const TexelLevel &to_level, TexelConversion conversion, uint32_t to_layers) {
    const bool d16 =
        from->format == VK_FORMAT_D16_UNORM && from_level.format == 5 && conversion == TexelConversion::Raw;
    const bool d32 =
        (from->format == VK_FORMAT_D32_SFLOAT || from->format == VK_FORMAT_D32_SFLOAT_S8_UINT) &&
        from_level.format == 0x0e &&
        (conversion == TexelConversion::Raw || (conversion == TexelConversion::DepthFloat && to_level.format == 0x0e));
    return (d16 || d32) && from_level.bpp == to_level.bpp && from_level.pitch == to_level.pitch &&
           from_level.padded_height == to_level.padded_height && from_level.tile_mode == to_level.tile_mode &&
           from_level.swizzle == to_level.swizzle && from_level.slice_bytes == to_level.slice_bytes &&
           from_level.depth_order == to_level.depth_order && to_level.width <= from_level.width &&
           to_level.height <= from_level.height && uint32_t(std::countr_one(from_layers)) >= to_layers;
}

void TexelPipe::copy_texels(const ImagePtr &from, const ImagePtr &to, VkImageAspectFlagBits aspect, VkExtent2D size,
                            uint32_t layers) {
    const uint32_t bytes = from->format == VK_FORMAT_D16_UNORM ? 2 : 4;
    const VkDeviceSize plane = align_up(VkDeviceSize(size.width) * size.height * bytes, 4);
    const auto linear = scratch(plane * layers);
    constexpr auto copy = VK_PIPELINE_STAGE_2_COPY_BIT;
    constexpr auto src = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    recorder.queue_image_access(from, {from->info.aspects, 0, 1, 0, layers}, src, copy, VK_ACCESS_2_TRANSFER_READ_BIT);
    recorder.image_access(to, {to->info.aspects, 0, 1, 0, layers}, dst, copy, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    std::vector<VkBufferImageCopy> regions(layers);
    for (uint32_t layer = 0; layer < layers; ++layer) {
        regions[layer].bufferOffset = linear.slice.offset + layer * plane;
        regions[layer].imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, layer, 1};
        regions[layer].imageExtent = {size.width, size.height, 1};
    }
    vkCmdCopyImageToBuffer(recorder.commands(), from->handle, src, linear.slice.buffer, layers, regions.data());
    barrier(copy, VK_ACCESS_2_TRANSFER_WRITE_BIT, copy, VK_ACCESS_2_TRANSFER_READ_BIT);
    for (auto &region : regions) region.imageSubresource.aspectMask = aspect;
    vkCmdCopyBufferToImage(recorder.commands(), linear.slice.buffer, to->handle, dst, layers, regions.data());
}

bool TexelPipe::transcode(const ImagePtr &from, const TexelLevel &from_level, uint64_t from_layers, const ImagePtr &to,
                          const TexelLevel &to_level, TexelConversion conversion, VkImageAspectFlagBits aspect,
                          uint32_t to_layers, std::span<const uint8_t> guest) {
    const bool depth = from->info.aspects & VK_IMAGE_ASPECT_DEPTH_BIT;
    const uint32_t layers = std::min<uint32_t>(std::min(from->info.layers, from_level.slices), 64);
    const VkDeviceSize bytes = guest.size();
    bool any = false;
    for (uint32_t layer = 0; layer < layers; ++layer) {
        if (!(from_layers >> layer & 1)) continue;
        const bool covered =
            depth ? from_level.depth_order && tiles_depth(from->format, from_level.format) &&
                        from->info.samples == VK_SAMPLE_COUNT_1_BIT && from->info.type != VK_IMAGE_VIEW_TYPE_3D &&
                        from->extent.width == from_level.width && from->extent.height == from_level.height &&
                        from_level.slice_bounds(layer).second <= bytes && bytes <= UINT32_MAX
                  : tiles(from, 0, layer, from_level, layer, bytes);
        if (!covered) return false;
        any = true;
    }
    if (!any || !to_layers) return false;
    for (uint32_t layer = 0; layer < to_layers; ++layer)
        if (!loads(to_level, layer, bytes, conversion, to, aspect, 0, layer)) return false;
    if (same_texels(from, from_level, from_layers, to_level, conversion, to_layers)) {
        copy_texels(from, to, aspect, {to_level.width, to_level.height}, to_layers);
        return true;
    }
    // Tiled layers without padding that cover every byte need no guest copy underneath. 0x1c keeps
    // its padding bytes, and depth without the stencil it packs with keeps the stencil bytes.
    const bool keeps = depth && (from_level.format == 0x1c || (depth_stencil(from_level.format) &&
                                                               !(from->info.aspects & VK_IMAGE_ASPECT_STENCIL_BIT)));
    // A split thick tile leaves gaps between its slices.
    const uint32_t run = std::countr_one(from_layers);
    const bool whole =
        !keeps && from_level.width == from_level.pitch && from_level.height == from_level.padded_height &&
        VkDeviceSize(run) * from_level.slice_bytes >= bytes && from_level.slice_bounds(run - 1).second >= bytes;
    const auto tiled = whole ? scratch(bytes) : stage(guest);
    for (uint32_t layer = 0; layer < layers; ++layer)
        if (from_layers >> layer & 1) tile_any(from, 0, layer, from_level, layer, tiled.slice, bytes);
    for (uint32_t layer = 0; layer < to_layers; ++layer)
        load(to_level, layer, tiled.slice.address, bytes, conversion, to, aspect, 0, layer, true);
    return true;
}

} // namespace gx2::vk
