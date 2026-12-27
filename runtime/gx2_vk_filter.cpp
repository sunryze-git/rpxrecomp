#include "gx2_vk_filter.h"
#include "gx2_shader_abi.h"
#include <shaderc/shaderc.hpp>
#include <algorithm>

namespace gx2::vk {
namespace {

enum Mode : uint32_t { kSharpBilinear, kBicubic, kEasu, kRcas, kFxaa, kFinish, kArea };

// Texel centers sit on integer positions. Edges clamp, as a blit does.
constexpr auto kSource = R"glsl(#version 450
#extension GL_EXT_samplerless_texture_functions : require
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 1, binding = 0) uniform texture2D source;
layout(set = 1, binding = 1, rgba8) uniform writeonly image2D target;
layout(push_constant) uniform Push { ivec2 src, dst; uint mode; float sharpening, brightness, contrast, saturation; };

vec4 texel(ivec2 p) { return texelFetch(source, clamp(p, ivec2(0), src - 1), 0); }

// Measure coverage in units of 1/dst of a source texel so adjacent pixels share exact boundaries.
vec4 area(ivec2 o) {
    ivec2 lo = o * src, hi = lo + src;
    ivec2 first = lo / dst, end = (hi - 1) / dst + 1;
    vec4 sum = vec4(0.0);
    for (int y = first.y; y < end.y; ++y) {
        float h = float(min(hi.y, (y + 1) * dst.y) - max(lo.y, y * dst.y));
        for (int x = first.x; x < end.x; ++x) {
            float w = float(min(hi.x, (x + 1) * dst.x) - max(lo.x, x * dst.x));
            sum += texelFetch(source, ivec2(x, y), 0) * (w * h);
        }
    }
    return sum / (float(src.x) * float(src.y));
}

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

// Rewrite of AMD FidelityFX Super Resolution 1.0 (EASU, then RCAS on its output).
// Upstream algorithm: Copyright (c) 2021 Advanced Micro Devices, Inc. (MIT). See THIRD_PARTY_NOTICES.md.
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

// Rewrite of NVIDIA FXAA 3.11, quality preset 39, at the picture's own size.
// Upstream algorithm: Copyright (c) 2014-2015, NVIDIA CORPORATION (BSD-3-Clause). See THIRD_PARTY_NOTICES.md.
float fxaa_luma(vec2 p) { return dot(bilinear(p).rgb, vec3(0.299, 0.587, 0.114)); }

vec4 fxaa(ivec2 p) {
    const float steps[12] = float[](1.0, 1.0, 1.0, 1.0, 1.0, 1.5, 2.0, 2.0, 2.0, 2.0, 4.0, 8.0);
    vec2 pos = vec2(p);
    float m = fxaa_luma(pos), n = fxaa_luma(pos + vec2(0, -1)), s = fxaa_luma(pos + vec2(0, 1));
    float w = fxaa_luma(pos + vec2(-1, 0)), e = fxaa_luma(pos + vec2(1, 0));
    float hi = max(max(n, s), max(w, max(e, m))), lo = min(min(n, s), min(w, min(e, m)));
    float range = hi - lo;
    if (range < max(0.0312, hi * 0.125)) return texel(p);
    float nw = fxaa_luma(pos + vec2(-1, -1)), ne = fxaa_luma(pos + vec2(1, -1));
    float sw = fxaa_luma(pos + vec2(-1, 1)), se = fxaa_luma(pos + vec2(1, 1));
    float horz = abs(nw + sw - 2.0 * w) + 2.0 * abs(n + s - 2.0 * m) + abs(ne + se - 2.0 * e);
    float vert = abs(nw + ne - 2.0 * n) + 2.0 * abs(w + e - 2.0 * m) + abs(sw + se - 2.0 * s);
    bool horizontal = horz >= vert;
    float subpix = clamp(abs((2.0 * (n + s + w + e) + nw + ne + sw + se) / 12.0 - m) / range, 0.0, 1.0);
    subpix = subpix * subpix * (3.0 - 2.0 * subpix);
    if (!horizontal) { n = w; s = e; }
    float gn = n - m, gs = s - m;
    bool pair_n = abs(gn) >= abs(gs);
    float gradient = max(abs(gn), abs(gs)) * 0.25, pair = (pair_n ? n : s) + m;
    float side = pair_n ? -1.0 : 1.0;
    vec2 along = horizontal ? vec2(1, 0) : vec2(0, 1), edge = pos + (horizontal ? vec2(0, side) : vec2(side, 0)) * 0.5;
    vec2 pn = edge - along, pp = edge + along;
    float end_n = fxaa_luma(pn) - pair * 0.5, end_p = fxaa_luma(pp) - pair * 0.5;
    bool done_n = abs(end_n) >= gradient, done_p = abs(end_p) >= gradient;
    for (int i = 1; i < 12 && !(done_n && done_p); ++i) {
        if (!done_n) { pn -= along * steps[i]; end_n = fxaa_luma(pn) - pair * 0.5; done_n = abs(end_n) >= gradient; }
        if (!done_p) { pp += along * steps[i]; end_p = fxaa_luma(pp) - pair * 0.5; done_p = abs(end_p) >= gradient; }
    }
    float dn = dot(pos - pn, along), dp = dot(pp - pos, along);
    bool below = m - pair * 0.5 < 0.0;
    bool good = (dn < dp ? end_n < 0.0 : end_p < 0.0) != below;
    float offset = max(good ? 0.5 - min(dn, dp) / (dn + dp) : 0.0, subpix * subpix * 0.75);
    return bilinear(pos + (horizontal ? vec2(0, side) : vec2(side, 0)) * offset);
}

// Rewrite of AMD FidelityFX CAS without scaling, with the diagonals and the green channel's weight for all three.
// Upstream algorithm: Copyright (c) 2017-2019, 2020 Advanced Micro Devices, Inc. (MIT). See THIRD_PARTY_NOTICES.md.
vec4 cas(ivec2 p) {
    vec4 e = texel(p);
    vec3 a = texel(p + ivec2(-1, -1)).rgb, b = texel(p + ivec2(0, -1)).rgb, c = texel(p + ivec2(1, -1)).rgb;
    vec3 d = texel(p + ivec2(-1, 0)).rgb, f = texel(p + ivec2(1, 0)).rgb;
    vec3 g = texel(p + ivec2(-1, 1)).rgb, h = texel(p + ivec2(0, 1)).rgb, i = texel(p + ivec2(1, 1)).rgb;
    vec3 lo = min(min(min(b, d), min(e.rgb, f)), h), hi = max(max(max(b, d), max(e.rgb, f)), h);
    lo += min(lo, min(min(a, c), min(g, i)));
    hi += max(hi, max(max(a, c), max(g, i)));
    float amp = sqrt(clamp(min(lo.g, 2.0 - hi.g) / max(hi.g, 1e-5), 0.0, 1.0));
    float weight = -amp / mix(8.0, 5.0, sharpening);
    return vec4(((b + d + f + h) * weight + e.rgb) / (1.0 + 4.0 * weight), e.a);
}

vec4 finish(ivec2 p) {
    vec4 c = sharpening > 0.0 ? cas(p) : texel(p);
    vec3 rgb = clamp(c.rgb, 0.0, 1.0);
    if (brightness != 1.0) rgb = pow(rgb, vec3(1.0 / brightness));
    if (contrast != 1.0) rgb = (rgb - 0.5) * contrast + 0.5;
    if (saturation != 1.0) rgb = mix(vec3(dot(rgb, vec3(0.2126, 0.7152, 0.0722))), rgb, saturation);
    return vec4(rgb, c.a);
}

void main() {
    ivec2 o = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(o, dst))) return;
    vec2 p = (vec2(o) + 0.5) * vec2(src) / vec2(dst) - 0.5;
    vec4 c;
    if (mode == 0u) c = sharp_bilinear(p);
    else if (mode == 1u) c = bicubic(p);
    else if (mode == 2u) c = easu(p);
    else if (mode == 3u) c = rcas(o);
    else if (mode == 4u) c = fxaa(o);
    else if (mode == 5u) c = finish(o);
    else c = area(o);
    imageStore(target, o, clamp(c, 0.0, 1.0));
}
)glsl";

// The composed SDR picture in nits, then PQ in BT.2020 or scRGB (1.0 is 80 nits, BT.709 primaries).
constexpr auto kHdrSource = R"glsl(#version 450
#extension GL_EXT_samplerless_texture_functions : require
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 1, binding = 0) uniform texture2D source;
layout(set = 1, binding = 1, rgba16f) uniform writeonly image2D target;
layout(push_constant) uniform Push { ivec2 size; uint pq; float paper_white, highlights; };

void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(p, size))) return;
    vec3 c = texelFetch(source, p, 0).rgb;
    vec3 rgb = mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), greaterThan(c, vec3(0.04045)));
    // Mid gray gains under 1% at full strength, SDR white 1 + highlights.
    rgb *= 1.0 + highlights * pow(dot(rgb, vec3(0.2126, 0.7152, 0.0722)), 4.0);
    vec3 nits = rgb * paper_white;
    if (pq != 0u) {
        const mat3 bt2020 = mat3(0.627404, 0.069097, 0.016391, 0.329283, 0.919540, 0.088013, 0.043313, 0.011362, 0.895595);
        vec3 y = pow(clamp(bt2020 * nits / 10000.0, 0.0, 1.0), vec3(0.1593017578125));
        rgb = pow((0.8359375 + 18.8515625 * y) / (1.0 + 18.6875 * y), vec3(78.84375));
    } else {
        rgb = nits / 80.0;
    }
    imageStore(target, p, vec4(rgb, 1.0));
}
)glsl";

} // namespace

struct OutputFilter::Kernel {
    VkDevice device;
    VkPipeline pipeline{};
    Kernel(Device &dev, const char *source) : device(dev.logical()) {
        shaderc::CompileOptions options;
        options.SetTargetEnvironment(shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_2);
        auto shader = shaderc::Compiler().CompileGlslToSpv(source, shaderc_compute_shader, "output_filter", options);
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

ImagePtr OutputFilter::image(VkExtent2D size, unsigned role, VkFormat format) {
    for (auto &s : scratch) {
        if (s.role == role && s.image->extent.width == size.width && s.image->extent.height == size.height &&
            s.image->format == format) {
            s.used = draws;
            return s.image;
        }
    }
    // Recorders hold the images they used until that work completes.
    std::erase_if(scratch, [&](const Scratch &s) { return draws - s.used > 16; });
    auto image = std::make_shared<Image>(device, size, format, VkImageUsageFlags(VK_IMAGE_USAGE_STORAGE_BIT));
    scratch.push_back({image, role, draws});
    return image;
}

void OutputFilter::dispatch(Recorder &recorder, const ImagePtr &from, const ImagePtr &to, uint32_t mode,
                            const display::Picture &picture) {
    if (!kernel) kernel = std::make_shared<Kernel>(device, kSource);
    const struct {
        VkExtent2D src, dst;
        uint32_t mode;
        float sharpening, brightness, contrast, saturation;
    } push{from->extent, to->extent, mode, picture.sharpening, picture.brightness, picture.contrast, picture.saturation};
    run(recorder, from, to, kernel, &push, sizeof(push));
}

void OutputFilter::run(Recorder &recorder, const ImagePtr &from, const ImagePtr &to, const std::shared_ptr<Kernel> &program,
                       const void *push, uint32_t size) {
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
    recorder.retain(program);
    recorder.retain(sets);
    auto cmd = recorder.bind_compute({});
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, program->pipeline);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bindings.compute, abi::kConversionSet, 1, &set, 0, nullptr);
    vkCmdPushConstants(cmd, bindings.compute, Bindings::stages, 0, size, push);
    vkCmdDispatch(cmd, (to->extent.width + 7) / 8, (to->extent.height + 7) / 8, 1);
}

void OutputFilter::draw(Recorder &recorder, const ImagePtr &from, const ImagePtr &to, VkRect2D dest, display::Filter filter,
                        const display::Picture &picture, bool supersampled) {
    using enum display::Filter;
    const auto [width, height] = dest.extent;
    const bool upscale = width >= from->extent.width && height >= from->extent.height &&
                         (width > from->extent.width || height > from->extent.height);
    // A linear blit already averages a 2x2 footprint exactly.
    const auto [w, h] = from->extent;
    const bool area = supersampled && filter == Bilinear && width <= w && height <= h &&
                      (width < w || height < h) && (w != 2 * width || h != 2 * height);
    const bool blits = filter == Nearest || (filter == Bilinear && !area) || (filter == Fsr && !upscale);
    const bool smooths = picture.antialias != display::Antialias::Off, finishes = picture.finishes();
    const VkFilter blit_filter = filter == Nearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
    if ((blits && !smooths && !finishes) || !width || !height) {
        recorder.blit(from, to, dest, blit_filter);
        return;
    }
    ++draws;
    auto source = from;
    if (smooths) {
        source = image(from->extent, 2);
        dispatch(recorder, from, source, kFxaa);
    }
    if (blits && !finishes) {
        recorder.blit(source, to, dest, blit_filter);
        return;
    }
    auto out = image(dest.extent, 0);
    if (blits) {
        recorder.blit(source, out, {{}, dest.extent}, blit_filter);
    } else if (area) {
        // Bound the work per invocation when the window is very small.
        while (source->extent.width > 4 * width || source->extent.height > 4 * height) {
            auto half = image({std::max(width, source->extent.width / 2),
                               std::max(height, source->extent.height / 2)}, 5);
            dispatch(recorder, source, half, kArea);
            source = half;
        }
        dispatch(recorder, source, out, kArea);
    } else if (filter == Fsr) {
        auto edges = image(dest.extent, 1);
        dispatch(recorder, source, edges, kEasu);
        dispatch(recorder, edges, out, kRcas);
    } else {
        dispatch(recorder, source, out, filter == SharpBilinear ? kSharpBilinear : kBicubic);
    }
    if (finishes) {
        auto finished = image(dest.extent, 3);
        dispatch(recorder, out, finished, kFinish, picture);
        out = finished;
    }
    recorder.blit(out, to, dest, VK_FILTER_NEAREST);
}

void OutputFilter::encode_hdr(Recorder &recorder, const ImagePtr &from, const ImagePtr &to, const HdrOutput &hdr) {
    if (!hdr_kernel) hdr_kernel = std::make_shared<Kernel>(device, kHdrSource);
    ++draws;
    auto out = image(from->extent, 4, VK_FORMAT_R16G16B16A16_SFLOAT);
    const struct {
        VkExtent2D size;
        uint32_t pq;
        float paper_white, highlights;
    } push{from->extent, hdr.pq, hdr.paper_white, hdr.highlights};
    run(recorder, from, out, hdr_kernel, &push, sizeof(push));
    recorder.blit(out, to, {{}, to->extent}, VK_FILTER_NEAREST);
}

} // namespace gx2::vk
