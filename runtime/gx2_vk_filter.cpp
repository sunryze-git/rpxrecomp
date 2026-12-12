#include "gx2_vk_filter.h"
#include "gx2_shader_abi.h"
#include <shaderc/shaderc.hpp>
#include <algorithm>

namespace gx2::vk {
namespace {

enum Mode : uint32_t { kSharpBilinear, kBicubic, kEasu, kRcas };

// Texel centers sit on integer positions. Edges clamp, as a blit does.
constexpr auto kSource = R"glsl(#version 450
#extension GL_EXT_samplerless_texture_functions : require
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 1, binding = 0) uniform texture2D source;
layout(set = 1, binding = 1, rgba8) uniform writeonly image2D target;
layout(push_constant) uniform Push { ivec2 src, dst; uint mode; };

vec4 texel(ivec2 p) { return texelFetch(source, clamp(p, ivec2(0), src - 1), 0); }

vec4 bilinear(vec2 p) {
    ivec2 i = ivec2(floor(p));
    vec2 f = p - floor(p);
    return mix(mix(texel(i), texel(i + ivec2(1, 0)), f.x), mix(texel(i + ivec2(0, 1)), texel(i + ivec2(1, 1)), f.x), f.y);
}

// Nearest up to the largest integer scale that fits, bilinear for the rest.
vec4 sharp_bilinear(vec2 p) {
    vec2 scale = max(floor(vec2(dst) / vec2(src)), 1.0);
    vec2 cell = floor(p + 0.5), offset = p + 0.5 - cell - 0.5, range = 0.5 - 0.5 / scale;
    return bilinear(cell + (offset - clamp(offset, -range, range)) * scale);
}

// Catmull-Rom.
vec4 weights(float f) {
    return vec4(f * (-0.5 + f * (1.0 - 0.5 * f)), 1.0 + f * f * (-2.5 + 1.5 * f),
                f * (0.5 + f * (2.0 - 1.5 * f)), f * f * (-0.5 + 0.5 * f));
}

vec4 bicubic(vec2 p) {
    ivec2 i = ivec2(floor(p));
    vec4 wx = weights(p.x - floor(p.x)), wy = weights(p.y - floor(p.y)), sum = vec4(0.0);
    for (int y = 0; y < 4; ++y) {
        vec4 row = vec4(0.0);
        for (int x = 0; x < 4; ++x) row += wx[x] * texel(i + ivec2(x - 1, y - 1));
        sum += wy[y] * row;
    }
    return sum;
}

// AMD FidelityFX Super Resolution 1.0: EASU, then RCAS on its output.
float luma(vec4 c) { return c.r * 0.5 + c.g + c.b * 0.5; }

void easu_set(inout vec2 dir, inout float len, float w, float a, float b, float c, float d, float e) {
    float x = clamp(abs(d - b) / max(max(abs(d - c), abs(c - b)), 1e-5), 0.0, 1.0);
    float y = clamp(abs(e - a) / max(max(abs(e - c), abs(c - a)), 1e-5), 0.0, 1.0);
    dir += vec2(d - b, e - a) * w;
    len += (x * x + y * y) * w;
}

void easu_tap(inout vec4 sum, inout float total, vec2 off, vec2 dir, vec2 len2, float lob, float clp, vec4 c) {
    vec2 v = vec2(dot(off, dir), dot(off, vec2(-dir.y, dir.x))) * len2;
    float d2 = min(dot(v, v), clp);
    float wb = 0.4 * d2 - 1.0, wa = lob * d2 - 1.0;
    float w = (1.5625 * wb * wb - 0.5625) * wa * wa;
    sum += c * w;
    total += w;
}

vec4 easu(vec2 p) {
    ivec2 i = ivec2(floor(p));
    vec2 f = p - floor(p);
    vec4 b = texel(i + ivec2(0, -1)), c = texel(i + ivec2(1, -1));
    vec4 e = texel(i + ivec2(-1, 0)), F = texel(i), g = texel(i + ivec2(1, 0)), h = texel(i + ivec2(2, 0));
    vec4 I = texel(i + ivec2(-1, 1)), j = texel(i + ivec2(0, 1)), k = texel(i + ivec2(1, 1)), l = texel(i + ivec2(2, 1));
    vec4 n = texel(i + ivec2(0, 2)), o = texel(i + ivec2(1, 2));
    float bL = luma(b), cL = luma(c), eL = luma(e), fL = luma(F), gL = luma(g), hL = luma(h);
    float iL = luma(I), jL = luma(j), kL = luma(k), lL = luma(l), nL = luma(n), oL = luma(o);
    vec2 dir = vec2(0.0);
    float len = 0.0;
    easu_set(dir, len, (1.0 - f.x) * (1.0 - f.y), bL, eL, fL, gL, jL);
    easu_set(dir, len, f.x * (1.0 - f.y), cL, fL, gL, hL, kL);
    easu_set(dir, len, (1.0 - f.x) * f.y, fL, iL, jL, kL, nL);
    easu_set(dir, len, f.x * f.y, gL, jL, kL, lL, oL);
    float r = dot(dir, dir);
    dir = r < 1.0 / 32768.0 ? vec2(1.0, dir.y) : dir * inversesqrt(r);
    len *= 0.5;
    len *= len;
    float stretch = dot(dir, dir) / max(abs(dir.x), abs(dir.y));
    vec2 len2 = vec2(1.0 + (stretch - 1.0) * len, 1.0 - 0.5 * len);
    float lob = 0.5 + (0.25 - 0.04 - 0.5) * len, clp = 1.0 / lob;
    vec4 sum = vec4(0.0);
    float total = 0.0;
    easu_tap(sum, total, vec2(0, -1) - f, dir, len2, lob, clp, b);
    easu_tap(sum, total, vec2(1, -1) - f, dir, len2, lob, clp, c);
    easu_tap(sum, total, vec2(-1, 1) - f, dir, len2, lob, clp, I);
    easu_tap(sum, total, vec2(0, 1) - f, dir, len2, lob, clp, j);
    easu_tap(sum, total, vec2(0, 0) - f, dir, len2, lob, clp, F);
    easu_tap(sum, total, vec2(-1, 0) - f, dir, len2, lob, clp, e);
    easu_tap(sum, total, vec2(1, 1) - f, dir, len2, lob, clp, k);
    easu_tap(sum, total, vec2(2, 1) - f, dir, len2, lob, clp, l);
    easu_tap(sum, total, vec2(2, 0) - f, dir, len2, lob, clp, h);
    easu_tap(sum, total, vec2(1, 0) - f, dir, len2, lob, clp, g);
    easu_tap(sum, total, vec2(1, 2) - f, dir, len2, lob, clp, o);
    easu_tap(sum, total, vec2(0, 2) - f, dir, len2, lob, clp, n);
    return clamp(sum / total, min(min(F, g), min(j, k)), max(max(F, g), max(j, k)));
}

// Sharpness 0.2 stops below the maximum.
vec4 rcas(ivec2 p) {
    vec4 b = texel(p + ivec2(0, -1)), d = texel(p + ivec2(-1, 0)), e = texel(p);
    vec4 f = texel(p + ivec2(1, 0)), h = texel(p + ivec2(0, 1));
    vec3 lo = min(min(b.rgb, d.rgb), min(f.rgb, h.rgb)), hi = max(max(b.rgb, d.rgb), max(f.rgb, h.rgb));
    vec3 hit_min = min(lo, e.rgb) / max(4.0 * hi, 1e-5);
    vec3 hit_max = (1.0 - max(hi, e.rgb)) / min(4.0 * lo - 4.0, -1e-5);
    vec3 lobes = max(-hit_min, hit_max);
    float lobe = max(-(0.25 - 1.0 / 16.0), min(max(lobes.r, max(lobes.g, lobes.b)), 0.0)) * exp2(-0.2);
    return (lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0);
}

void main() {
    ivec2 o = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(o, dst))) return;
    vec2 p = (vec2(o) + 0.5) * vec2(src) / vec2(dst) - 0.5;
    vec4 c;
    if (mode == 0u) c = sharp_bilinear(p);
    else if (mode == 1u) c = bicubic(p);
    else if (mode == 2u) c = easu(p);
    else c = rcas(o);
    imageStore(target, o, clamp(c, 0.0, 1.0));
}
)glsl";

} // namespace

struct OutputFilter::Kernel {
    VkDevice device;
    VkPipeline pipeline{};
    explicit Kernel(Device &dev) : device(dev.logical()) {
        shaderc::CompileOptions options;
        options.SetTargetEnvironment(shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_2);
        auto shader = shaderc::Compiler().CompileGlslToSpv(kSource, shaderc_compute_shader, "output_filter", options);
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
        check(vkCreateShaderModule(device, &mod, nullptr, &ci.stage.module), "create output filter shader");
        auto result = vkCreateComputePipelines(device, dev.pipeline_cache(), 1, &ci, nullptr, &pipeline);
        vkDestroyShaderModule(device, ci.stage.module, nullptr);
        check(result, "create output filter pipeline");
    }
    ~Kernel() { vkDestroyPipeline(device, pipeline, nullptr); }
};

struct OutputFilter::Sets {
    static constexpr unsigned capacity = 32;
    VkDevice device;
    VkDescriptorPool pool{};
    unsigned used{};
    explicit Sets(VkDevice dev) : device(dev) {
        VkDescriptorPoolSize sizes[] = {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, capacity}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, capacity}};
        VkDescriptorPoolCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        ci.poolSizeCount = 2;
        ci.pPoolSizes = sizes;
        ci.maxSets = capacity;
        check(vkCreateDescriptorPool(device, &ci, nullptr, &pool), "create output filter descriptor pool");
    }
    ~Sets() { vkDestroyDescriptorPool(device, pool, nullptr); }
};

ImagePtr OutputFilter::image(VkExtent2D size, unsigned role) {
    for (auto &s : scratch) {
        if (s.role == role && s.image->extent.width == size.width && s.image->extent.height == size.height) {
            s.used = draws;
            return s.image;
        }
    }
    // Recorders hold the images they used until that work completes.
    std::erase_if(scratch, [&](const Scratch &s) { return draws - s.used > 16; });
    auto image = std::make_shared<Image>(device, size, VK_FORMAT_R8G8B8A8_UNORM, VkImageUsageFlags(VK_IMAGE_USAGE_STORAGE_BIT));
    scratch.push_back({image, role, draws});
    return image;
}

void OutputFilter::dispatch(Recorder &recorder, const ImagePtr &from, const ImagePtr &to, uint32_t mode) {
    if (!kernel) kernel = std::make_shared<Kernel>(device);
    if (!sets || sets->used == Sets::capacity) sets = std::make_shared<Sets>(device.logical());
    auto &bindings = device.descriptors();
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorSetCount = 1;
    ai.pSetLayouts = &bindings.conversion;
    ai.descriptorPool = sets->pool;
    VkDescriptorSet set;
    check(vkAllocateDescriptorSets(device.logical(), &ai, &set), "allocate output filter bindings");
    ++sets->used;
    const VkDescriptorImageInfo images[] = {{{}, from->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                            {{}, to->view, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet writes[2];
    for (uint32_t i = 0; i < 2; ++i) {
        writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[i].dstSet = set;
        writes[i].dstBinding = i ? abi::kConversionDestBinding : abi::kConversionSourceBinding;
        writes[i].descriptorType = i ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        writes[i].descriptorCount = 1;
        writes[i].pImageInfo = &images[i];
    }
    vkUpdateDescriptorSets(device.logical(), 2, writes, 0, nullptr);
    recorder.sampled(from, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
    recorder.storage_output(to);
    recorder.retain(kernel);
    recorder.retain(sets);
    auto cmd = recorder.bind_compute({});
    const struct { VkExtent2D src, dst; uint32_t mode; } push{from->extent, to->extent, mode};
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, kernel->pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bindings.compute, abi::kConversionSet, 1, &set, 0, nullptr);
    vkCmdPushConstants(cmd, bindings.compute, Bindings::stages, 0, sizeof(push), &push);
    vkCmdDispatch(cmd, (to->extent.width + 7) / 8, (to->extent.height + 7) / 8, 1);
}

void OutputFilter::draw(Recorder &recorder, const ImagePtr &from, const ImagePtr &to, VkRect2D dest, display::Filter filter) {
    using enum display::Filter;
    const auto [width, height] = dest.extent;
    const bool upscale = width >= from->extent.width && height >= from->extent.height &&
                         (width > from->extent.width || height > from->extent.height);
    if (filter == Nearest || filter == Bilinear || (filter == Fsr && !upscale) || !width || !height) {
        recorder.blit(from, to, dest, filter == Nearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
        return;
    }
    ++draws;
    auto out = image(dest.extent, 0);
    if (filter == Fsr) {
        auto edges = image(dest.extent, 1);
        dispatch(recorder, from, edges, kEasu);
        dispatch(recorder, edges, out, kRcas);
    } else {
        dispatch(recorder, from, out, filter == SharpBilinear ? kSharpBilinear : kBicubic);
    }
    recorder.blit(out, to, dest, VK_FILTER_NEAREST);
}

} // namespace gx2::vk
