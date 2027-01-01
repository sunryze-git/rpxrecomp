#include "gx2_vk_resources.h"
#include "gx2_vk_debug.h"
#include "gx2_vk_scale.h"
#include "host_workers.h"
#include "latte_cp.h"
#include "latte_formats.h"
#include "latte_stats.h"
#include "platform.h"
#include <SDL3/SDL_timer.h>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <utility>

namespace gx2::vk {
namespace {
constexpr auto color_aspect = VK_IMAGE_ASPECT_COLOR_BIT;
constexpr VkImageUsageFlags sampled =
    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

VkFormat alternate(VkFormat format) {
    if (format == VK_FORMAT_R8G8B8A8_UNORM) return VK_FORMAT_R8G8B8A8_SRGB;
    if (format == VK_FORMAT_R8G8B8A8_SRGB) return VK_FORMAT_R8G8B8A8_UNORM;
    return VK_FORMAT_UNDEFINED;
}
// What a cached geometry key adds to the cache's byte budget.
size_t geometry_upload_bytes(const GeometryKey &key, const IndexBinding &binding) {
    return binding.owner ? (key.count ? size_t(binding.count) * 4 : size_t(key.size)) : 0;
}
ImageInfo info_for(const Surface &s, VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspects) {
    ImageInfo info{{s.width, s.height, 1}, format, usage, aspects};
    info.type = view_type(s);
    if (info.type == VK_IMAGE_VIEW_TYPE_3D) info.extent.depth = std::max(1u, uint32_t(s.depth));
    if (info.type == VK_IMAGE_VIEW_TYPE_CUBE) info.layers = 6;
    if (info.type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) info.layers = s.depth;
    if (info.type == VK_IMAGE_VIEW_TYPE_2D_ARRAY) info.layers = std::max(1u, uint32_t(s.depth));
    info.mips = std::clamp<uint32_t>(
        s.mip_levels, 1, std::bit_width(std::max({info.extent.width, info.extent.height, info.extent.depth})));
    info.samples = VkSampleCountFlagBits(1u << std::min(uint32_t(s.aa), 3u));
    info.alternate = alternate(format);
    return info;
}
constexpr uint32_t kFormatRgba8UnormRaw = __builtin_bswap32(0x1au);
constexpr uint32_t kFormatRgba8SrgbRaw = __builtin_bswap32(0x41au);

inline bool matches(const Surface &a, const Surface &b) {
    return a.dim.raw == b.dim.raw && a.width.raw == b.width.raw && a.height.raw == b.height.raw &&
           a.depth.raw == b.depth.raw && a.pitch.raw == b.pitch.raw && a.aa.raw == b.aa.raw &&
           a.tile_mode.raw == b.tile_mode.raw && a.swizzle.raw == b.swizzle.raw &&
           a.mip_levels.raw == b.mip_levels.raw && a.mipmaps.raw == b.mipmaps.raw &&
           a.image_size.raw == b.image_size.raw && a.mipmap_size.raw == b.mipmap_size.raw &&
           (!a.mipmap_size.raw || !std::memcmp(a.mip_offsets, b.mip_offsets, sizeof(a.mip_offsets))) &&
           (a.format.raw == b.format.raw ||
            ((a.format.raw == kFormatRgba8UnormRaw || a.format.raw == kFormatRgba8SrgbRaw) &&
             (b.format.raw == kFormatRgba8UnormRaw || b.format.raw == kFormatRgba8SrgbRaw)));
}

bool overlaps(uint32_t a, uint32_t as, uint32_t b, uint32_t bs) {
    return as && bs && uint64_t(a) < uint64_t(b) + bs && uint64_t(b) < uint64_t(a) + as;
}

bool overlaps(const Surface &s, uint32_t address, uint32_t bytes) {
    return overlaps(s.image, s.image_size, address, bytes) || overlaps(s.mipmaps, s.mipmap_size, address, bytes);
}

inline bool same_coverage(const Surface &a, const Surface &b) {
    return a.image.raw == b.image.raw && a.image_size.raw == b.image_size.raw && a.mipmaps.raw == b.mipmaps.raw &&
           a.mipmap_size.raw == b.mipmap_size.raw;
}

inline bool same_mip_mapping(const Surface &a, const Surface &b) {
    return a.mipmaps.raw == b.mipmaps.raw && a.mipmap_size.raw == b.mipmap_size.raw &&
           (!a.mipmap_size.raw || (a.tile_mode.raw == b.tile_mode.raw && a.swizzle.raw == b.swizzle.raw &&
                                   !std::memcmp(a.mip_offsets, b.mip_offsets, sizeof(a.mip_offsets))));
}

bool raw_color_transfer(const Surface &s) {
    const uint32_t base = s.format & 63;
    return !latte::packed_widths(base)[0] && (base < 0x2c || base > 0x2e) && base != 0x30 && base != 0x1b &&
           base != 0x11 && base != 0x12 && base != 0x13 && base != 0x1c && !is_block_compressed(s.format);
}

// GX2 stores A2 in bits 0..1, followed by B, G and R. Vulkan A2R10G10B10 stores A2 in bits 30..31.
void rotate_a2(std::vector<uint8_t> &rows, int shift) {
    for (size_t k = 0; k < rows.size(); k += 4) {
        uint32_t word;
        std::memcpy(&word, rows.data() + k, 4);
        word = std::rotr(word, shift);
        std::memcpy(rows.data() + k, &word, 4);
    }
}

bool transferable_color(const Surface &s) { return raw_color_transfer(s) || (s.format & 63) == 0x1b; }

std::vector<uint8_t> color_rows(const Surface &s, uint32_t mip, uint32_t layer) {
    uint32_t width, height;
    auto rows = read_level(s, mip, layer, width, height);
    if ((s.format & 63) == 0x1b) rotate_a2(rows, 2);
    return rows;
}

TextureSpan intersect(TextureSpan plane, TextureSpan range) {
    if (!range.size) return plane;
    const auto start = std::max(plane.addr, range.addr);
    const auto end = std::min(uint64_t(plane.addr) + plane.size, uint64_t(range.addr) + range.size);
    return {start, end > start ? uint32_t(end - start) : 0};
}

// The guest bytes of one mip level, all slices.
TextureSpan level_span(const Surface &s, uint32_t mip) {
    if (!mip) return {s.image, s.image_size};
    if (!s.mipmaps || mip >= s.mip_levels || mip > 13) return {};
    const uint32_t offset = mip == 1 ? 0u : uint32_t(s.mip_offsets[mip - 1]);
    if (offset >= s.mipmap_size) return {};
    return {s.mipmaps + offset, std::min(surface_level_info(s, mip).size, uint32_t(s.mipmap_size) - offset)};
}

uint32_t thin_layer_bytes(const Surface &s) {
    if ((s.dim != 1 && s.dim != 5) || s.mip_levels != 1 || s.aa || !s.depth || s.tile_mode == 3 || s.tile_mode == 7 ||
        (s.tile_mode > 7 && s.tile_mode != 16) || !s.tile_mode)
        return 0;
    const auto info = surface_level_info(s, 0);
    const uint32_t min_pitch = info.element_bpp < info.bpp ? 3 * uint32_t(s.width) : uint32_t(s.width);
    if (s.tile_mode == 1 && s.pitch >= min_pitch) {
        const uint64_t stride = uint64_t(s.pitch) * info.height * (info.element_bpp / 8);
        if (stride <= UINT32_MAX && stride * s.depth == s.image_size) return uint32_t(stride);
    }
    if (info.pitch != s.pitch || info.depth != s.depth || info.size != s.image_size) return 0;
    return info.size / info.depth;
}

// Color and depth view registers give the last selected slice, not the array's capacity.
// A shorter view of the same thin-tiled array keeps the backing and its other layers.
bool array_prefix(const Surface &array, const Surface &view) {
    if (array.dim != 5 || array.depth <= view.depth || array.format != view.format || array.aa != view.aa ||
        array.width != view.width || array.height != view.height || array.pitch != view.pitch ||
        array.tile_mode != view.tile_mode || array.swizzle != view.swizzle)
        return false;
    const uint32_t stride = thin_layer_bytes(array);
    return stride && stride == thin_layer_bytes(view);
}

TextureSpan target_span(const Surface &s, uint32_t mip, uint32_t layer) {
    if (!mip && s.dim == 5 && layer < s.depth) {
        if (const uint32_t stride = thin_layer_bytes(s)) return {s.image + layer * stride, stride};
    }
    return level_span(s, mip);
}

// The size of one face of a color target that draws a cube, or zero.
uint32_t face_bytes(const Surface &s) { return s.depth == 6 ? thin_layer_bytes(s) : 0; }

// The index of a plane in Target::reload: the level of a mipmapped target, else the layer.
uint32_t discard_bit(const Image &image, uint32_t mip, uint32_t layer) { return image.info.mips > 1 ? mip : layer; }

uint32_t plane_count(const Image &image) { return image.info.mips > 1 ? image.info.mips : image.info.layers; }

uint64_t plane_bit(uint32_t n) { return 1ull << std::min(n, 63u); }

// The guest bytes of the planes at one Target::reload index.
TextureSpan plane_span(const Surface &s, const Image &image, uint32_t n) {
    return image.info.mips > 1 ? level_span(s, n) : target_span(s, 0, n);
}

// The guest bytes a full clear of one plane replaces, or none when the plane shares them.
TextureSpan cleared_span(const Surface &s, uint32_t mip, uint32_t layer) {
    if (s.dim == 1 && s.depth == 1 && !layer) return level_span(s, mip);
    if (s.dim == 5 && !mip && layer < s.depth && thin_layer_bytes(s)) return target_span(s, 0, layer);
    return {};
}

// How read_level addresses one level's elements.
LevelInfo level_addressing(const Surface &s, uint32_t mip) {
    auto info = surface_level_info(s, mip);
    const uint32_t min_pitch = info.element_bpp < info.bpp ? 3 * uint32_t(s.width) : uint32_t(s.width);
    if (!mip && info.tile_mode == 1 && s.pitch >= min_pitch &&
        uint64_t(s.pitch) * info.height * info.depth * (info.element_bpp / 8) <= s.image_size)
        info.pitch = s.pitch;
    return info;
}

// Whether a target of one face has the bytes and tiling of that face in a cube's level.
bool draws_face(const Surface &cube, const LevelInfo &level, uint32_t face, const Surface &target) {
    const uint64_t bytes = uint64_t(level.pitch) * level.height * (level.element_bpp / 8);
    const auto drawn = level_addressing(target, 0);
    if (target.depth != 1 || thin_layer_bytes(target) != bytes || drawn.tile_mode != level.tile_mode ||
        drawn.pitch != level.pitch || drawn.height != level.height || drawn.bpp != level.bpp)
        return false;
    if (level.tile_mode < 4 || level.tile_mode == 16) return true;
    // Macro tiling rotates each slice by one bank and swizzles pipe and bank by bits 8 to 10.
    return !(bytes % 2048) && (((cube.swizzle >> 8) + 2 * face) & 7) == ((target.swizzle >> 8) & 7);
}

// A scratch guest address space. Plane writes cover whole tiled levels, padding included, so stores tile
// into it and copy only the owned bytes to guest memory, where CPU threads run concurrently.
std::shared_ptr<uint8_t> map_shadow() {
    uint8_t *base = platform::map(1ull << 32);
    if (!base) throw std::runtime_error("shadow guest memory");
    return {base, [](uint8_t *p) { platform::unmap(p, 1ull << 32); }};
}

// Copies src over dst where dst still holds before, so a concurrent CPU write wins.
void copy_unchanged(uint8_t *dst, const uint8_t *src, const uint8_t *before, uint32_t size,
                    uint8_t *baseline_dst = nullptr) {
    // Copies one element, or returns false if dst no longer holds before.
    auto copy = [&]<typename T>(uint32_t at, T expected) {
        T desired;
        std::memcpy(&expected, before + at, sizeof(T));
        std::memcpy(&desired, src + at, sizeof(T));
        auto *to = reinterpret_cast<T *>(dst + at);
        if (expected == desired
                ? __atomic_load_n(to, __ATOMIC_RELAXED) != expected
                : !__atomic_compare_exchange_n(to, &expected, desired, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            return false;
        if (baseline_dst) std::memcpy(baseline_dst + at, &desired, sizeof(T));
        return true;
    };
    auto bytes = [&](uint32_t from, uint32_t to) {
        for (; from < to; ++from) copy(from, uint8_t{});
    };
    uint32_t n = std::min<uint32_t>(size, (8 - uintptr_t(dst) % 8) % 8);
    bytes(0, n);
    for (; n + 8 <= size; n += 8)
        if (!copy(n, uint64_t{})) bytes(n, n + 8);
    bytes(n, size);
}

bool outside_differs_from_baseline(TextureSpan part, TextureSpan clipped, const uint8_t *part_bytes,
                                   const uint8_t *baseline) {
    if (!baseline) return true;
    if (clipped.addr > part.addr && std::memcmp(part_bytes, baseline + part.addr, clipped.addr - part.addr) != 0)
        return true;
    const uint64_t clipped_end = uint64_t(clipped.addr) + clipped.size;
    const uint64_t part_end = uint64_t(part.addr) + part.size;
    if (clipped_end < part_end &&
        std::memcmp(part_bytes + (clipped_end - part.addr), baseline + clipped_end, part_end - clipped_end) != 0)
        return true;
    return false;
}

// Points this thread's MEM at other memory for one scope.
struct MemoryScope {
    uint8_t *const saved;
    explicit MemoryScope(uint8_t *memory) : saved(std::exchange(ppc_mem, memory)) {}
    ~MemoryScope() { ppc_mem = saved; }
    MemoryScope(const MemoryScope &) = delete;
    MemoryScope &operator=(const MemoryScope &) = delete;
};

std::optional<uint64_t> guest_contents(const Surface &s) {
    const auto *base = mapped_memory(s.image, s.image_size);
    if (!base || !s.image_size) return {};
    uint64_t hash = hash_bytes(base, s.image_size);
    if (s.mipmaps && s.mipmap_size) {
        const auto *mips = mapped_memory(s.mipmaps, s.mipmap_size);
        if (!mips) return {};
        hash = hash_bytes(mips, s.mipmap_size, hash);
    }
    return hash;
}

void copy_bc_blocks(Device &device, Recorder &r, const ImagePtr &from, const ImagePtr &to, uint32_t guest_format,
                    BcDecoder *decoder) {
    const auto block_bytes = format_bits(guest_format) / 8;
    uint32_t bw = (to->extent.width + 3) / 4, bh = (to->extent.height + 3) / 4;
    if (bw > from->extent.width || bh > from->extent.height ||
        (block_bytes == 8 ? from->format != VK_FORMAT_R16G16B16A16_UINT : from->format != VK_FORMAT_R32G32B32A32_UINT))
        throw std::invalid_argument("invalid integer color target for BC blocks");
    if (to->info.block_view == from->format) {
        const VkImageSubresourceRange sub{color_aspect, 0, 1, 0, 1};
        const auto src = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        r.queue_image_access(from, sub, src, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        r.image_access(to, sub, dst, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        const VkImageSubresourceLayers plane{color_aspect, 0, 0, 1};
        const VkImageCopy copy{plane, {}, plane, {}, {bw, bh, 1}};
        vkCmdCopyImage(r.commands(), from->handle, src, to->handle, dst, 1, &copy);
        return;
    }
    auto buffer = std::make_shared<TransferBuffer>(device, VkDeviceSize(bw) * bh * block_bytes);
    r.retain(buffer);
    VkImageSubresourceRange sub{color_aspect, 0, 1, 0, 1};
    r.queue_image_access(from, sub, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT,
                         VK_ACCESS_2_TRANSFER_READ_BIT);
    r.image_access(to, sub, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT,
                   VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {color_aspect, 0, 0, 1};
    copy.imageExtent = {bw, bh, 1};
    auto cmd = r.commands();
    vkCmdCopyImageToBuffer(cmd, from->handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer->handle, 1, &copy);
    VkBufferMemoryBarrier2 bar{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
    bar.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    bar.dstStageMask = decoder ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_2_COPY_BIT;
    bar.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    bar.dstAccessMask = decoder ? VK_ACCESS_2_SHADER_STORAGE_READ_BIT : VK_ACCESS_2_TRANSFER_READ_BIT;
    bar.srcQueueFamilyIndex = bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bar.buffer = buffer->handle;
    bar.size = VK_WHOLE_SIZE;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.bufferMemoryBarrierCount = 1;
    dep.pBufferMemoryBarriers = &bar;
    device.cmd_pipeline_barrier2(cmd, &dep);
    if (decoder) {
        VkBufferDeviceAddressInfo ai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        ai.buffer = buffer->handle;
        decoder->decode(guest_format, vkGetBufferDeviceAddress(device.logical(), &ai), bw, bw * bh * block_bytes, to, 0,
                        0);
        return;
    }
    copy.imageExtent = to->info.extent;
    vkCmdCopyBufferToImage(cmd, buffer->handle, to->handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
}

// Copy the common pixels of an array, cube, or volume without routing them
// through guest RAM. Each Vulkan volume mip has one layout for all its z slices.
void copy_planes(Recorder &r, const ImagePtr &from, const ImagePtr &to) {
    const bool src_volume = from->info.type == VK_IMAGE_VIEW_TYPE_3D;
    const bool dst_volume = to->info.type == VK_IMAGE_VIEW_TYPE_3D;
    for (uint32_t mip = 0; mip < std::min(from->info.mips, to->info.mips); ++mip) {
        const auto planes = std::min(src_volume ? std::max(1u, from->info.extent.depth >> mip) : from->info.layers,
                                     dst_volume ? std::max(1u, to->info.extent.depth >> mip) : to->info.layers);
        const VkImageLayout src = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        r.queue_image_access(from, {color_aspect, mip, 1, 0, src_volume ? 1u : planes}, src,
                             VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        r.image_access(to, {color_aspect, mip, 1, 0, dst_volume ? 1u : planes}, dst, VK_PIPELINE_STAGE_2_COPY_BIT,
                       VK_ACCESS_2_TRANSFER_WRITE_BIT);
        std::vector<VkImageCopy> regions(planes);
        for (uint32_t p = 0; p < planes; ++p) {
            auto &copy = regions[p];
            copy.srcSubresource = {color_aspect, mip, src_volume ? 0u : p, 1};
            copy.dstSubresource = {color_aspect, mip, dst_volume ? 0u : p, 1};
            if (src_volume) copy.srcOffset.z = p;
            if (dst_volume) copy.dstOffset.z = p;
            copy.extent = {std::max(1u, std::min(from->extent.width, to->extent.width) >> mip),
                           std::max(1u, std::min(from->extent.height, to->extent.height) >> mip), 1};
        }
        vkCmdCopyImage(r.commands(), from->handle, src, to->handle, dst, regions.size(), regions.data());
    }
}
}

static std::optional<bool> detile_override() {
    static const auto value = []() -> std::optional<bool> {
        const char *mode = std::getenv("RECOMP_VK_GPU_DETILE");
        if (mode && std::string_view(mode) == "0") return false;
        if (mode && std::string_view(mode) == "1") return true;
        return {};
    }();
    return value;
}

bool gpu_detile() { return detile_override().value_or(true); }

bool gpu_guest_upload(const Device &device, bool partial) {
    // The compute pipe stages a whole slice, even for a single changed row.
    return detile_override().value_or(!partial && !device.hardware.is_uma &&
                                      device.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU);
}

std::span<const ReadbackReason> gpu_readbacks() {
    static constexpr ReadbackReason gpu[] = {ReadbackReason::StreamAlias, ReadbackReason::StreamOut};
    static constexpr ReadbackReason cpu[] = {ReadbackReason::StreamAlias, ReadbackReason::StreamOut,
                                             ReadbackReason::CopyDepth, ReadbackReason::Reinterpret,
                                             ReadbackReason::ReloadReconciled};
    return gpu_detile() ? std::span<const ReadbackReason>(gpu) : std::span<const ReadbackReason>(cpu);
}

std::array<TextureSpan, 2> surface_spans(const Surface &s) {
    return {TextureSpan{s.image, s.image_size}, TextureSpan{s.mipmaps, s.mipmap_size}};
}

bool overlaps(TextureSpan a, TextureSpan b) { return overlaps(a.addr, a.size, b.addr, b.size); }

VkFormat guest_format(uint32_t format) {
    if (format == 0x111) return VK_FORMAT_R32G32_UINT;
    if (format == 0x11C) return VK_FORMAT_R32_UINT;
    const uint32_t base = format & 63;
    const bool sign = format & 0x200, integer = format & 0x100, srgb = format & 0x400;
    const auto rgba = srgb ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_R8G8B8A8_UNORM;
    switch (base) {
    case 1:
        return integer ? (sign ? VK_FORMAT_R8_SINT : VK_FORMAT_R8_UINT)
                       : (sign ? VK_FORMAT_R8_SNORM : VK_FORMAT_R8_UNORM);
    case 2:
    case 3:
    case 8:
    case 9:
    case 10:
    case 11:
    case 12:
    case 0x2c: return rgba;
    case 5:
        return integer ? (sign ? VK_FORMAT_R16_SINT : VK_FORMAT_R16_UINT)
                       : (sign ? VK_FORMAT_R16_SNORM : VK_FORMAT_R16_UNORM);
    case 6: return VK_FORMAT_R16_SFLOAT;
    case 7:
        return integer ? (sign ? VK_FORMAT_R8G8_SINT : VK_FORMAT_R8G8_UINT)
                       : (sign ? VK_FORMAT_R8G8_SNORM : VK_FORMAT_R8G8_UNORM);
    case 0xd: return sign ? VK_FORMAT_R32_SINT : VK_FORMAT_R32_UINT;
    case 0xe: return VK_FORMAT_R32_SFLOAT;
    case 0xf:
        return integer ? (sign ? VK_FORMAT_R16G16_SINT : VK_FORMAT_R16G16_UINT)
                       : (sign ? VK_FORMAT_R16G16_SNORM : VK_FORMAT_R16G16_UNORM);
    case 0x10: return VK_FORMAT_R16G16_SFLOAT;
    case 0x11:
    case 0x12:
    case 0x1c:
    case 0x1e: return VK_FORMAT_R32G32_SFLOAT;
    case 0x16: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    case 0x1b: return integer && !sign ? VK_FORMAT_A2B10G10R10_UINT_PACK32 : VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    case 0x19:
        return (integer && !sign) || format == 0x319 ? VK_FORMAT_A2B10G10R10_UINT_PACK32
                                                     : VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    case 0x1d: return sign ? VK_FORMAT_R32G32_SINT : VK_FORMAT_R32G32_UINT;
    case 0x1a:
        return integer ? (sign ? VK_FORMAT_R8G8B8A8_SINT : VK_FORMAT_R8G8B8A8_UINT)
               : sign  ? VK_FORMAT_R8G8B8A8_SNORM
                       : rgba;
    case 0x1f:
    case 0x2d:
        return integer          ? (sign ? VK_FORMAT_R16G16B16A16_SINT : VK_FORMAT_R16G16B16A16_UINT)
               : format & 0x800 ? VK_FORMAT_R16G16B16A16_SFLOAT
               : sign           ? VK_FORMAT_R16G16B16A16_SNORM
                                : VK_FORMAT_R16G16B16A16_UNORM;
    case 0x20:
    case 0x2e: return VK_FORMAT_R16G16B16A16_SFLOAT;
    case 0x22: return sign ? VK_FORMAT_R32G32B32A32_SINT : VK_FORMAT_R32G32B32A32_UINT;
    case 0x23:
    case 0x30: return VK_FORMAT_R32G32B32A32_SFLOAT;
    case 0x31: return srgb ? VK_FORMAT_BC1_RGBA_SRGB_BLOCK : VK_FORMAT_BC1_RGBA_UNORM_BLOCK;
    case 0x32: return srgb ? VK_FORMAT_BC2_SRGB_BLOCK : VK_FORMAT_BC2_UNORM_BLOCK;
    case 0x33: return srgb ? VK_FORMAT_BC3_SRGB_BLOCK : VK_FORMAT_BC3_UNORM_BLOCK;
    case 0x34: return sign ? VK_FORMAT_BC4_SNORM_BLOCK : VK_FORMAT_BC4_UNORM_BLOCK;
    case 0x35: return sign ? VK_FORMAT_BC5_SNORM_BLOCK : VK_FORMAT_BC5_UNORM_BLOCK;
    default: throw std::invalid_argument("unsupported Latte image format " + std::to_string(format));
    }
}

abi::NumericClass numeric_class(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8_SINT:
    case VK_FORMAT_R8G8_SINT:
    case VK_FORMAT_R8G8B8A8_SINT:
    case VK_FORMAT_R16_SINT:
    case VK_FORMAT_R16G16_SINT:
    case VK_FORMAT_R16G16B16A16_SINT:
    case VK_FORMAT_R32_SINT:
    case VK_FORMAT_R32G32_SINT:
    case VK_FORMAT_R32G32B32A32_SINT: return abi::NumericClass::SInt;
    case VK_FORMAT_R8_UINT:
    case VK_FORMAT_R8G8_UINT:
    case VK_FORMAT_R8G8B8A8_UINT:
    case VK_FORMAT_R16_UINT:
    case VK_FORMAT_R16G16_UINT:
    case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R32_UINT:
    case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R32G32B32A32_UINT:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32: return abi::NumericClass::UInt;
    default: return abi::NumericClass::Float;
    }
}

float depth_clear_value(VkFormat format, float depth) {
    if (format != VK_FORMAT_D16_UNORM) return depth;
    const double exact = std::floor(double(depth) * 65535 + 0.5) / 65535;
    // Stay at or above the code, so that a driver that truncates still stores it.
    const float value = float(exact);
    return value < exact ? std::nextafter(value, 1.f) : value;
}

uint32_t guest_channels(uint32_t format) {
    // As measured, FLOAT_X8_X24 returns its depth in every lane.
    if (format == 0x11C || ((format & 63) == 0x1c && (format & 0x800))) return 1;
    return latte::format_layout(format & 63).channels;
}

uint32_t component_swizzle(uint32_t format, uint32_t component_map) {
    // Missing channels repeat in order. The 0x1B upload moves the low two bits into Vulkan's alpha field.
    static constexpr auto defaults = [] {
        std::array<uint32_t, 64> maps{};
        for (unsigned base = 0; base < maps.size(); ++base)
            for (unsigned i = 0; i < 4; ++i) maps[base] = (maps[base] << 8) | (i % latte::format_layout(base).channels);
        return maps;
    }();
    const uint32_t base = format & 63;
    uint32_t lanes = defaults[base];
    if (base == 0x1b) lanes = (format & 0x300) == 0x100 ? 0x03000102 : 0x03020100;
    if (base == 0x1c && guest_channels(format) == 1) lanes = 0;
    if (component_map == 0x00010203) return lanes;
    // Selector 6 maps to integer one or floating-point zero in a native view.
    const uint32_t six = numeric_class_from_guest(format) == abi::NumericClass::Float ? 4u : 5u;
    uint32_t out = 0;
    for (unsigned i = 0; i < 4; ++i) {
        const uint32_t sel = (component_map >> (24 - i * 8)) & 7u;
        const uint32_t lane = (lanes >> (24 - (sel & 3) * 8)) & 255;
        out = (out << 8) | (sel < 4 ? lane : sel == 6 ? six : sel == 7 ? 4u : sel);
    }
    return out;
}

namespace {
// Converts a float border channel the way the console stores it in a normalized or integer channel of `bits`.
uint32_t quantize_border(float v, uint32_t bits, bool sign, bool integer) {
    // The console returns 0 for any border of a 32-bit integer channel.
    if (bits >= 32 || std::isnan(v)) return 0;
    const float scale = float((1u << (bits - sign)) - 1);
    const long q = std::lround(std::clamp(v, sign ? -1.f : 0.f, 1.f) * scale);
    return integer ? uint32_t(int32_t(q)) : std::bit_cast<uint32_t>(float(q) / scale);
}
}

std::array<uint32_t, 4> lane_border(uint32_t format, uint32_t view_swizzle, uint32_t type, const uint32_t *custom) {
    const uint32_t one =
        numeric_class_from_guest(format) == abi::NumericClass::Float ? std::bit_cast<uint32_t>(1.f) : 1u;
    const uint32_t rgb = type == 2 ? one : 0u;
    std::array<uint32_t, 4> color{rgb, rgb, rgb, type ? one : 0u};
    const uint32_t n = guest_channels(format);
    const auto base = format & 63;
    const bool scalar = base == 1 || base == 5 || base == 6 || base == 0xe;
    const bool pair = base == 7 || base == 0xf || base == 0x10;
    auto narrow_source = [&](unsigned channel) {
        // An X constant selects border A for scalar views. For pairs a Z constant selects G instead of A.
        if (scalar) return (view_swizzle & (4u << 24)) ? 3u : 0u;
        if (pair) {
            const unsigned first = (view_swizzle >> 24) & 1u;
            if (channel == first) return 0u;
            return (view_swizzle & (4u << 8)) ? 1u : 3u;
        }
        return n == 2 && channel == 1 ? 3u : channel;
    };
    auto source = [&](unsigned lane) {
        if (view_swizzle == 0x00010203u) return lane;
        // The green selector chooses forward or reversed channel order for both lookups.
        const unsigned sel = (view_swizzle >> (24 - 8 * lane)) & 7u;
        if (sel >= 4) return lane;
        const bool reverse = view_swizzle & (2u << 16);
        return reverse ? 3u - ((view_swizzle >> (8 * sel)) & 3u) : (view_swizzle >> (24 - 8 * sel)) & 3u;
    };
    if (base == 0x19) {
        // Border codes use the selected channel width, including two bits for alpha.
        for (unsigned c = 0; c < 4; ++c) {
            const uint32_t sel = (view_swizzle >> (24 - c * 8)) & 255u;
            if (sel >= 4) continue;
            const uint32_t width = sel == 3 ? 2 : 10;
            const uint32_t mask = (1u << width) - 1;
            const auto src = source(c);
            const float v =
                type == 3 && custom ? std::bit_cast<float>(custom[src]) : float(type == 2 || (type && src == 3));
            const uint32_t code = quantize_border(v, width, format & 0x200, true) & mask;
            color[c] = (format & 0x100) ? code : std::bit_cast<uint32_t>(float(code) / float(mask));
        }
    } else if (type == 3 && custom) {
        const auto bits = latte::format_layout(format & 63).bits;
        const bool sign = format & 0x200, integer = format & 0x100, plain = !(format & 0xc00);
        for (unsigned c = 0; c < 4; ++c) {
            const uint32_t word = custom[narrow_source(c)];
            const float v = std::bit_cast<float>(word);
            if (bits[c] && plain) color[c] = quantize_border(v, bits[c], sign, integer);
            else if ((format & 63) == 0x16)
                color[c] = std::bit_cast<uint32_t>(std::clamp(v, 0.f, c == 2 ? 64512.f : 65024.f));
            else color[c] = word;
        }
    } else if (scalar || n == 2) {
        const auto fixed = color;
        for (unsigned c = 0; c < n; ++c) color[c] = fixed[narrow_source(c)];
    }
    // Route full-width channels after conversion. Packed RGB10 uses the source before conversion.
    const bool route = base == 0x1a || base == 0x1f || base == 0x20 || base == 0x22 || base == 0x23;
    std::array<uint32_t, 4> out{};
    for (unsigned k = 0; k < 4; ++k) {
        const uint32_t sel = (view_swizzle >> (24 - k * 8)) & 255u;
        if (sel >= 4) out[k] = sel == 5 ? one : 0u;
        else if (scalar || pair) out[k] = color[sel % n];
        else out[k] = color[route ? source(k) : k % n];
    }
    return out;
}

VkFormat Resources::native_packed_format(uint32_t format, VkFormat fallback) const {
    // Sampled textures are also copied in and out.
    constexpr VkFormatFeatureFlags needed = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                            VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                                            VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    auto usable = [&](VkFormat f) { return (device.optimal_features(f) & needed) == needed; };
    VkFormat native = VK_FORMAT_UNDEFINED;
    if (format == 0x08) native = VK_FORMAT_B5G6R5_UNORM_PACK16;
    else if (format == 0x0a && device.maintenance5) native = VK_FORMAT_A1B5G5R5_UNORM_PACK16_KHR;
    else if (format == 0x0b && device.format_a4b4g4r4) native = VK_FORMAT_A4B4G4R4_UNORM_PACK16;
    if (native && usable(native)) return native;
    if (!latte::packed_exact_in_rgba8(format & 63) && usable(VK_FORMAT_R32G32B32A32_SFLOAT))
        return VK_FORMAT_R32G32B32A32_SFLOAT;
    return fallback;
}

bool border_exact(uint32_t format, VkFormat view_format) {
    if (view_format != VK_FORMAT_R8G8B8A8_UNORM && view_format != VK_FORMAT_R8G8B8A8_SRGB) return true;
    for (uint32_t bits : latte::format_layout(format & 63).bits)
        if (bits && bits < 8) return false;
    return true;
}

uint32_t Resources::depth_clear_color(const Surface &s, uint64_t drawn) {
    auto clear = depth_clears.find(s.image);
    if (clear == depth_clears.end() || s.image_size > clear->second.size || drawn > clear->second.revision) return 0;
    auto *depth = depths.get(s.image);
    if (depth && depth->revision > clear->second.revision) return 0;
    if (clear->second.guest->changed_in_range({s.image, s.image_size}, invalidation_counts.target_bytes)) {
        depth_clears.erase(clear);
        return 0;
    }
    return clear->second.word;
}

bool Resources::has_plane(const Surface &s, uint32_t mip, uint32_t layer) {
    const auto info = info_for(s, VK_FORMAT_UNDEFINED, 0, 0);
    return mip < info.mips && layer < (info.type == VK_IMAGE_VIEW_TYPE_3D ? info.extent.depth : info.layers);
}

void Resources::sync_image(Target &t) {
    if (!t.home.image || t.image_revision == t.revision) return;
    const auto &[from, mip, layer] = t.home;
    if (before_texture_overwrite && (!image_written_in_pending || image_written_in_pending(from.get())))
        before_texture_overwrite();
    previous_colors.try_emplace(t.layout.image, t);
    constexpr auto src = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const uint32_t layers = t.image->info.layers;
    recorder.queue_image_access(from, {color_aspect, mip, 1, layer, layers}, src, VK_PIPELINE_STAGE_2_COPY_BIT,
                                VK_ACCESS_2_TRANSFER_READ_BIT);
    recorder.image_access(t.image, {color_aspect, 0, 1, 0, layers}, dst, VK_PIPELINE_STAGE_2_COPY_BIT,
                          VK_ACCESS_2_TRANSFER_WRITE_BIT);
    const VkImageCopy region{
        {color_aspect, mip, layer, layers}, {}, {color_aspect, 0, 0, layers}, {}, t.image->info.extent};
    vkCmdCopyImage(recorder.commands(), from->handle, src, t.image->handle, dst, 1, &region);
    t.image_revision = t.revision;
}

void Resources::leave_home(Target &t) {
    sync_image(t);
    previous_colors.try_emplace(t.layout.image, t);
    t.home = t.offer = {};
    t.offer_frame = frame + kHomeRestFrames;
    bump_rt_samples();
    ++target_version_epoch;
}

BorrowedView Resources::bind_color(Target &t, const Surface &s, uint32_t mip, uint32_t layer) {
    if (!t.image || t.reload || !(matches(t.layout, s) || (layer < s.depth && array_prefix(t.layout, s))) ||
        mip >= t.image->info.mips || layer >= t.image->info.layers)
        return {};
    const VkFormat format = (s.format.raw == t.cached_fmt_raw && t.cached_fmt_vk != VK_FORMAT_UNDEFINED)
                                ? t.cached_fmt_vk
                                : guest_format(s.format);
    const auto req_samples =
        s.aa.raw ? VkSampleCountFlagBits(1u << std::min(uint32_t(s.aa), 3u)) : VK_SAMPLE_COUNT_1_BIT;
    if (t.image->info.samples != req_samples || (t.image->format != format && t.image->info.alternate != format))
        return {};
    if (t.offer.image) [[unlikely]] {
        if (t.offer_revision == t.revision && render_scale() == 1) {
            previous_colors.try_emplace(t.layout.image, t);
            // The sample copied from the pixels this target drew last, wherever they were.
            if (!t.home.image) t.image_revision = t.revision;
            t.home = std::move(t.offer);
            t.home_memos = {};
            bump_rt_samples();
        }
        t.offer = {};
    }
    t.cached_fmt_raw = s.format.raw;
    t.cached_fmt_vk = format;
    if (t.home.image) {
        // Cubes keep their native size.
        if (render_scale() != 1) return {};
        const VkImageSubresourceRange sub{color_aspect, t.home.mip, 1, t.home.layer + layer, 1};
        return {
            &t.home.image,
            resolve_view(t.home.image, t.home_memos, t.home_memo_pos, format, VK_IMAGE_VIEW_TYPE_2D, sub, 0x00010203u),
            sub, format, &t};
    }
    const VkImageSubresourceRange sub{color_aspect, mip, 1, layer, 1};
    return {&t.image,
            resolve_view(t.image, t.view_memos, t.view_memo_pos, format, VK_IMAGE_VIEW_TYPE_2D, sub, 0x00010203u), sub,
            format, &t};
}

BorrowedView Resources::color_fast(const Surface &s, uint32_t mip, uint32_t layer, void (*consume_fn)(void *),
                                   void *consume_ctx, bool discard_reload) {
    if (stream_out.dirty) materialize_stream_outputs(surface_spans(s));
    auto &mru = color_mru[(s.image.raw * 0x9E3779B1u) >> 29];
    if (mru.target && mru.addr_raw == s.image.raw) {
        if (const auto bound = bind_color(*mru.target, s, mip, layer); bound.owner) return bound;
    } else if (auto *found = colors.get(s.image); found && (found->home.image || found->offer.image)) {
        if (const auto bound = bind_color(*found, s, mip, layer); bound.owner) {
            mru = {s.image.raw, found};
            return bound;
        }
    }
    if (!has_plane(s, mip, layer)) throw std::invalid_argument("GX2 color view outside its surface");
    const Consume consume{consume_fn, consume_ctx};
    VkFormat format = guest_format(s.format);
    if ((format == VK_FORMAT_R8G8B8A8_SNORM || format == VK_FORMAT_R16G16B16A16_UNORM ||
         format == VK_FORMAT_A2R10G10B10_UNORM_PACK32) &&
        !(device.optimal_features(format) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))
        throw std::invalid_argument("GX2 unsupported normalized color attachment");
    auto info = info_for(s, format, sampled | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, color_aspect);
    auto &t = colors[s.image];
    if (t.home.image) leave_home(t);
    if (info.type == VK_IMAGE_VIEW_TYPE_3D) {
        info.type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        info.layers = std::exchange(info.extent.depth, 1);
    }
    bool compatible = t.image && t.image->extent.width == s.width && t.image->extent.height == s.height &&
                      (t.image->format == format || t.image->info.alternate == format);
    // A full clear of the only plane replaces every pixel. Bytes outside the new coverage are
    // stored when the coverage changes.
    const bool replaced = discard_reload && compatible && t.image->info.layers == 1 && t.image->info.mips == 1 &&
                          info.layers == 1 && info.mips == 1 && !mip && !layer;
    if (t.reload) {
        if (!compatible) {
            store_replaced(t, discard_reload ? cleared_span(s, mip, layer) : TextureSpan{}, false);
            t.reload = 0;
            bump_rt_samples();
            ++target_version_epoch;
        } else if (replaced) {
            recorder.discard_plane(t.image, mip, layer);
            t.reload = 0;
            t.saved_hash.reset();
            if (t.guest) t.guest->refresh();
            bump_rt_samples();
            ++target_version_epoch;
        } else if (!discard_plane(t, s, mip, layer, discard_reload)) {
            reload_reconciled(t, false);
        }
    }
    const bool remapped = compatible && !same_mip_mapping(t.layout, s);
    if (remapped && t.planes.has_non_zero_mip()) {
        if (consume) consume();
        auto old_mips = t;
        old_mips.planes.erase_zero_mip();
        store_target(old_mips, old_mips.layout, false, false, {}, "remapped_mips");
        t.owned = std::move(old_mips.owned);
    }
    const bool prefix = compatible && !remapped && layer < s.depth && array_prefix(t.layout, s);
    if (compatible && !prefix) reconcile_coverage(t, s, false, consume, replaced);
    const bool allocate = !compatible || t.image->info.samples != info.samples || t.image->info.layers < info.layers ||
                          t.image->info.mips < info.mips;
    if (allocate) {
        if (compatible) {
            info.format = t.image->format;
            info.alternate = t.image->info.alternate;
        }
        std::shared_ptr<Image> image;
        try {
            image = std::make_shared<Image>(device, info);
        } catch (...) {
            if (!t.image) {
                colors.erase(s.image);
                clear_target_mru();
            }
            throw;
        }
        VkClearColorValue initial{};
        // Uniform integer texels survive tiling unchanged. Load a CPU fill with the first render pass.
        if (!t.image && !discard_reload && info.type == VK_IMAGE_VIEW_TYPE_2D && info.mips == 1 &&
            info.samples == VK_SAMPLE_COUNT_1_BIT && format == VK_FORMAT_R32G32B32A32_UINT &&
            s.image_size >= sizeof(initial.uint32)) {
            const auto *bytes = mapped_memory(s.image, s.image_size);
            if (bytes && !std::memcmp(bytes, bytes + sizeof(initial.uint32), s.image_size - sizeof(initial.uint32)))
                std::memcpy(initial.uint32, bytes, sizeof(initial.uint32));
        }
        // This backing may contain a raw depth clear written for the color view. A replaced target of
        // another size or format at the same address keeps no pixels, so only a draw after the clear rules it out.
        if ((!t.revision || !compatible) && format == VK_FORMAT_R8G8B8A8_UNORM && info.type == VK_IMAGE_VIEW_TYPE_2D &&
            info.mips == 1 && info.samples == VK_SAMPLE_COUNT_1_BIT) {
            uint32_t word = depth_clear_color(s, t.drawn);
            for (unsigned c = 0; c < 4; ++c) initial.float32[c] = ((word >> (8 * c)) & 255) / 255.f;
        }
        (void)recorder.commands();
        image->initialize_clear({.color = initial}, discard_reload ? size_t(layer) * info.mips + mip : SIZE_MAX);
        if (compatible && t.revision) {
            if (consume) consume();
            copy_pixels(t.image, image);
        }
        previous_colors.try_emplace(s.image, t);
        // The same addresses stay covered, so textures that overlap no target still overlap none.
        const bool covered = t.image && same_coverage(t.layout, s);
        auto watch = compatible && covered ? t.guest : watch_target(s);
        color_index.replace(t, s, watch);
        if (covered) {
            bump_rt_samples();
            ++target_version_epoch;
        } else {
            invalidate_target_coverage(s);
        }
        auto owned = compatible ? std::move(t.owned) : Intervals{};
        const uint64_t prev_drawn = compatible ? t.drawn : 0, pending = compatible ? t.reload : 0;
        const uint64_t prev_offer_frame = t.offer_frame;
        t = {s,
             std::move(image),
             compatible ? t.revision : 0,
             std::move(watch),
             compatible ? std::move(t.planes) : PlaneSet{},
             {}};
        t.owned = std::move(owned);
        t.drawn = prev_drawn;
        t.reload = pending;
        t.offer_frame = prev_offer_frame;
    } else if (!prefix && !matches(t.layout, s)) {
        previous_colors.try_emplace(s.image, t);
        if (!same_coverage(t.layout, s)) {
            auto watch = watch_target(s);
            color_index.replace(t, s, watch);
            t.guest = std::move(watch);
            invalidate_target_coverage(s);
        } else {
            bump_rt_samples();
            ++target_version_epoch;
        }
        t.layout = s;
        t.saved_hash.reset();
        t.stored_faces = {};
    }
    if (remapped) {
        if (consume) consume();
        t.planes.erase_non_zero_mip();
        if (t.planes.empty()) t.revision = 0;
        const bool upload = transferable_color(s) && s.mipmap_size && mapped_memory(s.mipmaps, s.mipmap_size);
        for (uint32_t level = 1; level < info.mips; ++level) {
            if (upload) {
                for (uint32_t slice = 0; slice < info.layers; ++slice) {
                    if (gpu_upload(s, level, slice, t.image, color_aspect, level, slice, false)) continue;
                    recorder.upload_plane(t.image, color_aspect, level, slice, color_rows(s, level, slice));
                }
            } else {
                VkImageSubresourceRange sub{color_aspect, level, 1, 0, info.layers};
                constexpr auto dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                recorder.image_access(t.image, sub, dst, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                const VkClearColorValue clear{};
                vkCmdClearColorImage(recorder.commands(), t.image->handle, dst, &clear, 1, &sub);
            }
        }
    }
    t.cached_fmt_raw = s.format.raw;
    t.cached_fmt_vk = format;
    mru = {s.image.raw, &t};
    VkImageSubresourceRange sub{color_aspect, mip, 1, layer, 1};
    return {&t.image,
            resolve_view(t.image, t.view_memos, t.view_memo_pos, format, VK_IMAGE_VIEW_TYPE_2D, sub, 0x00010203u), sub,
            format, &t};
}

TextureView Resources::color(const Surface &s, uint32_t mip, uint32_t layer, const std::function<void()> &consume,
                             bool discard_reload) {
    if (auto *t = discard_reload ? nullptr : colors.get(s.image)) {
        if (t->home.image) leave_home(*t);
        t->offer = {};
    }
    auto b = color_fast(s, mip, layer,
                        consume ? +[](void *p) { (*static_cast<const std::function<void()> *>(p))(); } : nullptr,
                        const_cast<std::function<void()> *>(&consume), discard_reload);
    return {*b.owner, b.view, b.range, b.format};
}

void Resources::copy_pixels_batch(std::span<const PixelCopy> copies) {
    constexpr auto src = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    constexpr VkImageSubresourceRange range{color_aspect, 0, 1, 0, 1};
    auto simple = [](const ImagePtr &image) {
        const auto &i = image->info;
        return !image->scaled && i.samples == VK_SAMPLE_COUNT_1_BIT && i.aspects == color_aspect &&
               i.type == VK_IMAGE_VIEW_TYPE_2D && i.mips == 1 && i.layers == 1 && i.extent.depth == 1;
    };
    while (!copies.empty()) {
        size_t count = 0;
        if (copies.size() > 1)
            for (const auto &[from, to] : copies) {
                if (from == to || !simple(from) || !simple(to) || from->info.format != to->info.format ||
                    from->info.extent.width != to->info.extent.width ||
                    from->info.extent.height != to->info.extent.height)
                    break;
                if (std::ranges::any_of(copies.first(count), [&](const PixelCopy &prior) {
                        return prior.to == from || prior.to == to || prior.from == to;
                    }))
                    break;
                ++count;
            }
        if (count < 2) {
            copy_pixels(copies.front().from, copies.front().to);
            copies = copies.subspan(1);
            continue;
        }
        const auto run = copies.first(count);
        for (const auto &[from, to] : run) {
            recorder.queue_image_access(from, range, src, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            recorder.queue_image_access(to, range, dst, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        }
        recorder.flush_barriers();
        for (const auto &[from, to] : run) {
            VkImageCopy copy{};
            copy.srcSubresource = copy.dstSubresource = {color_aspect, 0, 0, 1};
            copy.extent = from->info.extent;
            vkCmdCopyImage(recorder.commands(), from->handle, src, to->handle, dst, 1, &copy);
        }
        copies = copies.subspan(count);
    }
}

void Resources::copy_pixels(const ImagePtr &from, const ImagePtr &to) {
    if (from->info.samples == to->info.samples) return copy_planes(recorder, from, to);
    if (from->info.samples != VK_SAMPLE_COUNT_1_BIT && to->info.samples != VK_SAMPLE_COUNT_1_BIT)
        throw std::invalid_argument("different multisample counts on two Latte views");
    const bool expand = from->info.samples == VK_SAMPLE_COUNT_1_BIT;
    const auto layers = std::min(from->info.layers, to->info.layers);
    const VkExtent2D size{std::min(from->extent.width, to->extent.width),
                          std::min(from->extent.height, to->extent.height)};
    if (!expand) return recorder.resolve_color(from, to, size, layers);
    for (unsigned layer = 0; layer < layers; ++layer) expand_color(from, to, layer, layer, size);
}

void Resources::expand_color(const ImagePtr &from, const ImagePtr &to, uint32_t src_layer, uint32_t dst_layer,
                             VkExtent2D size) {
    VkImageSubresourceRange source_range{color_aspect, 0, 1, src_layer, 1},
        dest_range{color_aspect, 0, 1, dst_layer, 1};
    auto &pipeline = copy_pipelines[{to->format, to->info.samples}];
    PipelineState state;
    state.samples = to->info.samples;
    if (!pipeline) {
        const auto numeric = numeric_class(to->format);
        auto [it, fresh] = copy_shaders.try_emplace(numeric);
        if (fresh) it->second = build_fullscreen_copy_recipe(numeric);
        state.color_count = 1;
        state.colors[0].format = to->format;
        state.colors[0].mask = 15;
        pipeline = PipelineFactory(device).build(state, it->second.vs, it->second.ps).pipeline;
    }
    Image::ViewSlots *slots;
    auto src = from->subview(from->format, VK_IMAGE_VIEW_TYPE_2D, source_range, 0, 0x00010203u, &slots);
    const auto layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    auto source = recorder.use_slot(abi::kBindlessImageBinding, slots->read);
    if (source == Bindings::kInvalidSlot)
        source = device.descriptors().acquire_image_slot(src, layout, recorder, &slots->read);
    recorder.bind_graphics_bindless();
    recorder.retain(pipeline);
    recorder.queue_image_access(from, source_range, layout, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    recorder.image_access(to, dest_range, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                          VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    color.imageView = to->subview(to->format, VK_IMAGE_VIEW_TYPE_2D, dest_range);
    color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo info{VK_STRUCTURE_TYPE_RENDERING_INFO};
    info.renderArea.extent = size;
    info.layerCount = info.colorAttachmentCount = 1;
    info.pColorAttachments = &color;
    abi::PushConstants push{};
    push.copy_image_slot = source;
    // Descriptor acquisition may submit the old command buffer under pressure.
    auto cmd = recorder.commands();
    device.cmd_begin_rendering(cmd, &info);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline->handle);
    DrawState dynamic{};
    if (state.dynamic_sample_mask(device)) dynamic.mask_samples = state.samples;
    dynamic.viewport = {0, 0, float(size.width), float(size.height), 0, 1};
    dynamic.scissor.extent = size;
    dynamic.color_count = 1;
    dynamic.color_write_mask[0] =
        VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    dynamic.record(device, cmd);
    vkCmdPushConstants(cmd, device.descriptors().graphics, Bindings::stages, 0, sizeof(push), &push);
    vkCmdDraw(cmd, 3, 1, 0, 0);
    device.cmd_end_rendering(cmd);
    recorder.notify_graphics_state_dirty();
}
VkSampleCountFlags Resources::supported_samples(VkFormat format, VkImageUsageFlags attachment) {
    auto [it, inserted] = sample_counts.try_emplace({format, attachment});
    if (inserted) {
        VkImageFormatProperties props{};
        if (vkGetPhysicalDeviceImageFormatProperties(
                device.gpu(), format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL, sampled | attachment,
                alternate(format) == VK_FORMAT_UNDEFINED ? 0 : VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT,
                &props) == VK_SUCCESS)
            it->second = props.sampleCounts;
    }
    return it->second;
}

VkFormat Resources::depth_format(uint32_t guest_format) {
    if (cached_depth_format == VK_FORMAT_UNDEFINED) {
        cached_depth_format =
            supported_samples(VK_FORMAT_D32_SFLOAT_S8_UINT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)
                ? VK_FORMAT_D32_SFLOAT_S8_UINT
                : VK_FORMAT_D24_UNORM_S8_UINT;
        constexpr VkFormatFeatureFlags d24 = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                             VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                                             VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        cached_d24_format =
            (device.optimal_features(VK_FORMAT_D24_UNORM_S8_UINT) & d24) == d24 &&
                    supported_samples(VK_FORMAT_D24_UNORM_S8_UINT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)
                ? VK_FORMAT_D24_UNORM_S8_UINT
                : cached_depth_format;
    }
    switch (guest_format & 63) {
    case 5: return VK_FORMAT_D16_UNORM;
    case 0x11: return cached_d24_format;
    default: return cached_depth_format;
    }
}

VkFormat Resources::target_depth_format(const Target *target, const Surface &s, uint32_t layer, bool discard) {
    const VkFormat native = depth_format(s.format);
    if (!target || !target->image || target->image->format == native) return native;
    const auto &held = target->layout;
    if (held.width != s.width || held.height != s.height || held.aa != s.aa) return native;
    if (discard && target->image->info.layers == 1 && s.depth == 1 && !layer) return native;
    const uint32_t from = held.format & 63, to = s.format & 63;
    if (from == to) return target->image->format;
    if ((from != 0x11 && from != 0x12) || (to != 0x11 && to != 0x12) || !target->revision || !same_coverage(held, s) ||
        depth_transcode(*target, s, native))
        return native;
    return target->image->format;
}

bool Resources::supports_depth_comparison(VkFormat format) { return device.depth_comparison(format); }

BorrowedView Resources::depth_fast(const Surface &s, uint32_t layer, void (*consume_fn)(void *), void *consume_ctx,
                                   bool discard_reload) {
    if (stream_out.dirty) materialize_stream_outputs(surface_spans(s));
    auto &mru = depth_mru[(s.image.raw * 0x9E3779B1u) >> 30];
    if (mru.target && mru.addr_raw == s.image.raw) {
        Target &t = *mru.target;
        if (t.image && !t.reload && (matches(t.layout, s) || (layer < s.depth && array_prefix(t.layout, s))) &&
            layer < t.image->info.layers &&
            (!discard_reload || t.image->format == target_depth_format(&t, s, layer, true))) {
            const VkImageSubresourceRange sub{t.image->info.aspects, 0, 1, layer, 1};
            const auto format = t.image->format;
            return {
                &t.image,
                resolve_view(t.image, t.view_memos, t.view_memo_pos, format, VK_IMAGE_VIEW_TYPE_2D, sub, 0x00010203u),
                sub, format, &t};
        }
    }
    if (!has_depth_plane(s, layer)) throw std::invalid_argument("GX2 depth view outside its surface");
    const Consume consume{consume_fn, consume_ctx};
    auto &t = depths[s.image];
    const VkFormat host_format = target_depth_format(&t, s, layer, discard_reload);
    bool compatible = t.image && t.layout.width == s.width && t.layout.height == s.height && t.layout.aa == s.aa &&
                      t.image->format == host_format;
    const bool replaced = discard_reload && compatible && t.image->info.layers == 1 && s.depth == 1 && !layer;
    if (t.reload) {
        if (!compatible) {
            store_replaced(t, discard_reload ? cleared_span(s, 0, layer) : TextureSpan{}, true);
            t.reload = 0;
            bump_rt_samples();
            ++target_version_epoch;
        } else if (replaced) {
            recorder.discard_plane(t.image, 0, layer);
            t.reload = 0;
            t.saved_hash.reset();
            if (t.guest) t.guest->refresh();
            bump_rt_samples();
            ++target_version_epoch;
        } else if (!discard_plane(t, s, 0, layer, discard_reload)) {
            reload_reconciled(t, true);
        }
    }
    const bool prefix = compatible && layer < s.depth && array_prefix(t.layout, s);
    if (compatible && !prefix) reconcile_coverage(t, s, true, consume, replaced);
    if (!compatible || layer >= t.image->info.layers) {
        const VkImageAspectFlags aspect =
            VK_IMAGE_ASPECT_DEPTH_BIT | (host_format == VK_FORMAT_D16_UNORM ? 0u : VK_IMAGE_ASPECT_STENCIL_BIT);
        const VkImageUsageFlags depth_usage = sampled | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        auto info = info_for(s, host_format, depth_usage, aspect);
        std::shared_ptr<Image> next;
        try {
            next = std::make_shared<Image>(device, info);
        } catch (...) {
            // A target without an image would crash a later sample of this address.
            if (!t.image) {
                depths.erase(s.image);
                clear_target_mru();
            }
            throw;
        }
        const VkClearValue initial{.depthStencil = {1, 0}};
        (void)recorder.commands();
        next->initialize_clear(initial, discard_reload ? size_t(layer) * info.mips : SIZE_MAX);
        // A new host format at the same coverage keeps the drawn depth through its guest bytes.
        const bool transcoded = !compatible && t.image && t.layout.width == s.width && t.layout.height == s.height &&
                                t.layout.aa == s.aa && transcode_depth(t, s, next, consume);
        const bool keep = compatible || transcoded;
        if (compatible) {
            if (consume) consume();
            VkImageSubresourceRange common{aspect, 0, 1, 0, t.image->info.layers};
            const auto src = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            recorder.queue_image_access(t.image, common, src, VK_PIPELINE_STAGE_2_COPY_BIT,
                                        VK_ACCESS_2_TRANSFER_READ_BIT);
            recorder.image_access(next, common, dst, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkImageCopy copies[2]{};
            const uint32_t planes = (aspect & VK_IMAGE_ASPECT_STENCIL_BIT) ? 2 : 1;
            for (unsigned i = 0; i < planes; ++i) {
                auto &copy = copies[i];
                copy.srcSubresource = copy.dstSubresource = {
                    i ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, common.layerCount};
                copy.extent = info.extent;
            }
            vkCmdCopyImage(recorder.commands(), t.image->handle, src, next->handle, dst, planes, copies);
        }
        previous_depths.try_emplace(s.image, t);
        const bool covered = t.image && same_coverage(t.layout, s);
        auto watch = keep && covered ? t.guest : watch_target(s);
        depth_index.replace(t, s, watch);
        if (covered) {
            bump_rt_samples();
            ++target_version_epoch;
        } else {
            invalidate_target_coverage(s);
        }
        auto owned = keep ? std::move(t.owned) : Intervals{};
        const uint64_t prev_drawn = keep ? t.drawn : 0, pending = compatible ? t.reload : 0;
        t = {s,
             std::move(next),
             keep ? (transcoded ? ++revision : t.revision) : 0,
             std::move(watch),
             keep ? std::move(t.planes) : PlaneSet{},
             {}};
        t.owned = std::move(owned);
        t.drawn = prev_drawn;
        t.reload = pending;
    } else if (!prefix && !matches(t.layout, s)) {
        previous_depths.try_emplace(s.image, t);
        if (!same_coverage(t.layout, s)) {
            auto watch = watch_target(s);
            depth_index.replace(t, s, watch);
            t.guest = std::move(watch);
            invalidate_target_coverage(s);
        } else if (t.layout.format.raw != s.format.raw) {
            // Attachments cached for the old format would draw without changing the layout back.
            bump_rt_samples();
            ++target_version_epoch;
        }
        t.layout = s;
    }
    mru = {s.image.raw, &t};
    VkImageSubresourceRange sub{t.image->info.aspects, 0, 1, layer, 1};
    const auto format = t.image->format;
    return {&t.image,
            resolve_view(t.image, t.view_memos, t.view_memo_pos, format, VK_IMAGE_VIEW_TYPE_2D, sub, 0x00010203u), sub,
            format, &t};
}

std::optional<Resources::DepthTranscode> Resources::depth_transcode(const Target &from, const Surface &s,
                                                                    VkFormat format) const {
    const auto &image = from.image;
    if (!gpu_detile() || !from.revision || from.reload || image->info.samples != VK_SAMPLE_COUNT_1_BIT || s.aa ||
        !same_coverage(from.layout, s))
        return std::nullopt;
    const auto from_level = TexelLevel::of(from.layout, 0, true), to_level = TexelLevel::of(s, 0, true);
    if (!from_level || !to_level || !TexelPipe::tiles_depth(image->format, from_level->format)) return std::nullopt;
    const auto conversion = TexelPipe::conversion(*to_level, format, VK_IMAGE_ASPECT_DEPTH_BIT);
    // Every layer it tiles must still own its bytes, or the tile would hide the CPU's.
    uint64_t layers = 0;
    for (uint32_t layer = 0; layer < std::min({image->info.layers, from_level->slices, 64u}); ++layer) {
        if (!from.planes.contains({0, layer})) continue;
        if (!from.owned.contains(target_span(from.layout, 0, layer))) return std::nullopt;
        layers |= 1ull << layer;
    }
    const uint64_t bytes = std::max(uint64_t(from_level->slices) * from_level->slice_bytes,
                                    uint64_t(to_level->slices) * to_level->slice_bytes);
    const auto *guest = bytes <= UINT32_MAX ? mapped_memory(s.image, uint32_t(bytes)) : nullptr;
    if (!conversion || !layers || !guest) return std::nullopt;
    return DepthTranscode{*from_level, *to_level, *conversion, layers, std::span(guest, size_t(bytes))};
}

bool Resources::transcode_depth(const Target &from, const Surface &s, const ImagePtr &to, Consume consume) {
    const auto plan = depth_transcode(from, s, to->format);
    if (!plan) return false;
    if (consume) consume();
    if (!texels) texels = std::make_unique<TexelPipe>(device, recorder);
    return texels->transcode(from.image, plan->from, plan->layers, to, plan->to, plan->conversion,
                             VK_IMAGE_ASPECT_DEPTH_BIT, to->info.layers, plan->guest);
}

TextureView Resources::depth(const Surface &s, uint32_t layer, const std::function<void()> &consume,
                             bool discard_reload) {
    auto b =
        depth_fast(s, layer, consume ? +[](void *p) { (*static_cast<const std::function<void()> *>(p))(); } : nullptr,
                   const_cast<std::function<void()> *>(&consume), discard_reload);
    return {*b.owner, b.view, b.range, b.format};
}

void Resources::written(const Surface &s, uint32_t mip, uint32_t layer, bool depth) {
    Target *target_ptr = nullptr;
    if (depth) {
        auto &mru = depth_mru[(s.image.raw * 0x9E3779B1u) >> 30];
        if (mru.target && mru.addr_raw == s.image.raw) target_ptr = mru.target;
        else if ((target_ptr = depths.get(s.image))) mru = {s.image.raw, target_ptr};
    } else {
        auto &mru = color_mru[(s.image.raw * 0x9E3779B1u) >> 29];
        if (mru.target && mru.addr_raw == s.image.raw) target_ptr = mru.target;
        else if ((target_ptr = colors.get(s.image))) mru = {s.image.raw, target_ptr};
    }
    if (!target_ptr) return;
    auto &target = *target_ptr;
    const auto plane = std::pair{mip, layer};
    const auto span = target_span(target.layout, mip, layer);
    // A sample of a cube checks its faces for CPU writes, so a draw has to take the older ones over. The first
    // draw of a face in each submission does.
    const bool cube = !depth && !mip && layer < 6 && face_bytes(target.layout);
    const uint64_t submission = latte::current_submission();
    const bool rewritten = cube &&
                           (!submission || std::exchange(target.face_submissions[layer], submission) != submission) &&
                           target.owned.contains(span) && cpu_wrote_owned(target, span);
    if (target.revision && !target.saved_hash && target.planes.contains(plane) && depth_clears.empty() && !mip &&
        !rewritten) {
        const auto &ranges = target.owned.ranges;
        if (ranges.size() == 1 && ranges[0].first <= target.layout.image &&
            ranges[0].second >= uint64_t(target.layout.image) + target.layout.image_size) {
            if (!cube) target.fast_written_epoch = target_version_epoch;
            target.revision = target.drawn = ++revision;
            return;
        }
    }
    auto &previous = depth ? previous_depths : previous_colors;
    const bool missing = !target.planes.contains(plane);
    const bool claims = span.size && (rewritten || !target.owned.contains(span));
    if (target.saved_hash || missing || claims || (!depth_clears.empty() && depth_clears.contains(s.image)))
        previous.try_emplace(s.image, target);
    if (missing) target.planes.insert(plane);
    if (!target.revision) invalidate_target_coverage(target.layout);
    target.revision = target.drawn = ++revision;
    target.saved_hash.reset();
    if (claims) claim(target, span);
    if (!mip && !cube && depth_clears.empty() && !target.saved_hash) {
        const auto &ranges = target.owned.ranges;
        if (ranges.size() == 1 && ranges[0].first <= target.layout.image &&
            ranges[0].second >= uint64_t(target.layout.image) + target.layout.image_size)
            target.fast_written_epoch = target_version_epoch;
    }
}

void Resources::record_baseline(TextureSpan span, bool scanned) {
    if (!span.size) return;
    const auto *src = mapped_memory(span.addr, span.size);
    if (!src) return;
    if (!baseline) baseline = map_shadow();
    auto copy = [&](uint32_t begin, uint32_t end) {
        if (begin == end) return;
        std::memcpy(baseline.get() + span.addr + begin, src + begin, end - begin);
        invalidation_counts.baseline_bytes += end - begin;
    };
    if (!submission_writes.broken_submission_pages.empty()) {
        const uint64_t end = uint64_t(span.addr) + span.size;
        for (uint64_t pg = span.addr & ~(kBlockBytes - 1u); pg < end; pg += kBlockBytes) {
            auto it = submission_writes.broken_submission_pages.find(uint32_t(pg));
            if (it == submission_writes.broken_submission_pages.end()) continue;
            const auto piece = intersect(span, {uint32_t(pg), kBlockBytes});
            std::memcpy(it->second.data() + (piece.addr - uint32_t(pg)), src + (piece.addr - span.addr), piece.size);
        }
    }
    if (!scanned || span.size < kBlockBytes) return copy(0, span.size);
    // A target the submission created had no watch when it began drawing. Its first GPU write is the
    // boundary for the pages the baseline now fully covers.
    auto &w = submission_writes;
    const uint64_t first = (uint64_t(span.addr) + kBlockBytes - 1) & ~uint64_t(kBlockBytes - 1);
    const uint64_t last = (uint64_t(span.addr) + span.size) & ~uint64_t(kBlockBytes - 1);
    if (w.submission && w.submission == latte::current_submission() && first < last) {
        const TextureSpan pages{uint32_t(first), uint32_t(last - first)};
        if (!w.scanned.contains(pages)) {
            w.scanned.add(pages);
            w.colors = w.depths = 0; // Rebuild the ranges for the next submission.
        }
    }
    // GPU aliases share the same guest baseline. Only a successful page scan can reuse it.
    auto valid = writes.baseline_pages();
    uint32_t begin = 0;
    for (uint32_t pos = -span.addr & (kBlockBytes - 1); pos <= span.size - kBlockBytes; pos += kBlockBytes) {
        if (!std::exchange(valid[(span.addr + pos) / kBlockBytes], 1)) continue;
        copy(begin, pos);
        begin = pos + kBlockBytes;
    }
    copy(begin, span.size);
}

void Resources::submission_draw() {
    const uint64_t submission = latte::current_submission();
    auto &w = submission_writes;
    if (!submission || w.submission == submission) return;
    w.submission = submission;
    w.cpu.ranges.clear();
    auto &ranges = w.scanned.ranges;
    // Reuse the range list, never its dirty state. Freeze coverage at the first
    // draw so a later alias cannot retroactively change the submission boundary.
    if (w.colors != color_index.version || w.depths != depth_index.version) {
        w.colors = color_index.version;
        w.depths = depth_index.version;
        ranges.clear();
        auto color = color_index.entries.begin(), depth = depth_index.entries.begin();
        const auto color_end = color_index.entries.end(), depth_end = depth_index.entries.end();
        while (color != color_end || depth != depth_end) {
            const auto &plane =
                depth == depth_end || (color != color_end && color->start < depth->start) ? *color++ : *depth++;
            if (!plane.tracked) continue;
            const uint32_t first = plane.start & ~(kBlockBytes - 1u);
            const uint64_t last = (plane.end + kBlockBytes - 1) & ~uint64_t(kBlockBytes - 1);
            if (!ranges.empty() && first <= ranges.back().second)
                ranges.back().second = std::max(ranges.back().second, last);
            else ranges.emplace_back(first, last);
        }
    }
    const bool refreshed = writes.refresh_tracked_pages(ranges);
    w.since = writes.current_epoch();
    w.broken_submission_pages.clear();
    if (!refreshed) {
        for (const auto &r : ranges) {
            for (uint64_t pg = r.first; pg < r.second; pg += kBlockBytes) {
                if (!writes.is_page_broken(pg / kBlockBytes)) continue;
                if (const auto *src = mapped_memory(uint32_t(pg), kBlockBytes)) {
                    auto &snap = w.broken_submission_pages[uint32_t(pg)];
                    std::memcpy(snap.data(), src, kBlockBytes);
                }
            }
        }
    }
}

const Resources::Intervals &Resources::cpu_writes_after_gpu(TextureSpan span, bool *scanned_range) {
    static const Intervals none;
    auto &w = submission_writes;
    if (!w.submission || w.submission != latte::current_submission()) return none;
    if (!baseline || !writes.is_available() || !mapped_memory(span.addr, span.size)) return w.cpu;
    bool scanned = false;
    writes.written(span, nullptr, &scanned);
    if (scanned && scanned_range) *scanned_range = true;
    auto &keys = disown_keys;
    auto disown = [&](TextureSpan part, SurfaceIndex &index, auto &targets, bool depth) {
        index.find(part, keys);
        for (auto key : keys) {
            auto &target = targets.at(key);
            if (!target.owned.overlaps(part)) continue;
            target.owned.remove(part);
            target.saved_hash.reset();
            if (depth) depth_clears.erase(key);
            if (target.image && target.image->info.samples == VK_SAMPLE_COUNT_1_BIT) mark_reload(target, part);
            ++target_version_epoch;
        }
    };
    auto found = [&](TextureSpan part) {
        if (w.cpu.contains(part)) return;
        w.cpu.add(part);
        disown(part, color_index, colors, false);
        disown(part, depth_index, depths, true);
        cpu_claims.push_back(part);
    };
    const uint64_t span_first_page = span.addr & ~(kBlockBytes - 1u);
    const uint64_t span_last_page = (uint64_t(span.addr) + span.size + kBlockBytes - 1) & ~uint64_t(kBlockBytes - 1);
    const auto &sr = w.scanned.ranges;
    auto it = std::ranges::upper_bound(sr, span_first_page, {}, &std::pair<uint32_t, uint64_t>::second);
    if (it == sr.end() || it->first >= span_last_page) return w.cpu;
    if (scanned && w.broken_submission_pages.empty() && writes.current_epoch() <= w.since) return w.cpu;
    const uint8_t *before = baseline.get();
    const auto base_valid = writes.baseline_pages();
    for (; it != sr.end() && it->first < span_last_page; ++it) {
        const uint64_t seg_start = std::max<uint64_t>(span_first_page, it->first);
        const uint64_t seg_end = std::min<uint64_t>(span_last_page, it->second);
        for (uint64_t page = seg_start; page < seg_end; page += kBlockBytes) {
            const auto broken_it = w.broken_submission_pages.empty() ? w.broken_submission_pages.end()
                                                                     : w.broken_submission_pages.find(uint32_t(page));
            const bool broken_at_sub = broken_it != w.broken_submission_pages.end();
            const size_t pi = page / kBlockBytes;
            // When a healthy page's post-submission scan fails, baseline matches the submission
            // boundary iff baseline_valid[pi] stayed set across submission_draw().
            const bool broken_now =
                !scanned && pi < base_valid.size() && base_valid[pi] != 0 && writes.is_page_broken(pi);
            if (!broken_at_sub && !broken_now && writes.observed_page_epoch(uint32_t(page)) <= w.since) continue;
            const auto piece = intersect(span, {uint32_t(page), kBlockBytes});
            const uint64_t piece_end = uint64_t(piece.addr) + piece.size;
            auto same = [&](uint64_t a, size_t n) {
                const uint8_t *ref = broken_at_sub ? broken_it->second.data() + (a - page) : before + a;
                return !std::memcmp(MEM(uint32_t(a)), ref, n);
            };
            for (uint64_t a = piece.addr; a < piece_end;) {
                if (piece_end - a >= 8 && same(a, 8)) {
                    a += 8;
                } else if (same(a, 1)) {
                    ++a;
                } else {
                    uint64_t b = a + 1;
                    while (b < piece_end && !same(b, 1)) ++b;
                    found({uint32_t(a), uint32_t(b - a)});
                    a = b;
                }
            }
        }
    }
    return w.cpu;
}

// Before replacing a compatible target's watch or coverage index, claim pending CPU writes on its
// old spans and release any owned bytes that fall outside the new surface coverage. A target that the
// caller replaces needs no reload after the claims.
void Resources::reconcile_coverage(Target &t, const Surface &s, bool depth, Consume consume, bool replaced) {
    if (!t.image || !t.revision || same_coverage(t.layout, s)) return;
    if (t.guest && !t.owned.ranges.empty()) {
        std::vector<TextureSpan> written;
        for (auto span : surface_spans(t.layout))
            if (span.size)
                t.guest->changed_in_range(span, invalidation_counts.target_bytes, false, &written, baseline.get(),
                                          &t.layout);
        if (!written.empty()) {
            for (auto part : written) t.owned.remove(part);
            cpu_claims.insert(cpu_claims.end(), written.begin(), written.end());
            t.saved_hash.reset();
            if (depth) depth_clears.erase(t.layout.image);
            if (t.image->info.samples == VK_SAMPLE_COUNT_1_BIT && !replaced) {
                for (auto part : written) mark_reload(t, part);
                ++target_version_epoch;
                if (consume) consume();
                reload_reconciled(t, depth);
            }
        }
    }
    Intervals dropped = t.owned;
    for (auto span : surface_spans(s))
        if (span.size) dropped.remove(span);
    if (!dropped.ranges.empty()) {
        const auto limits = dropped.parts();
        if (consume) consume();
        store_target(t, t.layout, depth, false, limits, "reconcile_coverage");
        for (auto part : limits) t.owned.remove(part);
        ++target_version_epoch;
    }
}

// Stores a target that a new surface at its address replaces, except the bytes that the new
// surface's full clear covers.
void Resources::store_replaced(Target &t, TextureSpan cleared, bool depth) {
    if (!cleared.size) {
        store_target(t, t.layout, depth, false, {}, "reload_incompatible");
        return;
    }
    Intervals kept = t.owned;
    kept.remove(cleared);
    if (!kept.ranges.empty()) store_target(t, t.layout, depth, false, kept.parts(), "reload_incompatible");
}

// The newest writer owns the bytes it drew.
void Resources::claim(Target &owner, TextureSpan span) {
    bool cpu_scanned = false;
    const auto &cpu = cpu_writes_after_gpu(span, &cpu_scanned);
    auto &keys = scratch_keys;
    auto take = [&](SurfaceIndex &index, auto &targets, auto &previous) {
        index.find(span, keys);
        for (auto key : keys) {
            auto &other = targets.at(key);
            if (&other == &owner || !other.owned.overlaps(span)) continue;
            previous.try_emplace(key, other);
            other.owned.remove(span);
            ++target_version_epoch;
            bump_rt_samples();
        }
    };
    take(color_index, colors, previous_colors);
    take(depth_index, depths, previous_depths);
    bool scanned = false;
    if (owner.guest) {
        // The draw replaces what the CPU wrote inside span; protect any unannounced CPU writes on
        // shared pages of bytes owner already owned outside span before advancing those watches.
        std::vector<TextureSpan> stale;
        uint64_t bytes{};
        const bool had_owned = !owner.owned.ranges.empty();
        owner.guest->changed_in_range(span, bytes, cpu_scanned, &stale, had_owned ? baseline.get() : nullptr,
                                      &owner.layout, &scanned);
        if (had_owned && !stale.empty()) {
            std::vector<TextureSpan> outside;
            const uint64_t s_end = uint64_t(span.addr) + span.size;
            auto drop = [&](uint32_t a, uint64_t b) {
                if (b <= a) return;
                const TextureSpan piece{a, uint32_t(b - a)};
                if (!owner.owned.overlaps(piece)) return;
                owner.owned.remove(piece);
                cpu_claims.push_back(piece);
                outside.push_back(piece);
            };
            for (auto part : stale) {
                const uint64_t p_end = uint64_t(part.addr) + part.size;
                // Discarding the recording brings back the pixels from before the CPU's write.
                const uint32_t first = std::max<uint32_t>(part.addr, span.addr);
                if (const uint64_t end = std::min(p_end, s_end); end > first)
                    for (auto lost : owner.owned.parts({first, uint32_t(end - first)})) cpu_claims.push_back(lost);
                if (part.addr < span.addr) drop(part.addr, std::min(p_end, uint64_t(span.addr)));
                if (p_end > s_end) drop(uint32_t(std::max<uint64_t>(part.addr, s_end)), p_end);
            }
            if (!outside.empty() && owner.image && owner.image->info.samples == VK_SAMPLE_COUNT_1_BIT) {
                for (auto piece : outside) mark_reload(owner, piece);
                ++target_version_epoch;
            }
        }
    }
    if (const uint32_t bytes = face_bytes(owner.layout))
        for (uint32_t face = 0; face < 6; ++face)
            if (overlaps({owner.layout.image + face * bytes, bytes}, span)) owner.stored_faces[face] = {};
    owner.owned.add(span);
    for (auto part : cpu.parts(span)) owner.owned.remove(part);
    record_baseline(span, scanned);
}

bool Resources::cpu_wrote_owned(const Target &target, TextureSpan face) {
    if (!target.guest) return false;
    const auto &plane = target.guest->planes[0];
    if (!plane.tracked) return true;
    // The first draw of a submission already scanned every tracked page.
    if (!submission_writes.submission || submission_writes.submission != latte::current_submission())
        writes.written(face);
    const size_t base = plane.guest.addr / kBlockBytes,
                 last = (uint64_t(face.addr) + face.size + kBlockBytes - 1) / kBlockBytes;
    for (size_t page = face.addr / kBlockBytes;
         (page = writes.next_written_page(page, last, plane.checked_epoch)) < last; ++page)
        if (writes.page_epoch(uint32_t(page * kBlockBytes)) > plane.pages[page - base].epoch) return true;
    return false;
}

// Heap reuse can skip the invalidate, so the CPU also claims the pages it wrote since a target's last check.
std::vector<TextureSpan> Resources::claim_written(TextureSpan span, const Target *skip) {
    std::vector<TextureSpan> claims;
    std::vector<uint32_t> keys;
    auto check = [&](auto &targets, const SurfaceIndex &index, bool depth) {
        index.find(span, keys);
        for (auto key : keys) {
            auto &target = targets.at(key);
            if (&target == skip || !target.guest || !target.image || target.owned.ranges.empty()) continue;
            std::vector<TextureSpan> written;
            target.guest->changed_in_range(span, invalidation_counts.target_bytes, false, &written, baseline.get(),
                                           &target.layout);
            if (written.empty()) continue;
            for (auto part : written) target.owned.remove(part);
            claims.insert(claims.end(), written.begin(), written.end());
            target.saved_hash.reset();
            if (depth) depth_clears.erase(key);
            if (target.image->info.samples == VK_SAMPLE_COUNT_1_BIT)
                for (auto part : written) mark_reload(target, part);
            ++target_version_epoch;
        }
    };
    check(colors, color_index, false);
    check(depths, depth_index, true);
    cpu_claims.insert(cpu_claims.end(), claims.begin(), claims.end());
    return claims;
}

bool Resources::cpu_wrote(TextureSpan span) {
    // On a page that this span shares, a claim can cover only the layer of another target next to it.
    const auto claims = claim_written(span);
    return std::ranges::any_of(claims, [&](TextureSpan claim) { return overlaps(claim, span); });
}

bool Resources::faces_current(Target &target, TextureSpan faces) {
    const bool tracked = target.guest && target.guest->planes[0].tracked;
    // Pages written after this scan get a later epoch, so a write during the hash below shows in the next check.
    bool scanned = false;
    if (tracked) {
        writes.written(faces, nullptr, &scanned);
        if (!scanned) return target.owned.contains(faces);
    }
    for (auto part : target.owned.parts(faces))
        if (cpu_wrote(part)) return false;
    if (target.owned.contains(faces)) return true;
    const uint32_t bytes = face_bytes(target.layout);
    if (!bytes || !tracked) return false;
    const uint64_t epoch = writes.current_epoch();
    for (uint32_t face = 0; face < 6; ++face) {
        const TextureSpan span{faces.addr + face * bytes, bytes};
        if (target.owned.contains(span)) continue;
        auto &stored = target.stored_faces[face];
        if (!stored.hash) return false;
        const size_t first = span.addr / kBlockBytes,
                     last = (uint64_t(span.addr) + bytes + kBlockBytes - 1) / kBlockBytes;
        if (stored.epoch && writes.next_written_page(first, last, stored.epoch) == last) continue;
        // A neighbor on the same page or the store itself also dirties pages. Only changed bytes count.
        const auto *guest = mapped_memory(span.addr, bytes);
        if (!guest || hash_bytes(guest, bytes) != *stored.hash) return false;
        stored.epoch = epoch;
    }
    return true;
}

ImagePtr Resources::drawn_color(const Surface &s) {
    auto *it = colors.get(s.image);
    if (!it || !it->revision) return nullptr;
    if (!it->reload) {
        sync_image(*it);
        return it->image;
    }
    store_target(*it, it->layout, false, false, {}, "drawn_color_reload");
    return nullptr;
}

bool Resources::copy_color(const ImagePtr &from, const ImagePtr &to, uint32_t src_mip, uint32_t src_layer,
                           uint32_t dst_mip, uint32_t dst_layer, VkExtent2D size) {
    if (from == to && src_mip == dst_mip && src_layer == dst_layer) return true;
    if (from->format != to->format && alternate(from->format) != to->format) return false;
    if (from->info.samples == VK_SAMPLE_COUNT_1_BIT && to->info.samples != VK_SAMPLE_COUNT_1_BIT) {
        if (src_mip || from->format != to->format) {
            auto plane = std::make_shared<Image>(device, size, to->format);
            if (!copy_color(from, plane, src_mip, src_layer, 0, 0, size)) return false;
            expand_color(plane, to, 0, dst_layer, size);
        } else {
            expand_color(from, to, src_layer, dst_layer, size);
        }
        return true;
    }
    const bool resolve = from->info.samples != to->info.samples;
    if (resolve && (to->info.samples != VK_SAMPLE_COUNT_1_BIT || from->format != to->format)) {
        if (to->info.samples != VK_SAMPLE_COUNT_1_BIT) return false;
        auto flat = std::make_shared<Image>(device, size, from->format);
        return copy_color(from, flat, src_mip, src_layer, 0, 0, size) &&
               copy_color(flat, to, 0, 0, dst_mip, dst_layer, size);
    }
    constexpr auto src = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    const auto stage = resolve ? VK_PIPELINE_STAGE_2_RESOLVE_BIT : VK_PIPELINE_STAGE_2_COPY_BIT;
    recorder.queue_image_access(from, {color_aspect, src_mip, 1, src_layer, 1}, src, stage,
                                VK_ACCESS_2_TRANSFER_READ_BIT);
    recorder.image_access(to, {color_aspect, dst_mip, 1, dst_layer, 1}, dst, stage, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkImageSubresourceLayers a{color_aspect, src_mip, src_layer, 1}, b{color_aspect, dst_mip, dst_layer, 1};
    if (resolve) {
        VkImageResolve region{a, {}, b, {}, {size.width, size.height, 1}};
        vkCmdResolveImage(recorder.commands(), from->handle, src, to->handle, dst, 1, &region);
    } else {
        VkImageCopy region{a, {}, b, {}, {size.width, size.height, 1}};
        vkCmdCopyImage(recorder.commands(), from->handle, src, to->handle, dst, 1, &region);
    }
    return true;
}

void Resources::copy_texels(const ImagePtr &from, uint32_t src_mip, uint32_t src_layer, const ImagePtr &to,
                            uint32_t dst_mip, uint32_t dst_layer, uint32_t layers, VkExtent2D size) {
    constexpr auto src = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    recorder.queue_image_access(from, {color_aspect, src_mip, 1, src_layer, layers}, src, VK_PIPELINE_STAGE_2_COPY_BIT,
                                VK_ACCESS_2_TRANSFER_READ_BIT);
    recorder.image_access(to, {color_aspect, dst_mip, 1, dst_layer, layers}, dst, VK_PIPELINE_STAGE_2_COPY_BIT,
                          VK_ACCESS_2_TRANSFER_WRITE_BIT);
    const VkImageSubresourceLayers a{color_aspect, src_mip, src_layer, layers},
        b{color_aspect, dst_mip, dst_layer, layers};
    const VkImageCopy region{a, {}, b, {}, {size.width, size.height, 1}};
    vkCmdCopyImage(recorder.commands(), from->handle, src, to->handle, dst, 1, &region);
}

void Resources::copy_aspect(const ImagePtr &from, VkImageAspectFlagBits from_aspect, uint32_t src_layer,
                            const ImagePtr &to, VkImageAspectFlagBits to_aspect, uint32_t dst_layer, uint32_t layers,
                            VkOffset2D offset, VkExtent2D size) {
    const bool texel16 = from->format == VK_FORMAT_R16_UNORM || from->format == VK_FORMAT_D16_UNORM;
    const VkDeviceSize layer_bytes = VkDeviceSize(size.width) * size.height * (texel16 ? 2 : 4);
    constexpr auto copy = VK_PIPELINE_STAGE_2_COPY_BIT;
    constexpr auto src = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    recorder.queue_image_access(from, {from->info.aspects, 0, 1, src_layer, layers}, src, copy,
                                VK_ACCESS_2_TRANSFER_READ_BIT);
    recorder.image_access(to, {to->info.aspects, 0, 1, dst_layer, layers}, dst, copy, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    const bool reuse = aspect_scratch && aspect_scratch->size >= layer_bytes * layers;
    if (!reuse) aspect_scratch = std::make_shared<TransferBuffer>(device, layer_bytes * layers);
    recorder.retain(aspect_scratch);
    auto cmd = recorder.commands();
    auto barrier = [&](VkAccessFlags2 before, VkAccessFlags2 after) {
        VkBufferMemoryBarrier2 b{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
        b.srcStageMask = b.dstStageMask = copy;
        b.srcAccessMask = before;
        b.dstAccessMask = after;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.buffer = aspect_scratch->handle;
        b.size = VK_WHOLE_SIZE;
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.bufferMemoryBarrierCount = 1;
        dep.pBufferMemoryBarriers = &b;
        device.cmd_pipeline_barrier2(cmd, &dep);
    };
    if (reuse) barrier(VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    std::vector<VkBufferImageCopy> regions(layers);
    for (uint32_t layer = 0; layer < layers; ++layer) {
        auto &region = regions[layer];
        region.bufferOffset = layer * layer_bytes;
        region.imageSubresource = {VkImageAspectFlags(from_aspect), 0, src_layer + layer, 1};
        region.imageOffset = {offset.x, offset.y, 0};
        region.imageExtent = {size.width, size.height, 1};
    }
    vkCmdCopyImageToBuffer(cmd, from->handle, src, aspect_scratch->handle, layers, regions.data());
    barrier(VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    for (uint32_t layer = 0; layer < layers; ++layer)
        regions[layer].imageSubresource = {VkImageAspectFlags(to_aspect), 0, dst_layer + layer, 1};
    vkCmdCopyBufferToImage(cmd, aspect_scratch->handle, to->handle, dst, layers, regions.data());
}

bool Resources::resolve_color(const Surface &from, const Surface &to, VkExtent2D size) {
    auto source = drawn_color(from);
    if (!source || !size.width || !size.height || size.width > std::min(source->extent.width, uint32_t(to.width)) ||
        size.height > std::min(source->extent.height, uint32_t(to.height)))
        return false;
    if (from.image == to.image) return true;
    auto dest = color(to);
    if (!copy_color(source, dest.image, 0, 0, 0, 0, size)) return false;
    written(to);
    return true;
}

bool Resources::copy_depth(const Surface &from, uint32_t src_layer, const Surface &to, uint32_t dst_layer,
                           uint32_t mode, const std::array<uint32_t, 4> &rect, bool depth_order, uint8_t *memory,
                           const char *reason) {
    auto *found = depths.get(from.image);
    if (!found || !found->image || src_layer >= found->image->info.layers || dst_layer >= to.depth ||
        found->image->extent.width != from.width || found->image->extent.height != from.height)
        return false;
    uint32_t format = to.format;
    if (format != 5 && format != 0x11 && format != 0x12 && format != 0x0e && format != 0x1c) return false;
    const bool stencil = (mode & 8) && (format == 0x11 || format == 0x12 || format == 0x1c);
    if (!(mode & 4) && !stencil) return true;
    const auto right = std::min({uint32_t(from.width), uint32_t(to.width), rect[2]});
    const auto bottom = std::min({uint32_t(from.height), uint32_t(to.height), rect[3]});
    if (rect[0] >= right || rect[1] >= bottom) return true;
    const auto destination = target_span(to, 0, dst_layer);
    const bool same_array = from.image == to.image && src_layer != dst_layer;
    const uint32_t keep_depth = same_array ? 0u : uint32_t(from.image);
    const bool depth_layout = depth_order || (to.use & 4) || same_array;
    const auto layout = level_addressing(to, 0);
    const auto stride = format_bits(format) / 8;
    const uint64_t layer_bytes = uint64_t(layout.pitch) * layout.height * stride;
    if (!depth_order && (!destination.size || !mapped_memory(destination.addr, destination.size) ||
                         layer_bytes > to.image_size || layer_bytes * (dst_layer + 1) > to.image_size))
        return false;
    // Other layers' reloads wait for their own use. A copy within the array also writes dst_layer.
    if (found->reloads(src_layer) || (same_array && found->reloads(dst_layer))) reload_reconciled(*found, true);
    auto image = found->image;
    if (image->info.samples != VK_SAMPLE_COUNT_1_BIT) {
        auto desc = image->info;
        desc.type = VK_IMAGE_VIEW_TYPE_2D;
        desc.samples = VK_SAMPLE_COUNT_1_BIT;
        desc.layers = desc.mips = 1;
        auto flat = std::make_shared<Image>(device, desc);
        VkImageSubresourceRange source{desc.aspects, 0, 1, src_layer, 1}, dest{desc.aspects, 0, 1, 0, 1};
        constexpr auto layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        constexpr auto tests =
            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        recorder.queue_image_access(image, source, layout, tests | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                    VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                        VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT);
        recorder.image_access(flat, dest, layout, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                              VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        VkRenderingAttachmentInfo attachment{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        attachment.imageView = image->subview(image->format, VK_IMAGE_VIEW_TYPE_2D, source);
        attachment.imageLayout = attachment.resolveImageLayout = layout;
        attachment.resolveImageView = flat->view;
        attachment.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
        attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo rendering{VK_STRUCTURE_TYPE_RENDERING_INFO};
        rendering.renderArea.extent = flat->extent;
        rendering.layerCount = 1;
        rendering.pDepthAttachment = &attachment;
        if (desc.aspects & VK_IMAGE_ASPECT_STENCIL_BIT) rendering.pStencilAttachment = &attachment;
        device.cmd_begin_rendering(recorder.commands(), &rendering);
        device.cmd_end_rendering(recorder.commands());
        image = std::move(flat);
        src_layer = 0;
    }
    // A copy into a depth buffer stays on the GPU like its draws. Other destinations are color
    // buffers the CPU may read, so they keep the eager write below. A partial copy needs a
    // destination that already holds every other pixel.
    if (!depth_order && depth_layout && (from.format & 63) == (to.format & 63) && !to.aa && (!same_array || !from.aa) &&
        (from.image == to.image ? same_array : !overlaps(from, to.image, to.image_size))) {
        const bool all_aspects = (mode & 4) && (stencil || format == 5 || format == 0x0e);
        const bool full = all_aspects && !rect[0] && !rect[1] && right == to.width && bottom == to.height;
        const auto *existing = depths.get(to.image);
        const bool current = existing && existing->image && !existing->reload && existing->revision &&
                             matches(existing->layout, to) && dst_layer < existing->image->info.layers &&
                             existing->owned.contains(destination);
        if ((current || (full && (to.depth == 1 || same_array))) &&
            image->format == target_depth_format(existing, to, dst_layer, full)) {
            auto dest = depth(to, dst_layer, {}, full);
            if (same_array) image = found->image;
            const VkImageAspectFlags aspects =
                ((mode & 4) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0u) | (stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0u);
            constexpr auto src = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            recorder.queue_image_access(image, {image->info.aspects, 0, 1, src_layer, 1}, src,
                                        VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            recorder.image_access(dest.image, dest.range, dst, VK_PIPELINE_STAGE_2_COPY_BIT,
                                  VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkImageCopy copies[2]{};
            uint32_t count = 0;
            for (auto aspect : {VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_ASPECT_STENCIL_BIT}) {
                if (!(aspects & aspect)) continue;
                auto &copy = copies[count++];
                copy.srcSubresource = {VkImageAspectFlags(aspect), 0, src_layer, 1};
                copy.dstSubresource = {VkImageAspectFlags(aspect), 0, dst_layer, 1};
                copy.srcOffset = copy.dstOffset = {int32_t(rect[0]), int32_t(rect[1]), 0};
                copy.extent = {right - rect[0], bottom - rect[1], 1};
            }
            vkCmdCopyImage(recorder.commands(), image->handle, src, dest.image->handle, dst, count, copies);
            written(to, 0, dst_layer, true);
            return true;
        }
    }
    // A float depth copy into a tiled R32F or R16 color buffer stays on the GPU in that color target,
    // which stores in the color tile order the CPU path writes. Every pixel of the destination array
    // that the copy leaves must already be on the target. Float depth converts to R16 in whole layers;
    // D16 copies its texels.
    const bool float_depth = image->format == VK_FORMAT_D32_SFLOAT_S8_UINT || image->format == VK_FORMAT_D32_SFLOAT;
    const bool d16 = image->format == VK_FORMAT_D16_UNORM;
    const bool full = !rect[0] && !rect[1] && right == to.width && bottom == to.height;
    const VkFormat texels = format == 0x0e ? VK_FORMAT_R32_SFLOAT : VK_FORMAT_R16_UNORM;
    if (!depth_order && !depth_layout &&
        ((format == 0x0e && float_depth) || (format == 5 && (d16 || (float_depth && full && !(to.width & 1))))) &&
        (from.format & 63) == format && (mode & 4) && layout.tile_mode >= 2 && !to.aa &&
        !overlaps(from, to.image, to.image_size)) {
        const auto *existing = colors.get(to.image);
        const bool keeps = !full || to.depth > 1;
        if (keeps) claim_written({to.image, to.image_size}, nullptr);
        auto ready = [&](uint32_t layer) {
            if (!existing) return false;
            const auto &t = *existing;
            const auto span = target_span(to, 0, layer), held = target_span(t.layout, 0, layer);
            return t.image && t.revision && t.image->format == texels &&
                   t.image->info.samples == VK_SAMPLE_COUNT_1_BIT && t.image->info.type != VK_IMAGE_VIEW_TYPE_3D &&
                   t.image->extent.width == to.width && t.image->extent.height == to.height &&
                   layer < t.image->info.layers && t.layout.format == to.format && t.layout.tile_mode == to.tile_mode &&
                   t.layout.pitch == to.pitch && t.layout.swizzle == to.swizzle && held.addr == span.addr &&
                   held.size == span.size && !t.reloads(discard_bit(*t.image, 0, layer)) &&
                   t.planes.contains({0, layer}) && t.owned.contains(span);
        };
        bool kept = true;
        for (uint32_t layer = 0; keeps && layer < to.depth; ++layer)
            if (layer != dst_layer || !full) kept &= ready(layer);
        if (kept) {
            // The copies below address the target's own image.
            if (auto *t = colors.get(to.image)) {
                if (t->home.image) leave_home(*t);
                t->offer = {};
            }
            auto dest = color(to, 0, dst_layer, {}, full && to.depth == 1);
            if (format == 5 && !d16) {
                recorder.queue_image_access(image, {image->info.aspects, 0, 1, src_layer, 1},
                                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_COPY_BIT,
                                            VK_ACCESS_2_TRANSFER_READ_BIT);
                recorder.image_access(dest.image, dest.range, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                      VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                recorder.depth_to_r16(image, src_layer, dest.image, dst_layer, image->extent, {right, bottom});
            } else {
                copy_aspect(image, VK_IMAGE_ASPECT_DEPTH_BIT, src_layer, dest.image, VK_IMAGE_ASPECT_COLOR_BIT,
                            dst_layer, 1, {int32_t(rect[0]), int32_t(rect[1])}, {right - rect[0], bottom - rect[1]});
            }
            written(to, 0, dst_layer);
            return true;
        }
    }
    std::vector<uint8_t> depth_values, stencils;
    const uint32_t depth_bytes = d16 ? 2 : 4;
    // The CPU reads a linear destination directly, so a copy into one reads the depth back.
    static constexpr ReadbackReason linear_copy[] = {ReadbackReason::CopyDepth};
    const uint32_t tile_mode = to.tile_mode;
    std::optional<NoReadbackScope> linear;
    if (!depth_order && (tile_mode <= 1 || tile_mode == 16)) linear.emplace(linear_copy);
    if (mode & 4)
        depth_values = recorder.readback_plane(image, VK_IMAGE_ASPECT_DEPTH_BIT, 0, src_layer, depth_bytes,
                                               reason ? reason : "copy_depth");
    // A source without stencil, like D16, copies zero stencil.
    if (stencil && (image->info.aspects & VK_IMAGE_ASPECT_STENCIL_BIT))
        stencils = recorder.readback_plane(image, VK_IMAGE_ASPECT_STENCIL_BIT, 0, src_layer, 1,
                                           depth_order && reason ? reason : "copy_depth_stencil");
    else if (stencil) stencils.assign(size_t(image->extent.width) * image->extent.height, 0);
    if (!depth_order) {
        // write_level rewrites the slice, including untouched pixels and channels.
        // Its read-modify-write must start with the latest bytes of every overlapping target.
        auto preserve = [&](const SurfaceIndex &index, auto &targets, bool depth) {
            std::vector<uint32_t> keys;
            index.find(destination, keys);
            for (auto key : keys) {
                auto &target = targets.at(key);
                if (target.owned.overlaps(destination) &&
                    !store_target(target, target.layout, depth, false, std::span(&destination, 1),
                                  "copy_depth_preserve"))
                    return false;
            }
            return true;
        };
        if (!preserve(color_index, colors, false) || !preserve(depth_index, depths, true)) return false;
        if (same_array && dst_layer < found->image->info.layers) found->planes.insert({0, dst_layer});
    }
    std::optional<MemoryScope> scope;
    if (memory) scope.emplace(memory);
    uint32_t width, height;
    auto rows = read_level(to, 0, dst_layer, width, height, depth_layout);
    host_workers::shared().parallel_for(bottom - rect[1], 32, [&](size_t first, size_t end) {
        first += rect[1];
        end += rect[1];
        for (uint32_t y = uint32_t(first); y < end; ++y) {
            for (uint32_t x = rect[0]; x < right; ++x) {
                auto *dst = rows.data() + (size_t(y) * width + x) * stride;
                const size_t i = size_t(y) * image->extent.width + x;
                if (mode & 4) {
                    uint32_t value = 0;
                    std::memcpy(&value, depth_values.data() + i * depth_bytes, depth_bytes);
                    const bool unorm = image->format == VK_FORMAT_D24_UNORM_S8_UINT;
                    const float z = d16     ? value / 65535.f
                                    : unorm ? (value & 0xffffffu) / 16777215.f
                                            : std::bit_cast<float>(value);
                    const unsigned count = format == 5 ? 2u : (format == 0x11 || format == 0x12) ? 3u : 4u;
                    if (format == 0x12) value = latte::pack_depth24_float(z);
                    else if (count < 4) value = std::lround(std::clamp(double(z), 0., 1.) * ((1u << (8 * count)) - 1));
                    else value = std::bit_cast<uint32_t>(z);
                    for (unsigned n = 0; n < count; ++n) dst[n] = value >> (8 * n);
                }
                if (stencil) dst[format == 0x1c ? 4 : 3] = stencils[i];
            }
        }
    });
    if (!depth_order && layout.tile_mode <= 1) {
        const uint32_t base = to.image + dst_layer * layer_bytes;
        const bool contiguous = !rect[0] && right == layout.pitch;
        const uint32_t step = contiguous ? bottom - rect[1] : 1;
        for (uint32_t y = rect[1]; y < bottom; y += step) {
            const uint32_t addr = base + (y * layout.pitch + rect[0]) * stride;
            const uint32_t bytes = (right - rect[0]) * stride * step;
            std::memcpy(MEM(addr), rows.data() + (size_t(y) * width + rect[0]) * stride, bytes);
            guest_changed(addr, bytes, 0, keep_depth, true);
            if (latte::current_submission()) record_baseline({addr, bytes});
        }
    } else {
        write_level(to, 0, dst_layer, rows, depth_layout);
        if (!depth_order) {
            guest_changed(destination.addr, destination.size, 0, keep_depth, true);
            if (latte::current_submission()) record_baseline(destination);
        }
    }
    return true;
}

Resources::StoredPart Resources::stored_part(const Target &target, const Surface &s,
                                             std::span<const TextureSpan> limits) {
    StoredPart stored;
    target.planes.for_each([&](uint32_t mip, uint32_t layer) {
        if (layer >= s.depth) return;
        const auto level = target_span(s, mip, layer);
        auto add = [&](TextureSpan within) {
            if (!within.size) return;
            for (auto part : target.owned.parts(within)) {
                stored.bytes.add(part);
                stored.planes.emplace(mip, layer);
            }
        };
        if (limits.empty()) add(level);
        for (auto limit : limits)
            if (limit.size) add(intersect(level, limit));
    });
    return stored;
}

bool Resources::storable(const Target &target, const Surface &s, bool depth) {
    const auto &source = target.image;
    if (!source || !s.image_size || !mapped_memory(s.image, s.image_size) ||
        (s.mipmap_size && !mapped_memory(s.mipmaps, s.mipmap_size)) || source->info.type == VK_IMAGE_VIEW_TYPE_3D ||
        source->extent.width != s.width || source->extent.height != s.height)
        return false;
    const auto format = guest_format(s.format);
    return depth || ((source->format == format || source->info.alternate == format) && transferable_color(s));
}

bool Resources::store_target(Target &target, const Surface &s, bool depth, bool exported,
                             std::span<const TextureSpan> limits, const char *reason, PlanePixels *pixels) {
    // An export keeps this target's bytes but must not hide the CPU's writes to other targets.
    auto claim_spans = [&] {
        for (auto span : surface_spans(s))
            if (span.size)
                for (auto part : claim_written(span, exported ? &target : nullptr)) target.owned.remove(part);
    };
    claim_spans();
    const auto stored = stored_part(target, s, limits);
    const auto &mask = stored.bytes;
    const auto &planes = stored.planes;
    if (planes.empty()) return true;
    if (!storable(target, s, depth)) return false;
    sync_image(target);
    const auto &source = target.image;
    if (!shadow) shadow = map_shadow();
    uint8_t *const shadow_base = shadow.get();
    std::vector<std::vector<uint8_t>> preload;
    for (auto part : mask.parts()) {
        preload.emplace_back(MEM(part.addr), MEM(part.addr) + part.size);
        std::memcpy(shadow_base + part.addr, preload.back().data(), part.size);
    }
    const auto base = s.format & 63;
    if (depth) {
        Surface packed = s;
        packed.format = base;
        // copy_depth reconciles its source first, which is this target.
        const uint64_t reload = std::exchange(target.reload, 0);
        for (auto [mip, layer] : planes) {
            if (layer >= s.depth || !copy_depth(target.layout, layer, packed, layer, 12, {0, 0, s.width, s.height},
                                                true, shadow_base, reason)) {
                target.reload = reload;
                return false;
            }
        }
        target.reload = reload;
    } else {
        for (auto [mip, layer] : planes) {
            if (mip >= s.mip_levels || (mip && !s.mipmaps) || layer >= s.depth) continue;
            ImagePtr plane = source;
            uint32_t src_layer = layer;
            if (source->info.samples != VK_SAMPLE_COUNT_1_BIT) {
                plane = std::make_shared<Image>(device, source->extent, source->format);
                if (!copy_color(source, plane, mip, layer, 0, 0, source->extent)) return false;
                src_layer = 0;
            }
            std::vector<uint8_t> rows;
            if (pixels) rows = std::move((*pixels)[{mip, layer}]);
            if (rows.empty())
                rows = recorder.readback_plane(plane, color_aspect, mip, src_layer, format_bits(s.format) / 8, reason);
            if (base == 0x1b) rotate_a2(rows, -2);
            MemoryScope scope(shadow_base);
            write_level(s, mip, layer, rows);
        }
    }
    // The CPU may have written during the readback waits.
    claim_spans();
    struct WriteSlice {
        TextureSpan owned;
        const uint8_t *before;
    };
    std::vector<WriteSlice> write_slices;
    Intervals written_intervals, written_pages_set;
    auto collect_writes = [&] {
        write_slices.clear();
        written_intervals = {};
        written_pages_set = {};
        size_t idx = 0;
        for (auto part : mask.parts()) {
            const auto *before = preload[idx++].data();
            for (auto owned : target.owned.parts(part)) {
                write_slices.push_back({owned, before + (owned.addr - part.addr)});
                written_intervals.add(owned);
                const uint32_t p_start = owned.addr & ~(kBlockBytes - 1u);
                const uint64_t p_end =
                    (uint64_t(owned.addr) + owned.size + kBlockBytes - 1u) & ~uint64_t(kBlockBytes - 1u);
                written_pages_set.add({p_start, uint32_t(p_end - p_start)});
            }
        }
    };
    collect_writes();
    if (!write_slices.empty()) {
        // Claim any pre-existing CPU writes on adjacent or overlapping targets sharing the 4 KiB pages
        // we are about to write, before our own copy_unchanged dirties those pages.
        for (auto page_span : written_pages_set.parts())
            for (auto part : claim_written(page_span, exported ? &target : nullptr)) target.owned.remove(part);
        collect_writes();
    }
    if (!write_slices.empty()) {
        const auto written_pages = written_pages_set.parts();
        Intervals tracked_pages;
        auto hash_spans = [](const std::vector<TextureSpan> &spans, bool &ok) {
            uint64_t h = 0;
            for (auto u : spans) {
                const auto *p = mapped_memory(u.addr, u.size);
                if (!p) {
                    ok = false;
                    return uint64_t(0);
                }
                h = h * 0x9E3779B97F4A7C15ull ^ hash_bytes(p, u.size);
            }
            return h;
        };
        struct CleanWatchPage {
            TargetWatch::Plane *plane;
            size_t index;
            uint32_t page;
            std::vector<TextureSpan> untouched;
            uint64_t untouched_hash;
        };
        std::vector<CleanWatchPage> clean_pages;
        auto snapshot_clean = [&](SurfaceIndex &index, auto &targets) {
            for (auto page_span : written_pages) {
                index.find(page_span, scratch_keys);
                for (auto key : scratch_keys) {
                    const auto &guest = targets.at(key).guest;
                    if (!guest) continue;
                    for (auto &plane : guest->planes) {
                        const auto hit = intersect(plane.guest, page_span);
                        if (!hit.size) continue;
                        const auto first = hit.addr / kBlockBytes - plane.guest.addr / kBlockBytes;
                        const auto end = uint64_t(hit.addr) + hit.size;
                        const auto last = (end - 1) / kBlockBytes - plane.guest.addr / kBlockBytes + 1;
                        for (size_t i = first; i < last; ++i) {
                            const auto part = plane.page(i);
                            const uint32_t page = part.addr & ~(kBlockBytes - 1u);
                            const auto *part_bytes = mapped_memory(part.addr, part.size);
                            if (!part_bytes) continue;
                            if (!plane.tracked) {
                                // Predict the hash from one clean snapshot. A CPU write can even
                                // restore the old hash after the store has changed a byte.
                                std::array<uint8_t, kBlockBytes> expected;
                                std::memcpy(expected.data(), part_bytes, part.size);
                                auto &hash = plane.pages[i].hash;
                                if (hash_bytes(expected.data(), part.size) != hash) continue;
                                for (auto w : written_intervals.parts(part))
                                    std::memcpy(expected.data() + (w.addr - part.addr), shadow_base + w.addr, w.size);
                                hash = hash_bytes(expected.data(), part.size);
                                continue;
                            }
                            tracked_pages.add({page, kBlockBytes});
                            Intervals rem;
                            rem.add(part);
                            for (auto w : written_intervals.parts(part)) rem.remove(w);
                            auto untouched = rem.parts();
                            bool ok = true;
                            const uint64_t h = hash_spans(untouched, ok);
                            if (ok) clean_pages.push_back({&plane, i, page, std::move(untouched), h});
                        }
                    }
                }
            }
        };
        snapshot_clean(color_index, colors);
        snapshot_clean(depth_index, depths);

        // Scan after hashing the untouched bytes, while writes still fault. A CPU write
        // included in the snapshot must keep the page dirty through our own copy.
        const auto tracked_spans = tracked_pages.parts();
        Intervals failed;
        for (auto span : tracked_spans) {
            bool scanned;
            writes.written(span, nullptr, &scanned);
            if (!scanned) failed.add(span);
        }
        std::erase_if(clean_pages, [&](const CleanWatchPage &entry) {
            return failed.overlaps({entry.page, kBlockBytes}) ||
                   entry.plane->pages[entry.index].epoch < writes.page_epoch(entry.page);
        });

        // The copy would fault once per page. The scan below reports these pages, copied to or not.
        for (auto span : tracked_spans) writes.unprotect(span);
        for (const auto &[owned, before] : write_slices)
            copy_unchanged(MEM(owned.addr), shadow_base + owned.addr, before, owned.size,
                           baseline ? baseline.get() + owned.addr : nullptr);
        // Re-arm write-protection BEFORE checking the page's bytes so any concurrent CPU write is caught
        // either by the check (if before scan) or by a subsequent WP fault (if after scan).
        for (auto span : tracked_spans) writes.written(span);
        for (const auto &entry : clean_pages) {
            if (std::ranges::any_of(written_intervals.parts({entry.page, kBlockBytes}), [&](TextureSpan stored) {
                    return std::memcmp(MEM(stored.addr), shadow_base + stored.addr, stored.size) != 0;
                }))
                continue;
            bool ok = true;
            if (hash_spans(entry.untouched, ok) != entry.untouched_hash || !ok) continue;
            entry.plane->pages[entry.index].epoch = writes.page_epoch(entry.page);
        }
    }
    if (const uint32_t bytes = face_bytes(target.layout);
        bytes && !depth && matches(target.layout, s) && source->info.layers == 6 && source->info.mips == 1) {
        for (uint32_t face = 0; face < 6; ++face) {
            const TextureSpan span{s.image + face * bytes, bytes};
            if (mask.contains(span) && target.owned.contains(span))
                target.stored_faces[face] = {hash_bytes(shadow_base + span.addr, bytes), 0};
        }
    }
    // The readbacks submitted the recording, so a later discard keeps this release.
    for (auto part : mask.parts()) target.owned.remove(part);
    ++target_version_epoch;
    for (auto span : surface_spans(s)) {
        if (!span.size) continue;
        invalidate(span.addr, span.size);
    }
    return true;
}

void Resources::store_color_range(TextureSpan range) {
    std::vector<uint32_t> keys;
    color_index.find(range, keys);
    for (auto key : keys) {
        auto &target = colors.at(key);
        if (!target.owned.overlaps(range)) continue;
        // Ownership is disjoint, including for aliases. Keep CPU writes made since the draw.
        if (!store_target(target, target.layout, false, false, std::span(&range, 1), "store_surface") &&
            latte::count_feature("unexported CPU color read", target.layout.format) == 1)
            log_line("Vulkan cannot store color format %#x for a CPU read", uint32_t(target.layout.format));
    }
}

void Resources::store_surface(const Surface &s) {
    if (stream_out.dirty) materialize_stream_outputs(surface_spans(s));
    auto &targets = (s.use & 4) ? depths : colors;
    auto *entry = targets.get(s.image);
    if (!entry) return;
    // A target the CPU claimed bytes of stores the rest in its own layout, as the claim's guest bytes use it.
    auto &target = *entry;
    if (store_target(target, target.reload ? target.layout : s, s.use & 4, true, {}, "store_surface")) {
        target.saved_hash = guest_contents(target.layout);
        ++target_version_epoch;
    }
}

std::vector<Resources::MultisampleBacking> Resources::store_surfaces(uint32_t address, uint32_t bytes) {
    auto contains = [=](uint32_t start, uint32_t size) {
        return size && start >= address && uint64_t(start) + size <= uint64_t(address) + bytes;
    };
    std::vector<std::pair<Target *, bool>> saved;
    auto collect = [&](auto &targets, bool depth) {
        for (auto &[key, target] : targets)
            if (target->revision && contains(key, target->layout.image_size) &&
                (!target->layout.mipmap_size || contains(target->layout.mipmaps, target->layout.mipmap_size)))
                saved.emplace_back(target, depth);
    };
    collect(colors, false);
    collect(depths, true);
    std::ranges::sort(saved, {}, [](auto item) { return item.first->revision; });
    for (auto [target, depth] : saved)
        target->saved_hash = store_target(*target, target->layout, depth, true, {}, "store_surfaces")
                                 ? guest_contents(target->layout)
                                 : std::nullopt;
    std::vector<MultisampleBacking> multisample;
    for (auto [target, depth] : saved) {
        if (!target->saved_hash || target->image->info.samples == VK_SAMPLE_COUNT_1_BIT) continue;
        auto backing = MultisampleBacking{
            target->layout, std::move(target->image), target->planes.to_set(), *target->saved_hash, depth, {}};
        if (depth) {
            if (auto raw = depth_clears.find(backing.layout.image); raw != depth_clears.end()) {
                if (raw->second.revision == target->revision && raw->second.size >= backing.layout.image_size)
                    backing.raw_depth_word = raw->second.word;
                depth_clears.erase(raw);
            }
        }
        (depth ? depth_index : color_index).erase(backing.layout);
        (depth ? depths : colors).erase(backing.layout.image);
        clear_target_mru();
        multisample.push_back(std::move(backing));
    }
    return multisample;
}

unsigned Resources::store_targets(std::vector<latte::SavedTarget> &saved) {
    std::vector<std::pair<Target *, bool>> drawn;
    for (auto &[key, target] : colors)
        if (target->revision) drawn.emplace_back(target, false);
    for (auto &[key, target] : depths)
        if (target->revision) drawn.emplace_back(target, true);
    std::ranges::sort(drawn, {}, [](auto item) { return item.first->revision; });
    unsigned failed = 0;
    // The guest can have reused the memory of an old target, so bytes the CPU wrote stay.
    for (auto [target, depth] : drawn) {
        const auto &s = target->layout;
        if (!store_target(*target, s, depth, false, {}, "store_targets") || (!depth && !transferable_color(s)) ||
            target->image->extent.width != s.width || target->image->extent.height != s.height ||
            !mapped_memory(s.image, s.image_size) || (s.mipmap_size && !mapped_memory(s.mipmaps, s.mipmap_size))) {
            ++failed;
            continue;
        }
        latte::SavedTarget to{depth ? latte::SavedTarget::Depth : latte::SavedTarget::Color,
                              s.image,
                              std::bit_cast<std::array<uint32_t, 29>>(s),
                              {},
                              target->reload};
        target->planes.for_each([&](uint32_t mip, uint32_t layer) {
            if (layer < s.depth) to.planes.emplace_back(mip, layer);
        });
        if (!to.planes.empty()) saved.push_back(std::move(to));
    }
    return failed;
}

std::vector<Surface> Resources::import_surfaces(std::vector<MultisampleBacking> backings) {
    std::vector<Surface> imported;
    for (auto &backing : backings) {
        auto &s = backing.layout;
        if (guest_contents(s) != backing.saved_hash) continue;
        auto &target = (backing.depth ? depths : colors)[s.image];
        auto watch = watch_target(s);
        (backing.depth ? depth_index : color_index).replace(target, s, watch);
        invalidate_target_coverage(s);
        clear_target_mru();
        target = {s,
                  std::move(backing.image),
                  ++revision,
                  std::move(watch),
                  PlaneSet::from_set(backing.planes),
                  backing.saved_hash};
        target.drawn = target.revision;
        if (backing.raw_depth_word && target.guest)
            depth_clears[s.image] = {s.image_size, *backing.raw_depth_word, target.revision, target.guest};
        s.use = (s.use & ~4u) | (backing.depth ? 4u : 0u);
        imported.push_back(s);
    }
    return imported;
}

static bool decode_uniform_depth_word(uint32_t format, uint32_t w0, float &z, uint32_t &stencil,
                                      VkImageAspectFlags &aspect) {
    z = 0.f;
    stencil = 0;
    aspect = VK_IMAGE_ASPECT_DEPTH_BIT;
    switch (format) {
    case 5:
        if ((w0 & 0xFFFFu) != (w0 >> 16)) return false;
        z = (w0 & 0xFFFFu) / 65535.f;
        return true;
    case 0x0E: z = std::bit_cast<float>(w0); return !std::isnan(z) && z >= 0.f && z <= 1.f;
    case 0x11:
        z = (w0 & 0xFFFFFFu) / 16777215.f;
        stencil = w0 >> 24;
        aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
        return true;
    case 0x12:
        z = latte::unpack_depth24_float(w0 & 0xFFFFFFu);
        stencil = w0 >> 24;
        aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
        return !std::isnan(z) && z >= 0.f && z <= 1.f;
    case 0x1C:
        if (w0 != 0) return false;
        aspect |= VK_IMAGE_ASPECT_STENCIL_BIT;
        return true;
    default: return false;
    }
}

static bool bytes_uniform_word(const uint8_t *data, size_t size, uint32_t &word) {
    if (size < 4 || (size & 3u)) return false;
    std::memcpy(&word, data, 4);
    return size == 4 || !std::memcmp(data, data + 4, size - 4);
}

void Resources::reload_target(Target &target, bool depth, uint64_t planes) {
    const auto &s = target.layout;
    const auto &image = target.image;
    const uint32_t format = s.format & 63;
    auto loads = [&](uint32_t mip, uint32_t layer) {
        return (planes & plane_bit(discard_bit(*image, mip, layer))) != 0;
    };
    bool all = true;
    target.planes.for_each([&](uint32_t mip, uint32_t layer) { all = all && loads(mip, layer); });
    // A raw clear through a depth view can cover a color or depth target.
    // A zero fill (or uniform-word fill for depth) is invariant under tiling.
    if (all && !depth && (s.dim == 1 || (s.dim == 5 && thin_layer_bytes(s))) && raw_color_transfer(s) &&
        image->info.mips == 1 && image->info.layers == s.depth && s.image_size) {
        const auto *data = mapped_memory(s.image, s.image_size);
        if (data && !data[0] && !std::memcmp(data, data + 1, s.image_size - 1)) {
            const VkImageSubresourceRange all{color_aspect, 0, 1, 0, image->info.layers};
            recorder.image_access(image, all, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_CLEAR_BIT,
                                  VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkClearColorValue zero{};
            vkCmdClearColorImage(recorder.commands(), image->handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1,
                                 &all);
            target.revision = ++revision;
            if (target.guest) target.guest->refresh();
            target.saved_hash.reset();
            return;
        }
    }
    if (all && depth && (s.dim == 1 || (s.dim == 5 && thin_layer_bytes(s))) && image->info.mips == 1 &&
        image->info.layers == s.depth && s.image_size >= 4 && !(s.image_size & 3u)) {
        const auto *data = mapped_memory(s.image, s.image_size);
        if (data) {
            uint32_t w0{};
            float z{};
            uint32_t stencil{};
            VkImageAspectFlags aspect{};
            if (bytes_uniform_word(data, s.image_size, w0) &&
                decode_uniform_depth_word(format, w0, z, stencil, aspect)) {
                const VkImageSubresourceRange all{image->info.aspects, 0, 1, 0, image->info.layers};
                recorder.image_access(image, all, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_CLEAR_BIT,
                                      VK_ACCESS_2_TRANSFER_WRITE_BIT);
                const VkImageSubresourceRange clear_range{aspect & image->info.aspects, 0, 1, 0, image->info.layers};
                VkClearDepthStencilValue val{depth_clear_value(image->format, z), stencil};
                vkCmdClearDepthStencilImage(recorder.commands(), image->handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                            &val, 1, &clear_range);
                target.revision = ++revision;
                if (target.guest) target.guest->refresh();
                target.saved_hash.reset();
                return;
            }
        }
    }
    target.planes.for_each([&](uint32_t mip, uint32_t layer) {
        if (!loads(mip, layer)) return;
        if (depth ? gpu_upload(s, mip, layer, image, VK_IMAGE_ASPECT_DEPTH_BIT, 0, layer, true, true)
                  : gpu_upload(s, mip, layer, image, color_aspect, mip, layer, false))
            return;
        uint32_t width, height;
        if (!depth) {
            recorder.upload_plane(image, color_aspect, mip, layer, color_rows(s, mip, layer));
            return;
        }
        auto rows = read_level(s, mip, layer, width, height, depth);
        const size_t texels = size_t(width) * height;
        const auto stride = format_bits(s.format) / 8;
        const bool d16 = image->format == VK_FORMAT_D16_UNORM;
        std::vector<uint8_t> depth_plane(texels * (d16 ? 2 : 4)), stencil_plane(texels);
        for (size_t i = 0; i < texels; ++i) {
            const auto *src = rows.data() + i * stride;
            float z = 0;
            switch (format) {
            case 5: z = (src[0] | uint32_t(src[1]) << 8) / 65535.f; break;
            case 0x11:
            case 0x12: {
                const uint32_t packed = src[0] | uint32_t(src[1]) << 8 | uint32_t(src[2]) << 16;
                z = format == 0x12 ? latte::unpack_depth24_float(packed) : packed / 16777215.f;
                stencil_plane[i] = src[3];
                break;
            }
            default:
                // A title can bind a surface whose format is no depth format, with smaller texels.
                std::memcpy(&z, src, std::min<size_t>(stride, 4));
                if (format == 0x1c) stencil_plane[i] = src[4];
                break;
            }
            uint32_t word = std::bit_cast<uint32_t>(z);
            if (image->format == VK_FORMAT_D24_UNORM_S8_UINT)
                word = std::lround(std::clamp(double(z), 0., 1.) * 16777215.);
            else if (d16) word = std::lround(std::clamp(double(z), 0., 1.) * 65535.);
            std::memcpy(depth_plane.data() + i * (d16 ? 2 : 4), &word, d16 ? 2 : 4);
        }
        recorder.upload_plane(image, VK_IMAGE_ASPECT_DEPTH_BIT, 0, layer, depth_plane);
        if ((format == 0x11 || format == 0x12 || format == 0x1c) && (image->info.aspects & VK_IMAGE_ASPECT_STENCIL_BIT))
            recorder.upload_plane(image, VK_IMAGE_ASPECT_STENCIL_BIT, 0, layer, stencil_plane);
    });
    reloaded(target, planes);
}

void Resources::reloaded(Target &target, uint64_t planes) {
    const auto &s = target.layout;
    const auto &image = target.image;
    target.revision = ++revision;
    // The watch keeps CPU writes on the planes that kept their pixels.
    const uint32_t count = plane_count(*image);
    const bool every = planes == ~0ull || (count < 64 && !(~planes & (plane_bit(count) - 1)));
    if (target.guest && every) target.guest->refresh();
    else if (target.guest)
        for (uint32_t n = 0; n < count; ++n)
            if (planes & plane_bit(n)) target.guest->refresh(plane_span(s, *image, n), baseline.get());
    target.saved_hash.reset();
}

unsigned Resources::load_targets(std::span<const latte::SavedTarget> saved) {
    colors.clear();
    depths.clear();
    color_index.clear();
    depth_index.clear();
    previous_colors.clear();
    previous_depths.clear();
    depth_clears.clear();
    uniform_clears = {};
    cpu_claims.clear();
    clear_target_mru();
    bump_target_coverage();
    unsigned failed = 0;
    for (const auto &from : saved) failed += !load_target(from);
    clear_target_mru();
    return failed;
}

bool Resources::load_target(const latte::SavedTarget &from) {
    const bool depth = from.kind == latte::SavedTarget::Depth;
    const auto s = std::bit_cast<Surface>(from.surface);
    if (depth) this->depth(s, 0, {}, false);
    else color(s, 0, 0, {}, false);
    auto &target = (depth ? depths : colors).at(s.image);
    const auto &image = target.image;
    for (auto [mip, layer] : from.planes)
        if (mip < image->info.mips && layer < image->info.layers) target.planes.insert({mip, layer});
    if (target.planes.empty()) return false;
    if (image->info.samples == VK_SAMPLE_COUNT_1_BIT) {
        reload_target(target, depth, ~0ull);
        // Textures over a stale target take another path than over one that still holds its pixels.
        target.reload = from.reload;
    } else if (depth) {
        // Guest memory holds one sample, and only a uniform one can be cleared into all of them.
        const auto *bytes = mapped_memory(s.image, s.image_size);
        uint32_t word, stencil;
        float z;
        VkImageAspectFlags aspect;
        if (!bytes || s.dim != 1 || image->info.layers != 1 || !bytes_uniform_word(bytes, s.image_size, word) ||
            !decode_uniform_depth_word(s.format & 63, word, z, stencil, aspect)) {
            target.planes = {};
            return false;
        }
        reload_target(target, true, ~0ull);
    } else {
        auto info = image->info;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        Target flat;
        flat.layout = s;
        flat.image = std::make_shared<Image>(device, info);
        flat.planes = target.planes;
        reload_target(flat, false, ~0ull);
        bool copied = true;
        flat.planes.for_each([&](uint32_t mip, uint32_t layer) {
            copied = copied && copy_color(flat.image, image, mip, layer, mip, layer, image->extent);
        });
        if (!copied) return false;
        target.revision = ++revision;
        if (target.guest) target.guest->refresh();
    }
    target.drawn = target.revision;
    return true;
}

// A full clear of one layer of a thin array, or of one level of a single-layer target, replaces that
// plane, so a pending reload skips it until the CPU claims more of its bytes. Returns whether this view
// needs no reload now: the clear itself or a view of a plane that has none pending. The clear's own
// write claims the CPU changes inside it.
bool Resources::discard_plane(Target &t, const Surface &s, uint32_t mip, uint32_t layer, bool discard_reload) {
    const auto &info = t.image->info;
    const bool levels = info.mips > 1;
    if (levels ? mip >= info.mips || mip >= 63 || layer || info.layers != 1 || t.layout.dim != 1 ||
                     t.layout.depth != 1 || !matches(t.layout, s)
               : mip || layer >= 63 || layer >= t.layout.depth || layer >= info.layers || !thin_layer_bytes(t.layout) ||
                     (!matches(t.layout, s) && !array_prefix(t.layout, s)))
        return false;
    const uint64_t bit = 1ull << discard_bit(*t.image, mip, layer);
    if (!discard_reload) return !(t.reload & bit);
    if (t.reload & bit) recorder.discard_plane(t.image, mip, layer);
    t.saved_hash.reset();
    if ((t.reload &= ~bit) == 0) {
        bump_rt_samples();
        ++target_version_epoch;
    }
    return true;
}

// Claimed bytes outside every plane still reload all of them.
void Resources::mark_reload(Target &t, TextureSpan claimed) {
    const uint32_t count = plane_count(*t.image);
    uint64_t planes = 0;
    if (t.image->info.mips > 1 || thin_layer_bytes(t.layout)) {
        for (uint32_t n = 0; n < count; ++n)
            if (overlaps(plane_span(t.layout, *t.image, n), claimed)) planes |= plane_bit(n);
    }
    t.reload |= planes ? planes : count >= 64 ? ~0ull : plane_bit(count) - 1;
    for (uint32_t face = 0; face < 6; ++face)
        if (t.reload >> face & 1) t.stored_faces[face] = {};
}

bool Resources::merge_reconciled(Target &target, bool depth) {
    const auto &s = target.layout;
    const auto &image = target.image;
    const auto format = guest_format(s.format);
    const auto aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : color_aspect;
    if (!gpu_detile() || !image || image->info.samples != VK_SAMPLE_COUNT_1_BIT ||
        image->info.type == VK_IMAGE_VIEW_TYPE_3D || image->extent.width != s.width ||
        image->extent.height != s.height ||
        (depth ? !TexelPipe::tiles_depth(image->format, s.format & 63)
               : (image->format != format && image->info.alternate != format) || !transferable_color(s)))
        return false;
    struct Plane {
        uint32_t mip, layer;
        TexelLevel level;
        uint32_t base;
        const uint8_t *bytes;
        size_t size;
    };
    std::vector<Plane> loads;
    bool covered = true;
    auto collect = [&] {
        loads.clear();
        target.planes.for_each([&](uint32_t mip, uint32_t layer) {
            if (!covered || !target.reloads(discard_bit(*image, mip, layer))) return;
            const auto level = TexelLevel::of(s, mip, depth);
            const auto span = level_span(s, mip);
            const auto *bytes = span.size ? mapped_memory(span.addr, span.size) : nullptr;
            const auto conversion = level ? TexelPipe::conversion(*level, image->format, aspect) : std::nullopt;
            covered = level && bytes && mip < image->info.mips && layer < image->info.layers && layer < level->slices &&
                      level->slice_bounds(layer).second <= span.size && conversion &&
                      (depth ? !mip : *conversion == TexelConversion::Raw || *conversion == TexelConversion::RotateA2);
            if (covered) loads.push_back({mip, layer, *level, span.addr, bytes, span.size});
        });
    };
    collect();
    if (!covered) return false;
    // As a store would, give up the bytes the CPU wrote since the last check. That can add planes.
    for (auto span : surface_spans(s))
        if (span.size)
            for (auto part : claim_written(span, nullptr)) target.owned.remove(part);
    const uint64_t planes = target.reload;
    collect();
    if (!covered) return false;
    auto find_uniform_word = [&](TextureSpan slice, uint32_t mip, const uint8_t *slice_bytes, uint32_t &word) -> bool {
        if (slice.size >= 4 && !(slice.size & 3u) && target.guest) {
            const auto &plane = target.guest->planes[mip != 0];
            if (plane.tracked && plane.guest.addr <= slice.addr &&
                uint64_t(slice.addr) + slice.size <= uint64_t(plane.guest.addr) + plane.guest.size) {
                for (const auto &entry : uniform_clears) {
                    if (!entry.epoch || entry.span.addr > slice.addr ||
                        uint64_t(slice.addr) + slice.size > uint64_t(entry.span.addr) + entry.span.size ||
                        ((slice.addr - entry.span.addr) & 3u) != 0)
                        continue;
                    bool scan_ok = false;
                    writes.written(slice, nullptr, &scan_ok);
                    const size_t first = slice.addr / kBlockBytes;
                    const size_t last = (uint64_t(slice.addr) + slice.size + kBlockBytes - 1) / kBlockBytes;
                    if (scan_ok && writes.next_written_page(first, last, entry.epoch) == last) {
                        word = entry.word;
                        return true;
                    }
                }
            }
        }
        if (!depth) {
            if (!slice.size || slice_bytes[0]) return false;
            if (slice.size > 1 && std::memcmp(slice_bytes, slice_bytes + 1, slice.size - 1) != 0) return false;
            word = 0;
            return true;
        }
        return bytes_uniform_word(slice_bytes, slice.size, word);
    };
    for (const auto &[mip, layer, level, base, bytes, size] : loads) {
        const auto [first, end] = level.slice_bounds(layer);
        const TextureSpan slice{uint32_t(base + first), uint32_t(end - first)};
        if (!target.owned.overlaps(slice)) {
            uint32_t uniform_word{};
            const uint8_t *slice_bytes = bytes + first;
            if (find_uniform_word(slice, mip, slice_bytes, uniform_word)) {
                if (!depth && uniform_word == 0) {
                    const VkImageSubresourceRange sub{color_aspect, mip, 1, layer, 1};
                    recorder.image_access(image, sub, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                          VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                    const VkClearColorValue zero{};
                    vkCmdClearColorImage(recorder.commands(), image->handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                         &zero, 1, &sub);
                    continue;
                }
                float z{};
                uint32_t stencil{};
                VkImageAspectFlags clear_aspect{};
                if (depth && decode_uniform_depth_word(s.format & 63, uniform_word, z, stencil, clear_aspect)) {
                    const VkImageSubresourceRange sub{image->info.aspects, mip, 1, layer, 1};
                    recorder.image_access(image, sub, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                          VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                    const VkImageSubresourceRange clear_range{clear_aspect & image->info.aspects, mip, 1, layer, 1};
                    const VkClearDepthStencilValue val{depth_clear_value(image->format, z), stencil};
                    vkCmdClearDepthStencilImage(recorder.commands(), image->handle,
                                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &val, 1, &clear_range);
                    continue;
                }
            }
            if (!texels) texels = std::make_unique<TexelPipe>(device, recorder);
            if (!texels->upload(level, layer, std::span(bytes, size),
                                *TexelPipe::conversion(level, image->format, aspect), image, aspect, mip, layer, true))
                throw std::logic_error("texel pipe rejected a covered reload");
            continue;
        }
        // The guest holds the current bytes wherever this target owns none.
        Intervals guest;
        guest.add(slice);
        for (auto part : target.owned.parts(slice)) guest.remove(part);
        std::vector<TexelPipe::Patch> patches;
        for (auto part : guest.parts())
            patches.push_back({part.addr - base, std::span(bytes + (part.addr - base), part.size)});
        if (!texels) texels = std::make_unique<TexelPipe>(device, recorder);
        if (!texels->merge(image, mip, layer, level, layer, patches))
            throw std::logic_error("texel pipe rejected a covered merge");
    }
    reloaded(target, planes);
    return true;
}

void Resources::reload_reconciled(Target &target, bool depth) {
    if (!target.reload) return;
    // A discarded recording drops the merge, so it restores the target as it was before it.
    if (Target before = target; merge_reconciled(target, depth)) {
        (depth ? previous_depths : previous_colors).try_emplace(target.layout.image, std::move(before));
        target.reload = 0;
        bump_rt_samples();
        ++target_version_epoch;
        return;
    }
    // Store only planes that the reload replaces. A CPU claim during the store can add planes.
    uint64_t planes;
    do {
        planes = target.reload;
        std::vector<TextureSpan> kept;
        bool all = true;
        target.planes.for_each([&](uint32_t mip, uint32_t layer) {
            if (target.reloads(discard_bit(*target.image, mip, layer)))
                kept.push_back(target_span(target.layout, mip, layer));
            else all = false;
        });
        if (all) store_target(target, target.layout, depth, false, {}, "reload_reconciled");
        else if (!kept.empty()) store_target(target, target.layout, depth, false, kept, "reload_reconciled");
    } while (target.reload != planes);
    (depth ? previous_depths : previous_colors).try_emplace(target.layout.image, target);
    reload_target(target, depth, planes);
    target.reload = 0;
    bump_rt_samples();
    ++target_version_epoch;
}

void Resources::stream_barrier() {
    VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    // Reuse also orders earlier vertex reads before the next write to the same buffer.
    barrier.srcStageMask = barrier.dstStageMask =
        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT |
        VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_INDEX_INPUT_BIT;
    barrier.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
                            VK_ACCESS_2_INDEX_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dep.memoryBarrierCount = 1;
    dep.pMemoryBarriers = &barrier;
    device.cmd_pipeline_barrier2(recorder.commands(), &dep);
}

void Resources::set_stream_range(StreamOutBuffer &buf, TextureSpan span) {
    if (buf.gpu_dirty) {
        page_table.remove_flag_range(buf.written.addr, buf.written.size, PageKind::StreamOut);
        --stream_out.dirty;
    }
    buf.written = span;
    buf.gpu_dirty = span.size != 0;
    if (!buf.gpu_dirty) buf.publish_requested = false;
    if (buf.gpu_dirty) {
        page_table.add_flag_range(span.addr, span.size, PageKind::StreamOut);
        ++stream_out.dirty;
        stream_out.grow(span);
    }
    stream_out.settle();
}

Resources::StreamOutBuffer *Resources::stream_buffer(TextureSpan span) {
    if (auto *buf = stream_out.buffers.get(span.addr); buf && buf->size >= span.size) return buf;
    // The CP can bind the remaining suffix of the same buffer on append.
    for (auto &[base, buf] : stream_out.buffers)
        if (base <= span.addr && uint64_t(span.addr) + span.size <= uint64_t(base) + buf->size) return buf;
    return nullptr;
}

TextureSpan Resources::stream_write_span(const Binding &binding, TextureSpan output) {
    // Re-seeding a reused buffer can also overwrite queued fetches outside the export range.
    auto *buf = stream_buffer({binding.addr, binding.size & ~3u});
    if (buf && (!buf->seeded || page_table.range_max_dirty_epoch(buf->guest_base, buf->size) > buf->synced_epoch))
        return buf->span();
    return output;
}

const Resources::Intervals &Resources::live_stream_ranges(const StreamOutBuffer &buf) {
    auto &keep = stream_out.keep;
    keep = buf.dirty_ranges;
    auto include = [&](const Intervals &parts) {
        for (auto [first, last] : parts.ranges) keep.add(intersect(buf.span(), {first, uint32_t(last - first)}));
    };
    include(buf.dynamic_ranges);
    for (const auto &copy : stream_out.pending_copies()) {
        if (!overlaps(copy.written, buf.span())) continue;
        include(copy.dirty_ranges);
        include(copy.dynamic_ranges);
    }
    return keep;
}

bool Resources::prepare_stream_buffer(TextureSpan span, bool markers) {
    auto *buf = stream_buffer(span);
    if (buf) {
        stream_out.preserve(buf->guest_base, *buf);
        const auto epoch = page_table.range_max_dirty_epoch(buf->guest_base, buf->size);
        if (!markers || buf->storage->size > buf->size) {
            bool changed = false;
            if (!buf->seeded || epoch > buf->synced_epoch) {
                const auto *guest = mapped_memory(buf->guest_base, buf->size);
                if (!guest) throw std::invalid_argument("unmapped stream buffer");
                // Preserve live exports when only a neighboring page or a stride gap changed.
                const auto &keep = live_stream_ranges(*buf);
                uint64_t cursor = buf->guest_base;
                auto seed = [&](uint64_t end) {
                    if (cursor >= end) return;
                    const auto offset = cursor - buf->guest_base;
                    const auto upload = recorder.upload_data(std::as_bytes(std::span(guest + offset, end - cursor)), 4);
                    VkBufferCopy copy{upload.offset, offset, end - cursor};
                    vkCmdCopyBuffer(recorder.commands(), upload.buffer, buf->storage->handle, 1, &copy);
                };
                for (auto [first, last] : keep.ranges) {
                    seed(first);
                    cursor = last;
                }
                seed(uint64_t(buf->guest_base) + buf->size);
                buf->seeded = true;
                buf->synced_epoch = epoch;
                changed = true;
            }
            if (markers && buf->dynamic_ranges.ranges.empty()) {
                vkCmdFillBuffer(recorder.commands(), buf->storage->handle, buf->size, buf->size, 0);
                changed = true;
            }
            if (changed) recorder.retain(buf->storage);
            return changed;
        }
        span = buf->span();
    }
    // A larger or rebased binding can subsume previously independent buffers.
    uint64_t end = uint64_t(span.addr) + span.size;
    for (auto &[base, other] : stream_out.buffers) {
        if (!overlaps(span, other->span())) continue;
        markers |= !other->dynamic_ranges.ranges.empty();
        span.addr = std::min(span.addr, base);
        end = std::max(end, uint64_t(base) + other->size);
        span.size = uint32_t(end - span.addr);
    }
    const auto *guest = mapped_memory(span.addr, span.size);
    if (!guest) throw std::invalid_argument("unmapped stream buffer");
    auto &entry = stream_out.buffers[span.addr];
    stream_out.preserve(span.addr, entry);
    StreamOutBuffer next;
    next.guest_base = span.addr;
    next.size = span.size;
    next.seeded = true;
    next.synced_epoch = page_table.range_max_dirty_epoch(span.addr, span.size);
    const VkDeviceSize capacity = span.size * (markers ? 2ull : 1ull);
    next.storage = std::make_shared<TransferBuffer>(device, capacity, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
    next.address = next.storage->address();
    recorder.retain(next.storage);
    const auto seed = recorder.upload_data(std::as_bytes(std::span(guest, span.size)), 4);
    VkBufferCopy copy{seed.offset, 0, span.size};
    vkCmdCopyBuffer(recorder.commands(), seed.buffer, next.storage->handle, 1, &copy);
    if (markers) vkCmdFillBuffer(recorder.commands(), next.storage->handle, span.size, span.size, 0);
    bool copied = false;
    for (auto &[base, old] : stream_out.buffers) {
        if (!overlaps(span, old->span())) continue;
        stream_out.preserve(base, *old);
        if (old->gpu_dirty) {
            next.publish_requested |= old->publish_requested;
            if (!copied) stream_barrier();
            copied = true;
            recorder.retain(old->storage);
            const auto range = old->written;
            auto copy_old = [&](uint32_t first, uint64_t bytes) {
                VkBufferCopy region{first - base, first - span.addr, bytes};
                vkCmdCopyBuffer(recorder.commands(), old->storage->handle, next.storage->handle, 1, &region);
            };
            if (old->seeded && page_table.range_max_dirty_epoch(base, old->size) <= old->synced_epoch)
                copy_old(range.addr, range.size);
            else
                for (auto [first, last] : live_stream_ranges(*old).ranges) copy_old(first, last - first);
            if (!old->dynamic_ranges.ranges.empty()) {
                VkBufferCopy region{VkDeviceSize(old->size) + range.addr - base,
                                    VkDeviceSize(span.size) + range.addr - span.addr, range.size};
                vkCmdCopyBuffer(recorder.commands(), old->storage->handle, next.storage->handle, 1, &region);
            }
            for (auto part : old->dirty_ranges.parts()) next.dirty_ranges.add(part);
            for (auto part : old->dynamic_ranges.parts()) next.dynamic_ranges.add(part);
            const auto first = next.written.size ? std::min(next.written.addr, range.addr) : range.addr;
            const auto last =
                std::max(uint64_t(next.written.addr) + next.written.size, uint64_t(range.addr) + range.size);
            next.written = {first, uint32_t(last - first)};
            set_stream_range(*old, {});
        }
        *old = {};
    }
    entry = std::move(next);
    if (entry.written.size) set_stream_range(entry, entry.written);
    return true;
}

void Resources::prepare_stream_buffers(std::span<const Binding> bindings, std::span<const TextureSpan> ranges,
                                       bool markers) {
    stream_barrier();
    bool changed = false;
    for (size_t i = 0; i < ranges.size(); ++i) {
        if (!ranges[i].size) continue;
        const TextureSpan binding{bindings[i].addr, bindings[i].size & ~3u};
        if (changed && markers) {
            stream_barrier();
        } else if (changed) {
            for (size_t j = 0; j < i; ++j)
                if (ranges[j].size && overlaps(binding, {bindings[j].addr, bindings[j].size})) {
                    stream_barrier();
                    break;
                }
        }
        changed |= prepare_stream_buffer(binding, markers);
    }
    if (changed) stream_barrier();
}

Recorder::BufferSlice Resources::stream_output(TextureSpan span, std::shared_ptr<void> *owner) {
    auto &buf = *stream_buffer(span);
    recorder.retain(buf.storage);
    if (owner) *owner = buf.storage;
    const auto offset = span.addr - buf.guest_base;
    return {buf.storage->handle, offset, buf.address + offset};
}

Recorder::BufferSlice Resources::stream_scratch(uint32_t bytes) {
    auto &scratch = stream_out.scratch;
    if (!scratch || scratch->size < bytes) scratch = std::make_shared<TransferBuffer>(device, bytes);
    recorder.retain(scratch);
    return {scratch->handle, 0, scratch->address()};
}

void Resources::invalidate_geometry(TextureSpan span) {
    if (untracked_geometry || page_table.range_has_flag(span.addr, span.size, PageKind::StaticGeom))
        geometry.erase_if([&](const GeometryKey &key, Geometry &entry) {
            if (!overlaps({key.address, key.size}, span)) return false;
            release_geometry(key, entry);
            return true;
        });
    for (auto &slot : streamed_geometry)
        if (overlaps({slot.key.address, slot.key.size}, span)) slot = {};
}

void Resources::stream_written(TextureSpan span, uint32_t stride, uint64_t words) {
    auto &buf = *stream_buffer(span);
    const uint64_t end = uint64_t(span.addr) + span.size;
    const auto start = buf.gpu_dirty ? std::min(span.addr, buf.written.addr) : span.addr;
    const auto limit = std::max(end, uint64_t(buf.written.addr) + buf.written.size);
    set_stream_range(buf, {start, uint32_t(limit - start)});
    auto &dirty = buf.dirty_ranges;
    if (!words) {
        // Indirect and conditional exports mark their actual stores in the second half of the buffer.
        buf.dynamic_ranges.add(span);
    } else if (std::countr_one(words) >= int(stride)) {
        dirty.add(span);
    } else {
        for (uint64_t row = span.addr; row < end; row += 4ull * stride) {
            for (uint64_t mask = stride < 64 ? words & ((uint64_t{1} << stride) - 1) : words; mask;) {
                const auto lane = std::countr_zero(mask);
                const auto count = std::countr_one(mask >> lane);
                dirty.add({uint32_t(row + 4 * lane), uint32_t(4 * count)});
                mask &= mask + (uint64_t{1} << lane);
            }
        }
    }
    invalidate_geometry(span);
    ++stream_out.epoch;
}

void Resources::request_stream_publish() {
    for (auto &[base, buf] : stream_out.buffers) {
        if (!buf->gpu_dirty || buf->empty() || buf->publish_requested) continue;
        // A pressure submit may already have closed the producer's command buffer.
        if (!recorder.is_recording()) recorder.commands();
        stream_out.preserve(base, *buf);
        buf->publish_requested = true;
    }
}

void Resources::queue_stream_copies() {
    if (!stream_out.dirty) return;
    for (auto &[base, buf] : stream_out.buffers) {
        if (!buf->publish_requested || !buf->gpu_dirty || buf->empty()) continue;
        if (!stream_out.recording) stream_barrier();
        const size_t index = stream_out.pending + stream_out.recording;
        if (index == stream_out.copies.size()) stream_out.copies.emplace_back();
        auto &copy = stream_out.copies[index];
        static_cast<StreamWrites &>(copy) = *buf;
        copy.guest_base = base;
        copy.has_markers = !copy.dynamic_ranges.ranges.empty();
        const auto span = copy.written;
        const VkDeviceSize offset = span.addr - base;
        const Recorder::BufferRead reads[]{{buf->storage->handle, offset, span.size},
                                           {buf->storage->handle, offset + buf->size, span.size}};
        recorder.retain(buf->storage);
        recorder.copy_buffers_async(std::span(reads).first(copy.has_markers ? 2 : 1), copy.staging);
        ++stream_out.recording;
    }
}

bool Resources::stream_copy_pending(TextureSpan span) {
    return std::ranges::any_of(stream_out.pending_copies(),
                               [&](const auto &copy) { return !copy.empty() && overlaps(span, copy.written); });
}

void Resources::publish_stream_bytes(StreamWrites &output, const uint8_t *bytes) {
    const auto span = output.written;
    const auto *markers = bytes + span.size;
    for (auto [start, end] : output.dynamic_ranges.ranges) {
        for (uint64_t p = start; p < end;) {
            const uint64_t next = std::min(end, (p + 4) & ~uint64_t{3});
            if (markers[(p - span.addr) & ~uint64_t{3}]) output.dirty_ranges.add({uint32_t(p), uint32_t(next - p)});
            p = next;
        }
    }
    if (auto *guest = mapped_memory(span.addr, span.size)) {
        for (auto [first, last] : output.dirty_ranges.ranges) {
            const auto offset = first - span.addr;
            std::memcpy(guest + offset, bytes + offset, last - first);
        }
        writes.publish(span);
        invalidate_textures(span.addr, span.size);
        if (latte::current_submission()) record_baseline(span);
    }
    output.clear();
}

void Resources::publish_completed_stream_outputs(uint64_t completed) {
    auto copies = stream_out.pending_copies();
    size_t done = 0;
    for (auto &copy : copies) {
        if (copy.submission > completed) break;
        ++done;
        if (copy.empty()) continue;
        auto *buf = stream_buffer(copy.written);
        const bool current =
            buf && buf->seeded && page_table.range_max_dirty_epoch(buf->guest_base, buf->size) <= buf->synced_epoch;
        const size_t bytes = copy.written.size * (copy.has_markers ? 2ull : 1ull);
        publish_stream_bytes(copy, recorder.completed_copy(*copy.staging, bytes));
        if (current) buf->synced_epoch = writes.current_epoch();
        if (buf && !buf->seeded && buf->empty() && !stream_copy_pending(buf->span())) set_stream_range(*buf, {});
    }
    if (done) {
        std::rotate(copies.begin(), copies.begin() + done, copies.end());
        stream_out.pending -= done;
        stream_out.settle();
    }
}

bool Resources::materialize_stream_outputs(std::span<const TextureSpan> ranges) {
    auto needed = [&](TextureSpan span) {
        return ranges.empty() || std::ranges::any_of(ranges, [&](TextureSpan s) { return overlaps(s, span); });
    };
    uint64_t wait = 0;
    for (const auto &copy : stream_out.pending_copies())
        if (!copy.empty() && needed(copy.written)) wait = copy.submission;
    if (wait) {
        recorder.wait_for(wait);
        publish_completed_stream_outputs(wait);
    }
    if (!stream_out.dirty) return false;
    if (!ranges.empty() && std::ranges::none_of(ranges, [&](TextureSpan s) {
            return page_table.range_has_flag(s.addr, s.size, PageKind::StreamOut);
        }))
        return false;
    std::vector<StreamOutBuffer *> buffers;
    std::vector<Recorder::BufferRead> reads;
    for (auto &[base, buf] : stream_out.buffers) {
        if (!buf->gpu_dirty || buf->empty() || !needed(buf->written)) continue;
        buf->publish_requested = false;
        buffers.push_back(buf);
        reads.push_back({buf->storage->handle, buf->written.addr - base, buf->written.size});
        if (!buf->dynamic_ranges.ranges.empty())
            reads.push_back(
                {buf->storage->handle, VkDeviceSize(buf->size) + buf->written.addr - base, buf->written.size});
    }
    if (reads.empty()) return false;
    auto bytes = recorder.readback_buffers(reads, ReadbackReason::StreamOut);
    for (auto *buf : buffers) {
        const size_t size = buf->written.size * (buf->dynamic_ranges.ranges.empty() ? 1ull : 2ull);
        publish_stream_bytes(*buf, bytes.data());
        bytes = bytes.subspan(size);
        if (!stream_copy_pending(buf->span())) set_stream_range(*buf, {});
    }
    return true;
}

void Resources::stream_cpu_write(TextureSpan span, const std::function<void()> &consume) {
    for (auto &copy : stream_out.pending_copies())
        if (overlaps(copy.written, span)) copy.remove(span);
    if (stream_out.buffers.empty()) return;
    bool partial = false;
    for (auto &[base, buf] : stream_out.buffers) {
        if (!overlaps(buf->span(), span)) continue;
        buf->seeded = false;
        if (buf->gpu_dirty && overlaps(buf->written, span)) {
            buf->remove(span);
            if (!buf->empty()) partial = true;
            else if (!stream_copy_pending(buf->span())) set_stream_range(*buf, {});
        }
    }
    // CPU claims survive command-buffer rollback.
    for (auto [base, index] : stream_out.previous) {
        auto &old = stream_out.backups[index];
        if (!overlaps(old.span(), span)) continue;
        old.seeded = false;
        old.remove(span);
        if (old.empty() && !stream_copy_pending(old.span())) {
            old.written = {};
            old.gpu_dirty = false;
            old.publish_requested = false;
        }
    }
    if (partial) {
        if (consume) consume();
        materialize_stream_outputs(std::span(&span, 1));
    }
}

void Resources::materialize_stream(std::span<const TextureSpan> ranges) {
    if (stream_out.dirty) materialize_stream_outputs(ranges);
    std::vector<std::pair<Target *, bool>> aliased;
    auto collect = [&](auto &targets, bool depth) {
        const auto kind = depth ? PageKind::DepthTarget : PageKind::ColorTarget;
        if (std::ranges::none_of(ranges,
                                 [&](auto span) { return page_table.range_has_flag(span.addr, span.size, kind); }))
            return;
        for (auto &[key, target] : targets) {
            if (!target->revision ||
                !std::ranges::any_of(ranges, [&](auto span) { return overlaps(target->layout, span.addr, span.size); }))
                continue;
            if (target->image->info.samples != VK_SAMPLE_COUNT_1_BIT || target->layout.tile_mode == 3 ||
                target->layout.tile_mode == 7)
                throw std::invalid_argument("stream alias sample count or tile mode");
            aliased.emplace_back(target, depth);
        }
    };
    collect(colors, false);
    collect(depths, true);
    std::ranges::sort(aliased, {}, [](auto item) { return item.first->revision; });
    for (auto [target, depth] : aliased)
        if (!store_target(*target, target->layout, depth, true, {}, "stream_alias"))
            throw std::invalid_argument("stream alias format");
}

void Resources::reload_stream(std::span<const TextureSpan> ranges) {
    for (auto span : ranges)
        if (span.size) stream_cpu_write(span, {});
    bump_batch(false);
    if (latte::current_submission())
        for (auto span : ranges) record_baseline(span);
    for (auto span : ranges)
        if (span.size) invalidate(span.addr, span.size);
    auto reload = [&](auto &targets, bool depth) {
        const auto kind = depth ? PageKind::DepthTarget : PageKind::ColorTarget;
        if (std::ranges::none_of(ranges,
                                 [&](auto span) { return page_table.range_has_flag(span.addr, span.size, kind); }))
            return;
        std::vector<Target *> aliased;
        for (auto &[key, target] : targets)
            if (target->revision &&
                std::ranges::any_of(ranges, [&](auto span) { return overlaps(target->layout, span.addr, span.size); }))
                aliased.push_back(target);
        std::ranges::sort(aliased, {}, [](const Target *target) { return uint32_t(target->layout.image); });
        for (auto *target : aliased) {
            if (!depth && (target->home.image || target->offer.image)) leave_home(*target);
            (depth ? previous_depths : previous_colors).try_emplace(target->layout.image, *target);
            reload_target(*target, depth);
            // Like a draw, the reload makes the target the owner of its planes again.
            target->planes.for_each([&](uint32_t mip, uint32_t layer) {
                if (const auto span = target_span(target->layout, mip, layer); span.size) claim(*target, span);
            });
        }
    };
    reload(colors, false);
    reload(depths, true);
}

VkImageView Resources::resolve_view(const ImagePtr &i, std::array<ViewMemo, 2> &memos, uint8_t &pos, VkFormat format,
                                    VkImageViewType vtype, VkImageSubresourceRange sub, uint32_t swizzle,
                                    Image::ViewSlots **slots) {
    for (auto &memo : memos) {
        if (!memo.matches(format, vtype, sub.aspectMask, sub.baseMipLevel, sub.levelCount, sub.baseArrayLayer,
                          sub.layerCount, swizzle))
            continue;
        if (slots) *slots = memo.slots;
        return memo.handle;
    }
    // Identity views of a color target can be rebound for drawing in either UNORM or sRGB.
    const bool attachment = (i->info.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) && format == i->info.alternate;
    const VkImageUsageFlags usage =
        ((format == i->format || attachment) && sub.aspectMask == i->info.aspects && swizzle == 0x00010203u)
            ? 0u
            : VK_IMAGE_USAGE_SAMPLED_BIT;
    Image::ViewSlots *cached;
    const VkImageView h = i->subview(format, vtype, sub, usage, swizzle, &cached);
    if (slots) *slots = cached;
    memos[pos++ & 1u] = {
        format,  vtype, sub.aspectMask, sub.baseMipLevel, sub.levelCount, sub.baseArrayLayer, sub.layerCount,
        swizzle, h,     cached};
    return h;
}

// The levels and layers a guest view selects, kept inside the image. Cube views hold whole cubes.
static VkImageSubresourceRange view_range(const ImageInfo &info, const Texture &t, VkImageViewType type,
                                          VkImageAspectFlags aspect) {
    const uint32_t mip = std::min(uint32_t(t.view_first_mip), info.mips - 1);
    uint32_t layer = std::min(uint32_t(t.view_first_slice), info.layers - 1);
    uint32_t count = std::clamp(uint32_t(t.view_num_slices), 1u, info.layers - layer);
    if (type == VK_IMAGE_VIEW_TYPE_2D) count = 1;
    if (type == VK_IMAGE_VIEW_TYPE_CUBE || type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY) {
        layer = std::min(layer, info.layers - std::min(info.layers, 6u));
        count = type == VK_IMAGE_VIEW_TYPE_CUBE ? 6 : std::max(count / 6 * 6, 6u);
    }
    return {aspect, mip, std::clamp(uint32_t(t.view_num_mips), 1u, info.mips - mip), layer, count};
}

BorrowedView Resources::view_borrowed(const ImagePtr &i, std::array<ViewMemo, 2> &memos, uint8_t &pos, const Texture &t,
                                      VkFormat format, VkImageAspectFlags aspect, bool allow_swizzle) {
    const auto vtype = sample_view_type(t.surface, device.enabled.imageCubeArray);
    const auto sub = view_range(i->info, t, view_type(t.surface), aspect);
    const uint32_t swizzle = allow_swizzle ? component_swizzle(t.surface.format, t.component_map) : 0x00010203u;
    Image::ViewSlots *slots;
    const VkImageView h = resolve_view(i, memos, pos, format, vtype, sub, swizzle, &slots);
    return {&i, h, sub, format, nullptr, slots};
}

TextureView Resources::view(const ImagePtr &i, const Texture &t, VkFormat format, VkImageAspectFlags aspect,
                            bool allow_swizzle) {
    const auto vtype = sample_view_type(t.surface, device.enabled.imageCubeArray);
    const auto sub = view_range(i->info, t, view_type(t.surface), aspect);
    const uint32_t swizzle = allow_swizzle ? component_swizzle(t.surface.format, t.component_map) : 0x00010203u;
    const VkImageUsageFlags usage =
        (format == i->format && aspect == i->info.aspects && swizzle == 0x00010203u) ? 0u : VK_IMAGE_USAGE_SAMPLED_BIT;
    Image::ViewSlots *slots;
    return {i, i->subview(format, vtype, sub, usage, swizzle, &slots), sub, format, slots};
}

abi::ViewClass Resources::classify(const Texture &tex) const {
    auto result = texture_class(tex);
    apply_cube_rules(result, tex.surface.format, device.enabled.imageCubeArray,
                     result.is_cube() && tex.surface.format == 0x823 &&
                         (device.optimal_features(VK_FORMAT_R32G32B32A32_SFLOAT) &
                          VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT));
    const auto *depth = (tex.surface.format & 63) == 0x0e ? depths.get(tex.surface.image) : nullptr;
    if (depth && depth->image) {
        const auto *color = colors.get(tex.surface.image);
        if (!color || !color->revision || color->image->format != VK_FORMAT_R32_SFLOAT)
            result.aspect = abi::ViewAspect::Depth;
    }
    if (!result.msaa) return result;
    const auto &sources = result.aspect == abi::ViewAspect::Depth ? depths : colors;
    auto *it = sources.get(tex.surface.image);
    if (it && it->image && it->image->info.samples == VK_SAMPLE_COUNT_1_BIT) result.msaa = false;
    return result;
}

BorrowedView Resources::dummy_fast(abi::ViewClass type) {
    const uint32_t packed = type.pack();
    if (auto it = dummy_views.find(packed); it != dummy_views.end())
        return {&it->second.image, it->second.view, it->second.range,
                it->second.format, nullptr,         it->second.image->primary_slots};
    (void)dummy(type);
    const auto &v = dummy_views.at(packed);
    return {&v.image, v.view, v.range, v.format, nullptr, v.image->primary_slots};
}

TextureView Resources::dummy(abi::ViewClass type) {
    if (auto it = dummy_views.find(type.pack()); it != dummy_views.end()) return it->second;
    VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    if (type.numeric == abi::NumericClass::SInt) format = VK_FORMAT_R8G8B8A8_SINT;
    if (type.numeric == abi::NumericClass::UInt) format = VK_FORMAT_R8G8B8A8_UINT;
    ImageInfo info{{1, 1, 1}, format, sampled};
    if (type.aspect == abi::ViewAspect::Depth) {
        info.format = VK_FORMAT_D16_UNORM;
        info.aspects = VK_IMAGE_ASPECT_DEPTH_BIT;
    } else if (type.aspect == abi::ViewAspect::Stencil) {
        info.format = VK_FORMAT_S8_UINT;
        info.aspects = VK_IMAGE_ASPECT_STENCIL_BIT;
    }
    if (type.dim == abi::ViewDim::D3) info.type = VK_IMAGE_VIEW_TYPE_3D;
    if (type.dim == abi::ViewDim::D2Array) info.type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    if (type.dim == abi::ViewDim::Cube || type.dim == abi::ViewDim::CubeArray) {
        info.type = type.dim == abi::ViewDim::Cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
        info.layers = 6;
    }
    if (type.msaa) info.samples = VK_SAMPLE_COUNT_4_BIT;
    auto image = std::make_shared<Image>(device, info);
    VkImageSubresourceRange range{info.aspects, 0, 1, 0, info.layers};
    constexpr auto layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    recorder.image_access(image, range, layout, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    if (type.aspect == abi::ViewAspect::Color) {
        VkClearColorValue black{};
        if (type.numeric == abi::NumericClass::Float) black.float32[3] = 1.f;
        else black.uint32[3] = 1;
        vkCmdClearColorImage(recorder.commands(), image->handle, layout, &black, 1, &range);
    } else {
        VkClearDepthStencilValue zero{};
        vkCmdClearDepthStencilImage(recorder.commands(), image->handle, layout, &zero, 1, &range);
    }
    return dummy_views.emplace(type.pack(), TextureView{image, image->view, range, info.format, image->primary_slots})
        .first->second;
}

Resources::Resources(Device &dev, Recorder &rec, uint8_t *guest_mem)
    : device(dev), recorder(rec), writes(guest_mem, &page_table) {
#ifdef __linux__
    writes.register_arenas();
#endif
    for (auto &row : native_bc_cache) row.fill(-1);
    recorder.on_resource_completion([this](bool submitted) { finish_recording(submitted); });
    recorder.on_before_submit([this] { queue_stream_copies(); });
    recorder.on_before_wait([this] {
        if (stream_out.dirty &&
            std::ranges::any_of(stream_out.buffers, [](const auto &entry) { return entry.second->publish_requested; }))
            recorder.finish(false);
        return materialize_stream_outputs();
    });
}

void Resources::finish_recording(bool submitted) {
    if (submitted) {
        // Other recorders share the timeline. Commit only the queue's actual signal value.
        for (size_t i = 0; i < stream_out.recording; ++i) {
            auto &copy = stream_out.copies[stream_out.pending++];
            copy.submission = recorder.submitted_work();
            auto &buf = stream_out.buffers.at(copy.guest_base);
            buf.clear();
            buf.publish_requested = false;
        }
    }
    stream_out.recording = 0;
    stream_out.settle();
    if (stream_out.used) {
        for (auto [base, index] : stream_out.previous) {
            auto &old = stream_out.backups[index];
            if (!submitted) {
                auto &current = stream_out.buffers.at(base);
                set_stream_range(current, old.written);
                current = std::move(old);
            }
            old.storage.reset();
        }
        if (!submitted) ++stream_out.epoch;
        stream_out.used = 0;
        stream_out.previous.clear();
        stream_out.buffers.erase_if([](uint32_t, const StreamOutBuffer &buf) { return !buf.storage; });
    }
    if (!submitted) {
        // A retried scaled resolve can reuse the discarded write count.
        snapshots = {};
        textures.clear();
        texture_index.clear();
        dummy_views.clear();
        bump_target_coverage();
        clear_target_mru();
        auto restore = [](auto &targets, auto &previous, auto &index) {
            for (auto &[addr, old] : previous) {
                auto &current = targets.at(addr);
                index.replace(current, old->layout, old->guest);
                if (old->image) current = std::move(*old);
                else targets.erase(addr);
            }
        };
        restore(colors, previous_colors, color_index);
        // The copy behind an offer is gone with the recording.
        for (auto &[address, target] : colors) target->offer = {};
        restore(depths, previous_depths, depth_index);
        for (auto span : cpu_claims)
            for (auto *targets : {&colors, &depths})
                for (auto &[address, target] : *targets) {
                    if (!target->image || !overlaps(target->layout, span.addr, span.size)) continue;
                    target->owned.remove(span);
                    if (target->image->info.samples == VK_SAMPLE_COUNT_1_BIT) mark_reload(*target, span);
                    ++target_version_epoch;
                }
    } else {
        auto retire_clear = [&](const auto &previous, const auto &targets) {
            for (const auto &[address, old] : previous) {
                auto clear = depth_clears.find(address);
                auto *target = targets.get(address);
                if (clear != depth_clears.end() && target && target->drawn > clear->second.revision)
                    depth_clears.erase(clear);
            }
        };
        retire_clear(previous_depths, depths);
        retire_clear(previous_colors, colors);
    }
    previous_colors.clear();
    previous_depths.clear();
    cpu_claims.clear();
}

void Resources::detach_watches() {
    recorder.on_before_wait({});
    recorder.on_before_submit({});
    stream_out.pending = stream_out.recording = 0;
    stream_out.settle();
    if (display_lists) {
        display_lists->detached.store(true, std::memory_order_release);
        display_lists.reset();
        page_table.clear_display_lists();
    }
    // Closing this process's userfaultfd releases every registration at once,
    // so watch destructors never touch guest memory after teardown or unmap.
    writes.close();
}

Resources::~Resources() {
    recorder.on_resource_completion({});
    detach_watches();
    for (auto &[address, bucket] : textures) {
        if (bucket->primary.guest) bucket->primary.guest->tracked = false;
        for (auto &extra : bucket->extra)
            if (extra.guest) extra.guest->tracked = false;
    }
    for (auto *targets : {&colors, &depths, &previous_colors, &previous_depths})
        for (auto &[address, target] : *targets)
            if (target->guest) target->guest->detach();
    for (auto &[address, clear] : depth_clears)
        if (clear.guest) clear.guest->detach();
    for (auto &[address, recent] : recent_watches) recent.watch->detach();
}

std::shared_ptr<Resources::TargetWatch> Resources::watch_target(const Surface &s) {
    if (!s.image_size || !mapped_memory(s.image, s.image_size) ||
        (s.mipmap_size && !mapped_memory(s.mipmaps, s.mipmap_size)))
        return {};
    if (auto it = recent_watches.find(s.image); it != recent_watches.end() && it->second.watch.use_count() == 1) {
        auto &w = it->second.watch;
        if (w->planes[0].tracked && w->planes[0].guest.addr == s.image && w->planes[0].guest.size == s.image_size &&
            w->planes[1].guest.addr == s.mipmaps && w->planes[1].guest.size == s.mipmap_size) {
            w->refresh();
            it->second.frame = frame;
            return w;
        }
    }
    auto watch = std::make_shared<TargetWatch>(writes, s, invalidation_counts.watch_bytes);
    // Keep pages protected across short-lived views of the same backing.
    if (watch->planes[0].tracked) {
        auto [it, added] = recent_watches.try_emplace(s.image, RecentWatch{watch, frame});
        if (!added && it->second.watch->planes[0].guest.size <= s.image_size) it->second = {watch, frame};
    }
    return watch;
}

void Resources::next_frame() {
    ++frame;
    writes.set_frame(frame);
    bump_rt_samples();
#ifdef __linux__
    writes.invalidate_texture_checks();
#endif
    recent_watches.erase_if([this](const auto &entry) { return frame - entry.second.frame > 1; });
}

Resources::TargetWatch::TargetWatch(WriteTracker &tracker, const Surface &s, uint64_t &hashed_bytes)
    : tracker(tracker) {
    planes[0].guest = {s.image, s.image_size};
    planes[1].guest = {s.mipmaps, s.mipmap_size};
    for (auto &plane : planes) {
        const auto [address, size] = plane.guest;
        if (!size) continue;
        uint64_t initial_epoch;
        plane.tracked = tracker.track(plane.guest, &initial_epoch, WriteTracker::WatchKind::Target);
        const auto count = ((address % kBlockBytes) + uint64_t(size) + kBlockBytes - 1) / kBlockBytes;
        plane.pages.resize(count);
        if (plane.tracked) {
            plane.checked_epoch = initial_epoch;
            const auto base_page = address / kBlockBytes;
            for (size_t i = 0; i < count; ++i)
                plane.pages[i] = {0, tracker.page_epoch(uint32_t((base_page + i) * kBlockBytes))};
        } else {
            for (size_t i = 0; i < count; ++i) {
                const auto part = plane.page(i);
                hashed_bytes += part.size;
                plane.pages[i] = {hash_bytes(MEM(part.addr), part.size), 0};
            }
        }
    }
}

Resources::TargetWatch::~TargetWatch() {
    for (auto &plane : planes)
        if (plane.tracked) tracker.untrack(plane.guest, WriteTracker::WatchKind::Target);
}

void Resources::TargetWatch::detach() {
    for (auto &plane : planes) plane.tracked = false;
}

void Resources::TargetWatch::refresh(TextureSpan range, const uint8_t *baseline, bool *scanned_range) {
    uint64_t bytes{};
    changed_in_range(range, bytes, false, nullptr, baseline, nullptr, scanned_range);
}

bool Resources::TargetWatch::changed_in_range(TextureSpan range, uint64_t &hashed_bytes, bool scanned,
                                              std::vector<TextureSpan> *patches, const uint8_t *baseline,
                                              const Surface *layout, bool *scanned_range, bool announced) {
    bool changed = false;
    for (auto &plane : planes) {
        const auto part_of_plane = intersect(plane.guest, range);
        if (!part_of_plane.size) continue;
        const auto first = part_of_plane.addr / kBlockBytes - plane.guest.addr / kBlockBytes;
        const auto end = uint64_t(part_of_plane.addr) + part_of_plane.size;
        const auto last = (end - 1) / kBlockBytes - plane.guest.addr / kBlockBytes + 1;
        bool scan_ok = plane.tracked && scanned;
        if (plane.tracked && !scanned) {
            tracker.written(part_of_plane, nullptr, &scan_ok);
        }
        if (scanned_range && scan_ok && part_of_plane.size == range.size) *scanned_range = true;
        const auto base_page = plane.guest.addr / kBlockBytes;
        bool left_dirty = false;
        // Each layer is an image of its own. On a page that several share, a layer with unchanged bytes keeps
        // its pixels if another one changed, unless an invalidate names it. If none changed, the CPU wrote
        // old values again and the page rule below applies.
        auto patch_layers = [&](TextureSpan part, const uint8_t *bytes) {
            if (!patches || !baseline || !layout || layout->depth <= 1 || &plane != &planes[0]) return false;
            const uint32_t size = thin_layer_bytes(*layout);
            if (!size) return false;
            const uint32_t begin = part.addr - plane.guest.addr;
            const uint32_t from = begin / size, to = (begin + part.size - 1) / size;
            if (from == to) return false;
            bool patched = false;
            for (uint32_t layer = from; layer <= to; ++layer) {
                const auto piece = intersect({plane.guest.addr + layer * size, size}, part);
                const auto *now = bytes + (piece.addr - part.addr);
                const auto inside = intersect(piece, range);
                if (!(announced && inside.size) && !std::memcmp(now, baseline + piece.addr, piece.size)) continue;
                const bool outside = !inside.size || outside_differs_from_baseline(piece, inside, now, baseline);
                patches->push_back(outside ? piece : inside);
                patched = true;
            }
            changed |= patched;
            return patched;
        };
        for (size_t i = first; i < last; ++i) {
            if (scan_ok) {
                i = tracker.next_written_page(base_page + i, base_page + last, plane.checked_epoch) - base_page;
                if (i == last) break;
                auto &old = plane.pages[i];
                const auto epoch = tracker.page_epoch(uint32_t((base_page + i) * kBlockBytes));
                if (epoch <= old.epoch) continue;
                const auto part = plane.page(i);
                const auto *bytes = mapped_memory(part.addr, part.size);
                if (!bytes) return true;
                // A page the plane only partly covers may have been written outside it. Unchanged plane bytes say so.
                if (part.size < kBlockBytes && baseline && !std::memcmp(bytes, baseline + part.addr, part.size)) {
                    old.epoch = epoch;
                    continue;
                }
                if (patch_layers(part, bytes)) {
                    old.epoch = epoch;
                    continue;
                }
                const auto clipped = intersect(part, range);
                const bool partial = clipped.addr != part.addr || clipped.size != part.size;
                const bool outside = partial && outside_differs_from_baseline(part, clipped, bytes, baseline);
                // A tracked page that one layer fully covers counts as written even when the CPU restored its old
                // bytes.
                if (patches) {
                    patches->push_back(outside ? part : clipped);
                    old.epoch = epoch;
                } else if (!outside) {
                    old.epoch = epoch;
                } else {
                    left_dirty = true;
                }
                changed = true;
                continue;
            }
            const auto part = plane.page(i);
            const auto *bytes = mapped_memory(part.addr, part.size);
            if (!bytes) return true;
            if (plane.tracked) {
                if (patches) patches->push_back(part);
                changed = true;
                left_dirty = true;
                continue;
            }
            auto &old = plane.pages[i];
            hashed_bytes += part.size;
            const auto hash = hash_bytes(bytes, part.size);
            if (hash != old.hash) {
                if (patch_layers(part, bytes)) {
                    old.hash = hash;
                    continue;
                }
                const auto clipped = intersect(part, range);
                const bool partial = clipped.addr != part.addr || clipped.size != part.size;
                const bool outside = partial && outside_differs_from_baseline(part, clipped, bytes, baseline);
                if (patches) {
                    patches->push_back(outside ? part : clipped);
                    old.hash = hash;
                } else if (!outside) {
                    old.hash = hash;
                }
                changed = true;
            }
        }
        if (scan_ok && !left_dirty && !first && last == plane.pages.size())
            plane.checked_epoch = tracker.current_epoch();
    }
    return changed;
}

bool Resources::GuestWatch::arm() {
    if (!tracker.track(base, &seen[0], WriteTracker::WatchKind::Texture)) return false;
    if (!mips.size || tracker.track(mips, &seen[1], WriteTracker::WatchKind::Texture)) return true;
    tracker.untrack(base, WriteTracker::WatchKind::Texture);
    return false;
}
void Resources::GuestWatch::disarm() {
    if (!tracked) return;
    tracker.untrack(base, WriteTracker::WatchKind::Texture);
    tracker.untrack(mips, WriteTracker::WatchKind::Texture);
    tracked = false;
}

// Keep the parallelism of hash_bytes for bulk uploads. Workers have no guest process.
template<typename Hash>
static void hash_pages(size_t count, Hash hash) {
    const auto *memory = MEM(0);
    auto run = [&](size_t first, size_t end) {
        for (size_t i = first; i < end; ++i) hash(i, memory);
    };
    if (count * kBlockBytes < (2u << 20)) run(0, count);
    else host_workers::shared().parallel_for(count, (512u << 10) / kBlockBytes, run);
}

Resources::GuestWatch::GuestWatch(WriteTracker &tracker, const Surface &s, uint32_t count, uint64_t frame)
    : levels(count), tracker(tracker), base{s.image, s.image_size},
      mips{s.mipmaps, s.mipmaps ? uint32_t(s.mipmap_size) : 0u}, stable_since(frame), tracked(arm()) {
    for (uint32_t mip = 0; mip < count; ++mip) {
        auto &level = levels[mip];
        level.span = level_span(s, mip);
        if (!level.span.size) continue;
        const auto [addr, size] = level.span;
        level.hashes.resize((addr % kBlockBytes + uint64_t(size) + kBlockBytes - 1) / kBlockBytes);
        hash_pages(level.hashes.size(), [&](size_t i, const uint8_t *memory) {
            const auto page = level.span.page(i);
            level.hashes[i] = hash_bytes(memory + page.addr, page.size);
        });
    }
}

static void include_span(TextureSpan &span, TextureSpan part) {
    if (!part.size) return;
    if (!span.size) {
        span = part;
        return;
    }
    const auto end = std::max(uint64_t(span.addr) + span.size, uint64_t(part.addr) + part.size);
    span.addr = std::min(span.addr, part.addr);
    span.size = uint32_t(end - span.addr);
}

void Resources::GuestWatch::invalidate(TextureSpan range) {
    for (auto &level : levels) include_span(level.pending, range.size ? intersect(level.span, range) : level.span);
}

bool Resources::GuestWatch::clean_for_global_inval() {
    if (!tracked) return false;
    if (tracker.range_has_hot_disarmed(base) || (mips.size && tracker.range_has_hot_disarmed(mips))) return false;
    auto pages_clean_since = [&](TextureSpan span, uint64_t seen_epoch) {
        const size_t first = span.addr / kBlockBytes;
        const size_t last = (uint64_t(span.addr) + span.size + kBlockBytes - 1) / kBlockBytes;
        return tracker.next_written_page(first, last, seen_epoch) == last;
    };
    if (!pages_clean_since(base, seen[0])) return false;
    if (mips.size && !pages_clean_since(mips, seen[1])) return false;
#ifdef __linux__
    const uint64_t submission = latte::current_submission();
    if (submission) {
        const uint64_t wait_epoch = latte::memory_wait_epoch();
        if (!tracker.texture_pages_clean(base, submission, wait_epoch)) return false;
        if (mips.size && !tracker.texture_pages_clean(mips, submission, wait_epoch)) return false;
    } else if (!tracker.texture_clean(base, mips, seen)) {
        return false;
    }
    const uint64_t now = tracker.current_epoch();
    seen[0] = now;
    if (mips.size) seen[1] = now;
    written_checks = 0;
    return true;
#else
    return false;
#endif
}

bool Resources::try_ack_global_inval(Cached &entry) {
    if (entry.tex_inval_ack == global_tex_inval_epoch) return true;
    if (entry.invalidated || entry.no_overlap_epoch != target_coverage_epoch || !entry.image || !entry.guest ||
        !entry.guest->tracked)
        return false;
    if (entry.frame != frame && (entry.layout.tile_mode == 1 || entry.layout.tile_mode == 16)) return false;
    if (!entry.guest->clean_for_global_inval()) return false;
    entry.tex_inval_ack = global_tex_inval_epoch;
    entry.frame = frame;
    return true;
}

LevelRows Resources::GuestWatch::Level::rows(const Surface &s, uint32_t mip, uint32_t slice) const {
    LevelRows band{UINT32_MAX, 0};
    for (const auto part : dirty) {
        const auto rows = level_rows(s, mip, slice, part.addr - span.addr, part.size);
        if (rows.first == rows.end) continue;
        band.first = std::min(band.first, rows.first);
        band.end = std::max(band.end, rows.end);
    }
    return band;
}

uint32_t Resources::GuestWatch::changed_levels(uint64_t frame, bool check_all) {
    const auto previous = seen;
    bool scanned = tracked;
    if (tracked) {
        auto check = [&](TextureSpan span, uint64_t &epoch) {
#ifdef __linux__
            if (tracker.texture_pages_clean(span, latte::current_submission(), latte::memory_wait_epoch())) {
                epoch = tracker.current_epoch();
                return;
            }
#endif
            tracker.written(span, &epoch, &scanned);
        };
        check(base, seen[0]);
        if (scanned && mips.size) check(mips, seen[1]);
        if (!scanned) check_all = true;
    }
    uint32_t changed = 0;
    for (uint32_t mip = 0; mip < levels.size(); ++mip) {
        auto &level = levels[mip];
        level.dirty.clear();
        const auto pending = std::exchange(level.pending, {});
        const auto range = scanned || check_all ? level.span : pending;
        if (!range.size) continue;
        const auto base_page = level.span.addr / kBlockBytes;
        const auto last = (uint64_t(range.addr) + range.size - 1) / kBlockBytes + 1;
        pages.clear();
        for (size_t p = range.addr / kBlockBytes; p < last; ++p) {
            if (scanned) {
                p = tracker.next_written_or_hot_page(p, last, previous[mip != 0]);
                if (p == last) break;
            }
            pages.push_back(uint32_t(p - base_page));
        }
        hash_pages(pages.size(), [&](size_t i, const uint8_t *memory) {
            const auto page = level.span.page(pages[i]);
            const auto current = hash_bytes(memory + page.addr, page.size);
            if (std::exchange(level.hashes[pages[i]], current) == current) pages[i] = UINT32_MAX;
        });
        for (auto index : pages) {
            if (index == UINT32_MAX) continue;
            const auto page = level.span.page(index);
            if (!level.dirty.empty() && level.dirty.back().addr + level.dirty.back().size == page.addr)
                level.dirty.back().size += page.size;
            else level.dirty.push_back(page);
            changed |= 1u << mip;
        }
    }
    if (changed) stable_since = frame;
    const auto &dirty = levels.front().dirty;
    if (tracked && dirty.size() == 1 && dirty.front().size == base.size) {
        if (++written_checks >= kWrittenChecksBeforeHashing) disarm();
    } else if (tracked) {
        written_checks = 0;
    } else if (written_checks >= kWrittenChecksBeforeHashing && frame - stable_since >= kStableFramesBeforeTracking) {
        tracked = arm();
        if (tracked) written_checks = 0;
    }
    return changed;
}

void Resources::release_geometry(const GeometryKey &key, Geometry &entry) {
    ++geometry_evict_epoch;
    auto &slot = geom_cache[GeometryHash{}(key) & 4095u];
    if (slot.ptr == &entry) slot.ptr = nullptr;
    if (entry.tracked) {
        page_table.remove_flag_range(key.address, key.size, PageKind::StaticGeom);
        writes.untrack({key.address, key.size}, WriteTracker::WatchKind::StaticGeom);
    } else if (key.size) {
        --untracked_geometry;
    }
    geometry_bytes -= geometry_upload_bytes(key, entry.binding);
}

void Resources::promote_geometry(const GeometryKey &key, Geometry &entry) {
    release_geometry(key, entry);
    geometry.erase(key);
    // Only look for other fetch lengths and index conversions if the page still has a watch.
    if (!untracked_geometry && !page_table.range_has_flag(key.address, key.size, PageKind::StaticGeom)) return;
    const uint32_t first = key.address / kBlockBytes;
    const uint32_t last = (uint64_t(key.address) + key.size - 1) / kBlockBytes;
    geometry.erase_if([&](const GeometryKey &other, Geometry &data) {
        if (!other.size || other.address / kBlockBytes > last ||
            (uint64_t(other.address) + other.size - 1) / kBlockBytes < first)
            return false;
        release_geometry(other, data);
        return true;
    });
}

Resources::Geometry &Resources::stream_geometry(const GeometryKey &key, size_t h) {
    auto &slot = streamed_geometry[h % streamed_geometry.size()];
    auto &entry = slot.data;
    if (!batch_epoch || entry.checked_batch != batch_epoch || slot.key != key ||
        entry.validated_epoch != recorder.upload_epoch()) {
        slot.key = key;
        entry = {};
        entry.streamed = true;
        entry.checked_batch = batch_epoch;
    }
    return entry;
}

Resources::Geometry &Resources::find_geometry_slow(const GeometryKey &key, size_t h,
                                                   std::vector<uint8_t> *upload_snapshot) {
    ++geometry_slow_lookups;
    auto &slot = geom_cache[h & 4095u];
    auto *entry = slot.ptr && slot.key == key ? slot.ptr : nullptr;
    if (!entry) {
        if (key.size && page_table.range_has_flag(key.address, key.size, PageKind::Dynamic))
            return stream_geometry(key, h);
        entry = geometry.get(key);
    }
    const TextureSpan span{key.address, key.size};
    auto hash = [&] {
        geometry_hashed_bytes += key.size;
        return hash_image(key.address, key.size);
    };
    auto snapshot_and_hash = [&](std::vector<uint8_t> &snap, bool fill_pages, size_t page_count) {
        snap.resize(key.size);
        std::memcpy(snap.data(), MEM(key.address), key.size);
        geometry_hashed_bytes += key.size;
        const uint64_t current = hash_bytes(snap.data(), snap.size());
        if (fill_pages) {
            entry->page_hashes.resize(page_count);
            for (size_t i = 0; i < page_count; ++i) {
                const auto part = span.page(i);
                entry->page_hashes[i] = hash_bytes(snap.data() + (part.addr - key.address), part.size);
            }
        }
        return current;
    };
    if (!entry) {
        if (geometry.size() >= 16384 || geometry_bytes >= (64u << 20)) {
            for (auto &[k, data] : geometry) release_geometry(k, *data);
            geometry.clear();
        }
        entry = &geometry[key];
        if (key.size) {
            entry->tracked = writes.track(span, &entry->validated_epoch, WriteTracker::WatchKind::StaticGeom);
            if (entry->tracked) page_table.add_flag_range(key.address, key.size, PageKind::StaticGeom);
            else ++untracked_geometry;
            if (upload_snapshot) entry->hash = snapshot_and_hash(*upload_snapshot, false, 0);
            else entry->hash = hash();
        }
    } else if (key.size && (!batch_epoch || entry->checked_batch != batch_epoch)) {
        bool synced = static_pages_synced;
        if (batch_epoch && entry->tracked && !static_pages_attempted) {
            static_pages_synced = writes.sync_tracked_static_pages();
            static_pages_attempted = true;
            synced = static_pages_synced;
        }
        if (!batch_epoch && entry->tracked) writes.written(span, nullptr, &synced);
        bool has_hot = entry->tracked && writes.range_has_hot_disarmed(span);
        // Before the epochs and bytes are read, so the check below covers every write made while unprotected.
        if (has_hot && synced && writes.rearm_static_pages(span)) {
            has_hot = writes.range_has_hot_disarmed(span);
            if (batch_epoch) batch_epoch = next_batch_epoch++;
        }
        const uint64_t geom_ep = page_table.static_geom_epoch();
        if (!entry->tracked || !synced || has_hot ||
            page_table.range_max_dirty_epoch(key.address, key.size) > entry->validated_epoch) {
            const uint64_t prev_epoch = entry->validated_epoch;
            entry->validated_epoch = writes.current_epoch();
            bool content_changed = false;
            const size_t first_p = key.address / kBlockBytes;
            const size_t last_p = (uint64_t(key.address) + key.size - 1) / kBlockBytes + 1;
            const size_t page_count = last_p - first_p;
            std::vector<uint8_t> local_snap;
            if (entry->tracked && (!entry->page_hashes.empty() || (has_hot && page_count > 2))) {
                if (entry->page_hashes.empty()) {
                    // Snapshot once so full-buffer, per-page hashes, and any re-upload describe the same bytes.
                    const uint64_t current = snapshot_and_hash(local_snap, true, page_count);
                    content_changed = std::exchange(entry->hash, current) != current;
                    if (has_hot) writes.observe_static_pages(first_p, last_p, !content_changed);
                } else {
                    for (size_t i = 0; i < page_count; ++i) {
                        const size_t p = first_p + i;
                        if (!synced || writes.is_hot_disarmed(p) ||
                            page_table.page_dirty_epoch(uint32_t(p * kBlockBytes)) > prev_epoch) {
                            const auto part = span.page(i);
                            geometry_hashed_bytes += part.size;
                            const uint64_t ph = hash_image(part.addr, part.size);
                            const bool page_changed = std::exchange(entry->page_hashes[i], ph) != ph;
                            content_changed |= page_changed;
                            if (has_hot) writes.observe_static_pages(p, p + 1, !page_changed);
                        }
                    }
                    if (content_changed && upload_snapshot) {
                        // Re-snapshot once so uploaded bytes and per-page hashes agree identically.
                        entry->hash = snapshot_and_hash(local_snap, true, page_count);
                    }
                }
            } else {
                const uint64_t current = hash();
                content_changed = std::exchange(entry->hash, current) != current;
                if (has_hot) writes.observe_static_pages(first_p, last_p, !content_changed);
                if (content_changed && upload_snapshot) entry->hash = snapshot_and_hash(local_snap, false, 0);
            }
            if (content_changed) {
                const auto epoch = batch_epoch ? batch_epoch : next_batch_epoch++;
                if (page_table.note_write(key.address, key.size, epoch)) {
                    promote_geometry(key, *entry);
                    return stream_geometry(key, h);
                }
                if (upload_snapshot) *upload_snapshot = std::move(local_snap);
                else entry->page_hashes.clear();
                geometry_bytes -= geometry_upload_bytes(key, entry->binding);
                entry->binding = {};
                entry->retained_upload_epoch = 0;
                entry->fast_geom_epoch = 0;
            }
        }
        entry->fast_geom_epoch =
            (batch_epoch && entry->tracked && synced && !has_hot && entry->binding.slice.buffer) ? geom_ep : 0;
    }
    if (key.size && !entry->streamed && !entry->binding.slice.buffer && upload_snapshot && upload_snapshot->empty()) {
        const size_t first_p = key.address / kBlockBytes;
        const size_t last_p = (uint64_t(key.address) + key.size - 1) / kBlockBytes + 1;
        entry->hash = snapshot_and_hash(*upload_snapshot, !entry->page_hashes.empty(), last_p - first_p);
    }
    entry->checked_batch = batch_epoch;
    slot = {key, entry};
    return *entry;
}

void Resources::upload_geometry(Geometry &entry, std::span<const std::byte> bytes) {
    entry.retained_upload_epoch = 0;
    if (entry.streamed) {
        entry.binding.slice = recorder.upload_data(bytes, 4);
        entry.validated_epoch = recorder.upload_epoch();
    } else {
        auto upload = recorder.immutable_data(bytes);
        entry.binding.slice = upload.slice;
        entry.binding.owner = std::move(upload.owner);
        geometry_bytes += bytes.size();
    }
}

bool Resources::resolve_stream_geometry(TextureSpan span) {
    if (span.size && stream_out.dirty && stream_might_overlap(span.addr, span.size) &&
        page_table.range_has_flag(span.addr, span.size, PageKind::StreamOut)) {
        auto *buf = stream_buffer(span);
        if (buf && buf->gpu_dirty && buf->seeded &&
            page_table.range_max_dirty_epoch(span.addr, span.size) <= buf->synced_epoch)
            return true;
        materialize_stream_outputs(std::span(&span, 1));
    }
    return false;
}

Recorder::BufferSlice Resources::geometry_data(const GeometryKey &key, std::span<const std::byte> encoded,
                                               bool *stream_read) {
    const TextureSpan span{key.address, key.size};
    const bool resident = stream_out.dirty && resolve_stream_geometry(span);
    if (stream_read) *stream_read = resident;
    if (resident) return stream_output(span);
    std::vector<uint8_t> upload_snapshot;
    auto &entry = find_geometry(key, &upload_snapshot);
    if (!entry.binding.slice.buffer) {
        const bool use_snap = !upload_snapshot.empty() && encoded.size() == upload_snapshot.size() && key.size &&
                              encoded.data() == reinterpret_cast<const std::byte *>(MEM(key.address));
        upload_geometry(entry, use_snap ? std::as_bytes(std::span(upload_snapshot)) : encoded);
    }
    if (entry.binding.owner) {
        const uint64_t up = recorder.upload_epoch();
        if (!up || entry.retained_upload_epoch != up) {
            recorder.retain(entry.binding.owner);
            entry.retained_upload_epoch = recorder.upload_epoch();
        }
    }
    return entry.binding.slice;
}

Resources::GuestWatch::~GuestWatch() { disarm(); }

namespace {
bool same_image_info(const ImageInfo &a, const ImageInfo &b) {
    return a.extent.width == b.extent.width && a.extent.height == b.extent.height && a.extent.depth == b.extent.depth &&
           a.format == b.format && a.usage == b.usage && a.aspects == b.aspects && a.mips == b.mips &&
           a.layers == b.layers && a.samples == b.samples && a.type == b.type && a.alternate == b.alternate &&
           a.block_view == b.block_view;
}

int native_bc_slot(VkFormat f) {
    switch (f) {
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return 0;
    case VK_FORMAT_BC1_RGBA_SRGB_BLOCK: return 1;
    case VK_FORMAT_BC2_UNORM_BLOCK: return 2;
    case VK_FORMAT_BC2_SRGB_BLOCK: return 3;
    case VK_FORMAT_BC3_UNORM_BLOCK: return 4;
    case VK_FORMAT_BC3_SRGB_BLOCK: return 5;
    case VK_FORMAT_BC4_UNORM_BLOCK: return 6;
    case VK_FORMAT_BC4_SNORM_BLOCK: return 7;
    case VK_FORMAT_BC5_UNORM_BLOCK: return 8;
    case VK_FORMAT_BC5_SNORM_BLOCK: return 9;
    default: return -1;
    }
}

int view_type_slot(VkImageViewType t) {
    switch (t) {
    case VK_IMAGE_VIEW_TYPE_2D: return 0;
    case VK_IMAGE_VIEW_TYPE_2D_ARRAY: return 1;
    case VK_IMAGE_VIEW_TYPE_CUBE: return 2;
    case VK_IMAGE_VIEW_TYPE_3D: return 3;
    case VK_IMAGE_VIEW_TYPE_CUBE_ARRAY: return 4;
    default: return 0;
    }
}
}

void Resources::find_drawn_targets(const std::array<TextureSpan, 2> &spans) {
    auto &drawn = scratch_drawn;
    drawn.clear();
    // SlabMap keeps target addresses stable across rehashes. Removing a
    // target or changing its covered spans advances that index's version.
    const OverlapKey query{color_index.version, depth_index.version, spans[0].addr,
                           spans[0].size,       spans[1].addr,       spans[1].size};
    const auto hash = (spans[0].addr * 0x9e3779b97f4a7c15ull) >> 32;
    auto &slot = sample_overlaps[hash & (sample_overlaps.size() - 1)];
    if (query == slot.key) {
        for (unsigned i = 0; i < slot.count; ++i)
            if (slot.targets[i]->revision) drawn.emplace_back(slot.targets[i], i >= slot.colors);
        return;
    }

    auto &keys = scratch_keys;
    auto find = [&](auto &index, auto &targets, bool depth) {
        for (auto span : spans) {
            if (!span.size) continue;
            index.find(span, keys);
            for (auto key : keys) {
                auto &target = targets.at(key);
                const auto hit = std::pair{&target, depth};
                // Each index lookup already returns unique keys. Only the separate
                // mip allocation can introduce a duplicate from the base level.
                if (!spans[1].size || std::ranges::find(drawn, hit) == drawn.end()) drawn.push_back(hit);
            }
        }
    };
    find(color_index, colors, false);
    const auto color_count = drawn.size();
    find(depth_index, depths, true);
    // Retain even targets that are not drawn yet. Their first write can
    // promote them without changing the index.
    if (drawn.size() <= slot.targets.size()) {
        slot.key = query;
        slot.colors = uint8_t(color_count);
        slot.count = uint8_t(drawn.size());
        for (size_t i = 0; i < drawn.size(); ++i) slot.targets[i] = drawn[i].first;
    }
    std::erase_if(drawn, [](const auto &entry) { return !entry.first->revision; });
}

BorrowedView Resources::sample_fast(const Texture &tex, bool comparison, bool scaled_crop, SampleCopy *queued) {
    const Surface &s = tex.surface;
    if (stream_out.dirty || stream_out.pending) {
        const auto spans = surface_spans(s);
        if (stream_might_overlap(spans[0].addr, spans[0].size) || stream_might_overlap(spans[1].addr, spans[1].size))
            materialize_stream_outputs(spans);
    }
    if (s.dim == 3 && s.depth > 6 && !device.enabled.imageCubeArray) {
        // Keep the array's mip addresses but expose only its first cube.
        auto first = tex;
        first.surface.depth = first.view_num_slices = 6;
        first.view_first_slice = 0;
        return sample_fast(first, comparison, scaled_crop, queued);
    }
    uint32_t sc_hash = (s.image.raw * 0x9E3779B1u) ^ (tex.component_map.raw * 0x85EBCA6Bu) ^
                       (s.format.raw * 0xC2B2AE35u) ^ (tex.view_first_mip.raw * 0x27D4EB2Fu) ^
                       (tex.view_first_slice.raw * 0x165667B1u) ^ uint32_t(comparison);
    sc_hash ^= sc_hash >> 16;
    auto &sc_set = sample_cache[sc_hash & 511u];
    const Cached *failed_ack = nullptr;
    for (auto &sc : sc_set) {
        // Alignment only describes allocation. Pitch still determines how texels are laid out.
        if (sc.live(static_sample_epoch, rt_sample_epoch) && sc.comparison == comparison &&
            sc.component_map_raw == tex.component_map.raw && sc.hdr_raw.back() == s.pitch.raw &&
            std::memcmp(sc.hdr_raw.data(), &s, offsetof(Surface, alignment)) == 0 &&
            sc.view_first_mip_raw == tex.view_first_mip.raw && sc.view_num_mips_raw == tex.view_num_mips.raw &&
            sc.view_first_slice_raw == tex.view_first_slice.raw && sc.view_num_slices_raw == tex.view_num_slices.raw &&
            (!s.mipmap_size.raw ||
             std::memcmp(sc.cached_layout->mip_offsets, s.mip_offsets, sizeof(s.mip_offsets)) == 0) &&
            (!sc.rt_target || !sc.rt_target->reload) &&
            (!sc.cached_tex || (sc.cached_tex->generation == sc.cached_tex_gen && !sc.cached_tex->invalidated)) &&
            (!sc.mip_epoch || ((!queued || sc.rt_target) && sc.mips_current(target_version_epoch)))) {
            if (sc.cached_tex && sc.cached_tex->tex_inval_ack != global_tex_inval_epoch &&
                !try_ack_global_inval(*sc.cached_tex)) {
                failed_ack = sc.cached_tex;
                break;
            }
            return {sc.owner, sc.view, sc.range, sc.vk_format, sc.rt_target, sc.slots, !sc.mip_epoch};
        }
    }
    // The entry the last store filled, for callers that add to it.
    SampleCacheEntry *sc = &sc_set[0];
    auto store_sc = [&](const Surface *layout_ptr, BorrowedView &bv, Target *rt_ptr, Cached *tex_entry = nullptr,
                        bool is_static = false) {
        bv.reusable = true;
        std::array<uint32_t, 16> hdr{};
        std::memcpy(hdr.data(), &s, sizeof(hdr));
        // An entry from an older epoch or invalidated texture is dead, so fill it before evicting a live one.
        auto slot_live = [&](const SampleCacheEntry &e) {
            return e.live(static_sample_epoch, rt_sample_epoch) &&
                   (!e.cached_tex || (e.cached_tex->generation == e.cached_tex_gen && !e.cached_tex->invalidated));
        };
        const unsigned way = !slot_live(sc_set[0]) ? 0u : !slot_live(sc_set[1]) ? 1u : (sample_cache_rr++ & 1u);
        sc = &sc_set[way];
        *sc = {is_static ? static_sample_epoch : rt_sample_epoch,
               hdr,
               tex.view_first_mip.raw,
               tex.view_num_mips.raw,
               tex.view_first_slice.raw,
               tex.view_num_slices.raw,
               tex.component_map.raw,
               comparison,
               layout_ptr,
               bv.owner,
               rt_ptr,
               bv.view,
               bv.range,
               bv.format,
               bv.slots,
               tex_entry,
               tex_entry ? tex_entry->generation : 0u};
        sc->static_entry = is_static;
    };
    // Linear textures are rechecked each frame, so only tiled ones outlive target updates.
    const bool static_tiling = s.tile_mode != 1 && s.tile_mode != 16;
    if (!comparison) {
        if (auto *bucket_it = textures.get(s.image)) {
            auto try_fast = [&](Cached &entry) -> bool {
                if (entry.no_overlap_epoch != target_coverage_epoch || !entry.image || entry.invalidated ||
                    entry.layout.format != s.format || entry.depth_order != bool(s.use & 4) ||
                    !matches(entry.layout, s))
                    return false;
                if (entry.frame != frame && (s.tile_mode == 1 || s.tile_mode == 16)) return false;
                const uint32_t mips = entry.image->info.mips;
                const uint32_t first_mip = std::min(uint32_t(tex.view_first_mip), mips - 1);
                const uint32_t view_levels =
                    (1u << (first_mip + std::clamp(uint32_t(tex.view_num_mips), 1u, mips - first_mip))) -
                    (1u << first_mip);
                if (view_levels & ~entry.levels) return false;
                if (&entry == failed_ack || !try_ack_global_inval(entry)) return false;
                entry.frame = frame;
                return true;
            };
            if (try_fast(bucket_it->primary)) {
                auto bv =
                    view_borrowed(bucket_it->primary.image, bucket_it->primary.view_memos,
                                  bucket_it->primary.view_memo_pos, tex, bucket_it->primary.view_format, color_aspect);
                store_sc(&bucket_it->primary.layout, bv, nullptr, &bucket_it->primary, static_tiling);
                return bv;
            }
            for (auto &extra : bucket_it->extra)
                if (try_fast(extra))
                    return view_borrowed(extra.image, extra.view_memos, extra.view_memo_pos, tex, extra.view_format,
                                         color_aspect);
        }
    }
    const auto spans = surface_spans(s);
    find_drawn_targets(spans);
    const auto &drawn = scratch_drawn;
    const auto order = [](const auto &entry) { return entry.first->revision; };
    const auto latest = std::ranges::max_element(drawn, {}, order);
    const bool offset_alias = latest != drawn.end() && latest->first->layout.image != s.image;
    // A target at another address decides by its next draw whether this one is read. The color and the depth target
    // that share an address do not.
    const bool one_address =
        std::ranges::all_of(drawn, [&](const auto &entry) { return entry.first->layout.image == s.image; });
    auto *ds = depths.get(s.image);
    // The descriptor reads only levels and layers the depth target drew, in a shape its image can view.
    const auto depth_view = [&] {
        // A tiled color-order view needs the depth bytes retiled even at the target's full size.
        if (!(s.use & 4) && s.tile_mode > 1 && s.tile_mode != 16) return false;
        const auto &target = *ds;
        const auto &info = target.image->info;
        const auto type = view_type(s);
        const auto flat = [](VkImageViewType t) {
            return t == VK_IMAGE_VIEW_TYPE_2D || t == VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        };
        if (type != info.type && !(flat(type) && flat(info.type))) return false;
        if (info.samples != VkSampleCountFlagBits(1u << std::min(uint32_t(s.aa), 3u)) ||
            s.width != target.layout.width || s.height != target.layout.height)
            return false;
        const uint32_t first_mip = tex.view_first_mip, first_layer = tex.view_first_slice;
        const uint32_t mip_end =
            first_mip + std::min(std::max(1u, uint32_t(tex.view_num_mips)), std::max(1u, uint32_t(s.mip_levels)));
        const uint32_t layer_end =
            first_layer + (type == VK_IMAGE_VIEW_TYPE_2D     ? 1u
                           : type == VK_IMAGE_VIEW_TYPE_CUBE ? 6u
                                                             : std::max(1u, uint32_t(tex.view_num_slices)));
        if (mip_end > info.mips || layer_end > info.layers) return false;
        for (uint32_t mip = first_mip; mip < mip_end; ++mip)
            for (uint32_t layer = first_layer; layer < layer_end; ++layer)
                if (!target.planes.contains({mip, layer})) return false;
        return true;
    };
    const bool wants_depth = ds && (comparison || classify(tex).aspect == abi::ViewAspect::Depth);
    if (!offset_alias && wants_depth && ds->image && depth_view()) {
        if (queued && ds->reload) return {};
        const auto &image = ds->image;
        if (comparison) {
            // Shadow maps stay native: a scaled copy settles back with nearest texels that miss the
            // depth an offset compare reads. A pending draw may still create or write the copy.
            if (queued && (!image->no_scale || image->scaled)) return {};
            image->no_scale = true;
            if (image->scaled) {
                recorder.preserve_scaled(image);
                settle_scaled(recorder, image);
                image->scaled.reset();
            }
        }
        reload_reconciled(*ds, true);
        auto bv = view_borrowed(ds->image, ds->view_memos, ds->view_memo_pos, tex, ds->image->format,
                                VK_IMAGE_ASPECT_DEPTH_BIT, !comparison);
        bv.target_token = ds;
        if (one_address && matches(ds->layout, s)) store_sc(&ds->layout, bv, ds);
        return bv;
    }
    VkFormat format = s.format == 0x13 ? VK_FORMAT_R32G32_SFLOAT : guest_format(s.format);
    const auto aspect = comparison ? VK_IMAGE_ASPECT_DEPTH_BIT : color_aspect;
    if (comparison) {
        switch (s.format & 63) {
        case 5: format = VK_FORMAT_D16_UNORM; break;
        case 0x11: {
            constexpr auto d24 = VK_FORMAT_D24_UNORM_S8_UINT;
            constexpr VkFormatFeatureFlags required = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                                      VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                                                      VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
            format = (device.optimal_features(d24) & required) == required && supports_depth_comparison(d24)
                         ? d24
                         : VK_FORMAT_D32_SFLOAT;
            break;
        }
        case 0xe:
        case 0x12:
        case 0x1c: format = VK_FORMAT_D32_SFLOAT; break;
        default: throw std::invalid_argument("unsupported GX2 shadow texture format");
        }
        if (s.aa || !supports_depth_comparison(format))
            throw std::invalid_argument("unsupported GX2 shadow texture comparison");
    }
    auto *rt = colors.get(s.image);
    const bool rendered = !offset_alias && rt && rt->revision && !rt->reload;
    const auto type = view_type(s);
    const bool array_slice_2d =
        rendered && type == VK_IMAGE_VIEW_TYPE_2D && rt->image->info.type == VK_IMAGE_VIEW_TYPE_2D_ARRAY &&
        rt->image->info.samples == VkSampleCountFlagBits(1u << std::min(uint32_t(s.aa), 3u)) &&
        s.width == rt->layout.width && s.height == rt->layout.height &&
        uint32_t(tex.view_first_slice) < rt->image->info.layers &&
        uint32_t(tex.view_first_mip) + std::max(1u, uint32_t(tex.view_num_mips)) <= rt->image->info.mips &&
        rt->planes.contains({0, uint32_t(tex.view_first_slice)}) &&
        rt->owned.contains(target_span(rt->layout, 0, uint32_t(tex.view_first_slice))) &&
        (tex.view_first_slice == 0 || level_addressing(s, 0).tile_mode == level_addressing(rt->layout, 0).tile_mode);
    const bool color_shape =
        rendered && (type == rt->image->info.type || array_slice_2d ||
                     ((type == VK_IMAGE_VIEW_TYPE_CUBE || type == VK_IMAGE_VIEW_TYPE_3D) &&
                      rt->image->info.type == VK_IMAGE_VIEW_TYPE_2D_ARRAY &&
                      rt->image->info.layers == (type == VK_IMAGE_VIEW_TYPE_CUBE ? 6u : uint32_t(s.depth))));
    // Without a mip allocation the descriptor can only expose the producer's backing.
    const auto requested_end =
        s.mipmaps && s.mipmap_size
            ? std::min<uint64_t>(s.mip_levels, uint64_t(tex.view_first_mip) + std::max(1u, uint32_t(tex.view_num_mips)))
            : 1;
    const auto covers_levels = [&] {
        const auto &target = *rt;
        if (requested_end > target.image->info.mips) return false;
        if (!s.mipmaps || !s.mipmap_size) return true;
        for (uint32_t level = tex.view_first_mip; level < requested_end; ++level) {
            const auto span = level_span(s, level);
            if (!span.size || !target.owned.contains(span)) return false;
        }
        return true;
    };
    const bool color_pixels = color_shape && covers_levels() &&
                              ((s.format & 63) == 0x1b) == ((rt->layout.format & 63) == 0x1b) &&
                              (format == rt->image->format || format == rt->image->info.alternate);
    if (color_pixels && type == VK_IMAGE_VIEW_TYPE_2D && !s.aa) {
        if (auto *alias = textures.get(s.image)) {
            auto check_alias = [&](const Cached &entry) -> bool {
                return entry.revision == rt->revision && entry.image && entry.image->info.block_view == format &&
                       entry.image->extent.width == 4u * s.width && entry.image->extent.height == 4u * s.height;
            };
            if (check_alias(alias->primary))
                return view_borrowed(alias->primary.image, alias->primary.view_memos, alias->primary.view_memo_pos, tex,
                                     format, color_aspect, !comparison);
            for (auto &extra : alias->extra)
                if (check_alias(extra))
                    return view_borrowed(extra.image, extra.view_memos, extra.view_memo_pos, tex, format, color_aspect,
                                         !comparison);
        }
    }
    // At another scale the cube keeps its copy, which has the native size.
    const bool cube_view = type == VK_IMAGE_VIEW_TYPE_CUBE && rendered && rt->image->info.cube_target() &&
                           render_scale() == 1 && !rt->image->scaled;
    if (color_pixels && (type == rt->image->info.type || array_slice_2d || cube_view) &&
        rt->image->info.samples == VkSampleCountFlagBits(1u << std::min(uint32_t(s.aa), 3u)) &&
        s.width == rt->layout.width && s.height == rt->layout.height &&
        (s.depth <= rt->image->info.layers || type == VK_IMAGE_VIEW_TYPE_3D)) {
        BorrowedView bv;
        if (rt->home.image) {
            auto range = view_range(rt->image->info, tex, type, color_aspect);
            range.baseMipLevel += rt->home.mip;
            range.baseArrayLayer += rt->home.layer;
            bv = {&rt->home.image, {}, range, format};
            bv.view =
                resolve_view(rt->home.image, rt->home_memos, rt->home_memo_pos, format,
                             sample_view_type(s, device.enabled.imageCubeArray), range,
                             comparison ? 0x00010203u : component_swizzle(s.format, tex.component_map), &bv.slots);
        } else {
            bv = view_borrowed(rt->image, rt->view_memos, rt->view_memo_pos, tex, format, color_aspect, !comparison);
        }
        bv.target_token = rt;
        // The next draw of the depth target can complete what a depth read wants of it.
        if (one_address && (drawn.size() == 1 || !wants_depth) && matches(rt->layout, s)) store_sc(&rt->layout, bv, rt);
        return bv;
    }
    // Direct views need only the latest draw. For copies, find all targets
    // that still own bytes this texture reads.
    auto &producers = scratch_producers;
    producers.clear();
    for (auto entry : drawn)
        if ((spans[0].size && entry.first->owned.overlaps(spans[0])) ||
            (spans[1].size && entry.first->owned.overlaps(spans[1])))
            producers.push_back(entry);
    // Pending draws can write a cube that this sample reads without a copy.
    const bool in_place =
        queued && !comparison && type == VK_IMAGE_VIEW_TYPE_CUBE && !color_pixels &&
        std::ranges::any_of(producers, [](const auto &producer) { return bool(producer.first->home.image); });
    if (in_place) queued = nullptr;
    if (rendered && (color_pixels || is_block_compressed(s.format))) sync_image(*rt);
    float scale = 1;
    ImagePtr crop;
    if (queued || scaled_crop) {
        const bool simple = color_pixels && !comparison && type == VK_IMAGE_VIEW_TYPE_2D && !s.aa &&
                            rt->image->info.samples == VK_SAMPLE_COUNT_1_BIT && rt->image->info.mips == 1 &&
                            rt->image->info.layers == 1 && !is_block_compressed(s.format);
        if (scaled_crop && simple) {
            const auto &source = rt->image;
            crop = scaled_source(source, {color_aspect, 0, 1, 0, 1});
            if (crop) scale = source->scaled->scale;
            else if (queued) return {}; // The pending draw can create the first scaled copy.
        }
        if (queued) {
            if (!simple) return {};
            queued->from = crop ? crop : rt->image;
        }
    }
    const bool compressed = is_block_compressed(s.format);
    const bool bc_alias = rendered && compressed;
    bool decode_bc = false;
    if (compressed) {
        const int bc_idx = native_bc_slot(format), vt_idx = view_type_slot(type);
        bool supported = false;
        if (bc_idx >= 0) {
            auto &slot = native_bc_cache[bc_idx][vt_idx];
            if (slot < 0) {
                bool ok = false;
                if (device.enabled.textureCompressionBC) {
                    VkImageFormatProperties props{};
                    ok = vkGetPhysicalDeviceImageFormatProperties(
                             device.gpu(), format, type == VK_IMAGE_VIEW_TYPE_3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D,
                             VK_IMAGE_TILING_OPTIMAL, sampled,
                             (type == VK_IMAGE_VIEW_TYPE_CUBE || type == VK_IMAGE_VIEW_TYPE_CUBE_ARRAY)
                                 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT
                                 : 0,
                             &props) == VK_SUCCESS;
                }
                slot = ok ? 1 : 0;
            }
            supported = slot > 0;
        }
        decode_bc = !supported;
        if (decode_bc)
            format = s.format & 0x200   ? VK_FORMAT_R16G16B16A16_SFLOAT
                     : s.format & 0x400 ? VK_FORMAT_R8G8B8A8_SRGB
                                        : VK_FORMAT_R8G8B8A8_UNORM;
    } else if (!color_pixels && !bc_alias) {
        format = native_packed_format(s.format, format);
    }
    // Keep the producer's encoding through the resolve. The sampled view
    // below selects the descriptor's UNORM or sRGB interpretation.
    const auto storage_format = color_pixels ? rt->image->format : format;
    const auto mips = info_for(s, storage_format, sampled, aspect).mips;
    // A level-zero copy and a later sample of a full mip chain can share the guest descriptor.
    const auto stored_mips = bc_alias ? 1u : color_pixels ? std::min(mips, rt->image->info.mips) : mips;
    // The guest surface usage determines the tile order, whatever the sampler.
    const bool depth_order = s.use & 4;
    auto &bucket = textures[s.image];
    Cached *slot = nullptr;
    auto slot_matches = [&](const Cached &c) {
        return c.image && c.scale == scale && matches(c.layout, s) && c.image->format == storage_format &&
               c.image->info.mips == stored_mips && c.depth_order == depth_order;
    };
    if (slot_matches(bucket.primary)) slot = &bucket.primary;
    else {
        for (auto &extra : bucket.extra) {
            if (slot_matches(extra)) {
                slot = &extra;
                break;
            }
        }
    }
    if (!slot) {
        if (in_place) return {};
        if (!bucket.primary.image) {
            slot = &bucket.primary;
        } else if (bucket.extra.size() < 4) {
            slot = &bucket.extra.emplace_back();
        } else {
            auto victim = std::ranges::min_element(bucket.extra, {}, &Cached::frame);
            texture_index.erase(victim->layout);
            *victim = {};
            slot = &*victim;
        }
    }
    auto &cached = *slot;
    const bool gpu_pixels = bc_alias || color_pixels;
    const bool reinterpret = !gpu_pixels && latest != drawn.end();
    const auto alias_revision = reinterpret ? latest->first->revision : 0;
    const uint32_t first_mip = std::min(uint32_t(tex.view_first_mip), mips - 1);
    const uint32_t view_levels =
        (1u << (first_mip + std::clamp(uint32_t(tex.view_num_mips), 1u, mips - first_mip))) - (1u << first_mip);
    // Render to mip: a level whose only owner was drawn as its own target at the level's address,
    // with the level's addressing, is copied on the GPU. Levels without an owner come from guest memory.
    std::array<Target *, 16> level_targets{};
    // Levels that six targets of one face each drew, and those targets. A level's revision is their newest.
    std::array<std::array<Target *, 6>, 16> level_faces;
    std::array<uint64_t, 16> source_revisions{};
    uint32_t split_levels = 0;
    std::array<uint32_t, 16> source_mips{};
    uint32_t gpu_levels = 0;
    const bool cube = type == VK_IMAGE_VIEW_TYPE_CUBE && s.depth == 6;
    const bool per_level = !comparison && reinterpret && (cube || (type == VK_IMAGE_VIEW_TYPE_2D && s.depth <= 1)) &&
                           !s.aa && !compressed && mips <= level_targets.size();
    // A raw color target read as another raw format of the same texel size, which keeps its bytes.
    const bool raw_view = raw_color_transfer(s) && format == guest_format(s.format);
    const auto raw_alias = [&](const Target &target) {
        if (!raw_view || !raw_color_transfer(target.layout) ||
            format_bits(target.layout.format) != format_bits(s.format))
            return false;
        const auto drawn_format = guest_format(target.layout.format);
        return target.image->format == drawn_format || target.image->info.alternate == drawn_format;
    };
    const bool global_invalidated = cached.tex_inval_ack != global_tex_inval_epoch;
    const bool cached_invalidated = cached.invalidated || global_invalidated;
    uint32_t alias_levels = 0;
    for (uint32_t level = 0; per_level && level < mips; ++level) {
        if (!(view_levels >> level & 1)) continue;
        auto span = level_span(s, level);
        const auto want = level_addressing(s, level);
        if (cube) {
            // The two padding slices can overlap a separately rendered mip.
            const uint64_t bytes = uint64_t(want.pitch) * want.height * (want.bpp / 8) * 6;
            if (bytes > span.size) continue;
            span.size = uint32_t(bytes);
        }
        const std::pair<Target *, bool> *owner = nullptr;
        unsigned owners = 0;
        for (const auto &producer : producers) {
            if (!producer.first->owned.overlaps(span)) continue;
            owner = &producer;
            ++owners;
        }
        if (owners == 1 && level && !cube && !owner->second) {
            auto *target = owner->first;
            auto as_drawn = s;
            as_drawn.format = target->layout.format;
            const bool alias = !matches(target->layout, s) && matches(target->layout, as_drawn) && raw_alias(*target);
            if (!target->reload && target->layout.image == s.image && (alias || matches(target->layout, s)) &&
                target->planes.contains({level, 0}) && target->owned.contains(span)) {
                level_targets[level] = target;
                source_revisions[level] = target->revision;
                source_mips[level] = level;
                gpu_levels |= 1u << level;
                if (alias) alias_levels |= 1u << level;
                continue;
            }
        }
        // A mip level with no overlapping producer, or one that producers only overlap without
        // targeting its address, keeps guest memory instead of reading back whole scene targets.
        if (!owners || (!cube && level && std::ranges::none_of(producers, [&](const auto &producer) {
                return producer.first->layout.image == span.addr && producer.first->owned.overlaps(span);
            }))) {
            gpu_levels |= 1u << level;
            continue;
        }
        if (cube && owners == 6) {
            const uint32_t bytes = span.size / 6;
            auto &faces = level_faces[level];
            faces = {};
            uint64_t newest = 0;
            for (const auto &[target, depth] : producers) {
                if (!target->owned.overlaps(span)) continue;
                const uint32_t at = target->layout.image - span.addr, face = at / bytes;
                const auto &info = target->image->info;
                if (depth || target->reload || at % bytes || face >= 6 || !draws_face(s, want, face, target->layout) ||
                    info.type != VK_IMAGE_VIEW_TYPE_2D || info.mips != 1 || info.samples != VK_SAMPLE_COUNT_1_BIT ||
                    (info.format != format && info.alternate != format) || !target->planes.contains({0, 0}) ||
                    !target->owned.contains({span.addr + face * bytes, bytes}) ||
                    info.extent.width < std::max(1u, uint32_t(s.width) >> level) ||
                    info.extent.height < std::max(1u, uint32_t(s.height) >> level))
                    break;
                faces[face] = target;
                newest = std::max(newest, target->revision);
            }
            if (std::ranges::find(faces, nullptr) != faces.end()) continue;
            // As below, a current copy needs no check until a draw or an invalidate.
            if ((cached_invalidated || cached.level_revisions[level] != newest) && cpu_wrote(span)) continue;
            level_targets[level] = faces[0];
            source_revisions[level] = newest;
            split_levels |= 1u << level;
            gpu_levels |= 1u << level;
            continue;
        }
        const auto &[target, depth] = *owner;
        const auto &image = *target->image;
        const auto drawn_addr = level_addressing(target->layout, 0);
        if (cube) {
            if (image.info.layers != 6 || drawn_addr.height != want.height) continue;
            bool complete = true;
            for (uint32_t face = 0; face < 6; ++face) complete &= target->planes.contains({0, face});
            if (!complete) continue;
        }
        const bool macro = want.tile_mode >= 4 && want.tile_mode != 16;
        const bool alias = !depth && image.format != format && image.info.alternate != format && raw_alias(*target) &&
                           target->owned.contains(span);
        if (owners > 1 || depth || target->reload || target->layout.image != span.addr ||
            !target->planes.contains({0, 0}) || image.info.samples != VK_SAMPLE_COUNT_1_BIT ||
            image.info.type != (cube ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D) ||
            (image.format != format && image.info.alternate != format && !alias) ||
            drawn_addr.tile_mode != want.tile_mode || drawn_addr.bpp != want.bpp || drawn_addr.pitch != want.pitch ||
            (macro && ((target->layout.swizzle ^ s.swizzle) & 0x700)) ||
            image.extent.width < std::max(1u, uint32_t(s.width) >> level) ||
            image.extent.height < std::max(1u, uint32_t(s.height) >> level))
            continue;
        // A current copy of a cube the target owns needs no check until a draw or an invalidate.
        const bool copied = !cached_invalidated && cached.level_revisions[level] == target->revision;
        if (cube && !(copied && target->owned.contains(span)) && !faces_current(*target, span)) continue;
        level_targets[level] = target;
        source_revisions[level] = target->revision;
        gpu_levels |= 1u << level;
        if (alias) alias_levels |= 1u << level;
    }
    bool changed =
        !cached.image || (reinterpret && cached.revision != alias_revision) || (view_levels & ~cached.levels);
    // CPU writes the aliased bytes have not claimed yet keep the guest path.
    for (uint32_t level = 0; (changed || cached_invalidated) && level < mips; ++level)
        if ((alias_levels >> level & 1) && cpu_wrote(level_span(s, level))) gpu_levels &= ~(1u << level);
    const bool by_level = per_level && !(view_levels & ~gpu_levels);
    // Calls visit(target, first layer) for each target that supplies a level.
    const auto each_source = [&](uint32_t level, auto &&visit) {
        if (!level_targets[level]) return;
        if (!(split_levels >> level & 1)) return visit(*level_targets[level], 0u);
        for (uint32_t face = 0; face < 6; ++face) visit(*level_faces[level][face], face);
    };
    const auto homed = [&](const Target &target, uint32_t level, uint32_t layer) {
        const auto &home = target.home;
        return home.image && home.image == cached.image && home.mip == level && home.layer == layer;
    };
    // Levels in view whose targets draw straight to the cached image.
    uint32_t home_levels = 0;
    for (uint32_t level = 0; cube && by_level && level < mips; ++level) {
        if (!(view_levels >> level & 1) || !level_targets[level]) continue;
        bool all = true;
        each_source(level, [&](const Target &target, uint32_t layer) { all &= homed(target, level, layer); });
        home_levels |= uint32_t(all) << level;
    }
    if (in_place && home_levels != view_levels) return {};
    // A level that this image copied from a target comes from guest memory once no target supplies it.
    for (uint32_t level = 0; level < cached.level_revisions.size(); ++level)
        changed |=
            cached.level_revisions[level] && (!by_level || ((view_levels >> level & 1) && !level_targets[level]));
    // The one producer of every byte this texture reads converts its texels on the GPU: it tiles them
    // into the guest bytes it would store, which load as this texture reads them, with no readback.
    // A cached result stays while its source, revision, conversion and aspect match.
    struct Transcode {
        Target *target;
        TexelLevel from, to;
        TexelConversion conversion;
        uint64_t layers;
        std::span<const uint8_t> guest;
    };
    const auto transcode = [&]() -> std::optional<Transcode> {
        if (!reinterpret || by_level || !gpu_detile() || producers.size() != 1 || producers.front() != *latest ||
            s.aa || s.mip_levels != 1 || s.mipmap_size || compressed ||
            (type != VK_IMAGE_VIEW_TYPE_2D && type != VK_IMAGE_VIEW_TYPE_2D_ARRAY))
            return std::nullopt;
        const auto &[target, depth] = producers.front();
        const auto &from = target->layout;
        const auto &image = target->image;
        if (!image || target->reload || from.image != s.image || image->info.samples != VK_SAMPLE_COUNT_1_BIT ||
            image->info.type == VK_IMAGE_VIEW_TYPE_3D || !target->owned.contains(spans[0]) ||
            (!depth && !transferable_color(from)))
            return std::nullopt;
        const auto from_level = TexelLevel::of(from, 0, depth);
        const auto to_level = TexelLevel::of(s, 0, depth_order);
        if (!from_level || !to_level || to_level->slices < s.depth) return std::nullopt;
        const auto conversion = TexelPipe::conversion(*to_level, storage_format, aspect);
        if (!conversion) return std::nullopt;
        if (depth) {
            if (!TexelPipe::tiles_depth(image->format, from_level->format)) return std::nullopt;
        } else {
            auto source = TexelPipe::conversion(*from_level, image->format, color_aspect);
            if (source != TexelConversion::Raw && source != TexelConversion::RotateA2) return std::nullopt;
        }
        uint64_t layers = 0;
        for (uint32_t layer = 0; layer < std::min({image->info.layers, from_level->slices, 64u}); ++layer)
            if (target->planes.contains({0, layer}) && intersect(target_span(from, 0, layer), spans[0]).size)
                layers |= 1ull << layer;
        const uint64_t bytes = std::max(uint64_t(from_level->slices) * from_level->slice_bytes,
                                        uint64_t(to_level->slices) * to_level->slice_bytes);
        const auto *guest = bytes <= UINT32_MAX ? mapped_memory(s.image, uint32_t(bytes)) : nullptr;
        if (!layers || !guest) return std::nullopt;
        if ((changed || cached_invalidated) && cpu_wrote(spans[0])) return std::nullopt;
        return Transcode{target, *from_level, *to_level, *conversion, layers, std::span(guest, size_t(bytes))};
    }();
    if (transcode) {
        const Cached::TranscodeKey key{transcode->target, transcode->target->revision, transcode->layers,
                                       uint32_t(transcode->conversion), uint32_t(aspect)};
        changed |= cached.transcode != key;
        cached.transcode = key;
    } else {
        cached.transcode = {};
    }
    if (reinterpret && !by_level && !transcode && (changed || !cached.guest)) {
        // Store only the producers' bytes this texture reads. A producer that cannot export its bytes
        // leaves the guest's.
        std::ranges::sort(producers, {}, order);
        // One submission reads all single-sample color planes, as a cube can be drawn as dozens of targets.
        for (const auto &[target, depth] : producers)
            if (!depth) sync_image(*target);
        std::vector<PlanePixels> pixels(producers.size());
        std::vector<Recorder::PlaneRead> reads;
        std::vector<std::vector<uint8_t> *> results;
        for (size_t n = 0; n < producers.size(); ++n) {
            const auto &[target, depth] = producers[n];
            const auto &layout = target->layout;
            if (depth || !storable(*target, layout, depth) || target->image->info.samples != VK_SAMPLE_COUNT_1_BIT)
                continue;
            // Bytes that the CPU wrote since the last check need no readback. The check covers the whole
            // target, as in the store, because it also resets what is known of the target's other layers.
            for (auto span : surface_spans(layout))
                if (span.size) claim_written(span, nullptr);
            for (auto plane : stored_part(*target, layout, spans).planes) {
                reads.push_back(
                    {target->image, color_aspect, plane.first, plane.second, format_bits(layout.format) / 8});
                results.push_back(&pixels[n][plane]);
            }
        }
        if (!reads.empty()) {
            auto planes = recorder.readback_planes(reads, ReadbackReason::Reinterpret, "reinterpret");
            for (size_t n = 0; n < planes.size(); ++n) *results[n] = std::move(planes[n]);
        }
        for (size_t n = 0; n < producers.size(); ++n)
            if (const auto [target, depth] = producers[n];
                !store_target(*target, target->layout, depth, false, spans, "reinterpret", &pixels[n]) &&
                latte::count_feature("unexported render target reinterpretation", s.format & 63) == 1)
                log_line("Vulkan samples guest memory for a render target it cannot export as format %#x",
                         uint32_t(s.format & 63));
    }
    const bool refresh_guest = !changed || by_level;
    uint32_t guest_dirty = 0;
    if (transcode) {
        changed |= bool(cached.guest);
        cached.guest.reset();
        cached.zero_checked = cached.zero_levels = 0;
    } else if (gpu_pixels) {
        changed |= cached.revision != rt->revision || bool(cached.guest);
        cached.guest.reset();
        cached.zero_checked = cached.zero_levels = 0;
    } else if (!cached.guest) {
        cached.guest = std::make_unique<GuestWatch>(writes, s, mips, frame);
        changed = true;
        cached.guest_levels = 0;
        cached.zero_checked = cached.zero_levels = 0;
    } else {
        const bool check_all = cached.frame != frame && (s.tile_mode == 1 || s.tile_mode == 16);
        if (cached_invalidated || check_all) {
            if (global_invalidated) cached.guest->invalidate({0, 0});
            guest_dirty = cached.guest->changed_levels(frame, check_all);
            changed |= guest_dirty != 0;
            cached.zero_checked &= ~guest_dirty;
            cached.zero_levels &= ~guest_dirty;
        }
    }
    if (!refresh_guest) cached.zero_checked = cached.zero_levels = 0;
    if (changed) {
        // Entries for this texture end with its generation. Other views can still point to the primary image
        // and its old mip contents, but their entries follow their own targets and textures.
        ++cached.generation;
        if (slot == &bucket.primary && cached.image) ++sample_version_epoch;
        auto info = info_for(s, storage_format, sampled, aspect);
        // Barriers cover both aspects even though the sampled view and copies use depth alone.
        if (storage_format == VK_FORMAT_D24_UNORM_S8_UINT) info.aspects |= VK_IMAGE_ASPECT_STENCIL_BIT;
        info.mips = stored_mips;
        if (bc_alias && !decode_bc && device.compatible_views && info.type == VK_IMAGE_VIEW_TYPE_2D &&
            !(info.extent.width % 4) && !(info.extent.height % 4)) {
            const auto block = rt->image->format;
            const uint64_t bv_key = (uint64_t(uint32_t(info.format)) << 32) | uint32_t(block);
            auto [bv_it, bv_inserted] = block_view_cache.try_emplace(bv_key, false);
            if (bv_inserted && (device.optimal_features(block) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
                std::array formats{info.format, block};
                VkImageFormatListCreateInfo list{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO};
                list.viewFormatCount = formats.size();
                list.pViewFormats = formats.data();
                VkPhysicalDeviceImageFormatInfo2 query{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2, &list};
                query.format = info.format;
                query.type = VK_IMAGE_TYPE_2D;
                query.tiling = VK_IMAGE_TILING_OPTIMAL;
                query.usage = info.usage;
                query.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_BLOCK_TEXEL_VIEW_COMPATIBLE_BIT;
                VkImageFormatProperties2 properties{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
                bv_it->second =
                    vkGetPhysicalDeviceImageFormatProperties2(device.gpu(), &query, &properties) == VK_SUCCESS;
            }
            if (bv_it->second) info.block_view = block;
        }
        if (color_pixels) {
            // CP targets can have fewer levels and a smaller logical extent
            // than the sampled descriptor. Expose only the copied pixels.
            const auto &source = *rt->image;
            info.extent.width = std::min(info.extent.width, source.extent.width);
            info.extent.height = std::min(info.extent.height, source.extent.height);
            if (scale != 1) {
                auto extent = scale_extent({info.extent.width, info.extent.height}, scale);
                info.extent = {extent.width, extent.height, 1};
            }
        }
        // Targets that draw the levels can then move into the cube.
        const bool attachable =
            cube && by_level && render_scale() == 1 && !alias_levels &&
            (device.optimal_features(info.format) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) &&
            std::ranges::any_of(level_targets, [](const Target *target) { return target != nullptr; });
        if (attachable) info.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        const bool allow_host_copy =
            !comparison && !bc_alias && !color_pixels && !transcode && !decode_bc && !by_level &&
            info.samples == VK_SAMPLE_COUNT_1_BIT && info.type != VK_IMAGE_VIEW_TYPE_3D &&
            info.block_view == VK_FORMAT_UNDEFINED && device.host_transfer_supported(info.format) &&
            (info.alternate == VK_FORMAT_UNDEFINED || device.host_transfer_supported(info.alternate));
        if (allow_host_copy) info.usage |= VK_IMAGE_USAGE_HOST_TRANSFER_BIT_EXT;
        // Other pixels must not replace those of a target that draws to this image. It keeps the image and
        // the cube gets a new one.
        bool home_lost = false, has_home = false;
        for (const auto &[target, depth] : drawn) {
            if (depth || !cached.image) continue;
            if (target->offer.image == cached.image) target->offer = {};
            if (target->home.image != cached.image) continue;
            has_home = true;
            const uint32_t level = target->home.mip;
            bool supplies = by_level && !(view_levels >> level & 1);
            if (by_level) each_source(level, [&](const Target &source, uint32_t) { supplies |= &source == target; });
            home_lost |= !supplies;
        }
        const bool reuse_image = cached.image && !home_lost && same_image_info(cached.image->info, info);
        if (has_home && !reuse_image)
            for (const auto &[target, depth] : drawn)
                if (!depth && target->home.image == cached.image) target->offer_frame = frame + kHomeRestFrames;
        // Immediate GPU copies must run after any pending draws that write their source target.
        auto flush_if_source_written = [&](const Image *src) {
            if (queued || !before_texture_overwrite) return;
            if (!image_written_in_pending || image_written_in_pending(src)) before_texture_overwrite();
        };
        if (transcode) {
            sync_image(*transcode->target);
            flush_if_source_written(transcode->target->image.get());
        } else if (bc_alias) {
            flush_if_source_written(rt->image.get());
        } else if (color_pixels) {
            flush_if_source_written((crop ? crop : rt->image).get());
        } else if (by_level) {
            for (uint32_t mip = 0; mip < info.mips; ++mip) {
                if (!(view_levels >> mip & 1) || (home_levels >> mip & 1)) continue;
                each_source(mip, [&](Target &source, uint32_t) {
                    if (!cube) sync_image(source);
                    flush_if_source_written((source.home.image ? source.home.image : source.image).get());
                });
            }
        }
        const auto prev_resident = reuse_image && refresh_guest ? cached.guest_levels : 0u;
        bool renamed = false;
        bool newly_allocated = false;
        ImagePtr image;
        // Draws already wrote every level in view.
        const bool complete = reuse_image && home_levels == view_levels;
        if (complete) {
            image = cached.image;
            cached.guest_levels &= ~guest_dirty;
        } else if (reuse_image) {
            const bool in_pending =
                image_in_pending ? image_in_pending(cached.image.get()) : bool(before_texture_overwrite);
            if (in_pending) {
                bool can_rename = false;
                if (image_in_pending && !has_home) {
                    if (transcode || bc_alias || queued || color_pixels) {
                        can_rename = true;
                    } else if (!by_level) {
                        can_rename =
                            !prev_resident || (!decode_bc && info.mips == 1 && level_span(s, 0).size <= 262144);
                    } else {
                        can_rename = true;
                        for (uint32_t mip = 0; mip < info.mips; ++mip) {
                            if (!(view_levels >> mip & 1)) continue;
                            if (level_targets[mip]) {
                                if (cached.level_revisions[mip] == source_revisions[mip]) {
                                    can_rename = false;
                                    break;
                                }
                            } else if ((prev_resident & (1u << mip)) && !(guest_dirty & (1u << mip))) {
                                can_rename = false;
                                break;
                            }
                        }
                    }
                }
                if (can_rename) {
                    size_t spare_idx = cached.spares.size();
                    for (size_t i = 0; i < cached.spares.size(); ++i) {
                        if (cached.spares[i].image && same_image_info(cached.spares[i].image->info, info) &&
                            !image_in_pending(cached.spares[i].image.get())) {
                            spare_idx = i;
                            break;
                        }
                    }
                    if (spare_idx == cached.spares.size() && cached.spares.size() < 3) {
                        cached.spares.push_back({std::make_shared<Image>(device, info), {}, 0});
                        spare_idx = cached.spares.size() - 1;
                        newly_allocated = true;
                    }
                    if (spare_idx < cached.spares.size()) {
                        auto &spare = cached.spares[spare_idx];
                        std::swap(cached.image, spare.image);
                        std::swap(cached.view_memos, spare.view_memos);
                        std::swap(cached.view_memo_pos, spare.view_memo_pos);
                        cached.level_revisions = {};
                        cached.guest_levels = 0;
                        cached.zero_checked = cached.zero_levels = 0;
                        cached.levels = 0;
                        ++sample_version_epoch;
                        renamed = true;
                    }
                }
                if (!renamed && !queued && before_texture_overwrite) before_texture_overwrite();
            }
            image = cached.image;
            if (!renamed) cached.guest_levels &= ~guest_dirty;
        } else {
            cached.image.reset();
            cached.spares.clear();
            cached.view_memos = {};
            cached.view_memo_pos = 0;
            cached.level_revisions = {};
            cached.guest_levels = 0;
            cached.zero_checked = cached.zero_levels = 0;
            cached.levels = 0;
            newly_allocated = true;
            image = std::make_shared<Image>(device, info);
        }
        const bool reused_contents = reuse_image && !renamed;
        const auto resident = reused_contents && refresh_guest ? prev_resident : 0u;
        if (transcode) {
            if (!texels) texels = std::make_unique<TexelPipe>(device, recorder);
            const auto &t = *transcode;
            if (!texels->transcode(t.target->image, t.from, t.layers, image, t.to, t.conversion,
                                   VkImageAspectFlagBits(aspect), info.layers, t.guest))
                throw std::logic_error("texel pipe rejected a covered transcode");
            cached.level_revisions = {};
            cached.guest_levels = 0;
        } else if (bc_alias) {
            copy_bc_blocks(device, recorder, rt->image, image, s.format, decode_bc ? &bc : nullptr);
            cached.level_revisions = {};
            cached.guest_levels = 0;
        } else if (queued) {
            queued->to = image;
            cached.level_revisions = {};
            cached.guest_levels = 0;
        } else if (color_pixels) {
            copy_pixels(crop ? crop : rt->image, image);
            cached.level_revisions = {};
            cached.guest_levels = 0;
        } else {
            // The GPU texel pipe loads the levels it covers. Host copies stay for the rest.
            const auto gpu_level = gpu_guest_upload(device) && !decode_bc && !compressed
                                       ? TexelLevel::of(s, 0, depth_order)
                                       : std::nullopt;
            const bool gpu_texels = gpu_level && TexelPipe::conversion(*gpu_level, image->format, aspect);
            const bool use_host_copy =
                allow_host_copy && !gpu_texels &&
                (newly_allocated || image->host_copy_ready(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL));
            if (use_host_copy && newly_allocated) {
                VkHostImageLayoutTransitionInfoEXT trans{VK_STRUCTURE_TYPE_HOST_IMAGE_LAYOUT_TRANSITION_INFO_EXT};
                trans.image = image->handle;
                trans.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                trans.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                trans.subresourceRange = {color_aspect, 0, info.mips, 0, info.layers};
                check(device.cmd_transition_image_layout(device.logical(), 1, &trans),
                      "host transition texture layout");
            }
            for (uint32_t mip = 0; mip < info.mips; ++mip) {
                const auto width = std::max(1u, info.extent.width >> mip),
                           height = std::max(1u, info.extent.height >> mip);
                if (by_level && !(view_levels >> mip & 1)) continue;
                if (by_level && level_targets[mip]) {
                    // Targets in drawn/level_targets have revision >= 1, and every non-target write clears
                    // level_revisions[mip].
                    if (reused_contents &&
                        ((home_levels >> mip & 1) || cached.level_revisions[mip] == source_revisions[mip])) {
                        cached.level_revisions[mip] = source_revisions[mip];
                        continue;
                    }
                    if (cube) {
                        each_source(mip, [&](const Target &source, uint32_t layer) {
                            if (reused_contents && homed(source, mip, layer)) return;
                            const auto own = CubePlane{source.image};
                            const auto &from = source.home.image ? source.home : own;
                            copy_texels(from.image, from.mip, from.layer, image, mip, layer,
                                        split_levels >> mip & 1 ? 1u : info.layers, {width, height});
                        });
                    } else if (alias_levels >> mip & 1) {
                        copy_texels(level_targets[mip]->image, source_mips[mip], 0, image, mip, 0, info.layers,
                                    {width, height});
                    } else {
                        for (uint32_t layer = 0; layer < info.layers; ++layer)
                            if (!copy_color(level_targets[mip]->image, image, source_mips[mip], layer, mip, layer,
                                            {width, height}))
                                throw std::invalid_argument("render target mip copy");
                    }
                    cached.level_revisions[mip] = source_revisions[mip];
                    cached.guest_levels &= ~(1u << mip);
                    continue;
                }
                const bool update = resident & (1u << mip);
                if (update && !(guest_dirty & (1u << mip))) continue;
                if (!update && !use_host_copy && !comparison && !decode_bc && !compressed && raw_color_transfer(s) &&
                    info.type != VK_IMAGE_VIEW_TYPE_3D && mip < 16) {
                    const uint32_t bit = 1u << mip;
                    if (!(cached.zero_checked & bit)) {
                        const auto span = level_span(s, mip);
                        const uint32_t need = surface_level_info(s, mip).size;
                        const auto *guest = (need && span.size >= need) ? mapped_memory(span.addr, span.size) : nullptr;
                        cached.zero_checked |= bit;
                        if (guest && !guest[0] && (span.size == 1 || !std::memcmp(guest, guest + 1, span.size - 1)))
                            cached.zero_levels |= bit;
                    }
                    if (cached.zero_levels & bit) {
                        const VkImageSubresourceRange sub{aspect, mip, 1, 0, info.layers};
                        recorder.image_access(image, sub, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                              VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                        VkClearColorValue zero{};
                        vkCmdClearColorImage(recorder.commands(), image->handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                             &zero, 1, &sub);
                        cached.guest_levels |= bit;
                        cached.level_revisions[mip] = 0;
                        continue;
                    }
                }
                uint32_t slices =
                    info.type == VK_IMAGE_VIEW_TYPE_3D ? std::max(1u, info.extent.depth >> mip) : info.layers;
                VkImageSubresourceRange sub{aspect, mip, 1, 0, info.layers};
                const bool separate_layers = update && info.layers > 1;
                if (!use_host_copy && !separate_layers) {
                    recorder.image_access(image, sub, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                          VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                }
                for (uint32_t slice = 0; slice < slices; ++slice) {
                    LevelRows band;
                    const uint32_t block = compressed ? 4 : 1;
                    if (update) {
                        band = cached.guest->levels[mip].rows(s, mip, slice);
                        if (band.first >= band.end || band.first * block >= height) continue;
                        if (decode_bc) band = {};
                    }
                    if (!use_host_copy && separate_layers)
                        recorder.image_access(image, {aspect, mip, 1, slice, 1}, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                              VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                    const bool partial = band.first || band.end < (height + block - 1) / block;
                    if (gpu_texels && gpu_guest_upload(device, partial) &&
                        gpu_upload(s, mip, slice, image, VkImageAspectFlagBits(aspect), mip, slice, depth_order))
                        continue;
                    uint32_t cols, rows;
                    auto &data = texture_rows;
                    read_level_into(data, s, mip, slice, cols, rows, depth_order, band);
                    if (decode_bc) {
                        auto blocks = recorder.upload_data(std::as_bytes(std::span(data)), 4);
                        bc.decode(s.format, blocks.address, cols, data.size(), image, mip, slice);
                        continue;
                    }
                    auto base = s.format & 63;
                    if (latte::packed_widths(base)[0] && !native_packed(base, storage_format)) {
                        if (storage_format == VK_FORMAT_R32G32B32A32_SFLOAT)
                            latte::expand_packed_float(data, base, converted_rows);
                        else latte::expand_packed(data, base, converted_rows);
                        data.swap(converted_rows);
                    }
                    if ((base >= 0x2c && base <= 0x2e) || base == 0x30) {
                        latte::expand_rgb(data, base, converted_rows);
                        data.swap(converted_rows);
                    }
                    if (base == 0x1b) rotate_a2(data, 2);
                    if (!comparison && (s.format == 0x111 || s.format == 0x11C)) {
                        const bool stencil_only = base == 0x1c;
                        const size_t stride = stencil_only ? 8 : 4;
                        auto &integers = converted_rows;
                        integers.assign(data.size() / stride * (stencil_only ? 4 : 8), 0);
                        for (size_t k = 0; k < data.size() / stride; ++k) {
                            const auto *p = data.data() + k * stride;
                            if (stencil_only) integers[4 * k] = p[4];
                            else {
                                std::memcpy(integers.data() + 8 * k, p, 3);
                                integers[8 * k + 4] = p[3];
                            }
                        }
                        data.swap(integers);
                    } else if ((base == 0x11 && storage_format != VK_FORMAT_D24_UNORM_S8_UINT) || base == 0x12 ||
                               base == 0x13 || base == 0x1c) {
                        const bool scaled = !comparison && s.format == 0x811;
                        size_t stride = base == 0x1c ? 8 : 4;
                        const size_t output_stride = comparison ? 4 : 8;
                        auto &floats = converted_rows;
                        floats.resize(data.size() / stride * output_stride);
                        for (size_t k = 0; k < data.size() / stride; ++k) {
                            const auto *p = data.data() + k * stride;
                            float rg[2];
                            if (base == 0x13) {
                                rg[0] = p[0] / 255.f;
                                rg[1] = (p[1] | uint32_t(p[2]) << 8 | uint32_t(p[3]) << 16) / 16777215.f;
                            } else if (stride == 8) {
                                std::memcpy(rg, p, 4);
                                rg[1] = p[4] / 255.f;
                            } else {
                                uint32_t z = p[0] | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16;
                                rg[0] = scaled         ? float(z)
                                        : base == 0x12 ? latte::unpack_depth24_float(z)
                                                       : z / 16777215.f;
                                rg[1] = p[3] / (scaled ? 1.f : 255.f);
                            }
                            std::memcpy(floats.data() + output_stride * k, rg, output_stride);
                        }
                        data.swap(floats);
                    }
                    const VkImageSubresourceLayers plane{aspect, mip, info.type == VK_IMAGE_VIEW_TYPE_3D ? 0u : slice,
                                                         1};
                    const VkOffset3D offset{0, int32_t(band.first * block),
                                            info.type == VK_IMAGE_VIEW_TYPE_3D ? int32_t(slice) : 0};
                    const VkExtent3D extent{width, std::min(height - band.first * block, rows * block), 1};
                    if (use_host_copy) {
                        VkMemoryToImageCopyEXT region{VK_STRUCTURE_TYPE_MEMORY_TO_IMAGE_COPY_EXT};
                        region.pHostPointer = data.data();
                        region.imageSubresource = plane;
                        region.imageOffset = offset;
                        region.imageExtent = extent;
                        VkCopyMemoryToImageInfoEXT copy_info{VK_STRUCTURE_TYPE_COPY_MEMORY_TO_IMAGE_INFO_EXT};
                        copy_info.dstImage = image->handle;
                        copy_info.dstImageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                        copy_info.regionCount = 1;
                        copy_info.pRegions = &region;
                        check(device.cmd_copy_memory_to_image(device.logical(), &copy_info), "host copy texture");
                        if (!newly_allocated) ++image->writes[size_t(slice) * info.mips + mip];
                        continue;
                    }
                    // All supported texel blocks divide 16. The driver's preferred
                    // copy alignment can be larger than the BDA arena's type alignment.
                    auto upload = recorder.upload_copy_data(std::as_bytes(std::span(data)));
                    VkBufferImageCopy copy{};
                    copy.bufferOffset = upload.offset;
                    copy.imageSubresource = plane;
                    copy.imageOffset = offset;
                    copy.imageExtent = extent;
                    vkCmdCopyBufferToImage(recorder.commands(), upload.buffer, image->handle,
                                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
                }
                if (mip < 16) {
                    cached.guest_levels |= 1u << mip;
                    cached.level_revisions[mip] = 0;
                }
            }
            if (use_host_copy && newly_allocated) {
                image->set_host_layout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                       VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                                           VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                       VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            }
        }
        cached.image = std::move(image);
        if (attachable) {
            bool offered = false;
            for (uint32_t level = 0; level < info.mips; ++level) {
                if (!(view_levels >> level & 1)) continue;
                each_source(level, [&](Target &target, uint32_t layer) {
                    const auto &own = target.image->info;
                    if (homed(target, level, layer) || frame < target.offer_frame || target.image->scaled ||
                        own.format != info.format || own.alternate != info.alternate || own.mips != 1 ||
                        own.extent.width != std::max(1u, info.extent.width >> level) ||
                        own.extent.height != std::max(1u, info.extent.height >> level))
                        return;
                    target.offer = {cached.image, level, layer};
                    target.offer_revision = target.revision;
                    offered = true;
                });
            }
            // Attachments bound before now are looked up again.
            if (offered) ++target_version_epoch;
        }
        cached.scale = scale;
        if (!same_coverage(cached.layout, s)) {
            texture_index.erase(cached.layout);
            texture_index.insert(s, nullptr);
        }
        cached.layout = s;
        cached.depth_order = depth_order;
        const uint64_t prev_revision = cached.revision;
        cached.revision = gpu_pixels ? rt->revision : alias_revision;
        cached.levels =
            by_level ? ((reused_contents && prev_revision == alias_revision ? (cached.levels & ~guest_dirty) : 0u) |
                        view_levels)
                     : ~0u;
    }
    cached.view_format = format;
    cached.no_overlap_epoch =
        (!comparison && drawn.empty() && !ds && !rt && !gpu_pixels && !reinterpret) ? target_coverage_epoch : 0;
    cached.frame = frame;
    cached.invalidated = false;
    cached.tex_inval_ack = global_tex_inval_epoch;
    auto bv = view_borrowed(cached.image, cached.view_memos, cached.view_memo_pos, tex, format, aspect, !comparison);
    // A draw can bind one level of the cube and sample another, or the same one.
    if (cube)
        for (const auto &[target, depth] : drawn)
            if (!depth && target->home.image == cached.image) bv.target_token = target;
    if (slot == &bucket.primary && cached.no_overlap_epoch == target_coverage_epoch) {
        store_sc(&cached.layout, bv, nullptr, &cached, static_tiling);
    } else if (slot == &bucket.primary && by_level && !queued && !changed && drawn.size() <= sc->mip_sources.size()) {
        // A draw can make any overlapping target the newest writer, even if it owns no levels now.
        store_sc(&cached.layout, bv, static_cast<Target *>(bv.target_token), &cached);
        bv.reusable = false;
        sc->mip_epoch = target_version_epoch;
        for (size_t i = 0; i < drawn.size(); ++i) sc->mip_sources[i] = {drawn[i].first, drawn[i].first->revision};
    }
    return bv;
}

TextureView Resources::sample(const Texture &tex, bool comparison) {
    auto bv = sample_fast(tex, comparison);
    return {*bv.owner, bv.view, bv.range, bv.format, bv.slots};
}

bool Resources::gpu_upload(const Surface &s, uint32_t mip, uint32_t slice, const ImagePtr &image,
                           VkImageAspectFlagBits aspect, uint32_t dst_mip, uint32_t layer, bool depth_order,
                           bool stencil) {
    if (!gpu_guest_upload(device)) return false;
    const auto level = TexelLevel::of(s, mip, depth_order);
    if (!level) return false;
    const auto conversion = TexelPipe::conversion(*level, image->format, aspect);
    const auto span = level_span(s, mip);
    const auto *bytes = conversion && span.size ? mapped_memory(span.addr, span.size) : nullptr;
    if (!bytes) return false;
    if (!texels) texels = std::make_unique<TexelPipe>(device, recorder);
    return texels->upload(*level, slice, std::span(bytes, span.size), *conversion, image, aspect, dst_mip, layer,
                          stencil);
}

TextureView Resources::snapshot(const TextureView &from, const Texture &texture, std::optional<VkRect2D> region) {
    const auto &info = from.image->info;
    const auto range = from.range;
    if (from.image->scaled) settle_scaled(recorder, from.image);
    Snapshot *entry = &snapshots.front();
    bool reuse = false;
    for (auto &candidate : snapshots) {
        if (candidate.source.expired()) candidate = {};
        if (candidate.image && candidate.source.lock() == from.image && same_image_info(candidate.image->info, info)) {
            entry = &candidate;
            reuse = true;
            break;
        }
        if (candidate.used < entry->used) entry = &candidate;
    }
    entry->used = ++snapshot_uses;
    if (!reuse) {
        entry->source.reset();
        entry->spare.reset();
        entry->image = std::make_shared<Image>(device, info);
        entry->synced.assign(from.image->writes.size(), UINT64_MAX);
        entry->source = from.image;
    }
    auto stale = [&](uint32_t mip, uint32_t layer) {
        const size_t idx = size_t(layer) * info.mips + mip;
        return entry->synced[idx] != from.image->writes[idx];
    };
    bool any = false;
    for (uint32_t mip = range.baseMipLevel; !any && mip < range.baseMipLevel + range.levelCount; ++mip)
        for (uint32_t layer = range.baseArrayLayer; !any && layer < range.baseArrayLayer + range.layerCount; ++layer)
            any = stale(mip, layer);
    if (any && before_texture_overwrite && (!image_written_in_pending || image_written_in_pending(from.image.get())))
        before_texture_overwrite();
    bool renamed = false;
    if (reuse && any) {
        const bool in_pending =
            image_in_pending ? image_in_pending(entry->image.get()) : bool(before_texture_overwrite);
        if (in_pending) {
            if (image_in_pending) {
                if (!entry->spare || !same_image_info(entry->spare->info, info))
                    entry->spare = std::make_shared<Image>(device, info);
                if (!image_in_pending(entry->spare.get())) {
                    std::swap(entry->image, entry->spare);
                    entry->synced.assign(from.image->writes.size(), UINT64_MAX);
                    renamed = true;
                }
            }
            // Queued draws may still read the previous contents.
            if (!renamed && before_texture_overwrite) before_texture_overwrite();
        }
    }
    const auto &image = entry->image;
    const bool tight = region && reuse && !renamed && info.mips == 1 && info.layers == 1 && info.extent.depth == 1 &&
                       tight_feedback_snapshots();
    // Both aspects of a depth/stencil image, so a later view of the other aspect finds it current.
    auto &copies = snapshot_copies;
    copies.clear();
    for (uint32_t mip = range.baseMipLevel; mip < range.baseMipLevel + range.levelCount; ++mip)
        for (uint32_t layer = range.baseArrayLayer; layer < range.baseArrayLayer + range.layerCount; ++layer) {
            if (!stale(mip, layer)) continue;
            if (!copies.empty() && copies.back().srcSubresource.mipLevel == mip &&
                copies.back().srcSubresource.baseArrayLayer + copies.back().srcSubresource.layerCount == layer) {
                ++copies.back().srcSubresource.layerCount;
                ++copies.back().dstSubresource.layerCount;
                continue;
            }
            VkImageCopy copy{};
            copy.srcSubresource = copy.dstSubresource = {info.aspects, mip, layer, 1};
            copy.extent = {std::max(1u, info.extent.width >> mip), std::max(1u, info.extent.height >> mip),
                           std::max(1u, info.extent.depth >> mip)};
            if (tight) {
                auto clip = [](int32_t start, uint32_t size, uint32_t limit) {
                    const auto end = std::clamp<int64_t>(int64_t(start) + size, 0, limit);
                    return uint32_t(std::max<int64_t>(0, end - std::max(0, start)));
                };
                const auto [x, y] = region->offset;
                copy.srcOffset = copy.dstOffset = {std::max(0, x), std::max(0, y), 0};
                copy.extent = {clip(x, region->extent.width, info.extent.width),
                               clip(y, region->extent.height, info.extent.height), 1};
                if (!copy.extent.width || !copy.extent.height) continue;
            }
            copies.push_back(copy);
        }
    if (!copies.empty()) {
        const auto src = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        for (const auto &copy : copies) {
            const auto &sub = copy.srcSubresource;
            const VkImageSubresourceRange part{info.aspects, sub.mipLevel, 1, sub.baseArrayLayer, sub.layerCount};
            recorder.queue_image_access(from.image, part, src, VK_PIPELINE_STAGE_2_COPY_BIT,
                                        VK_ACCESS_2_TRANSFER_READ_BIT);
            recorder.queue_image_access(image, part, dst, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        }
        recorder.flush_barriers();
        vkCmdCopyImage(recorder.commands(), from.image->handle, src, image->handle, dst, uint32_t(copies.size()),
                       copies.data());
        for (const auto &copy : copies)
            for (uint32_t n = 0; n < copy.srcSubresource.layerCount; ++n) {
                const size_t idx =
                    size_t(copy.srcSubresource.baseArrayLayer + n) * info.mips + copy.srcSubresource.mipLevel;
                // A later draw may sample a different rectangle without another source write.
                if (!tight || (copy.extent.width == info.extent.width && copy.extent.height == info.extent.height))
                    entry->synced[idx] = from.image->writes[idx];
            }
    }
    auto format = guest_format(texture.surface.format);
    if (format != info.alternate) format = info.format;
    const uint32_t swizzle = (range.aspectMask == VK_IMAGE_ASPECT_DEPTH_BIT)
                                 ? 0x00010203u
                                 : component_swizzle(texture.surface.format, texture.component_map);
    const VkImageUsageFlags usage =
        (format == info.format && range.aspectMask == info.aspects && swizzle == 0x00010203u)
            ? 0u
            : VK_IMAGE_USAGE_SAMPLED_BIT;
    Image::ViewSlots *slots;
    return {image,
            image->subview(format, sample_view_type(texture.surface, device.enabled.imageCubeArray), range, usage,
                           swizzle, &slots),
            range, format, slots};
}
Resources::Sampler::Sampler(Device &device, const VkSamplerCreateInfo &info) : device(device) {
    check(vkCreateSampler(device.logical(), &info, nullptr, &handle), "create Latte sampler");
}
Resources::Sampler::~Sampler() {
    device.descriptors().release_sampler_slot(bindless_slot);
    vkDestroySampler(device.logical(), handle, nullptr);
}

namespace {
// The hardware does not permute the border color with the component map, though its 0 and 1 selectors
// still replace channels. Finds the border that the view swizzle maps onto `border`, if one exists.
bool unswizzle_border(uint32_t view_swizzle, std::array<uint32_t, 4> &border) {
    std::array<uint32_t, 4> out = border;
    uint32_t taken = 0;
    for (unsigned i = 0; i < 4; ++i) {
        const uint32_t sel = (view_swizzle >> (24 - i * 8)) & 255u;
        if (sel >= 4) continue;
        if ((taken >> sel & 1u) && out[sel] != border[i]) return false;
        out[sel] = border[i];
        taken |= 1u << sel;
    }
    border = out;
    return true;
}
}

uint32_t Resources::anisotropy_flags(uint32_t mode, uint32_t lod, bool linear_allowed, bool compare, bool mipmapped) {
    // Only blended minification with mips to choose from gains from more taps.
    const bool has_lod_range = ((lod >> 10) & 1023u) > (lod & 1023u);
    const bool anisotropic =
        mipmapped && has_lod_range && linear_allowed && !compare && (mode >> 12 & 1) && (mode >> 17 & 3);
    return anisotropic ? uint32_t(std::countr_zero(anisotropy())) << 6 : 0u;
}

Resources::SamplerKey Resources::plain_sampler_key(const uint32_t words[3], bool linear_allowed, bool compare,
                                                   bool is_int, bool mipmapped) {
    return {words[0],
            words[1],
            uint32_t(linear_allowed) | (uint32_t(compare) << 1) | (uint32_t(is_int) << 2) |
                anisotropy_flags(words[0], words[1], linear_allowed, compare, mipmapped),
            {}};
}

Resources::SamplerResolution Resources::resolve_sampler(const uint32_t words[3], bool linear_allowed, bool compare,
                                                        bool is_int, bool can_soft_border, uint32_t view_swizzle,
                                                        const std::array<uint32_t, 4> &border, bool border_exact,
                                                        VkFormat view_format, bool mipmapped) const {
    const uint32_t mode = words[0];
    const uint32_t x = mode & 7u, y = (mode >> 3) & 7u, z = (mode >> 6) & 7u;
    const uint32_t border_min = device.sampler_mirror_clamp ? 4u : 3u;
    const bool has_border_xy = (x >= border_min || y >= border_min);
    const bool has_border_any = has_border_xy || (z >= border_min);
    const uint32_t anisotropy_bits = anisotropy_flags(mode, words[1], linear_allowed, compare, mipmapped);
    const uint32_t one = is_int ? 1u : std::bit_cast<uint32_t>(1.f);
    auto fixed = [one](uint32_t kind) {
        const uint32_t rgb = kind == 2u ? one : 0u;
        return std::array<uint32_t, 4>{rgb, rgb, rgb, kind ? one : 0u};
    };
    // Picks the Vulkan border type (0 transparent black, 1 opaque black, 2 opaque white, 3 custom) for bits.
    uint32_t border_kind = 3u;
    std::array<uint32_t, 4> border_bits{};
    auto classify = [&](const std::array<uint32_t, 4> &bits) {
        border_kind = 3u;
        border_bits = bits;
        for (uint32_t kind = 0; kind < 3; ++kind) {
            if (bits == fixed(kind)) {
                border_kind = kind;
                border_bits = {};
            }
        }
    };
    classify(border);
    // A depth compare reads only the red border channel.
    if (compare && (border[0] == 0u || border[0] == one)) classify(fixed(border[0] ? 2u : 1u));
    const bool shader_border = can_soft_border && (shader_border_mode(x) || shader_border_mode(y));
    // Through a view swizzle other than the identity, Vulkan defines transparent black and opaque white like
    // texels but leaves opaque black and custom borders undefined unless the device swizzles borders.
    bool swizzle_ok = view_swizzle == 0x00010203u;
    if (!swizzle_ok && has_border_any && device.border_color_swizzle_from_image) {
        std::array<uint32_t, 4> bits = border;
        swizzle_ok = unswizzle_border(view_swizzle, bits);
        if (swizzle_ok) classify(bits);
    } else if (!swizzle_ok) {
        for (uint32_t kind : {0u, 2u}) {
            std::array<uint32_t, 4> swizzled{};
            for (unsigned i = 0; i < 4; ++i) {
                const uint32_t sel = (view_swizzle >> (24 - i * 8)) & 255u;
                swizzled[i] = sel < 4 ? fixed(kind)[sel] : sel == 5 ? one : 0u;
            }
            if (swizzled != border) continue;
            swizzle_ok = true;
            border_kind = kind;
            border_bits = {};
        }
    }
    const bool needs_custom = has_border_any && border_kind == 3u;
    // These packed views require an explicit format even with customBorderColorWithoutFormat.
    const bool packed_border =
        view_format == VK_FORMAT_B4G4R4A4_UNORM_PACK16 || view_format == VK_FORMAT_B5G6R5_UNORM_PACK16 ||
        view_format == VK_FORMAT_A1B5G5R5_UNORM_PACK16_KHR || view_format == VK_FORMAT_B5G5R5A1_UNORM_PACK16;
    const auto border_format =
        device.custom_border_color_without_format && !packed_border ? VK_FORMAT_UNDEFINED : view_format;
    bool hw_border = false;
    if (has_border_any && !shader_border && swizzle_ok && (!needs_custom || border_exact || !can_soft_border)) {
        if (!needs_custom) {
            hw_border = true;
        } else if (device.custom_border_color && (device.custom_border_color_without_format || view_format)) {
            const uint32_t cap = std::min(device.max_custom_border_samplers, 256u);
            if (custom_border_samplers < cap) {
                hw_border = true;
            } else {
                SamplerKey probe{words[0], words[1],
                                 uint32_t(linear_allowed) | (uint32_t(compare) << 1) | (uint32_t(is_int) << 2) |
                                     (1u << 3) | (3u << 4) | anisotropy_bits,
                                 border_bits, border_format};
                hw_border = samplers->contains(probe);
            }
        }
    }
    const bool soft_border = can_soft_border && has_border_xy && !hw_border;
    SamplerResolution out{};
    out.hw_border = hw_border;
    out.soft_border = soft_border;
    out.key.w0 = words[0];
    out.key.w1 = words[1];
    out.key.flags = uint32_t(linear_allowed) | (uint32_t(compare) << 1) | (uint32_t(is_int) << 2) |
                    (uint32_t(hw_border) << 3) | (hw_border ? (border_kind << 4) : 0u) | anisotropy_bits;
    if (hw_border && border_kind == 3u) {
        out.key.border = border_bits;
        out.key.format = border_format;
    }
    return out;
}

const std::shared_ptr<Resources::Sampler> &Resources::sampler_owner(const SamplerKey &key) {
    auto &s = (*samplers)[key];
    if (!s) {
        const uint32_t mode = key.w0, lod = key.w1, mip_filter = mode >> 17 & 3;
        const bool linear_allowed = (key.flags & 1u) != 0;
        const bool compare = (key.flags & 2u) != 0;
        const bool is_int = (key.flags & 4u) != 0;
        const bool hw_border = (key.flags & 8u) != 0;
        const uint32_t border_kind = (key.flags >> 4) & 3u;
        auto wrap = [hw_border, mirror_clamp = device.sampler_mirror_clamp](uint32_t v) {
            if (v == 0) return VK_SAMPLER_ADDRESS_MODE_REPEAT;
            if (v == 1) return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
            if (v == 3 && mirror_clamp) return VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
            if (v == 2 || !hw_border) return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        };
        VkSamplerCreateInfo ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        ci.addressModeU = wrap(mode & 7);
        ci.addressModeV = wrap(mode >> 3 & 7);
        ci.addressModeW = wrap(mode >> 6 & 7);
        ci.magFilter = linear_allowed && (mode >> 9 & 1) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        ci.minFilter = linear_allowed && (mode >> 12 & 1) ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        ci.mipmapMode =
            linear_allowed && mip_filter > 1 ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        ci.minLod = (lod & 1023) / 64.f;
        ci.maxLod = mip_filter ? std::max(ci.minLod, ((lod >> 10) & 1023) / 64.f) : ci.minLod;
        // Preserve minification at positive LOD while nearest mip selection stays on level zero.
        if (!mip_filter && ci.minLod == 0.f && ci.minFilter != ci.magFilter) ci.maxLod = 0.25f;
        float limit = device.properties.limits.maxSamplerLodBias;
        const float bias = (int32_t(lod) >> 20) / 64.f;
        ci.mipLodBias = std::clamp(bias, -limit, limit);
        ci.compareEnable = compare;
        ci.compareOp = VkCompareOp(mode >> 26 & 7);
        if (const uint32_t level = 1u << (key.flags >> 6 & 7); level > 1 && device.enabled.samplerAnisotropy) {
            ci.anisotropyEnable = VK_TRUE;
            ci.maxAnisotropy = std::min(float(level), device.properties.limits.maxSamplerAnisotropy);
        }
        VkSamplerCustomBorderColorCreateInfoEXT custom{VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT};
        if (hw_border) {
            if (border_kind == 0u)
                ci.borderColor =
                    is_int ? VK_BORDER_COLOR_INT_TRANSPARENT_BLACK : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
            else if (border_kind == 1u)
                ci.borderColor = is_int ? VK_BORDER_COLOR_INT_OPAQUE_BLACK : VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK;
            else if (border_kind == 2u)
                ci.borderColor = is_int ? VK_BORDER_COLOR_INT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
            else {
                ci.borderColor = is_int ? VK_BORDER_COLOR_INT_CUSTOM_EXT : VK_BORDER_COLOR_FLOAT_CUSTOM_EXT;
                for (unsigned i = 0; i < 4; ++i) custom.customBorderColor.uint32[i] = key.border[i];
                custom.format = key.format;
                ci.pNext = &custom;
                ++custom_border_samplers;
            }
        }
        s = std::make_shared<Sampler>(device, ci);
    }
    return s;
}

void Resources::retain_samplers() {
    // Resources can die before the recorder drains. This covers pushed samplers too.
    if (sampler_epoch == recorder.upload_epoch()) return;
    recorder.retain(samplers);
    sampler_epoch = recorder.upload_epoch();
}

std::pair<VkSampler, std::shared_ptr<void>> Resources::sampler(const SamplerKey &key) {
    const auto &s = sampler_owner(key);
    return {s->handle, s};
}

std::pair<VkSampler, std::shared_ptr<void>> Resources::sampler(const uint32_t words[3], bool linear_allowed,
                                                               bool compare) {
    return sampler(SamplerKey{words[0], words[1], uint32_t(linear_allowed) | (uint32_t(compare) << 1), {}});
}

void Resources::Intervals::add(TextureSpan span) {
    if (!span.size) return;
    uint64_t start = span.addr, end = start + span.size;
    auto first = std::ranges::lower_bound(ranges, start, {}, &std::pair<uint32_t, uint64_t>::second);
    auto last = first;
    for (; last != ranges.end() && last->first <= end; ++last) {
        start = std::min<uint64_t>(start, last->first);
        end = std::max(end, last->second);
    }
    ranges.insert(ranges.erase(first, last), {uint32_t(start), end});
}

void Resources::Intervals::remove(TextureSpan span) {
    if (!span.size) return;
    const uint64_t start = span.addr, end = start + span.size;
    auto it = std::ranges::upper_bound(ranges, start, {}, &std::pair<uint32_t, uint64_t>::second);
    while (it != ranges.end() && it->first < end) {
        if (it->first < start && it->second > end) {
            const std::pair<uint32_t, uint64_t> tail{uint32_t(end), it->second};
            it->second = start;
            ranges.insert(it + 1, tail);
            return;
        }
        if (it->first < start) {
            it->second = start;
            ++it;
        } else if (it->second > end) {
            it->first = uint32_t(end);
            return;
        } else {
            it = ranges.erase(it);
        }
    }
}

bool Resources::Intervals::contains(TextureSpan span) const {
    if (ranges.empty()) return false;
    const uint64_t end = uint64_t(span.addr) + span.size;
    if (ranges.size() == 1) return ranges[0].first <= span.addr && ranges[0].second >= end;
    auto it = std::ranges::upper_bound(ranges, uint64_t(span.addr), {}, &std::pair<uint32_t, uint64_t>::second);
    return it != ranges.end() && it->first <= span.addr && it->second >= end;
}

bool Resources::Intervals::overlaps(TextureSpan span) const {
    if (!span.size || ranges.empty()) return false;
    const uint64_t end = uint64_t(span.addr) + span.size;
    if (ranges.size() == 1) return ranges[0].first < end && ranges[0].second > span.addr;
    auto it = std::ranges::upper_bound(ranges, uint64_t(span.addr), {}, &std::pair<uint32_t, uint64_t>::second);
    return it != ranges.end() && it->first < end;
}

std::vector<TextureSpan> Resources::Intervals::parts(TextureSpan within) const {
    std::vector<TextureSpan> out;
    const uint64_t start = within.size ? within.addr : 0, end = within.size ? start + within.size : UINT64_MAX;
    for (auto it = std::ranges::upper_bound(ranges, start, {}, &std::pair<uint32_t, uint64_t>::second);
         it != ranges.end() && it->first < end; ++it) {
        const auto first = std::max<uint64_t>(it->first, start), last = std::min(it->second, end);
        out.push_back({uint32_t(first), uint32_t(last - first)});
    }
    return out;
}

void Resources::SurfaceIndex::clear() {
    ++version;
    for (const auto &entry : entries) pages.remove_flag_range(entry.start, entry.end - entry.start, kind);
    entries.clear();
    prefix_max_end.clear();
}

void Resources::SurfaceIndex::insert(const Surface &s, const TargetWatch *watch) {
    ++version;
    auto add = [&](uint32_t start, uint32_t size, unsigned plane) {
        if (!size) return;
        pages.add_flag_range(start, size, kind);
        const uint64_t end = uint64_t(start) + size;
        auto it = std::ranges::lower_bound(entries, start, {}, &Entry::start);
        const size_t idx = size_t(it - entries.begin());
        entries.insert(it, {start, s.image, end, watch && watch->planes[plane].tracked});
        const uint64_t prev = idx ? prefix_max_end[idx - 1] : 0;
        const uint64_t val = std::max(prev, end);
        prefix_max_end.insert(prefix_max_end.begin() + ptrdiff_t(idx), val);
        for (size_t k = idx + 1; k < prefix_max_end.size(); ++k) {
            if (prefix_max_end[k] >= val) break;
            prefix_max_end[k] = val;
        }
    };
    add(s.image, s.image_size, 0);
    add(s.mipmaps, s.mipmap_size, 1);
}

void Resources::SurfaceIndex::erase(const Surface &s) {
    ++version;
    auto remove = [&](uint32_t start, uint32_t size) {
        if (!size) return;
        const uint64_t end = uint64_t(start) + size;
        auto it = std::ranges::lower_bound(entries, start, {}, &Entry::start);
        for (; it != entries.end() && it->start == start; ++it) {
            if (it->key == s.image && it->end == end) {
                pages.remove_flag_range(start, size, kind);
                const size_t idx = size_t(it - entries.begin());
                entries.erase(it);
                prefix_max_end.erase(prefix_max_end.begin() + ptrdiff_t(idx));
                uint64_t cur = idx ? prefix_max_end[idx - 1] : 0;
                for (size_t k = idx; k < entries.size(); ++k) {
                    cur = std::max(cur, entries[k].end);
                    if (prefix_max_end[k] == cur) break;
                    prefix_max_end[k] = cur;
                }
                return;
            }
        }
    };
    remove(s.image, s.image_size);
    remove(s.mipmaps, s.mipmap_size);
}

void Resources::SurfaceIndex::replace(const Target &old, const Surface &next,
                                      const std::shared_ptr<TargetWatch> &watch) {
    if (same_coverage(old.layout, next) && old.guest == watch) return;
    erase(old.layout);
    insert(next, watch.get());
}

void Resources::SurfaceIndex::find(TextureSpan range, std::vector<uint32_t> &keys) const {
    keys.clear();
    if (entries.empty() || !pages.range_has_flag(range.addr, range.size, kind)) return;
    const uint64_t addr = range.addr;
    const uint64_t end = addr + range.size;
    auto pit = std::ranges::upper_bound(prefix_max_end, addr);
    for (size_t i = size_t(pit - prefix_max_end.begin()); i < entries.size() && entries[i].start < end; ++i)
        if (entries[i].end > addr) keys.push_back(entries[i].key);
    if (keys.size() > 1) {
        std::ranges::sort(keys);
        keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    }
}

void Resources::invalidate_host(uint32_t address, uint32_t bytes, bool published) {
    if (!bytes || bytes >= 0xFFFFFF00u) ++host_full_epoch;
    else host_ranges[host_range_seq++ & (kHostRanges - 1)] = {address, bytes};
    bool rescan = !bytes;
    const bool statics = bytes && page_table.range_has_flag(address, bytes, PageKind::StaticGeom);
    if (!bytes || bytes >= 0xFFFFFF00u || statics) page_table.bump_static_geom_epoch();
    if (statics && !published && page_table.range_has_armed_static(address, bytes)) {
        bool ok = false;
        if (writes.is_available()) writes.written({address, bytes}, nullptr, &ok);
        rescan = !ok;
    }
    // Geometry is the only thing a batch caches against guest memory the CPU reads.
    if (rescan || !bytes || bytes == UINT32_MAX || statics || untracked_geometry ||
        page_table.range_has_flag(address, bytes, PageKind::Dynamic))
        bump_batch(rescan);
}

void Resources::invalidate(uint32_t address, uint32_t bytes, bool published) {
    invalidate_host(address, bytes, published);
    invalidate_textures(address, bytes);
}

void Resources::invalidate_target_coverage(const Surface &s) {
    bump_rt_samples();
    ++target_version_epoch;
    auto clear_bucket = [](TextureBucket &bucket) {
        auto clear_entry = [](Cached &entry) {
            if (!entry.no_overlap_epoch) return;
            entry.no_overlap_epoch = 0;
            ++entry.generation;
        };
        clear_entry(bucket.primary);
        for (auto &extra : bucket.extra) clear_entry(extra);
    };
    if (auto *exact = textures.get(s.image)) clear_bucket(*exact);
    for (auto span : surface_spans(s)) {
        if (!span.size) continue;
        texture_index.find(span, changed_textures);
        for (auto key : changed_textures)
            if (auto *bucket = textures.get(key)) clear_bucket(*bucket);
    }
}

void Resources::invalidate_textures(uint32_t address, uint32_t bytes) {
#ifdef __linux__
    writes.invalidate_texture_checks();
#endif
    if (!bytes || (!address && bytes >= 0xFFFFFF00u)) {
        ++global_tex_inval_epoch;
        bump_rt_samples();
        return;
    }
    auto mark = [&](Cached &cached) {
        cached.invalidated = true;
        if (cached.guest) cached.guest->invalidate({address, bytes});
    };
    auto invalidate_bucket = [&](TextureBucket &bucket) {
        mark(bucket.primary);
        for (auto &extra : bucket.extra) mark(extra);
    };
    texture_index.find({address, bytes}, changed_textures);
    if (changed_textures.empty()) return;
    // Only these textures' cached views are stale, and their entries see the invalidated flag.
    ++sample_version_epoch;
    for (auto key : changed_textures) invalidate_bucket(textures.at(key));
}

bool Resources::scan_target_writes(TextureSpan range, uint32_t keep_color, uint32_t keep_depth) {
    auto &ranges = target_scan_ranges;
    ranges.clear();
    auto collect = [&](const auto &targets, const auto &keys, uint32_t keep) {
        for (auto address : keys) {
            if (address == keep) continue;
            const auto &target = targets.at(address);
            if (!target.guest) continue;
            for (const auto &plane : target.guest->planes) {
                if (!plane.tracked) continue;
                const auto overlap = intersect(plane.guest, range);
                if (!overlap.size) continue;
                const uint64_t start = overlap.addr & ~(kBlockBytes - 1u);
                const auto end = (uint64_t(overlap.addr) + overlap.size + kBlockBytes - 1) & ~uint64_t(kBlockBytes - 1);
                ranges.emplace_back(start, end);
            }
        }
    };
    collect(colors, changed_colors, keep_color);
    collect(depths, changed_depths, keep_depth);
    std::sort(ranges.begin(), ranges.end());
    for (size_t i = 0; i < ranges.size();) {
        auto [start, end] = ranges[i++];
        while (i < ranges.size() && ranges[i].first <= end && ranges[i].second - start <= UINT32_MAX)
            end = std::max(end, ranges[i++].second);
        if (end - start > UINT32_MAX) return false;
        bool scanned;
        writes.written({uint32_t(start), uint32_t(end - start)}, nullptr, &scanned);
        if (!scanned) return false;
    }
    return true;
}

bool Resources::guest_changed(uint32_t address, uint32_t bytes, uint32_t keep_color, uint32_t keep_depth,
                              bool published, const std::function<void()> &consume) {
    const uint64_t start = profile ? SDL_GetTicksNS() : 0;
    const auto scans = writes.scan_count();
    if (published && bytes) {
        writes.publish({address, bytes});
        stream_cpu_write({address, bytes}, consume);
    }
    invalidate(address, bytes, published && bytes);
    const TextureSpan range{address, bytes};
    if (bytes) {
        color_index.find(range, changed_colors);
        depth_index.find(range, changed_depths);
        if (changed_colors.empty() && changed_depths.empty() && !keep_color && !keep_depth) {
            ++invalidation_counts.calls;
            invalidation_counts.requested_bytes += bytes;
            if (start) invalidation_counts.elapsed_ns += SDL_GetTicksNS() - start;
            return false;
        }
    } else {
        auto all = [](const auto &targets, auto &keys) {
            keys.clear();
            for (const auto &[key, target] : targets) keys.push_back(key);
        };
        all(colors, changed_colors);
        all(depths, changed_depths);
    }
    const bool scanned = scan_target_writes(range, keep_color, keep_depth);
    // The CPU claims a published range outright and the written pages of any other range.
    auto &claims = changed_claims;
    claims.clear();
    auto find_claims = [&](auto &targets, const auto &keys, uint32_t keep) {
        for (const auto base : keys) {
            if (base == keep) continue;
            auto &target = targets.at(base);
            if (published) {
                for (auto span : surface_spans(target.layout)) {
                    const auto part = intersect(span, range);
                    if (part.size && mapped_memory(part.addr, part.size)) claims.push_back(part);
                }
                // Claim any unannounced CPU writes on dirty pages partially covered by range before advancing watches.
                if (target.guest) {
                    uint64_t ignored{};
                    target.guest->changed_in_range(range, ignored, scanned, &claims, baseline.get(), &target.layout,
                                                   nullptr, true);
                }
            } else if (target.guest) {
                target.guest->changed_in_range(range, invalidation_counts.target_bytes, scanned, &claims,
                                               baseline.get(), &target.layout, nullptr, true);
            }
        }
    };
    find_claims(colors, changed_colors, keep_color);
    find_claims(depths, changed_depths, keep_depth);
    std::ranges::sort(claims, {}, &TextureSpan::addr);
    size_t unique = 0;
    for (size_t i = 0; i < claims.size();) {
        auto [begin, size] = claims[i++];
        uint64_t end = uint64_t(begin) + size;
        while (i < claims.size() && claims[i].addr <= end) {
            end = std::max(end, uint64_t(claims[i].addr) + claims[i].size);
            ++i;
        }
        claims[unique++] = {begin, uint32_t(end - begin)};
    }
    claims.resize(unique);
    auto claimed = [&](TextureSpan span) {
        auto it = std::ranges::upper_bound(claims, uint64_t(span.addr), {},
                                           [](TextureSpan c) { return uint64_t(c.addr) + c.size; });
        return std::span(it, std::find_if(it, claims.end(), [&](TextureSpan c) {
                             return uint64_t(c.addr) >= uint64_t(span.addr) + span.size;
                         }));
    };
    const auto covers = [&](TextureSpan span) {
        const auto parts = claimed(span);
        return !span.size || (parts.size() == 1 && parts[0].addr <= span.addr &&
                              uint64_t(parts[0].addr) + parts[0].size >= uint64_t(span.addr) + span.size);
    };
    auto &changed = changed_targets;
    changed.clear();
    auto collect = [&](auto &targets, const auto &keys, uint32_t keep, bool depth) {
        for (const auto base : keys) {
            auto &target = targets.at(base);
            if (base != keep && std::ranges::any_of(surface_spans(target.layout), [&](TextureSpan span) {
                    return span.size && !claimed(span).empty();
                }))
                changed.push_back({base, &target, depth});
        }
    };
    collect(colors, changed_colors, keep_color, false);
    collect(depths, changed_depths, keep_depth, true);
    if (!changed.empty()) {
        cpu_claims.insert(cpu_claims.end(), claims.begin(), claims.end());
        ++target_version_epoch;
    }
    if (published && keep_depth) depth_clears.erase(keep_depth);
    std::ranges::sort(changed, {}, [](const auto &item) { return item.target->revision; });
    bool consumed = false;
    for (auto [base, target, depth] : changed) {
        const auto &s = target->layout;
        const bool reloads = target->image->info.samples == VK_SAMPLE_COUNT_1_BIT;
        for (auto span : surface_spans(s))
            if (span.size)
                for (auto part : claimed(span)) {
                    target->owned.remove(part);
                    if (reloads) mark_reload(*target, part);
                }
        if (depth) depth_clears.erase(base);
        target->saved_hash.reset();
        const bool covered = covers({s.image, s.image_size}) && covers({s.mipmaps, s.mipmap_size});
        // Draws recorded before this write must reach the images before a reload or store uses them.
        if (!covered && consume && !std::exchange(consumed, true)) consume();
        if (!covered && reloads) {
            ++target_version_epoch;
            continue;
        }
        // A multisample image cannot load guest memory. Store what it still owns and drop it.
        if (!covered) store_target(*target, s, depth, false, {}, "msaa_evict");
        (depth ? previous_depths : previous_colors).erase(base);
        (depth ? depth_index : color_index).erase(s);
        (depth ? depths : colors).erase(base);
        clear_target_mru();
    }
    bool kept_scanned = false;
    for (auto [targets, keep] : {std::pair{&colors, keep_color}, std::pair{&depths, keep_depth}})
        if (auto *target = targets->get(keep)) {
            for (auto span : surface_spans(target->layout))
                if (const auto within = intersect(span, range); within.size)
                    for (auto part : target->owned.parts(within)) record_baseline(part);
            if (target->guest) target->guest->refresh(range, baseline.get(), &kept_scanned);
        }
    // Other targets compare the rest of a shared page against the baseline, so bytes the kept target does not
    // own, written onto pages they still own, must be current in it.
    if (published && bytes && (keep_color || keep_depth)) {
        const uint64_t first = address & ~uint64_t(kBlockBytes - 1);
        const uint64_t last = (uint64_t(address) + bytes + kBlockBytes - 1) & ~uint64_t(kBlockBytes - 1);
        const TextureSpan pages{uint32_t(first), uint32_t(last - first)};
        Intervals shared;
        auto &keys = shared_keys;
        auto share = [&](const SurfaceIndex &index, const auto &targets, uint32_t keep) {
            index.find(pages, keys);
            for (auto key : keys) {
                if (key == keep) continue;
                for (auto part : targets.at(key).owned.parts(pages)) {
                    const uint64_t begin = part.addr & ~uint64_t(kBlockBytes - 1);
                    const uint64_t end =
                        (uint64_t(part.addr) + part.size + kBlockBytes - 1) & ~uint64_t(kBlockBytes - 1);
                    shared.add({uint32_t(begin), uint32_t(end - begin)});
                }
            }
        };
        share(color_index, colors, keep_color);
        share(depth_index, depths, keep_depth);
        for (auto part : shared.parts(range)) record_baseline(part);
    }
    ++invalidation_counts.calls;
    invalidation_counts.scans += writes.scan_count() - scans;
    invalidation_counts.requested_bytes += bytes;
    if (start) invalidation_counts.elapsed_ns += SDL_GetTicksNS() - start;
    return kept_scanned;
}

TextureSpan Resources::depth_word_span(const Surface &s, uint32_t layer) {
    if (layer >= s.depth || uint64_t(s.image) + s.image_size > (1ull << 32) ||
        (s.depth > 1 && (s.dim != 5 || !thin_layer_bytes(s))))
        return {};
    const auto span = target_span(s, 0, layer);
    if (span.size & 3) return {};
    return span;
}

bool Resources::fill_depth_words(const Surface &s, TextureSpan span, uint32_t word) {
    submission_draw();
    bool scanned = false;
    const auto &cpu = cpu_writes_after_gpu(span, &scanned);
    const auto *it = depths.get(s.image);
    auto *watch = !it ? nullptr : it->guest.get();
    const auto *plane = watch ? &watch->planes[0] : nullptr;
    const bool tracked = plane && plane->tracked && plane->guest.addr <= span.addr &&
                         uint64_t(span.addr) + span.size <= uint64_t(plane->guest.addr) + plane->guest.size;
    auto *dest = mapped_memory(span.addr, span.size);
    if (span.size >= 4 && !cpu.overlaps(span)) {
        const bool cacheable = tracked && scanned;
        if (cacheable) {
            // Another scan may have rearmed a modified page since the last comparison of this span.
            const size_t first = span.addr / kBlockBytes;
            const size_t last = (uint64_t(span.addr) + span.size + kBlockBytes - 1) / kBlockBytes;
            for (const auto &entry : watch->uniform_spans) {
                if (entry.epoch && entry.word == word && entry.span.addr <= span.addr &&
                    uint64_t(span.addr) + span.size <= uint64_t(entry.span.addr) + entry.span.size &&
                    ((span.addr - entry.span.addr) & 3u) == 0 &&
                    writes.next_written_page(first, last, entry.epoch) == last)
                    return true;
            }
        }
        // The first word and a four-byte shift compare every adjacent pair.
        if (!std::memcmp(dest, &word, 4) && !std::memcmp(dest, dest + 4, span.size - 4)) {
            if (cacheable) {
                const uint64_t epoch = writes.current_epoch();
                bool updated = false;
                for (auto &entry : watch->uniform_spans) {
                    if (entry.span.addr == span.addr && entry.span.size == span.size) {
                        entry = {span, epoch, word};
                        updated = true;
                        break;
                    }
                }
                if (!updated)
                    watch->uniform_spans[watch->uniform_pos++ % watch->uniform_spans.size()] = {span, epoch, word};
            }
            return true;
        }
    }
    for (auto &entry : uniform_clears)
        if (entry.epoch && overlaps(entry.span.addr, entry.span.size, span.addr, span.size)) entry.epoch = 0;
    if (tracked) {
        for (auto &entry : watch->uniform_spans)
            if (entry.epoch && overlaps(entry.span.addr, entry.span.size, span.addr, span.size)) entry.epoch = 0;
        writes.unprotect(span);
    }
    auto fill = [&](uint32_t from, uint32_t to) {
        if (word == (word & 0xff) * 0x01010101u) {
            std::memset(dest + from, int(word & 0xff), to - from);
            return;
        }
        const uint64_t pair = uint64_t(word) << 32 | word;
        for (; from + 8 <= to; from += 8) std::memcpy(dest + from, &pair, 8);
        if (from < to) std::memcpy(dest + from, &word, 4);
    };
    uint32_t at = 0;
    for (auto part : cpu.parts(span)) {
        const uint32_t from = (part.addr - span.addr) & ~3u;
        if (from > at) fill(at, from);
        at = std::max<uint32_t>(
            at, std::min<uint64_t>((uint64_t(part.addr) - span.addr + part.size + 3) & ~3ull, span.size));
    }
    if (!at) {
        fill(0, span.size);
        return true;
    }
    if (at < span.size) fill(at, span.size);
    return false;
}

void Resources::depth_words_written(const Surface &s, uint32_t word, uint32_t layer, bool complete) {
    auto &target = depths.at(s.image);
    const auto span = target_span(s, 0, layer);
    // Guest memory holds the cleared words, so the target owns none of them.
    target.owned.remove(span);
    ++target_version_epoch;
    const bool scanned = guest_changed(span.addr, span.size, 0, s.image, true);
    cpu_claims.push_back(span);
    if (target.guest && !layer && complete) depth_clears[s.image] = {span.size, word, target.revision, target.guest};
    else if (!layer) depth_clears.erase(s.image);
    if (complete && scanned && target.guest && target.guest->planes[0].tracked) {
        const uint64_t epoch = writes.current_epoch();
        bool updated = false;
        for (auto &entry : uniform_clears) {
            if (entry.span.addr == span.addr && entry.span.size == span.size) {
                entry = {span, epoch, word};
                updated = true;
                break;
            }
        }
        if (!updated) uniform_clears[uniform_clear_pos++ % uniform_clears.size()] = {span, epoch, word};
    } else if (!complete) {
        for (auto &entry : uniform_clears)
            if (entry.epoch && overlaps(entry.span.addr, entry.span.size, span.addr, span.size)) entry.epoch = 0;
    }
    if (latte::current_submission()) record_baseline(span, scanned);
    ++target_version_epoch;
}

void Resources::bucket_acquired(uint32_t address, uint32_t bytes) {
    writes.publish({address, bytes});
    bump_batch(false);
    clear_target_mru();
    page_table.reset_dynamic(address, bytes);
    const TextureSpan bucket{address, bytes};
    for (auto &copy : stream_out.pending_copies()) copy.remove(bucket);
    stream_out.buffers.erase_if([&](uint32_t base, StreamOutBuffer &buf) {
        auto it = stream_out.previous.find(base);
        auto *old = it == stream_out.previous.end() ? nullptr : &stream_out.backups[it->second];
        if (!overlaps(buf.span(), bucket) && !(old && overlaps(old->span(), bucket))) return false;
        set_stream_range(buf, {});
        if (old) old->storage.reset();
        stream_out.previous.erase(base);
        ++stream_out.epoch;
        return true;
    });
    auto in_bucket = [&](uint32_t, const Target &target) { return overlaps(target.layout, address, bytes); };
    depth_clears.erase_if([&](const auto &entry) { return overlaps(entry.first, entry.second.size, address, bytes); });
    for (auto &entry : uniform_clears)
        if (entry.epoch && overlaps(entry.span.addr, entry.span.size, address, bytes)) entry.epoch = 0;
    recent_watches.erase_if([&](const auto &entry) {
        return std::ranges::any_of(entry.second.watch->planes, [&](const auto &plane) {
            return overlaps(plane.guest.addr, plane.guest.size, address, bytes);
        });
    });
    for (auto it = textures.begin(); it != textures.end();) {
        auto &bucket = *it->second;
        std::erase_if(bucket.extra, [&](const Cached &c) {
            if (!overlaps(c.layout, address, bytes)) return false;
            texture_index.erase(c.layout);
            return true;
        });
        if (overlaps(bucket.primary.layout, address, bytes)) {
            texture_index.erase(bucket.primary.layout);
            // Cached views point at the primary entry, which is replaced or freed here.
            bump_all_samples();
            if (!bucket.extra.empty()) {
                bucket.primary = std::move(bucket.extra.back());
                bucket.extra.pop_back();
                ++it;
            } else {
                it = textures.erase(it);
            }
        } else {
            ++it;
        }
    }
    auto discard = [&](auto &targets, SurfaceIndex &index) {
        const size_t erased = targets.erase_if([&](uint32_t key, const Target &target) {
            if (!in_bucket(key, target) || (target.saved_hash && target.saved_hash == guest_contents(target.layout)))
                return false;
            index.erase(target.layout);
            return true;
        });
        if (erased) {
            clear_target_mru();
        }
        for (auto &[key, target] : targets)
            if (overlaps(target->layout, address, bytes) && target->guest) target->guest->refresh();
    };
    discard(colors, color_index);
    discard(depths, depth_index);
    previous_colors.erase_if(in_bucket);
    previous_depths.erase_if(in_bucket);
    invalidate_geometry(bucket);
    writes.reset_hot_pages(bucket);
}
}
