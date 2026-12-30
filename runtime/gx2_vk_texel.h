#pragma once

#include "gx2.h"
#include "gx2_vk_recorder.h"
#include "gx2_vk_texel_shaders.h"
#include <array>
#include <optional>
#include <span>
#include <utility>

// Guest texel layouts to and from single-sample Vulkan images through buffer-to-buffer compute
// kernels. Uploads detile guest bytes into a linear scratch buffer and copy it into the image; tiling
// copies the image into scratch and tiles it into a buffer of guest bytes. Images need no STORAGE
// usage and depth needs no shader stencil export.
namespace gx2::vk {

// One level of a guest surface, addressed as gx2::read_level addresses it.
struct TexelLevel {
    uint32_t format{}, bpp{}, width{}, height{}, pitch{}, padded_height{}, tile_mode{}, swizzle{};
    uint32_t slice_bytes{}, slices{};
    bool depth_order{}, scaled_d24s8{};
    static std::optional<TexelLevel> of(const Surface &s, uint32_t mip, bool depth_order = false);
    // The bytes of the slices that share this one's tiles, from the level's base to an end.
    std::pair<VkDeviceSize, VkDeviceSize> slice_bounds(uint32_t slice) const {
        const auto group = slice_group(tile_mode, bpp, slice);
        return {VkDeviceSize(group.first) * slice_bytes, (VkDeviceSize(group.first) + group.count) * slice_bytes};
    }
};

// How guest elements become the texels of the image they load into.
enum class TexelConversion {
    Raw,              // guest bytes are the texels, also D16 elements of a D16_UNORM aspect
    RotateA2,         // move the low two bits of 0x1B to the high end of a Vulkan packed texel
    Rgba8,            // packed 8 or 16-bit color widened to RGBA8
    Rgba32f,          // packed 8 or 16-bit color widened to RGBA32F, exactly
    DepthStencil,     // two floats, unnormalized for FLOAT_D24_S8 (R32G32_SFLOAT)
    DepthStencilUint, // raw 24-bit depth and 8-bit stencil (R32G32_UINT)
    StencilUint,      // stencil from a 64-bit depth/stencil texel (R32_UINT)
    DepthFloat,       // depth as float, for a D32 aspect or R32_SFLOAT
    DepthUnorm24,     // depth rounded to D24, for a D24_UNORM_S8_UINT aspect
};

// Whether `image_format` stores the packed guest format `base` in its own bit layout.
constexpr bool native_packed(uint32_t base, VkFormat image_format) {
    return (base == 0x08 && image_format == VK_FORMAT_B5G6R5_UNORM_PACK16) ||
           (base == 0x0a && image_format == VK_FORMAT_A1B5G5R5_UNORM_PACK16_KHR) ||
           (base == 0x0b && image_format == VK_FORMAT_A4B4G4R4_UNORM_PACK16);
}

class TexelPipe {
public:
    static constexpr VkDeviceSize kRingBytes = VkDeviceSize(32) << 20;
    TexelPipe(Device &, Recorder &, VkDeviceSize ring_bytes = kRingBytes);
    ~TexelPipe();
    TexelPipe(const TexelPipe &) = delete;
    TexelPipe &operator=(const TexelPipe &) = delete;

    // The conversion that loads level into an image aspect of this format, if the kernels cover it.
    static std::optional<TexelConversion> conversion(const TexelLevel &, VkFormat image_format,
                                                     VkImageAspectFlags aspect);

    // Loads one slice of a level into mip and layer of image. level_bytes start at the level's guest
    // base and cover at least that slice. Stencil also loads the stencil aspect from formats that have
    // one. False, with nothing recorded, when the layout or conversion is not covered.
    bool upload(const TexelLevel &, uint32_t slice, std::span<const uint8_t> level_bytes, TexelConversion,
                const ImagePtr &image, VkImageAspectFlagBits aspect, uint32_t mip, uint32_t layer,
                bool stencil = false);

    // Tiles mip and layer of a raw color image into one slice of guest bytes at tiled, which holds
    // tiled_bytes from the level's base. Bytes outside the image's texels keep their value.
    bool tile(const ImagePtr &image, uint32_t mip, uint32_t layer, const TexelLevel &, uint32_t slice,
              Recorder::BufferSlice tiled, VkDeviceSize tiled_bytes);
    // The same for a depth image, packed as the CPU depth copy packs guest format level.format.
    bool tile_depth(const ImagePtr &image, uint32_t layer, const TexelLevel &, uint32_t slice,
                    Recorder::BufferSlice tiled, VkDeviceSize tiled_bytes, bool depth, bool stencil);
    // Whether tile_depth packs an image of this format into elements of guest depth format base.
    static bool tiles_depth(VkFormat image_format, uint32_t base);

    // Byte offsets within a slice and the guest bytes the CPU wrote there.
    struct Patch {
        uint32_t offset;
        std::span<const uint8_t> bytes;
    };
    // Replaces the patched bytes of a raw color or depth image's tiled slice with the CPU's and keeps
    // every other byte as the image holds it, in one GPU pass and without a readback. Depth images
    // take a level in depth order and also merge their stencil.
    bool merge(const ImagePtr &image, uint32_t mip, uint32_t layer, const TexelLevel &, uint32_t slice,
               std::span<const Patch> patches);

    // Loads layers of to, read as to_level, from the guest bytes that layers of the single-sample
    // image from store as from_level, when both levels start at the same address. guest holds the
    // bytes from that address; the layers in from_layers replace theirs in a scratch copy and every
    // other byte keeps its guest value. Nothing is read back. False, with nothing recorded, when a
    // layout or conversion is not covered.
    bool transcode(const ImagePtr &from, const TexelLevel &from_level, uint64_t from_layers, const ImagePtr &to,
                   const TexelLevel &to_level, TexelConversion, VkImageAspectFlagBits aspect, uint32_t to_layers,
                   std::span<const uint8_t> guest);

    struct Stats {
        uint64_t ring_bytes{}, overflow_bytes{}, dispatches{};
    };
    Stats take_stats() { return std::exchange(stats, {}); }

private:
    struct Kernel;
    struct Scratch {
        Recorder::BufferSlice slice;
        VkDeviceSize size;
    };
    Device &device;
    Recorder &recorder;
    const VkDeviceSize ring_capacity;
    std::shared_ptr<TransferBuffer> ring;
    VkDeviceAddress ring_address{};
    VkDeviceSize head{};
    struct Live {
        VkDeviceSize offset, size;
        std::shared_ptr<const uint64_t> receipt;
    };
    std::vector<Live> live;
    std::vector<uint8_t> patch_bytes;
    std::vector<VkBufferCopy> patch_copies;
    std::array<std::shared_ptr<Kernel>, kTexelShaderCount> kernels;
    Stats stats;

    Scratch scratch(VkDeviceSize bytes);
    void retire();
    const Kernel &kernel(size_t index);
    void dispatch(size_t kernel, const abi::ConversionJobRecord &, std::array<uint32_t, 3> groups);
    void barrier(VkPipelineStageFlags2 src, VkAccessFlags2 src_access, VkPipelineStageFlags2 dst,
                 VkAccessFlags2 dst_access);
    void detile_into(const TexelLevel &, uint32_t slice, VkDeviceAddress tiled, VkDeviceSize tiled_bytes,
                     const Scratch &linear, uint32_t linear_pitch);
    bool loads(const TexelLevel &, uint32_t slice, VkDeviceSize tiled_bytes, TexelConversion, const ImagePtr &,
               VkImageAspectFlagBits, uint32_t mip, uint32_t layer) const;
    bool tiles(const ImagePtr &, uint32_t mip, uint32_t layer, const TexelLevel &, uint32_t slice,
               VkDeviceSize tiled_bytes) const;
    // upload from guest bytes already on the GPU at tiled, the level's base.
    void load(const TexelLevel &, uint32_t slice, VkDeviceAddress tiled, VkDeviceSize tiled_bytes, TexelConversion,
              const ImagePtr &, VkImageAspectFlagBits, uint32_t mip, uint32_t layer, bool stencil);
    // tile or tile_depth, by the image's aspects, with depth and stencil.
    void tile_any(const ImagePtr &, uint32_t mip, uint32_t layer, const TexelLevel &, uint32_t slice,
                  Recorder::BufferSlice tiled, VkDeviceSize tiled_bytes);
    static bool same_texels(const ImagePtr &from, const TexelLevel &from_level, uint64_t from_layers,
                            const TexelLevel &to_level, TexelConversion, uint32_t to_layers);
    // Copies the depth of the first layers of from into an aspect of to with texels of the same size.
    void copy_texels(const ImagePtr &from, const ImagePtr &to, VkImageAspectFlagBits aspect, VkExtent2D size,
                     uint32_t layers);
    // A scratch copy of guest bytes, addressed from their first byte.
    Scratch stage(std::span<const uint8_t> bytes);
};

} // namespace gx2::vk
