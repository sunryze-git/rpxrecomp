#include "gx2_vk_scale.h"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <optional>

namespace gx2::vk {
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
    r.image_access(from, range, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, blit_stage, VK_ACCESS_2_TRANSFER_READ_BIT);
    r.image_access(to, range, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, blit_stage, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    const auto native_size = mip_extent(*native, mip), copy_size = scale_extent(native_size, copy.scale);
    const auto &src = up ? native_size : copy_size;
    const auto &dst = up ? copy_size : native_size;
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

VkExtent2D scale_extent(VkExtent2D extent, float scale) {
    return {std::max(1u, uint32_t(extent.width * scale)), std::max(1u, uint32_t(extent.height * scale))};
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
    const auto scaled = uint32_t(std::ceil(std::max(image.info.extent.width, image.info.extent.height) * scale));
    return image.info.samples == VK_SAMPLE_COUNT_1_BIT && image.info.extent.depth == 1 &&
           image.info.type != VK_IMAGE_VIEW_TYPE_3D && (device.optimal_features(image.format) & blits) == blits &&
           scaled <= device.properties.limits.maxImageDimension2D && image.info.mips <= uint32_t(std::bit_width(scaled));
}

VkImageView scaled_target(Device &device, Recorder &r, const ImagePtr &native, const VkImageSubresourceRange &range,
                         VkFormat format, float scale) {
    r.preserve_scaled(native);
    retire_scaled(r, native, scale);
    if (!native->scaled) {
        auto info = native->info;
        info.extent = {uint32_t(std::ceil(info.extent.width * scale)), uint32_t(std::ceil(info.extent.height * scale)), 1};
        info.usage = (info.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) |
                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        // Depth, stencil and integer formats blit only with the nearest filter. Above 1x, nearest
        // enlarging keeps whole pixels, so a native pixel survives the trip back at integer scales.
        const VkFilter linear = native->info.aspects == VK_IMAGE_ASPECT_COLOR_BIT &&
            (device.optimal_features(native->format) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT)
            ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        auto copy = std::make_shared<ScaledCopy>();
        copy->image = std::make_shared<Image>(device, info);
        copy->scale = scale;
        copy->up = scale > 1 ? VK_FILTER_NEAREST : linear;
        copy->down = linear;
        copy->synced.assign(native->writes.size(), 0);
        copy->newer.assign(native->writes.size(), 0);
        native->scaled = std::move(copy);
    }
    auto &copy = *native->scaled;
    for (uint32_t layer = range.baseArrayLayer; layer < range.baseArrayLayer + range.layerCount; ++layer)
        for (uint32_t mip = range.baseMipLevel; mip < range.baseMipLevel + range.levelCount; ++mip) {
            const size_t idx = size_t(layer) * native->info.mips + mip;
            if (copy.newer[idx] || copy.synced[idx] == native->writes[idx]) continue;
            blit(r, native, copy, mip, layer, true);
            copy.synced[idx] = native->writes[idx];
        }
    return copy.image->subview(format, VK_IMAGE_VIEW_TYPE_2D, range);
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
