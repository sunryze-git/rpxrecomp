#include "gx2_vk_scale.h"
#include <shaderc/shaderc.hpp>
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <optional>

namespace gx2::vk {

// Copy both planes as raw words. This works without depth blits or shader stencil export, and
// preserves the bits of D24 and D32 alike. One invocation owns a full word of packed stencil.
struct Recorder::DepthResampler {
    VkDevice device;
    VkPipeline pipeline{};
    std::shared_ptr<TransferBuffer> scratch;
    explicit DepthResampler(Device &dev) : device(dev.logical()) {
        constexpr auto source = R"glsl(#version 450
#extension GL_EXT_buffer_reference : require
layout(local_size_x=8, local_size_y=8) in;
layout(buffer_reference, std430, buffer_reference_align=4) buffer Words { uint data[]; };
layout(push_constant) uniform Push {
    Words depthIn, stencilIn, depthOut, stencilOut;
    uvec2 src, dst;
    // 0 scales both planes. 1 packs D16 into R16 microtile order and 2 packs each D16 texel in place.
    // 3, 4 and 5 pack 32-bit depth into 32-bit color microtile order as float bits, D24 or D24F.
    uint mode;
};
// Round z * (range - 1) like the CPU's double-precision conversion, including near half steps.
uint unorm(float z, float range) {
    z = clamp(z, 0.0, 1.0);
    float scaled = z * range;
    uint v = uint(scaled);
    float f = fract(scaled);
    if (f - 0.5 >= z) return v + 1;
    if (z - 0.5 > f) return v - 1;
    return v;
}
// latte::pack_depth24_float.
uint float24(float z) {
    if (!(z > 0.0)) return 0u;
    if (z >= 1.0) return 0xF00000u;
    if (z < 1.0 / 16384.0) return uint(z * 17179869184.0);
    return (floatBitsToUint(z) - (112u << 23)) >> 3;
}
uint colorWord(uvec2 p) {
    uint x = p.x, y = p.y;
    if (mode == 1u) {
        // The same 8x8 microtile uses row-major R16 and Morton-ordered D16 texels.
        x = (p.x & ~6u) | ((p.x & 4u) >> 1) | ((p.y & 2u) << 1);
        y = (p.y & ~3u) | ((p.x & 2u) >> 1) | ((p.y & 1u) << 1);
    }
    return unorm(uintBitsToFloat(depthIn.data[y * src.x + x]), 65536.0);
}
uint stencil(uvec2 q) {
    return (stencilIn.data[q.y * ((src.x + 3) / 4) + q.x / 4] >> (8 * (q.x % 4))) & 255;
}
void main() {
    uvec2 p = gl_GlobalInvocationID.xy * uvec2(4, 1);
    if (any(greaterThanEqual(p, dst))) return;
    if (mode >= 3u) {
        for (uint i = 0; i < 4 && p.x+i < dst.x; ++i) {
            uvec2 t = p + uvec2(i, 0);
            // A 32-bit color microtile interleaves x0 x1 y0 x2 y1 y2, depth x0 y0 x1 y1 x2 y2.
            uvec2 q = uvec2((t.x & ~7u) | (t.x & 1u) | ((t.y & 3u) << 1), (t.y & ~3u) | ((t.x >> 1) & 3u));
            uint word = depthIn.data[q.y * src.x + q.x];
            if (mode != 3u) {
                float z = uintBitsToFloat(word);
                word = (stencil(q) << 24) | (mode == 4u ? unorm(z, 16777216.0) : float24(z));
            }
            depthOut.data[t.y * dst.x + t.x] = word;
        }
        return;
    }
    if (mode != 0u) {
        for (uint i = 0; i < 4 && p.x+i < dst.x; i += 2) {
            uint lo = colorWord(p + uvec2(i, 0));
            uint hi = colorWord(p + uvec2(i + 1, 0));
            depthOut.data[(p.y * dst.x + p.x + i) / 2] = lo | (hi << 16);
        }
        return;
    }
    uint packed = 0;
    for (uint i = 0; i < 4 && p.x+i < dst.x; ++i) {
        uvec2 q = ((2 * (p + uvec2(i, 0)) + 1) * src) / (2 * dst);
        depthOut.data[p.y * dst.x + p.x + i] = depthIn.data[q.y * src.x + q.x];
        packed |= stencil(q) << (8 * i);
    }
    stencilOut.data[p.y * ((dst.x + 3) / 4) + p.x / 4] = packed;
}
)glsl";
        shaderc::CompileOptions options;
        options.SetTargetEnvironment(shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_2);
        auto shader = shaderc::Compiler().CompileGlslToSpv(source, shaderc_compute_shader, "depth_scale", options);
        if (shader.GetCompilationStatus() != shaderc_compilation_status_success)
            throw std::runtime_error(shader.GetErrorMessage());
        VkShaderModuleCreateInfo mod{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mod.pCode = shader.cbegin();
        mod.codeSize = (shader.cend() - shader.cbegin()) * sizeof(uint32_t);
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.layout = dev.descriptors().compute;
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        ci.stage.pName = "main";
        check(vkCreateShaderModule(device, &mod, nullptr, &ci.stage.module), "create depth resample shader");
        auto result = vkCreateComputePipelines(device, dev.pipeline_cache(), 1, &ci, nullptr, &pipeline);
        vkDestroyShaderModule(device, ci.stage.module, nullptr);
        check(result, "create depth resample pipeline");
    }
    ~DepthResampler() { vkDestroyPipeline(device, pipeline, nullptr); }
};

void Recorder::resample_depth(const ImagePtr &from, const ImagePtr &to, uint32_t mip, uint32_t layer,
                              VkExtent2D src, VkExtent2D dst) {
    run_depth_resampler(from, to, mip, layer, layer, src, dst, 0);
}

void Recorder::depth_to_r16(const ImagePtr &from, uint32_t src_layer, const ImagePtr &to, uint32_t dst_layer,
                            VkExtent2D src, VkExtent2D dst) {
    run_depth_resampler(from, to, 0, src_layer, dst_layer, src, dst, 2);
}

void Recorder::depth_as_color(const ImagePtr &from, uint32_t format, const ImagePtr &to, uint32_t layer,
                              VkExtent2D src, VkExtent2D dst) {
    const uint32_t mode = format == 5 ? 1 : format == 0x0e ? 3 : format == 0x11 ? 4 : 5;
    run_depth_resampler(from, to, 0, layer, layer, src, dst, mode);
}

void Recorder::run_depth_resampler(const ImagePtr &from, const ImagePtr &to, uint32_t mip, uint32_t src_layer,
                                   uint32_t dst_layer, VkExtent2D src, VkExtent2D dst, uint32_t mode) try {
    if (!depth_resampler) depth_resampler = std::make_shared<DepthResampler>(device);
    VkDeviceSize bytes = 0;
    const uint32_t color_bytes = mode >= 3 ? 4 : 2;
    const auto regions = [&](VkExtent2D size, bool color, uint32_t layer, uint32_t count) {
        std::array<VkBufferImageCopy, 2> planes{};
        for (unsigned i = 0; i < count; ++i) {
            auto &plane = planes[i];
            const auto aspect = color ? VK_IMAGE_ASPECT_COLOR_BIT : i ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT;
            plane.imageSubresource = {aspect, mip, layer, 1};
            plane.imageExtent = {size.width, size.height, 1};
            plane.bufferOffset = bytes;
            plane.bufferRowLength = i ? (size.width + 3) & ~3u : size.width;
            bytes += VkDeviceSize(plane.bufferRowLength) * size.height * (color ? color_bytes : i ? 1 : 4);
        }
        return planes;
    };
    const uint32_t inputs = mode == 0 || mode >= 4 ? 2 : 1, outputs = mode ? 1 : 2;
    const auto input = regions(src, false, src_layer, inputs), output = regions(dst, mode != 0, dst_layer, outputs);
    auto &scratch = depth_resampler->scratch;
    auto cmd = commands();
    const auto barrier = [&](VkPipelineStageFlags2 before, VkAccessFlags2 write,
                             VkPipelineStageFlags2 after, VkAccessFlags2 read) {
        VkBufferMemoryBarrier2 b{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
        b.srcStageMask = before;
        b.srcAccessMask = write;
        b.dstStageMask = after;
        b.dstAccessMask = read;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.buffer = scratch->handle;
        b.size = VK_WHOLE_SIZE;
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.bufferMemoryBarrierCount = 1;
        dep.pBufferMemoryBarriers = &b;
        device.cmd_pipeline_barrier2(cmd, &dep);
    };
    constexpr auto copy = VK_PIPELINE_STAGE_2_COPY_BIT, compute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    if (!scratch || scratch->size < bytes) scratch = std::make_shared<TransferBuffer>(device, bytes);
    else barrier(copy | compute, VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                 copy | compute, VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    retain(scratch);
    vkCmdCopyImageToBuffer(cmd, from->handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, scratch->handle, inputs, input.data());
    barrier(copy, VK_ACCESS_2_TRANSFER_WRITE_BIT, compute, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    VkBufferDeviceAddressInfo ai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    ai.buffer = scratch->handle;
    const auto base = vkGetBufferDeviceAddress(device.logical(), &ai);
    struct Push {
        VkDeviceAddress depth_in, stencil_in, depth_out, stencil_out;
        VkExtent2D src, dst;
        uint32_t mode;
    } push{base, base + input[1].bufferOffset, base + output[0].bufferOffset, base + output[1].bufferOffset, src, dst, mode};
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, depth_resampler->pipeline);
    vkCmdPushConstants(cmd, device.descriptors().compute, Bindings::stages, 0, sizeof(push), &push);
    vkCmdDispatch(cmd, (dst.width + 31) / 32, (dst.height + 7) / 8, 1);
    barrier(compute, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, copy, VK_ACCESS_2_TRANSFER_READ_BIT);
    vkCmdCopyBufferToImage(cmd, scratch->handle, to->handle, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, outputs, output.data());
} catch (const Error &) {
    discard();
    throw;
}

namespace {

constexpr auto blit_stage = VK_PIPELINE_STAGE_2_BLIT_BIT;

VkExtent2D mip_extent(const Image &image, uint32_t mip) {
    return {std::max(1u, image.extent.width >> mip), std::max(1u, image.extent.height >> mip)};
}

// One subresource from one image to the other, stretched over the scaled size of the native mip.
void blit(Recorder &r, const ImagePtr &native, const ScaledCopy &copy, uint32_t mip, uint32_t layer, bool up) {
    const auto &from = up ? native : copy.image;
    const auto &to = up ? copy.image : native;
    const VkImageSubresourceRange range{native->info.aspects, mip, 1, layer, 1};
    const auto stage = copy.compute_depth ? VK_PIPELINE_STAGE_2_COPY_BIT : blit_stage;
    r.queue_image_access(from, range, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stage, VK_ACCESS_2_TRANSFER_READ_BIT);
    r.image_access(to, range, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, stage, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    const auto native_size = mip_extent(*native, mip), copy_size = scale_extent(native_size, copy.scale);
    const auto &src = up ? native_size : copy_size;
    const auto &dst = up ? copy_size : native_size;
    if (copy.compute_depth) return r.resample_depth(from, to, mip, layer, src, dst);
    VkImageBlit region{};
    region.srcSubresource = region.dstSubresource = {native->info.aspects, mip, layer, 1};
    region.srcOffsets[1] = {int32_t(src.width), int32_t(src.height), 1};
    region.dstOffsets[1] = {int32_t(dst.width), int32_t(dst.height), 1};
    vkCmdBlitImage(r.commands(), from->handle, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, to->handle,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, up ? copy.up : copy.down);
}

} // namespace

namespace {

std::optional<float> parse(const char *text) {
    if (!text || !*text) return {};
    char *end = nullptr;
    const float value = std::strtof(text, &end);
    if (*end || !(value >= 0.5f && value <= 4.f) || std::fmod(value * 2, 1.f) != 0) {
        std::fprintf(stderr, "RECOMP_LATTE_RENDER_SCALE=%s ignored: use 0.5 to 4 in steps of 0.5\n", text);
        return {};
    }
    return value;
}

const std::optional<float> &forced_scale() {
    static const std::optional<float> scale = parse(std::getenv("RECOMP_LATTE_RENDER_SCALE"));
    return scale;
}

std::atomic<float> &current_scale() {
    static std::atomic<float> scale = [] {
        const float value = forced_scale().value_or(1);
        if (value != 1) std::fprintf(stderr, "Latte render scale %gx\n", value);
        return value;
    }();
    return scale;
}

} // namespace

float parse_render_scale(const char *text) {
    return parse(text).value_or(1);
}

float render_scale() {
    return current_scale().load(std::memory_order_relaxed);
}

void set_render_scale(double value) {
    if (forced_scale() || !std::isfinite(value)) return;
    const float scale = float(std::clamp(std::round(value * 2) / 2, 0.5, 4.0));
    if (current_scale().exchange(scale, std::memory_order_relaxed) != scale)
        std::fprintf(stderr, "Latte render scale %gx\n", scale);
}

namespace {

std::optional<uint32_t> parse_level(const char *text) {
    if (!text || !*text) return {};
    char *end = nullptr;
    const unsigned long value = std::strtoul(text, &end, 10);
    if (*end || value < 1 || value > 16 || !std::has_single_bit(value)) {
        std::fprintf(stderr, "RECOMP_LATTE_ANISOTROPY=%s ignored: use 1, 2, 4, 8 or 16\n", text);
        return {};
    }
    return uint32_t(value);
}

const std::optional<uint32_t> &forced_anisotropy() {
    static const std::optional<uint32_t> level = parse_level(std::getenv("RECOMP_LATTE_ANISOTROPY"));
    return level;
}

std::atomic<uint32_t> &current_anisotropy() {
    static std::atomic<uint32_t> level = forced_anisotropy().value_or(1);
    return level;
}

} // namespace

uint32_t parse_anisotropy(const char *text) {
    return parse_level(text).value_or(1);
}

uint32_t anisotropy() {
    return current_anisotropy().load(std::memory_order_relaxed);
}

void set_anisotropy(double level) {
    if (forced_anisotropy() || !std::isfinite(level)) return;
    current_anisotropy().store(std::bit_floor(uint32_t(std::clamp(level, 1.0, 16.0))), std::memory_order_relaxed);
}

VkExtent2D scale_extent(VkExtent2D extent, float scale) {
    return {std::max(1u, uint32_t(extent.width * scale)), std::max(1u, uint32_t(extent.height * scale))};
}

bool scale_size(VkExtent2D extent, float scale) {
    // Keep the last steps of reduction chains such as exposure at native size.
    return scale > 1 || (scale < 1 && std::min(extent.width, extent.height) >= 128);
}

void scale_draw_state(const Device &device, DrawState &d, float scale, VkExtent2D extent) {
    d.viewport.x *= scale;
    d.viewport.y *= scale;
    d.viewport.width *= scale;
    d.viewport.height *= scale;
    const auto limit = scale_extent(extent, scale);
    const auto edge = [&](int32_t at, uint32_t end) { return std::min(uint32_t(at * scale), end); };
    const uint32_t x0 = edge(d.scissor.offset.x, limit.width - 1), y0 = edge(d.scissor.offset.y, limit.height - 1);
    const uint32_t x1 = edge(d.scissor.offset.x + int32_t(d.scissor.extent.width), limit.width);
    const uint32_t y1 = edge(d.scissor.offset.y + int32_t(d.scissor.extent.height), limit.height);
    d.scissor = {{int32_t(x0), int32_t(y0)}, {std::max(x1, x0 + 1) - x0, std::max(y1, y0 + 1) - y0}};
    if (device.enabled.wideLines)
        d.line_width = std::clamp(d.line_width * scale, device.properties.limits.lineWidthRange[0],
                                  device.properties.limits.lineWidthRange[1]);
    // Depth slopes are per pixel, so a pixel of the copy covers 1/scale of the guest's slope.
    d.bias_slope *= scale;
}

bool scales(const Device &device, const Image &image, float scale) {
    constexpr auto blits = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    const auto extent = scale_extent(image.extent, scale);
    const auto scaled = std::max(extent.width, extent.height);
    return image.info.samples == VK_SAMPLE_COUNT_1_BIT && image.info.extent.depth == 1 &&
           image.info.type != VK_IMAGE_VIEW_TYPE_3D &&
           ((device.optimal_features(image.format) & blits) == blits || image.format == VK_FORMAT_D32_SFLOAT_S8_UINT ||
            image.format == VK_FORMAT_D24_UNORM_S8_UINT) &&
           scaled <= device.properties.limits.maxImageDimension2D && image.info.mips <= uint32_t(std::bit_width(scaled));
}

const ImagePtr &scaled_target(Device &device, Recorder &r, const ImagePtr &native, const VkImageSubresourceRange &range,
                              float scale, bool discard) {
    r.preserve_scaled(native);
    retire_scaled(r, native, scale);
    if (!native->scaled) {
        auto info = native->info;
        const auto extent = scale_extent(native->extent, scale);
        info.extent = {extent.width, extent.height, 1};
        info.usage = (info.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT |
                                    VK_IMAGE_USAGE_SAMPLED_BIT)) |
                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        // Depth, stencil and integer formats blit only with the nearest filter. Above 1x, nearest
        // enlarging keeps whole pixels, so a native pixel survives the trip back at integer scales.
        const VkFilter linear = native->info.aspects == VK_IMAGE_ASPECT_COLOR_BIT &&
            (device.optimal_features(native->format) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)
            ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        auto copy = std::make_shared<ScaledCopy>();
        copy->image = std::make_shared<Image>(device, info);
        copy->scale = scale;
        constexpr auto blits = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
        copy->compute_depth = (device.optimal_features(native->format) & blits) != blits;
        copy->up = scale > 1 ? VK_FILTER_NEAREST : linear;
        copy->down = linear;
        copy->synced.assign(native->writes.size(), 0);
        copy->newer.assign(native->writes.size(), 0);
        native->scaled = std::move(copy);
    }
    auto &copy = *native->scaled;
    if (discard) return copy.image;
    for (uint32_t layer = range.baseArrayLayer; layer < range.baseArrayLayer + range.layerCount; ++layer)
        for (uint32_t mip = range.baseMipLevel; mip < range.baseMipLevel + range.levelCount; ++mip) {
            const size_t idx = size_t(layer) * native->info.mips + mip;
            if (copy.newer[idx] || copy.synced[idx] == native->writes[idx]) continue;
            if (native->writes[idx] == 1 && native->initial_clear) {
                const VkImageSubresourceRange sub{native->info.aspects, mip, 1, layer, 1};
                constexpr auto dst = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                r.image_access(copy.image, sub, dst, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                if (sub.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT)
                    vkCmdClearColorImage(r.commands(), copy.image->handle, dst, &native->initial_clear->color, 1, &sub);
                else
                    vkCmdClearDepthStencilImage(r.commands(), copy.image->handle, dst, &native->initial_clear->depthStencil, 1, &sub);
            } else {
                blit(r, native, copy, mip, layer, true);
            }
            copy.synced[idx] = native->writes[idx];
        }
    return copy.image;
}

ImagePtr scaled_source(const ImagePtr &native, const VkImageSubresourceRange &range) {
    if (!native->scaled || native->scaled->scale != render_scale()) return {};
    const auto &copy = *native->scaled;
    for (uint32_t layer = range.baseArrayLayer; layer < range.baseArrayLayer + range.layerCount; ++layer)
        for (uint32_t mip = range.baseMipLevel; mip < range.baseMipLevel + range.levelCount; ++mip) {
            const size_t idx = size_t(layer) * native->info.mips + mip;
            if (!copy.newer[idx] && copy.synced[idx] != native->writes[idx]) return {};
            const auto used = scale_extent(mip_extent(*native, mip), copy.scale);
            const auto actual = mip_extent(*copy.image, mip);
            if (used.width != actual.width || used.height != actual.height) return {};
        }
    return copy.image;
}

void scaled_drawn(const ImagePtr &native, const VkImageSubresourceRange &range) {
    auto &copy = *native->scaled;
    for (uint32_t layer = range.baseArrayLayer; layer < range.baseArrayLayer + range.layerCount; ++layer)
        for (uint32_t mip = range.baseMipLevel; mip < range.baseMipLevel + range.levelCount; ++mip)
            copy.newer[size_t(layer) * native->info.mips + mip] = 1;
    copy.pending = true;
}

void retire_scaled(Recorder &r, const ImagePtr &native, float scale) {
    if (!native->scaled || native->scaled->scale == scale) return;
    r.preserve_scaled(native);
    settle_scaled(r, native);
    native->scaled.reset();
}

void settle_scaled(Recorder &r, const ImagePtr &native) {
    auto &copy = *native->scaled;
    if (!copy.pending) return;
    r.preserve_scaled(native);
    // Cleared first: the blits use the native image through the recorder, which comes back here.
    copy.pending = false;
    for (size_t idx = 0; idx < copy.newer.size(); ++idx) {
        if (!copy.newer[idx]) continue;
        copy.newer[idx] = 0;
        blit(r, native, copy, uint32_t(idx % native->info.mips), uint32_t(idx / native->info.mips), false);
        copy.synced[idx] = native->writes[idx];
    }
}

} // namespace gx2::vk
