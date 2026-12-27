// Vulkan 1.3 / SPIR-V 1.5 shader compilation, compute conversion kernels, and GPL stage keys.
#include "gx2_shader.h"
#include "gx2_shader_spv.h"
#include "latte_formats.h"
#include <shaderc/shaderc.hpp>
#include <vulkan/vulkan.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace gx2 {
namespace {

std::vector<uint32_t> compile_glsl_to_spv(const std::string &glsl, shaderc_shader_kind kind,
                                          const char *label, const abi::StageCompileOptions &opts,
                                          std::string &error) {
    if (glsl.empty()) return {};
    thread_local shaderc::Compiler compiler;
    shaderc::CompileOptions options;
    options.SetTargetEnvironment(shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
    options.SetTargetSpirv(shaderc_spirv_version_1_5);
    switch (opts.opt_level) {
    case abi::ShaderOptLevel::Performance:
        options.SetOptimizationLevel(shaderc_optimization_level_performance);
        break;
    case abi::ShaderOptLevel::Size:
        options.SetOptimizationLevel(shaderc_optimization_level_size);
        break;
    default:
        options.SetOptimizationLevel(shaderc_optimization_level_zero);
        break;
    }
    if (opts.fast_math) options.AddMacroDefinition("RECOMP_FAST_MATH");
    if (opts.exact_muladd) options.AddMacroDefinition("RECOMP_EXACT_MULADD");
    if (opts.quad_derivatives) options.AddMacroDefinition("RECOMP_QUAD_DERIVATIVES");
    if (opts.minor_axis) options.AddMacroDefinition("RECOMP_MINOR_AXIS");
    auto result = compiler.CompileGlslToSpv(glsl, kind, label, options);
    if (result.GetCompilationStatus() != shaderc_compilation_status_success) {
        error = result.GetErrorMessage();
        return {};
    }
    return {result.cbegin(), result.cend()};
}

std::vector<uint32_t> compile_glsl_to_spv(const std::string &glsl, shaderc_shader_kind kind,
                                          const char *label, std::string &error) {
    return compile_glsl_to_spv(glsl, kind, label, abi::StageCompileOptions{}, error);
}

const char *conv_src_type(const abi::ViewClass &vc) {
    if (vc.dim == abi::ViewDim::D2Array) {
        if (vc.msaa) return vc.numeric == abi::NumericClass::SInt ? "itexture2DMSArray"
                          : vc.numeric == abi::NumericClass::UInt ? "utexture2DMSArray" : "texture2DMSArray";
        return vc.numeric == abi::NumericClass::SInt ? "itexture2DArray"
             : vc.numeric == abi::NumericClass::UInt ? "utexture2DArray" : "texture2DArray";
    }
    if (vc.dim == abi::ViewDim::D3) {
        return vc.numeric == abi::NumericClass::SInt ? "itexture3D"
             : vc.numeric == abi::NumericClass::UInt ? "utexture3D" : "texture3D";
    }
    if (vc.msaa) {
        return vc.numeric == abi::NumericClass::SInt ? "itexture2DMS"
             : vc.numeric == abi::NumericClass::UInt ? "utexture2DMS" : "texture2DMS";
    }
    return vc.numeric == abi::NumericClass::SInt ? "itexture2D"
         : vc.numeric == abi::NumericClass::UInt ? "utexture2D" : "texture2D";
}

std::string conv_texel_fetch_expr(const abi::ViewClass &vc, const char *sample_expr) {
    if (vc.dim == abi::ViewDim::D2Array || vc.dim == abi::ViewDim::D3) {
        return vc.msaa
            ? std::string("texelFetch(uConvSrc, ivec3(coord, int(job.depth_or_slice)), ") + sample_expr + ")"
            : std::string("texelFetch(uConvSrc, ivec3(coord, int(job.depth_or_slice)), 0)");
    }
    return vc.msaa
        ? std::string("texelFetch(uConvSrc, coord, ") + sample_expr + ")"
        : std::string("texelFetch(uConvSrc, coord, 0)");
}

struct StorageFmtInfo {
    bool valid;
    uint32_t vk_format;
    const char *glsl_layout;
    const char *image_prefix;
    abi::NumericClass numeric;
};

StorageFmtInfo resolve_storage_format(uint32_t vk_format) {
    switch (vk_format) {
    case 0:
    case VK_FORMAT_R8G8B8A8_UNORM:
        return {true, VK_FORMAT_R8G8B8A8_UNORM, "rgba8", "", abi::NumericClass::Float};
    case VK_FORMAT_R8G8B8A8_SNORM:
        return {true, VK_FORMAT_R8G8B8A8_SNORM, "rgba8_snorm", "", abi::NumericClass::Float};
    case VK_FORMAT_R8G8B8A8_UINT:
        return {true, VK_FORMAT_R8G8B8A8_UINT, "rgba8ui", "u", abi::NumericClass::UInt};
    case VK_FORMAT_R8G8B8A8_SINT:
        return {true, VK_FORMAT_R8G8B8A8_SINT, "rgba8i", "i", abi::NumericClass::SInt};
    case VK_FORMAT_R16G16B16A16_UNORM:
        return {true, VK_FORMAT_R16G16B16A16_UNORM, "rgba16", "", abi::NumericClass::Float};
    case VK_FORMAT_R16G16B16A16_SNORM:
        return {true, VK_FORMAT_R16G16B16A16_SNORM, "rgba16_snorm", "", abi::NumericClass::Float};
    case VK_FORMAT_R16G16B16A16_SFLOAT:
        return {true, VK_FORMAT_R16G16B16A16_SFLOAT, "rgba16f", "", abi::NumericClass::Float};
    case VK_FORMAT_R16G16B16A16_UINT:
        return {true, VK_FORMAT_R16G16B16A16_UINT, "rgba16ui", "u", abi::NumericClass::UInt};
    case VK_FORMAT_R16G16B16A16_SINT:
        return {true, VK_FORMAT_R16G16B16A16_SINT, "rgba16i", "i", abi::NumericClass::SInt};
    case VK_FORMAT_R32G32B32A32_SFLOAT:
        return {true, VK_FORMAT_R32G32B32A32_SFLOAT, "rgba32f", "", abi::NumericClass::Float};
    case VK_FORMAT_R32G32B32A32_UINT:
        return {true, VK_FORMAT_R32G32B32A32_UINT, "rgba32ui", "u", abi::NumericClass::UInt};
    case VK_FORMAT_R32G32B32A32_SINT:
        return {true, VK_FORMAT_R32G32B32A32_SINT, "rgba32i", "i", abi::NumericClass::SInt};
    case VK_FORMAT_R32G32_SFLOAT:
        return {true, VK_FORMAT_R32G32_SFLOAT, "rg32f", "", abi::NumericClass::Float};
    case VK_FORMAT_R32G32_UINT:
        return {true, VK_FORMAT_R32G32_UINT, "rg32ui", "u", abi::NumericClass::UInt};
    case VK_FORMAT_R32G32_SINT:
        return {true, VK_FORMAT_R32G32_SINT, "rg32i", "i", abi::NumericClass::SInt};
    case VK_FORMAT_R16G16_SFLOAT:
        return {true, VK_FORMAT_R16G16_SFLOAT, "rg16f", "", abi::NumericClass::Float};
    case VK_FORMAT_R16G16_UINT:
        return {true, VK_FORMAT_R16G16_UINT, "rg16ui", "u", abi::NumericClass::UInt};
    case VK_FORMAT_R16G16_SINT:
        return {true, VK_FORMAT_R16G16_SINT, "rg16i", "i", abi::NumericClass::SInt};
    case VK_FORMAT_R32_SFLOAT:
        return {true, VK_FORMAT_R32_SFLOAT, "r32f", "", abi::NumericClass::Float};
    case VK_FORMAT_R32_UINT:
        return {true, VK_FORMAT_R32_UINT, "r32ui", "u", abi::NumericClass::UInt};
    case VK_FORMAT_R32_SINT:
        return {true, VK_FORMAT_R32_SINT, "r32i", "i", abi::NumericClass::SInt};
    case VK_FORMAT_R16_SFLOAT:
        return {true, VK_FORMAT_R16_SFLOAT, "r16f", "", abi::NumericClass::Float};
    case VK_FORMAT_R16_UINT:
        return {true, VK_FORMAT_R16_UINT, "r16ui", "u", abi::NumericClass::UInt};
    case VK_FORMAT_R16_SINT:
        return {true, VK_FORMAT_R16_SINT, "r16i", "i", abi::NumericClass::SInt};
    case VK_FORMAT_R8_UNORM:
        return {true, VK_FORMAT_R8_UNORM, "r8", "", abi::NumericClass::Float};
    case VK_FORMAT_R8_UINT:
        return {true, VK_FORMAT_R8_UINT, "r8ui", "u", abi::NumericClass::UInt};
    case VK_FORMAT_R8_SINT:
        return {true, VK_FORMAT_R8_SINT, "r8i", "i", abi::NumericClass::SInt};
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        return {true, VK_FORMAT_A2B10G10R10_UNORM_PACK32, "rgb10_a2", "", abi::NumericClass::Float};
    case VK_FORMAT_A2B10G10R10_UINT_PACK32:
        return {true, VK_FORMAT_A2B10G10R10_UINT_PACK32, "rgb10_a2ui", "u", abi::NumericClass::UInt};
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
        return {true, VK_FORMAT_B10G11R11_UFLOAT_PACK32, "r11f_g11f_b10f", "", abi::NumericClass::Float};
    default:
        return {false, vk_format, "", "", abi::NumericClass::Float};
    }
}

std::string abi_glsl_prefix(bool samplerless_and_nonuniform) {
    std::string out = "#version 450 core\n"
                      "#extension GL_EXT_buffer_reference : require\n"
                      "#extension GL_EXT_buffer_reference2 : require\n"
                      "#extension GL_EXT_buffer_reference_uvec2 : require\n";
    if (samplerless_and_nonuniform) {
        out += "#extension GL_EXT_nonuniform_qualifier : require\n"
               "#extension GL_EXT_samplerless_texture_functions : require\n";
    }
    out += "layout(push_constant, std430) uniform Push {\n"
           "    uvec2 vertex_stage;\n"
           "    uvec2 fragment_stage;\n"
           "    uvec2 compute_stage;\n"
           "    uvec2 fetch_records;\n"
           "    uvec2 job_records;\n"
           "    uint fetch_record_count;\n"
           "    int base_vertex;\n"
           "    uint start_instance;\n"
           "    uint copy_image_slot;\n"
           "    uint reserved1;\n"
           "    uint reserved2;\n"
           "} push;\n"
           "layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer WordInSpan {\n"
           "    uint words[];\n"
           "};\n"
           "layout(buffer_reference, std430, buffer_reference_align = 4) buffer WordRWSpan {\n"
           "    uint words[];\n"
           "};\n";
    return out;
}

std::string conversion_job_header() {
    return abi_glsl_prefix(true) +
           "layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer ConversionJobBuf {\n"
           "    uint kernel_id;\n"
           "    uint version;\n"
           "    uint width;\n"
           "    uint height;\n"
           "    uint depth_or_slice;\n"
           "    uint src_format;\n"
           "    uint dst_format;\n"
           "    uint flags;\n"
           "    uint src_pitch;\n"
           "    uint dst_pitch;\n"
           "    uint tile_mode;\n"
           "    uint swizzle;\n"
           "    uint padded_height;\n"
           "    uint tiled_slice_stride;\n"
           "    uint src_byte_size;\n"
           "    uint dst_byte_size;\n"
           "    uvec2 src_bda;\n"
           "    uvec2 dst_bda;\n"
           "};\n"
           "bool has_bda(uvec2 addr) { return (addr.x | addr.y) != 0u; }\n";
}

// Guest element addressing shared by the texel kernels, as gx2_surface.cpp's read_level lays
// elements out. micro_tile_coord inverts micro_tile_index for 8 and 16-bit elements.
std::string tiling_glsl() {
    return "uint micro_tile_index(uint x, uint y, uint bpp, bool depth_order) {\n"
           "    uint x0 = x & 1u, x1 = (x >> 1u) & 1u, x2 = (x >> 2u) & 1u;\n"
           "    uint y0 = y & 1u, y1 = (y >> 1u) & 1u, y2 = (y >> 2u) & 1u;\n"
           "    if (depth_order) return x0 | (y0 << 1u) | (x1 << 2u) | (y1 << 3u) | (x2 << 4u) | (y2 << 5u);\n"
           "    if (bpp == 8u) return x0 | (x1 << 1u) | (x2 << 2u) | (y1 << 3u) | (y0 << 4u) | (y2 << 5u);\n"
           "    if (bpp == 16u) return x0 | (x1 << 1u) | (x2 << 2u) | (y0 << 3u) | (y1 << 4u) | (y2 << 5u);\n"
           "    if (bpp == 64u) return x0 | (y0 << 1u) | (x1 << 2u) | (x2 << 3u) | (y1 << 4u) | (y2 << 5u);\n"
           "    if (bpp == 128u) return y0 | (x0 << 1u) | (x1 << 2u) | (x2 << 3u) | (y1 << 4u) | (y2 << 5u);\n"
           "    return x0 | (x1 << 1u) | (y0 << 2u) | (x2 << 3u) | (y1 << 4u) | (y2 << 5u);\n"
           "}\n"
           "uvec2 micro_tile_coord(uint e, uint bpp, bool depth_order) {\n"
           "    if (depth_order) return uvec2((e & 1u) | ((e >> 1u) & 2u) | ((e >> 2u) & 4u),\n"
           "                                  ((e >> 1u) & 1u) | ((e >> 2u) & 2u) | ((e >> 3u) & 4u));\n"
           "    if (bpp == 8u) return uvec2(e & 7u, ((e >> 4u) & 1u) | ((e >> 2u) & 2u) | ((e >> 3u) & 4u));\n"
           "    return uvec2(e & 7u, e >> 3u);\n"
           "}\n"
           "uint tiled_byte_offset(uint x, uint y, uint slice, uint pitch, uint slice_bytes, uint bpp, uint tile_mode, uint swizzle, bool depth_order) {\n"
           "    uint bpe = bpp >> 3u;\n"
           "    if (tile_mode <= 1u || tile_mode == 16u) return slice * slice_bytes + (y * pitch + x) * bpe;\n"
           "    uint elem = micro_tile_index(x, y, bpp, depth_order);\n"
           "    uint within = elem * bpe;\n"
           // slice_group in gx2_surface.cpp: the slices of a thick tile that lie together, and the first of them.
           "    uint thick = (tile_mode == 3u || tile_mode == 7u || tile_mode == 11u || tile_mode == 13u || tile_mode == 15u) ? 4u : 1u;\n"
           "    uint group = (tile_mode == 7u && bpp == 128u) ? 2u : thick;\n"
           "    uint split = (slice % thick) / group;\n"
           "    uint slice_offset = (slice / thick + split) * group * slice_bytes;\n"
           "    uint micro_bytes = 64u * bpe;\n"
           "    within += (slice % group) * micro_bytes;\n"
           "    if (tile_mode == 2u || tile_mode == 3u) {\n"
           "        uint tx = x >> 3u, ty = y >> 3u, tiles_x = pitch >> 3u;\n"
           "        return slice_offset + (ty * tiles_x + tx) * micro_bytes * group + within;\n"
           "    }\n"
           "    uint pipe = ((y >> 3u) ^ (x >> 3u)) & 1u;\n"
           "    uint bank = (((y >> 5u) ^ (x >> 3u)) & 1u) | ((((y >> 4u) ^ (x >> 4u)) & 1u) << 1u);\n"
           "    uint p_swz = (swizzle >> 8u) & 1u, b_swz = (swizzle >> 9u) & 3u;\n"
           "    uint rotation = tile_mode >= 12u ? 1u : 2u;\n"
           "    uint bp = ((pipe + 2u * bank) ^ (p_swz + 2u * b_swz + slice / thick * rotation) ^ (split * 6u)) & 7u;\n"
           "    uint ratio = (tile_mode == 5u || tile_mode == 9u) ? 2u : (tile_mode == 6u || tile_mode == 10u) ? 4u : 1u;\n"
           "    uint macro_w = 32u / ratio, macro_h = 16u * ratio;\n"
           "    uint mx = x / macro_w, my = y / macro_h, macros_x = pitch / macro_w;\n"
           "    if ((tile_mode >= 8u && tile_mode <= 11u) || tile_mode == 14u || tile_mode == 15u) {\n"
           "        uint swap_width = min(4096u, 8192u / ratio / thick) / bpp;\n"
           "        while (swap_width >= 2u * pitch && swap_width > 1u) swap_width >>= 1u;\n"
           "        bp ^= uvec4(0u, 1u, 3u, 2u)[(macro_w * mx / swap_width) & 3u] << 1u;\n"
           "    }\n"
           "    uint tile_bytes = macro_w * macro_h * bpe * group;\n"
           "    uint tile_offset = (my * macros_x + mx) * tile_bytes;\n"
           "    uint total = within + ((tile_offset + slice_offset) >> 3u);\n"
           "    return (total & 0xFFu) | (bp << 8u) | ((total & ~0xFFu) << 3u);\n"
           "}\n";
}

// Depth conversions rounded and divided exactly like the CPU reference. unorm is gx2_vk_scale.cpp's
// lround(double(z) * (range - 1)); ratio is the float quotient a / b of the CPU's z / 16777215.f.
const char *depth_rounding_glsl() {
    return "uint unorm(float z, float range) {\n"
           "    z = clamp(z, 0.0, 1.0);\n"
           "    precise float scaled = z * range;\n"
           "    uint v = uint(scaled);\n"
           "    precise float f = fract(scaled);\n"
           "    if (f - 0.5 >= z) return v + 1u;\n"
           "    if (z - 0.5 > f) return v - 1u;\n"
           "    return v;\n"
           "}\n"
           "float ratio(uint a, uint b) {\n"
           "    if (a == 0u) return 0.0;\n"
           "    if (a >= b) return 1.0;\n"
           "    uint r = a, e = 0u;\n"
           "    while (r < b) { r <<= 1u; ++e; }\n"
           "    uint q = 0u;\n"
           "    for (uint i = 0u; i < 25u; ++i) {\n"
           "        q <<= 1u;\n"
           "        if (r >= b) { r -= b; q |= 1u; }\n"
           "        r <<= 1u;\n"
           "    }\n"
           "    uint mant = q >> 1u;\n"
           "    if ((q & 1u) != 0u && (r != 0u || (mant & 1u) != 0u)) ++mant;\n"
           "    if (mant == 0x1000000u) { mant = 0x800000u; --e; }\n"
           "    return uintBitsToFloat(((127u - e) << 23u) | (mant & 0x7FFFFFu));\n"
           "}\n";
}

uint32_t sanitize_stream_mask(uint32_t mask, const std::array<uint32_t, 4> &stride) {
    uint32_t effective = mask & 0xFu;
    for (uint32_t i = 0; i < 4; ++i) {
        if (stride[i] == 0u) effective &= ~(1u << i);
    }
    return effective;
}

void populate_stream_capture_recipe(abi::KernelRecipe &recipe, uint32_t shader_stream_mask,
                                    uint32_t vertex_count, uint32_t input_words_per_vertex,
                                    const StreamCaptureTarget *target) {
    recipe.abi_version = abi::kShaderAbiVersion;
    recipe.kernel_id = abi::KernelId::StreamCapture;
    recipe.record_version = abi::kStreamCaptureJobVersion;
    recipe.record_size = sizeof(abi::StreamCaptureJobRecord);
    recipe.workgroup_size = {64u, 1u, 1u};
    recipe.group_count = {(vertex_count + 63u) / 64u, 1u, 1u};
    recipe.buffer_ranges.clear();
    recipe.publication_ranges.clear();

    if (vertex_count > 0 && input_words_per_vertex > 0) {
        uint64_t input_bytes = uint64_t(vertex_count) * input_words_per_vertex * 4ull;
        recipe.buffer_ranges.push_back({0u, 0ull, input_bytes, false});
    }

    if (!target) {
        recipe.active_stream_mask = shader_stream_mask & 0xFu;
        return;
    }

    uint32_t effective_mask = sanitize_stream_mask(shader_stream_mask & target->active_mask, target->stride);
    recipe.active_stream_mask = effective_mask;

    if (vertex_count == 0) return;
    for (uint32_t i = 0; i < 4; ++i) {
        if (!(effective_mask & (1u << i))) continue;
        uint64_t words = uint64_t(vertex_count) * target->stride[i];
        if (words == 0) continue;
        uint64_t off_bytes = uint64_t(target->start[i]) * 4ull;
        uint64_t len_bytes = words * 4ull;
        recipe.buffer_ranges.push_back({1u, off_bytes, len_bytes, true});

        abi::KernelPublicationRange pub{};
        pub.stream_index = i;
        pub.buffer_slot = 1u;
        pub.capture_offset_bytes = off_bytes;
        pub.size_bytes = len_bytes;
        pub.guest_address = target->guest_address[i]
            ? target->guest_address[i] + target->written_words[i] * 4ull
            : 0ull;
        pub.cursor_offset_words = target->written_words[i];
        pub.cursor_delta_words = words;
        pub.invalidate_textures = (target->guest_address[i] != 0ull);
        recipe.publication_ranges.push_back(pub);
    }
}

bool init_conversion_recipe(abi::KernelRecipe &recipe, abi::KernelId id, const abi::ViewClass &src_class,
                            uint32_t dst_vk_format, StorageFmtInfo &dst_fmt_out) {
    recipe.abi_version = abi::kShaderAbiVersion;
    recipe.kernel_id = id;
    recipe.record_version = abi::kConversionJobVersion;
    recipe.record_size = sizeof(abi::ConversionJobRecord);
    recipe.workgroup_size = {8u, 8u, 1u};
    recipe.set1_bindings = {};
    recipe.buffer_ranges.clear();

    if (id == abi::KernelId::StreamCapture) {
        recipe.error = "use translate_stream_capture_kernel for StreamCapture";
        return false;
    }

    dst_fmt_out = resolve_storage_format(dst_vk_format);
    if ((id == abi::KernelId::ColorConvert || id == abi::KernelId::BcDecode) && !dst_fmt_out.valid) {
        recipe.error = "unsupported storage format for conversion kernel";
        return false;
    }

    if (id == abi::KernelId::ColorConvert) {
        if (!src_class.is_valid() || src_class.dim == abi::ViewDim::Cube || src_class.dim == abi::ViewDim::CubeArray) {
            recipe.error = "invalid source ViewClass for ColorConvert";
            return false;
        }
        recipe.set1_bindings[0] = {abi::kConversionSourceBinding, true, false, src_class, 0u};
        recipe.set1_bindings[1] = {abi::kConversionDestBinding, true, true,
                                    {abi::ViewDim::D2, dst_fmt_out.numeric, abi::ViewAspect::Color, false},
                                    dst_fmt_out.vk_format};
    } else if (id == abi::KernelId::BcDecode) {
        recipe.set1_bindings[1] = {abi::kConversionDestBinding, true, true,
                                    {abi::ViewDim::D2, dst_fmt_out.numeric, abi::ViewAspect::Color, false},
                                    dst_fmt_out.vk_format};
    } else if (id == abi::KernelId::DepthStencilConvert) {
        abi::ViewClass vc = src_class;
        if (vc.aspect == abi::ViewAspect::Stencil) {
            vc.numeric = abi::NumericClass::UInt;
        } else {
            vc.aspect = abi::ViewAspect::Depth;
            vc.numeric = abi::NumericClass::Float;
        }
        if (!vc.is_valid() || vc.dim == abi::ViewDim::Cube || vc.dim == abi::ViewDim::CubeArray) {
            recipe.error = "invalid source ViewClass for DepthStencilConvert";
            return false;
        }
        recipe.set1_bindings[0] = {abi::kConversionSourceBinding, true, false, vc, 0u};
    } else if (id != abi::KernelId::DetileToLinear && id != abi::KernelId::TileFromLinear) {
        recipe.error = "unsupported conversion kernel ID";
        return false;
    }
    return true;
}

} // namespace

namespace {

abi::SpirvEmitter resolve_emitter(const abi::StageCompileOptions &options, bool has_snapshot) {
    if (options.emitter == abi::SpirvEmitter::Direct) return abi::SpirvEmitter::Direct;
    if (has_snapshot) {
        if (const char *env = std::getenv("RECOMP_SHADER_EMITTER")) {
            if (std::strcmp(env, "direct") == 0) return abi::SpirvEmitter::Direct;
        }
    }
    return abi::SpirvEmitter::Shaderc;
}

} // namespace

void compile_stage(TranslatedVs &stage, const abi::StageCompileOptions &options) {
    if (!stage.error.empty()) return;
    stage.compile_options = options;
    stage.compile_options.emitter = resolve_emitter(options, stage.source_snapshot != nullptr);
    if (stage.compile_options.emitter == abi::SpirvEmitter::Direct) {
        if (!stage.source_snapshot) {
            stage.error = "missing StageSourceSnapshot for Direct SPIR-V emission";
            return;
        }
        stage.spirv = detail::emit_stage_spirv_direct(*stage.source_snapshot, &stage.reflection, nullptr, nullptr,
                                                      stage.error, stage.compile_options);
    } else {
        if (stage.glsl.empty()) {
            stage.error = "empty VS GLSL";
            return;
        }
        stage.spirv = compile_glsl_to_spv(stage.glsl, shaderc_vertex_shader, "GX2_VS", options, stage.error);
    }
    if (!stage.spirv.empty()) {
        stage.spirv_hash = hash_spirv_words(stage.spirv);
        stage.has_spirv_hash = true;
    }
}

void compile_stage(TranslatedPs &stage, const abi::StageCompileOptions &options) {
    if (!stage.error.empty()) return;
    stage.compile_options = options;
    stage.compile_options.emitter = resolve_emitter(options, stage.source_snapshot != nullptr);
    if (stage.compile_options.emitter == abi::SpirvEmitter::Direct) {
        if (!stage.source_snapshot) {
            stage.error = "missing StageSourceSnapshot for Direct SPIR-V emission";
            return;
        }
        stage.spirv = detail::emit_stage_spirv_direct(*stage.source_snapshot, nullptr, &stage.reflection, nullptr, stage.error,
                                                      stage.compile_options);
    } else {
        if (stage.glsl.empty()) {
            stage.error = "empty PS GLSL";
            return;
        }
        stage.spirv = compile_glsl_to_spv(stage.glsl, shaderc_fragment_shader, "GX2_PS", options, stage.error);
    }
    if (!stage.spirv.empty()) {
        stage.spirv_hash = hash_spirv_words(stage.spirv);
        stage.has_spirv_hash = true;
    }
}

void compile_stage(StreamCaptureKernel &kernel, const abi::StageCompileOptions &options) {
    if (!kernel.recipe.error.empty()) return;
    kernel.compile_options = options;
    kernel.compile_options.emitter = resolve_emitter(options, kernel.source_snapshot != nullptr);
    if (kernel.compile_options.emitter == abi::SpirvEmitter::Direct) {
        if (!kernel.source_snapshot) {
            kernel.recipe.error = "missing StageSourceSnapshot for Direct SPIR-V emission";
            return;
        }
        kernel.recipe.spirv = detail::emit_stage_spirv_direct(*kernel.source_snapshot, nullptr, nullptr, &kernel, kernel.recipe.error,
                                                              options);
        return;
    }
    if (kernel.glsl.empty()) {
        kernel.recipe.error = "empty stream capture GLSL";
        return;
    }
    kernel.recipe.spirv = compile_glsl_to_spv(kernel.glsl, shaderc_compute_shader, "GX2_STREAM_CS", options, kernel.recipe.error);
}

TranslatedVs translate_vs(const VsTranslateInput &input, const abi::StageCompileOptions &options) {
    TranslatedVs out = translate_vs_glsl(input);
    if (!out.error.empty()) return out;
    compile_stage(out, options);
    return out;
}

TranslatedPs translate_ps(const PsTranslateInput &input, const abi::StageCompileOptions &options) {
    TranslatedPs out = translate_ps_glsl(input);
    if (!out.error.empty()) return out;
    compile_stage(out, options);
    return out;
}

StreamCaptureKernel translate_stream_capture_program(const VsTranslateInput &input, uint32_t vertex_count,
                                                     uint32_t input_words_per_vertex,
                                                     const StreamCaptureTarget *target) {
    StreamCaptureKernel out = translate_stream_capture_glsl(input);
    if (!out.recipe.error.empty()) return out;
    populate_stream_capture_recipe(out.recipe, out.recipe.active_stream_mask, vertex_count, input_words_per_vertex, target);
    compile_stage(out);
    return out;
}

abi::KernelRecipe translate_stream_capture_kernel(const VsTranslateInput &input, uint32_t vertex_count,
                                                  uint32_t input_words_per_vertex,
                                                  const StreamCaptureTarget *target) {
    return translate_stream_capture_program(input, vertex_count, input_words_per_vertex, target).recipe;
}

StreamCapturePlan plan_stream_capture(uint32_t shader_stream_mask, uint64_t vertex_count,
                                      uint32_t per_primitive,
                                      const std::array<uint32_t, 4> &buffer_size_bytes,
                                      const std::array<uint32_t, 4> &buffer_stride_words,
                                      const std::array<uint32_t, 4> &already_written_words,
                                      uint32_t host_only_mask) {
    StreamCapturePlan plan{};
    uint32_t arity = std::max(1u, per_primitive);
    uint64_t needed = vertex_count / arity;
    plan.primitives_needed = needed > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(needed);
    uint64_t limit = vertex_count;
    uint64_t stride_sum = 0;
    for (uint32_t i = 0; i < 4u; ++i) {
        if (!(shader_stream_mask & (1u << i)) || !buffer_stride_words[i]) continue;
        plan.active_mask |= 1u << i;
        plan.stride[i] = buffer_stride_words[i];
        stride_sum += buffer_stride_words[i];
        if (host_only_mask & (1u << i)) {
            uint64_t cap = buffer_size_bytes[i] / 4u;
            limit = std::min<uint64_t>(limit, cap / buffer_stride_words[i]);
        } else {
            uint32_t cap = buffer_size_bytes[i] / 4u;
            uint32_t used = std::min(cap, already_written_words[i]);
            limit = std::min<uint64_t>(limit, (cap - used) / buffer_stride_words[i]);
        }
    }
    limit -= limit % arity;
    if (!limit || !stride_sum) {
        plan.vertex_count = 0;
        plan.primitives_written = 0;
        return plan;
    }
    plan.vertex_count = limit > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(limit);
    plan.primitives_written = plan.vertex_count / arity;
    uint32_t next = 0;
    for (uint32_t i = 0; i < 4u; ++i) {
        plan.start[i] = next;
        if (plan.active_mask & (1u << i)) next += plan.vertex_count * plan.stride[i];
    }
    plan.total_capture_words = next;
    return plan;
}

abi::KernelRecipe build_conversion_kernel(abi::KernelId id, const abi::ViewClass &src_class,
                                          uint32_t dst_vk_format) {
    abi::KernelRecipe recipe;
    StorageFmtInfo dst_fmt{};
    if (!init_conversion_recipe(recipe, id, src_class, dst_vk_format, dst_fmt)) return recipe;

    std::string glsl = conversion_job_header();

    if (id == abi::KernelId::ColorConvert) {
        char buf[2048];
        std::snprintf(buf, sizeof(buf),
            "layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;\n"
            "layout(set = %u, binding = %u) uniform %s uConvSrc;\n"
            "layout(set = %u, binding = %u, %s) uniform writeonly %simage2D uConvDst;\n"
            "void main() {\n"
            "    if (!has_bda(push.job_records)) return;\n"
            "    ConversionJobBuf job = ConversionJobBuf(push.job_records);\n"
            "    ivec2 coord = ivec2(gl_GlobalInvocationID.xy);\n"
            "    if (coord.x >= int(job.width) || coord.y >= int(job.height)) return;\n",
            abi::kConversionSet, abi::kConversionSourceBinding, conv_src_type(src_class),
            abi::kConversionSet, abi::kConversionDestBinding, dst_fmt.glsl_layout, dst_fmt.image_prefix);
        glsl += buf;

        std::string fetch = conv_texel_fetch_expr(src_class, "int(job.flags & 0xFFu)");
        if (src_class.numeric == abi::NumericClass::UInt) {
            glsl += "    uvec4 val = " + fetch + ";\n";
            if (dst_fmt.numeric == abi::NumericClass::UInt)
                glsl += "    imageStore(uConvDst, coord, val);\n}\n";
            else if (dst_fmt.numeric == abi::NumericClass::SInt)
                glsl += "    imageStore(uConvDst, coord, ivec4(val));\n}\n";
            else
                glsl += "    imageStore(uConvDst, coord, uintBitsToFloat(val));\n}\n";
        } else if (src_class.numeric == abi::NumericClass::SInt) {
            glsl += "    ivec4 val = " + fetch + ";\n";
            if (dst_fmt.numeric == abi::NumericClass::SInt)
                glsl += "    imageStore(uConvDst, coord, val);\n}\n";
            else if (dst_fmt.numeric == abi::NumericClass::UInt)
                glsl += "    imageStore(uConvDst, coord, uvec4(val));\n}\n";
            else
                glsl += "    imageStore(uConvDst, coord, intBitsToFloat(val));\n}\n";
        } else {
            glsl += "    vec4 val = " + fetch + ";\n";
            if (dst_fmt.numeric == abi::NumericClass::UInt)
                glsl += "    imageStore(uConvDst, coord, floatBitsToUint(val));\n}\n";
            else if (dst_fmt.numeric == abi::NumericClass::SInt)
                glsl += "    imageStore(uConvDst, coord, floatBitsToInt(val));\n}\n";
            else
                glsl += "    imageStore(uConvDst, coord, val);\n}\n";
        }
    } else if (id == abi::KernelId::DetileToLinear || id == abi::KernelId::TileFromLinear) {
        const bool to_linear = (id == abi::KernelId::DetileToLinear);
        recipe.buffer_ranges.push_back({0u, 0u, 0u, false});
        recipe.buffer_ranges.push_back({1u, 0u, 0u, true});
        glsl += "layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;\n";
        glsl += tiling_glsl();
        glsl += "uint load_small(WordInSpan buf, uint byte, uint bpe) {\n"
                "    return (buf.words[byte >> 2u] >> ((byte & 3u) * 8u)) & (bpe == 1u ? 0xFFu : 0xFFFFu);\n"
                "}\n"
                "void main() {\n"
                "    if (!has_bda(push.job_records)) return;\n"
                "    ConversionJobBuf job = ConversionJobBuf(push.job_records);\n"
                "    if (!has_bda(job.src_bda) || !has_bda(job.dst_bda)) return;\n"
                "    uint bpp = job.flags & 0xFFu;\n"
                "    if (bpp == 0u) bpp = 32u;\n"
                "    if (bpp != 8u && bpp != 16u && bpp != 32u && bpp != 64u && bpp != 128u) return;\n"
                "    uint bpe = bpp >> 3u;\n"
                "    bool depth_order = (job.flags & 0x100u) != 0u;\n";
        glsl += to_linear
            ? "    uint linear_pitch = max(job.dst_pitch, job.width);\n"
              "    uint tiled_pitch = max(job.src_pitch, job.width);\n"
            : "    uint linear_pitch = max(job.src_pitch, job.width);\n"
              "    uint tiled_pitch = max(job.dst_pitch, job.width);\n";
        glsl += "    uint padded_h = (job.padded_height != 0u) ? job.padded_height : job.height;\n"
                "    uint slice_bytes = (job.tiled_slice_stride != 0u) ? job.tiled_slice_stride : (tiled_pitch * padded_h * bpe);\n"
                "    uint slice = job.depth_or_slice;\n"
                "    WordInSpan src_buf = WordInSpan(job.src_bda);\n"
                "    WordRWSpan dst_buf = WordRWSpan(job.dst_bda);\n"
                "    if (bpp >= 32u) {\n"
                "        uint x = gl_GlobalInvocationID.x, y = gl_GlobalInvocationID.y;\n"
                "        if (x >= job.width || y >= job.height) return;\n"
                "        uint linear_byte = (y * linear_pitch + x) * bpe;\n"
                "        uint tiled_byte = tiled_byte_offset(x, y, slice, tiled_pitch, slice_bytes, bpp, job.tile_mode, job.swizzle, depth_order);\n";
        glsl += to_linear
            ? "        uint src_byte = tiled_byte, dst_byte = linear_byte;\n"
            : "        uint src_byte = linear_byte, dst_byte = tiled_byte;\n";
        glsl += "        if (src_byte > job.src_byte_size || job.src_byte_size - src_byte < bpe) return;\n"
                "        if (dst_byte > job.dst_byte_size || job.dst_byte_size - dst_byte < bpe) return;\n"
                "        uint src_word = src_byte >> 2u, dst_word = dst_byte >> 2u;\n";
        if (!to_linear)
            glsl += "        if ((job.flags & " + std::to_string(abi::kConvFlagRotateA2) + "u) != 0u) {\n"
                    "            uint w = src_buf.words[src_word];\n"
                    "            dst_buf.words[dst_word] = (w << 2u) | (w >> 30u);\n"
                    "            return;\n"
                    "        }\n";
        glsl += "        for (uint i = 0u; i < (bpp >> 5u); ++i) dst_buf.words[dst_word + i] = src_buf.words[src_word + i];\n"
                "        return;\n"
                "    }\n";
        // Each 8 or 16-bit invocation owns one destination word and fills it from its 4 or 2
        // source elements, keeping the bytes it has no element for, so no two invocations share a word.
        glsl += "    uint slot = gl_GlobalInvocationID.y * (gl_NumWorkGroups.x * 8u) + gl_GlobalInvocationID.x;\n"
                "    uint per_word = 4u / bpe;\n"
                "    uint elem_mask = bpe == 1u ? 0xFFu : 0xFFFFu;\n"
                "    uint dst_word = 0u, value = 0u, written = 0u;\n";
        if (to_linear) {
            glsl += "    {\n";
        } else {
            glsl += "    if (job.tile_mode > 1u && job.tile_mode != 16u) {\n"
                    "        uint tiles_x = (job.width + 7u) >> 3u, tiles_y = (job.height + 7u) >> 3u;\n"
                    "        uint words_per_tile = 16u * bpe;\n"
                    "        uint tile = slot / words_per_tile;\n"
                    "        if (tile >= tiles_x * tiles_y) return;\n"
                    "        uint first = (slot % words_per_tile) * per_word;\n"
                    "        uint tx = (tile % tiles_x) << 3u, ty = (tile / tiles_x) << 3u;\n"
                    "        for (uint i = 0u; i < per_word; ++i) {\n"
                    "            uvec2 at = uvec2(tx, ty) + micro_tile_coord(first + i, bpp, depth_order);\n"
                    "            uint dst_byte = tiled_byte_offset(at.x, at.y, slice, tiled_pitch, slice_bytes, bpp, job.tile_mode, job.swizzle, depth_order);\n"
                    "            dst_word = dst_byte >> 2u;\n"
                    "            if (at.x >= job.width || at.y >= job.height) continue;\n"
                    "            uint src_byte = (at.y * linear_pitch + at.x) * bpe;\n"
                    "            if (src_byte > job.src_byte_size || job.src_byte_size - src_byte < bpe) continue;\n"
                    "            uint shift = (dst_byte & 3u) * 8u;\n"
                    "            value |= load_small(src_buf, src_byte, bpe) << shift;\n"
                    "            written |= elem_mask << shift;\n"
                    "        }\n"
                    "    } else {\n";
        }
        glsl += to_linear
            ? "        uint pitch = linear_pitch, base = 0u;\n"
            : "        uint pitch = tiled_pitch, base = slice * slice_bytes;\n";
        glsl += "        uint words = ((base & 3u) + pitch * job.height * bpe + 3u) >> 2u;\n"
                "        if (slot >= words) return;\n"
                "        dst_word = (base >> 2u) + slot;\n"
                "        for (uint i = 0u; i < per_word; ++i) {\n"
                "            uint dst_byte = dst_word * 4u + i * bpe;\n"
                "            if (dst_byte < base) continue;\n"
                "            uint elem = (dst_byte - base) / bpe;\n"
                "            uint x = elem % pitch, y = elem / pitch;\n"
                "            if (x >= job.width || y >= job.height) continue;\n";
        glsl += to_linear
            ? "            uint src_byte = tiled_byte_offset(x, y, slice, tiled_pitch, slice_bytes, bpp, job.tile_mode, job.swizzle, depth_order);\n"
            : "            uint src_byte = (y * linear_pitch + x) * bpe;\n";
        glsl += "            if (src_byte > job.src_byte_size || job.src_byte_size - src_byte < bpe) continue;\n"
                "            uint shift = (dst_byte & 3u) * 8u;\n"
                "            value |= load_small(src_buf, src_byte, bpe) << shift;\n"
                "            written |= elem_mask << shift;\n"
                "        }\n"
                "    }\n"
                "    if (written == 0u || dst_word * 4u >= job.dst_byte_size) return;\n"
                "    if (written != 0xFFFFFFFFu) value |= dst_buf.words[dst_word] & ~written;\n"
                "    dst_buf.words[dst_word] = value;\n"
                "}\n";
    } else if (id == abi::KernelId::BcDecode) {
        recipe.buffer_ranges.push_back({0u, 0u, 0u, false});
        char buf[1024];
        std::snprintf(buf, sizeof(buf),
            "layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;\n"
            "layout(set = %u, binding = %u, %s) uniform writeonly %simage2D uConvDst;\n",
            abi::kConversionSet, abi::kConversionDestBinding, dst_fmt.glsl_layout, dst_fmt.image_prefix);
        glsl += buf;
        glsl += "vec4 decode_bc1_texel(uint w0, uint w1, uint texel, bool allow_3color) {\n"
                "    uint c0 = w0 & 0xFFFFu;\n"
                "    uint c1 = (w0 >> 16u) & 0xFFFFu;\n"
                "    uint r0 = (c0 >> 11u) & 0x1Fu, g0 = (c0 >> 5u) & 0x3Fu, b0 = c0 & 0x1Fu;\n"
                "    uint r1 = (c1 >> 11u) & 0x1Fu, g1 = (c1 >> 5u) & 0x3Fu, b1 = c1 & 0x1Fu;\n"
                "    uvec3 rgb0 = uvec3((r0 << 3u) | (r0 >> 2u), (g0 << 2u) | (g0 >> 4u), (b0 << 3u) | (b0 >> 2u));\n"
                "    uvec3 rgb1 = uvec3((r1 << 3u) | (r1 >> 2u), (g1 << 2u) | (g1 >> 4u), (b1 << 3u) | (b1 >> 2u));\n"
                "    uint idx = (w1 >> (texel * 2u)) & 3u;\n"
                "    if (idx == 0u) return vec4(vec3(rgb0) / 255.0, 1.0);\n"
                "    if (idx == 1u) return vec4(vec3(rgb1) / 255.0, 1.0);\n"
                "    if (!allow_3color || c0 > c1) {\n"
                "        if (idx == 2u) return vec4(vec3(2u * rgb0 + rgb1) / (3.0 * 255.0), 1.0);\n"
                "        return vec4(vec3(rgb0 + 2u * rgb1) / (3.0 * 255.0), 1.0);\n"
                "    }\n"
                "    if (idx == 2u) return vec4(vec3(rgb0 + rgb1) / (2.0 * 255.0), 1.0);\n"
                "    return vec4(0.0, 0.0, 0.0, 0.0);\n"
                "}\n"
                "float decode_bc4_sample(uint w0, uint w1, uint texel, bool is_signed) {\n"
                "    int a = int(w0 & 0xFFu), b = int((w0 >> 8u) & 0xFFu);\n"
                "    if (is_signed) {\n"
                "        a = max((a << 24) >> 24, -127);\n"
                "        b = max((b << 24) >> 24, -127);\n"
                "    }\n"
                "    uint bit_off = 16u + texel * 3u;\n"
                "    uint sel = bit_off < 32u ? ((w0 >> bit_off) & 7u) : ((w1 >> (bit_off - 32u)) & 7u);\n"
                "    if (bit_off == 30u) sel = ((w0 >> 30u) & 3u) | ((w1 & 1u) << 2u);\n"
                "    if (bit_off == 31u) sel = ((w0 >> 31u) & 1u) | ((w1 & 3u) << 1u);\n"
                "    float denom = is_signed ? 127.0 : 255.0;\n"
                "    if (sel == 0u) return float(a) / denom;\n"
                "    if (sel == 1u) return float(b) / denom;\n"
                "    if (a > b) return float((8 - int(sel)) * a + (int(sel) - 1) * b) / (7.0 * denom);\n"
                "    if (sel == 6u) return is_signed ? -1.0 : 0.0;\n"
                "    if (sel == 7u) return 1.0;\n"
                "    return float((6 - int(sel)) * a + (int(sel) - 1) * b) / (5.0 * denom);\n"
                "}\n"
                "void main() {\n"
                "    if (!has_bda(push.job_records)) return;\n"
                "    ConversionJobBuf job = ConversionJobBuf(push.job_records);\n"
                "    if (!has_bda(job.src_bda)) return;\n"
                "    ivec2 coord = ivec2(gl_GlobalInvocationID.xy);\n"
                "    if (uint(coord.x) >= job.width || uint(coord.y) >= job.height) return;\n"
                "    uint base_fmt = job.src_format & 0x3Fu;\n"
                "    if (base_fmt < 0x31u || base_fmt > 0x35u) return;\n"
                "    uint bx = uint(coord.x) >> 2u, by = uint(coord.y) >> 2u;\n"
                "    uint texel = (uint(coord.y) & 3u) * 4u + (uint(coord.x) & 3u);\n"
                "    uint block_words = (base_fmt == 0x31u || base_fmt == 0x34u) ? 2u : 4u;\n"
                "    uint blocks_w = max(job.src_pitch, (job.width + 3u) >> 2u);\n"
                "    uint block_base = (by * blocks_w + bx) * block_words;\n"
                "    uint block_byte = block_base * 4u;\n"
                "    uint block_bytes = block_words * 4u;\n"
                "    if (block_byte > job.src_byte_size || job.src_byte_size - block_byte < block_bytes) return;\n"
                "    WordInSpan src_buf = WordInSpan(job.src_bda);\n"
                "    vec4 rgba = vec4(0.0, 0.0, 0.0, 1.0);\n"
                "    if (base_fmt == 0x31u) {\n"
                "        rgba = decode_bc1_texel(src_buf.words[block_base], src_buf.words[block_base + 1u], texel, true);\n"
                "    } else if (base_fmt == 0x32u) {\n"
                "        uint aw = texel < 8u ? src_buf.words[block_base] : src_buf.words[block_base + 1u];\n"
                "        uint alpha4 = (aw >> ((texel & 7u) * 4u)) & 0xFu;\n"
                "        vec4 rgb = decode_bc1_texel(src_buf.words[block_base + 2u], src_buf.words[block_base + 3u], texel, false);\n"
                "        rgba = vec4(rgb.rgb, float(alpha4) / 15.0);\n"
                "    } else if (base_fmt == 0x33u) {\n"
                "        float alpha = decode_bc4_sample(src_buf.words[block_base], src_buf.words[block_base + 1u], texel, false);\n"
                "        vec4 rgb = decode_bc1_texel(src_buf.words[block_base + 2u], src_buf.words[block_base + 3u], texel, false);\n"
                "        rgba = vec4(rgb.rgb, alpha);\n"
                "    } else {\n"
                "        bool is_signed = ((job.flags & 1u) != 0u) || ((job.src_format & 0x200u) != 0u);\n"
                "        float r = decode_bc4_sample(src_buf.words[block_base], src_buf.words[block_base + 1u], texel, is_signed);\n"
                "        float g = (base_fmt == 0x35u)\n"
                "            ? decode_bc4_sample(src_buf.words[block_base + 2u], src_buf.words[block_base + 3u], texel, is_signed)\n"
                "            : 0.0;\n"
                "        rgba = vec4(r, g, 0.0, 1.0);\n"
                "    }\n"
                "    imageStore(uConvDst, coord, rgba);\n"
                "}\n";
    } else if (id == abi::KernelId::DepthStencilConvert) {
        const abi::ViewClass &vc = recipe.set1_bindings[0].view_class;
        recipe.buffer_ranges.push_back({1u, 0u, 0u, true});
        std::string fetch = conv_texel_fetch_expr(vc, "int((job.flags >> 16u) & 0xFFu)");
        char buf[2560];
        std::snprintf(buf, sizeof(buf),
            "layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;\n"
            "layout(set = %u, binding = %u) uniform %s uConvSrc;\n"
            "%s"
            "uint pack_depth24_float(float z) {\n"
            "    if (!(z > 0.0)) return 0u;\n"
            "    if (z >= 1.0) return 0xF00000u;\n"
            "    if (z < exp2(-14.0)) return uint(z * exp2(34.0));\n"
            "    return (floatBitsToUint(z) - (112u << 23u)) >> 3u;\n"
            "}\n"
            "void main() {\n"
            "    if (!has_bda(push.job_records)) return;\n"
            "    ConversionJobBuf job = ConversionJobBuf(push.job_records);\n"
            "    if (!has_bda(job.dst_bda)) return;\n"
            "    ivec2 coord = ivec2(gl_GlobalInvocationID.xy);\n"
            "    if (coord.x >= int(job.width) || coord.y >= int(job.height)) return;\n"
            "    uint fmt = job.dst_format & 0x3Fu;\n"
            "    if (fmt == 0u) fmt = 0x11u;\n"
            "    uint elem_bytes = (fmt == 5u) ? 2u : (fmt == 0x1Cu) ? 8u : 4u;\n"
            "    uint dst_p = max(job.dst_pitch, job.width);\n"
            "    uint idx = uint(coord.y) * dst_p + uint(coord.x);\n"
            "    uint dst_byte = idx * elem_bytes;\n"
            "    if (dst_byte > job.dst_byte_size || job.dst_byte_size - dst_byte < elem_bytes) return;\n"
            "    WordRWSpan dst_buf = WordRWSpan(job.dst_bda);\n",
            abi::kConversionSet, abi::kConversionSourceBinding, conv_src_type(vc), depth_rounding_glsl());
        glsl += buf;
        if (vc.aspect == abi::ViewAspect::Stencil) {
            glsl += "    if ((job.flags & 0xC00u) != 0u && (job.flags & 0x800u) == 0u) return;\n"
                    "    uint s8 = " + fetch + ".x & 0xFFu;\n"
                    "    if (fmt == 0x1Cu) {\n"
                    "        uint w = idx * 2u + 1u;\n"
                    "        dst_buf.words[w] = (dst_buf.words[w] & 0xFFFFFF00u) | s8;\n"
                    "    } else if (fmt == 0x11u || fmt == 0x12u) {\n"
                    "        dst_buf.words[idx] = (dst_buf.words[idx] & 0x00FFFFFFu) | (s8 << 24u);\n"
                    "    }\n"
                    "}\n";
        } else {
            glsl += "    bool write_depth = (job.flags & 0xC00u) == 0u || (job.flags & 0x400u) != 0u;\n"
                    "    bool write_stencil = (job.flags & 0xC00u) == 0u || (job.flags & 0x800u) != 0u;\n"
                    "    float raw_z = " + fetch + ".x;\n"
                    "    if (fmt == 5u) {\n"
                    "        if (!write_depth) return;\n"
                    "        uint d16 = uint(clamp(clamp(raw_z, 0.0, 1.0) * 65535.0 + 0.5, 0.0, 65535.0));\n"
                    "        uint w = dst_byte >> 2u;\n"
                    "        uint shift = (dst_byte & 2u) * 8u;\n"
                    "        atomicAnd(dst_buf.words[w], ~(0xFFFFu << shift));\n"
                    "        atomicOr(dst_buf.words[w], d16 << shift);\n"
                    "    } else if (fmt == 0x0Eu) {\n"
                    "        if (write_depth) dst_buf.words[idx] = floatBitsToUint(raw_z);\n"
                    "    } else {\n"
                    "        uint s8 = job.flags & 0xFFu;\n"
                    "        if (write_stencil) {\n"
                    "            if (has_bda(job.src_bda)) {\n"
                    "                uint src_p = max(job.src_pitch, job.width);\n"
                    "                uint s_off = uint(coord.y) * src_p + uint(coord.x);\n"
                    "                if (s_off < job.src_byte_size) {\n"
                    "                    WordInSpan src_buf = WordInSpan(job.src_bda);\n"
                    "                    s8 = (src_buf.words[s_off >> 2u] >> ((s_off & 3u) * 8u)) & 0xFFu;\n"
                    "                }\n"
                    "            } else if ((job.flags & 0x200u) != 0u) {\n"
                    "                s8 = (fmt == 0x1Cu) ? (dst_buf.words[idx * 2u + 1u] & 0xFFu) : ((dst_buf.words[idx] >> 24u) & 0xFFu);\n"
                    "            }\n"
                    "        }\n"
                    "        if (fmt == 0x1Cu) {\n"
                    "            if (write_depth) dst_buf.words[idx * 2u] = floatBitsToUint(raw_z);\n"
                    "            if (write_stencil) {\n"
                    "                uint w = idx * 2u + 1u;\n"
                    "                dst_buf.words[w] = (dst_buf.words[w] & 0xFFFFFF00u) | s8;\n"
                    "            }\n"
                    "        } else {\n"
                    "            float zc = clamp(raw_z, 0.0, 1.0);\n"
                    "            uint d24 = (fmt == 0x12u) ? pack_depth24_float(zc) : unorm(zc, 16777216.0);\n"
                    "            uint cur = (!write_depth || !write_stencil) ? dst_buf.words[idx] : 0u;\n"
                    "            uint out_d = write_depth ? d24 : (cur & 0x00FFFFFFu);\n"
                    "            uint out_s = write_stencil ? (s8 << 24u) : (cur & 0xFF000000u);\n"
                    "            dst_buf.words[idx] = out_d | out_s;\n"
                    "        }\n"
                    "    }\n"
                    "}\n";
        }
    }

    recipe.spirv = compile_glsl_to_spv(glsl, shaderc_compute_shader, "GX2_CONV_CS", recipe.error);
    return recipe;
}

abi::KernelRecipe build_texel_kernel(TexelKernel kernel) {
    abi::KernelRecipe recipe;
    const auto id = kernel == TexelKernel::PackDepth ? abi::KernelId::TileFromLinear : abi::KernelId::DetileToLinear;
    StorageFmtInfo unused{};
    if (!init_conversion_recipe(recipe, id, {}, 0, unused)) return recipe;
    recipe.buffer_ranges.push_back({0u, 0u, 0u, false});
    recipe.buffer_ranges.push_back({1u, 0u, 0u, true});
    std::string glsl = conversion_job_header();
    glsl += "layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;\n";
    glsl += tiling_glsl();
    glsl += depth_rounding_glsl();
    glsl += "uint load_small(WordInSpan buf, uint byte, uint bpe) {\n"
            "    return (buf.words[byte >> 2u] >> ((byte & 3u) * 8u)) & (bpe == 1u ? 0xFFu : 0xFFFFu);\n"
            "}\n"
            "uint slice_stride(ConversionJobBuf job, uint pitch, uint bpe) {\n"
            "    uint padded_h = (job.padded_height != 0u) ? job.padded_height : job.height;\n"
            "    return (job.tiled_slice_stride != 0u) ? job.tiled_slice_stride : pitch * padded_h * bpe;\n"
            "}\n";
    switch (kernel) {
    case TexelKernel::UnpackPacked: {
        // One RGBA8 word per pixel, expanded like latte::expand_packed, or four RGBA32F words like
        // latte::expand_packed_float. A table holds c / (2^b - 1) correctly rounded at c + 2^b - 2.
        glsl += "const uint kUnorm[126] = uint[](";
        for (unsigned bits = 1, n = 0; bits <= 6; ++bits)
            for (unsigned c = 0, mask = (1u << bits) - 1; c <= mask; ++c, ++n)
                glsl += std::to_string(std::bit_cast<uint32_t>(float(c) / float(mask))) + (n < 125 ? "u, " : "u);\n");
        glsl += "uvec4 packed_widths(uint f) {\n";
        for (unsigned f = 0; f < 64; ++f) {
            if (const auto w = latte::packed_widths(f); w[0]) {
                glsl += "    if (f == " + std::to_string(f) + "u) return uvec4(" + std::to_string(w[0]) + "u, " +
                        std::to_string(w[1]) + "u, " + std::to_string(w[2]) + "u, " + std::to_string(w[3]) + "u);\n";
            }
        }
        glsl += "    return uvec4(0u);\n"
                "}\n"
                "void main() {\n"
                "    if (!has_bda(push.job_records)) return;\n"
                "    ConversionJobBuf job = ConversionJobBuf(push.job_records);\n"
                "    if (!has_bda(job.src_bda) || !has_bda(job.dst_bda)) return;\n"
                "    uint x = gl_GlobalInvocationID.x, y = gl_GlobalInvocationID.y;\n"
                "    if (x >= job.width || y >= job.height) return;\n"
                "    uint fmt = job.src_format & 0x3Fu;\n"
                "    uvec4 widths = packed_widths(fmt);\n"
                "    uint bpp = fmt == 0x1Bu ? 32u : widths.x + widths.y + widths.z + widths.w;\n"
                "    if (bpp != 8u && bpp != 16u && fmt != 0x1Bu) return;\n"
                "    uint bpe = bpp >> 3u;\n"
                "    uint pitch = max(job.src_pitch, job.width);\n"
                "    uint src_byte = tiled_byte_offset(x, y, job.depth_or_slice, pitch, slice_stride(job, pitch, bpe), bpp,\n"
                "                                      job.tile_mode, job.swizzle, (job.flags & 0x100u) != 0u);\n"
                "    if (src_byte > job.src_byte_size || job.src_byte_size - src_byte < bpe) return;\n"
                "    bool floats = (job.flags & " + std::to_string(abi::kConvFlagFloatOut) + "u) != 0u;\n"
                "    uint out_bytes = floats ? 16u : 4u;\n"
                "    uint dst_byte = (y * max(job.dst_pitch, job.width) + x) * out_bytes;\n"
                "    if (dst_byte > job.dst_byte_size || job.dst_byte_size - dst_byte < out_bytes) return;\n"
                "    if (fmt == 0x1Bu) {\n"
                "        uint w = WordInSpan(job.src_bda).words[src_byte >> 2u];\n"
                "        WordRWSpan(job.dst_bda).words[dst_byte >> 2u] = (w >> 2u) | (w << 30u);\n"
                "        return;\n"
                "    }\n"
                "    uint v = load_small(WordInSpan(job.src_bda), src_byte, bpe);\n"
                "    uint rgba = 0u;\n"
                "    for (uint k = 0u; k < 4u; ++k) {\n"
                "        uint mask = (1u << widths[k]) - 1u;\n"
                "        if (floats) {\n"
                "            uint f = mask != 0u ? kUnorm[(v & mask) + mask - 1u] : (k == 3u ? 0x3F800000u : 0u);\n"
                "            WordRWSpan(job.dst_bda).words[(dst_byte >> 2u) + k] = f;\n"
                "        }\n"
                "        uint c = mask != 0u ? ((v & mask) * 255u + mask / 2u) / mask : (k == 3u ? 255u : 0u);\n"
                "        v >>= widths[k];\n"
                "        rgba |= c << (8u * k);\n"
                "    }\n"
                "    if (!floats) WordRWSpan(job.dst_bda).words[dst_byte >> 2u] = rgba;\n"
                "}\n";
        break;
    }
    case TexelKernel::UnpackDepth:
        // Four pixels per invocation, so the stencil plane gets whole words.
        glsl += "float unpack_depth24_float(uint w) {\n"
                "    uint e = (w >> 20u) & 15u, f = w & 0xFFFFFu;\n"
                "    if (e == 0u) return float(f) * uintBitsToFloat(93u << 23u);\n"
                "    return uintBitsToFloat(((e + 112u) << 23u) | (f << 3u));\n"
                "}\n"
                "void main() {\n"
                "    if (!has_bda(push.job_records)) return;\n"
                "    ConversionJobBuf job = ConversionJobBuf(push.job_records);\n"
                "    if (!has_bda(job.src_bda) || !has_bda(job.dst_bda)) return;\n"
                "    uint x0 = gl_GlobalInvocationID.x * 4u, y = gl_GlobalInvocationID.y;\n"
                "    if (x0 >= job.width || y >= job.height) return;\n"
                "    uint fmt = job.src_format & 0x3Fu;\n"
                "    uint bpp = fmt == 5u ? 16u : fmt == 0x1Cu ? 64u : 32u;\n"
                "    uint bpe = bpp >> 3u;\n"
                "    uint mode = job.dst_format;\n"
                "    uint out_words = mode == 0u || mode == 3u ? 2u : 1u;\n"
                "    bool stencil = (job.flags & 0x800u) != 0u && (fmt == 0x11u || fmt == 0x12u || fmt == 0x1Cu);\n"
                "    uint pitch = max(job.src_pitch, job.width);\n"
                "    uint slice_bytes = slice_stride(job, pitch, bpe);\n"
                "    uint dst_pitch = max(job.dst_pitch, job.width);\n"
                "    uint stencil_word_base = dst_pitch * job.height * out_words;\n"
                "    WordInSpan src_buf = WordInSpan(job.src_bda);\n"
                "    WordRWSpan dst_buf = WordRWSpan(job.dst_bda);\n"
                "    uint stencils = 0u;\n"
                "    for (uint i = 0u; i < 4u; ++i) {\n"
                "        uint x = x0 + i;\n"
                "        if (x >= job.width) break;\n"
                "        uint src_byte = tiled_byte_offset(x, y, job.depth_or_slice, pitch, slice_bytes, bpp, job.tile_mode,\n"
                "                                          job.swizzle, (job.flags & 0x100u) != 0u);\n"
                "        if (src_byte > job.src_byte_size || job.src_byte_size - src_byte < bpe) continue;\n"
                "        if (mode == 3u || mode == 4u) {\n"
                "            uint dst = (y * dst_pitch + x) * out_words;\n"
                "            if (mode == 3u) {\n"
                "                uint w = src_buf.words[src_byte >> 2u];\n"
                "                dst_buf.words[dst] = w & 0xFFFFFFu;\n"
                "                dst_buf.words[dst + 1u] = w >> 24u;\n"
                "            } else dst_buf.words[dst] = src_buf.words[(src_byte >> 2u) + 1u] & 0xFFu;\n"
                "            continue;\n"
                "        }\n"
                "        float z;\n"
                "        uint s = 0u;\n"
                "        if (fmt == 5u) {\n"
                "            z = ratio(load_small(src_buf, src_byte, 2u), 65535u);\n"
                "        } else {\n"
                "            uint w = src_buf.words[src_byte >> 2u];\n"
                "            if (fmt == 0x13u && mode == 0u) {\n"
                "                uint dst = (y * dst_pitch + x) * 2u;\n"
                "                dst_buf.words[dst] = floatBitsToUint(ratio(w & 255u, 255u));\n"
                "                dst_buf.words[dst + 1u] = floatBitsToUint(ratio(w >> 8u, 0xFFFFFFu));\n"
                "                continue;\n"
                "            }\n"
                "            if (fmt == 0x11u || fmt == 0x12u) {\n"
                "                z = job.src_format == 0x811u ? float(w & 0xFFFFFFu) :\n"
                "                    fmt == 0x12u ? unpack_depth24_float(w & 0xFFFFFFu) : ratio(w & 0xFFFFFFu, 0xFFFFFFu);\n"
                "                s = w >> 24u;\n"
                "            } else {\n"
                "                z = uintBitsToFloat(w);\n"
                "                if (fmt == 0x1Cu) s = src_buf.words[(src_byte >> 2u) + 1u] & 0xFFu;\n"
                "            }\n"
                "        }\n"
                "        uint idx = y * dst_pitch + x;\n"
                "        if (mode == 0u) {\n"
                "            dst_buf.words[idx * 2u] = floatBitsToUint(z);\n"
                "            dst_buf.words[idx * 2u + 1u] = floatBitsToUint(job.src_format == 0x811u ? float(s) : ratio(s, 255u));\n"
                "        } else {\n"
                "            dst_buf.words[idx] = mode == 2u ? unorm(z, 16777216.0) : floatBitsToUint(z);\n"
                "        }\n"
                "        stencils |= s << (8u * i);\n"
                "    }\n"
                "    if (stencil) dst_buf.words[stencil_word_base + ((y * dst_pitch + x0) >> 2u)] = stencils;\n"
                "}\n";
        break;
    case TexelKernel::PackDepth:
        // Four pixels per invocation, so 16-bit elements fill whole words. Channels that are not
        // written keep the destination's bytes, like the CPU depth copy's read-modify-write.
        glsl += "uint pack_depth24_float(float z) {\n"
                "    if (!(z > 0.0)) return 0u;\n"
                "    if (z >= 1.0) return 0xF00000u;\n"
                "    if (z < uintBitsToFloat(113u << 23u)) return uint(z * uintBitsToFloat(161u << 23u));\n"
                "    return (floatBitsToUint(z) - (112u << 23u)) >> 3u;\n"
                "}\n"
                "void main() {\n"
                "    if (!has_bda(push.job_records)) return;\n"
                "    ConversionJobBuf job = ConversionJobBuf(push.job_records);\n"
                "    if (!has_bda(job.src_bda) || !has_bda(job.dst_bda)) return;\n"
                "    uint x0 = gl_GlobalInvocationID.x * 4u, y = gl_GlobalInvocationID.y;\n"
                "    if (x0 >= job.width || y >= job.height) return;\n"
                "    uint fmt = job.dst_format & 0x3Fu;\n"
                "    bool write_depth = (job.flags & 0x400u) != 0u;\n"
                "    bool write_stencil = (job.flags & 0x800u) != 0u && (fmt == 0x11u || fmt == 0x12u || fmt == 0x1Cu);\n"
                "    bool unorm_in = job.src_format == 1u;\n"
                "    uint src_pitch = max(job.src_pitch, job.width);\n"
                "    uint dst_pitch = max(job.dst_pitch, job.width);\n"
                "    WordInSpan src_buf = WordInSpan(job.src_bda);\n"
                "    WordRWSpan dst_buf = WordRWSpan(job.dst_bda);\n"
                "    uint stencil_byte_base = src_pitch * job.height * 4u;\n"
                "    uint d16 = 0u, d16_mask = 0u;\n"
                "    for (uint i = 0u; i < 4u; ++i) {\n"
                "        uint x = x0 + i;\n"
                "        if (x >= job.width) break;\n"
                "        uint at = y * src_pitch + x;\n"
                "        uint value = src_buf.words[at];\n"
                "        float z = unorm_in ? ratio(value & 0xFFFFFFu, 0xFFFFFFu) : uintBitsToFloat(value);\n"
                "        uint s = write_stencil ? load_small(src_buf, stencil_byte_base + at, 1u) : 0u;\n"
                "        uint idx = y * dst_pitch + x;\n"
                "        if (fmt == 5u) {\n"
                "            uint shift = (idx & 1u) * 16u;\n"
                "            d16 |= unorm(z, 65536.0) << shift;\n"
                "            d16_mask |= 0xFFFFu << shift;\n"
                "            if ((idx & 1u) == 1u || i == 3u || x + 1u == job.width) {\n"
                "                if (write_depth) {\n"
                "                    uint w = idx >> 1u;\n"
                "                    dst_buf.words[w] = d16 | (d16_mask == 0xFFFFFFFFu ? 0u : dst_buf.words[w] & ~d16_mask);\n"
                "                }\n"
                "                d16 = d16_mask = 0u;\n"
                "            }\n"
                "        } else if (fmt == 0x1Cu) {\n"
                "            if (write_depth) dst_buf.words[idx * 2u] = floatBitsToUint(z);\n"
                "            if (write_stencil) {\n"
                "                uint w = idx * 2u + 1u;\n"
                "                dst_buf.words[w] = (dst_buf.words[w] & 0xFFFFFF00u) | s;\n"
                "            }\n"
                "        } else {\n"
                "            uint d = fmt == 0x12u ? pack_depth24_float(z) : fmt == 0x11u ? unorm(z, 16777216.0) : floatBitsToUint(z);\n"
                "            uint keep = (write_depth ? 0u : (fmt == 0x0Eu ? 0xFFFFFFFFu : 0x00FFFFFFu)) |\n"
                "                        (write_stencil || fmt == 0x0Eu ? 0u : 0xFF000000u);\n"
                "            uint put = (write_depth ? d : 0u) | (write_stencil ? s << 24u : 0u);\n"
                "            dst_buf.words[idx] = put | (keep != 0u ? dst_buf.words[idx] & keep : 0u);\n"
                "        }\n"
                "    }\n"
                "}\n";
        break;
    }
    recipe.spirv = compile_glsl_to_spv(glsl, shaderc_compute_shader, "GX2_TEXEL_CS", recipe.error);
    return recipe;
}

FullscreenCopyRecipe build_fullscreen_copy_recipe(abi::NumericClass numeric) {
    FullscreenCopyRecipe out{};
    const char *arr_type = nullptr;
    const char *arr_name = nullptr;
    const char *out_type = nullptr;
    switch (numeric) {
    case abi::NumericClass::Float:
        arr_type = "texture2D";
        arr_name = "uTex2DF";
        out_type = "vec4";
        break;
    case abi::NumericClass::SInt:
        arr_type = "itexture2D";
        arr_name = "uTex2DS";
        out_type = "ivec4";
        break;
    case abi::NumericClass::UInt:
        arr_type = "utexture2D";
        arr_name = "uTex2DU";
        out_type = "uvec4";
        break;
    }
    if (!arr_type) {
        out.vs.error = out.ps.error = "unsupported numeric class for FullscreenCopyRecipe";
        return out;
    }

    char vs_buf[1024];
    std::snprintf(vs_buf, sizeof(vs_buf),
        "layout(constant_id = %u) const bool kSpecZRemap = false;\n"
        "layout(constant_id = %u) const bool kSpecZClamp = false;\n"
        "void main() {\n"
        "    vec2 uv = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);\n"
        "    float z = kSpecZRemap ? 0.5 : 0.0;\n"
        "    if (kSpecZClamp) z = clamp(z, 0.0, 1.0);\n"
        "    gl_Position = vec4(uv * 2.0 - 1.0, z, 1.0 + float(push.copy_image_slot & 0u));\n"
        "}\n",
        abi::kSpecIdZRemap, abi::kSpecIdZClamp);
    out.vs.glsl = abi_glsl_prefix(false) + vs_buf;
    out.vs.reflection.abi_version = abi::kShaderAbiVersion;
    out.vs.reflection.caps.built_in_components = 4u;
    out.vs.reflection.caps.uses_vertex_id = true;
    compile_stage(out.vs);

    char ps_buf[1024];
    std::snprintf(ps_buf, sizeof(ps_buf),
        "layout(set = %u, binding = %u) uniform %s %s[];\n"
        "layout(location = 0) out %s out_color0;\n"
        "void main() {\n"
        "    out_color0 = texelFetch(%s[push.copy_image_slot], ivec2(gl_FragCoord.xy), 0);\n"
        "}\n",
        abi::kBindlessSet, abi::kBindlessImageBinding, arr_type, arr_name, out_type, arr_name);
    out.ps.glsl = abi_glsl_prefix(true) + ps_buf;
    out.ps.reflection.abi_version = abi::kShaderAbiVersion;
    out.ps.reflection.outputs = {{0u, 0u, 0u, numeric}};
    out.ps.reflection.caps.uses_frag_coord = true;
    out.ps.reflection.caps.built_in_components = 4u;
    compile_stage(out.ps);
    return out;
}

abi::StreamCaptureJobRecord pack_stream_capture_job(uint32_t vertex_count, uint32_t input_words_per_vertex,
                                                    uint64_t inputs_bda, uint64_t capture_bda,
                                                    uint32_t active_mask,
                                                    const std::array<uint32_t, 4> &start,
                                                    const std::array<uint32_t, 4> &stride) {
    abi::StreamCaptureJobRecord rec{};
    rec.kernel_id = static_cast<uint32_t>(abi::KernelId::StreamCapture);
    rec.version = abi::kStreamCaptureJobVersion;
    rec.vertex_count = vertex_count;
    rec.input_words_per_vertex = input_words_per_vertex;
    rec.inputs = abi::make_bda(inputs_bda);
    rec.capture = abi::make_bda(capture_bda);
    for (uint32_t i = 0; i < 4; ++i) {
        rec.start[i] = start[i];
        rec.stride[i] = stride[i];
    }
    rec.active_mask = sanitize_stream_mask(active_mask, stride);
    return rec;
}

void pack_stream_capture_dispatch(StreamCaptureDispatch &out, uint32_t shader_stream_mask, uint32_t vertex_count,
                                  uint32_t input_words_per_vertex, uint64_t inputs_bda, uint64_t capture_bda,
                                  const StreamCaptureTarget &target) {
    uint32_t effective_mask = sanitize_stream_mask(shader_stream_mask & target.active_mask, target.stride);
    out.job = pack_stream_capture_job(vertex_count, input_words_per_vertex, inputs_bda, capture_bda,
                                      effective_mask, target.start, target.stride);
    populate_stream_capture_recipe(out.recipe, shader_stream_mask, vertex_count, input_words_per_vertex, &target);
}

StreamCaptureDispatch pack_stream_capture_dispatch(uint32_t shader_stream_mask, uint32_t vertex_count,
                                                   uint32_t input_words_per_vertex,
                                                   uint64_t inputs_bda, uint64_t capture_bda,
                                                   const StreamCaptureTarget &target) {
    StreamCaptureDispatch out{};
    pack_stream_capture_dispatch(out,shader_stream_mask,vertex_count,input_words_per_vertex,inputs_bda,capture_bda,target);
    return out;
}

abi::ConversionJobRecord pack_conversion_job(abi::KernelId id, uint32_t width, uint32_t height,
                                             uint32_t depth_or_slice, uint32_t src_format, uint32_t dst_format,
                                             uint32_t flags, uint32_t src_pitch, uint32_t dst_pitch,
                                             uint32_t tile_mode, uint32_t swizzle,
                                             uint32_t padded_height, uint32_t tiled_slice_stride,
                                             uint32_t src_byte_size, uint32_t dst_byte_size,
                                             uint64_t src_bda, uint64_t dst_bda) {
    abi::ConversionJobRecord rec{};
    rec.kernel_id = static_cast<uint32_t>(id);
    rec.version = abi::kConversionJobVersion;
    rec.width = width;
    rec.height = height;
    rec.depth_or_slice = depth_or_slice;
    rec.src_format = src_format;
    rec.dst_format = dst_format;
    rec.flags = flags;
    rec.src_pitch = src_pitch;
    rec.dst_pitch = dst_pitch;
    rec.tile_mode = tile_mode;
    rec.swizzle = swizzle;
    rec.padded_height = padded_height ? padded_height : height;
    rec.tiled_slice_stride = tiled_slice_stride;
    rec.src_byte_size = src_byte_size;
    rec.dst_byte_size = dst_byte_size;
    rec.src_bda = abi::make_bda(src_bda);
    rec.dst_bda = abi::make_bda(dst_bda);
    return rec;
}

namespace {

// 8 and 16-bit elements dispatch one invocation per destination word, flattened over
// gl_NumWorkGroups.x * 8 columns. The destination buffer must be padded to whole words.
std::array<uint32_t, 3> small_element_groups(bool to_linear, const abi::ConversionJobRecord &job) {
    const uint32_t bpe = (job.flags & abi::kConvFlagBppMask) / 8u;
    const uint64_t pitch = std::max(job.dst_pitch, job.width);
    uint64_t words;
    if (!to_linear && job.tile_mode > 1u && job.tile_mode != 16u) {
        words = uint64_t((job.width + 7u) / 8u) * ((job.height + 7u) / 8u) * 16u * bpe;
    } else {
        const uint64_t slice_bytes = job.tiled_slice_stride ? job.tiled_slice_stride : pitch * job.padded_height * bpe;
        const uint64_t base = to_linear ? 0u : job.depth_or_slice * slice_bytes;
        words = ((base & 3u) + pitch * job.height * bpe + 3u) / 4u;
    }
    const uint64_t groups = std::max<uint64_t>(1u, (words + 63u) / 64u);
    const uint64_t columns = std::min<uint64_t>(groups, 4096u);
    return {uint32_t(columns), uint32_t((groups + columns - 1u) / columns), 1u};
}

} // namespace

ConversionDispatch pack_conversion_dispatch(abi::KernelId id, uint32_t width, uint32_t height,
                                            uint32_t depth_or_slice, uint32_t src_format, uint32_t dst_format,
                                            uint32_t flags, uint32_t src_pitch, uint32_t dst_pitch,
                                            uint32_t tile_mode, uint32_t swizzle,
                                            uint32_t padded_height, uint32_t tiled_slice_stride,
                                            uint32_t src_byte_size, uint32_t dst_byte_size,
                                            uint64_t src_bda, uint64_t dst_bda,
                                            const abi::ViewClass &src_class,
                                            uint32_t dst_vk_format) {
    ConversionDispatch out{};
    out.job = pack_conversion_job(id, width, height, depth_or_slice, src_format, dst_format, flags,
                                  src_pitch, dst_pitch, tile_mode, swizzle, padded_height,
                                  tiled_slice_stride, src_byte_size, dst_byte_size, src_bda, dst_bda);
    StorageFmtInfo dst_fmt{};
    if (!init_conversion_recipe(out.recipe, id, src_class, dst_vk_format, dst_fmt)) return out;
    out.recipe.group_count = {(width + 7u) / 8u, (height + 7u) / 8u, 1u};

    if (id == abi::KernelId::DetileToLinear || id == abi::KernelId::TileFromLinear) {
        if (const uint32_t bpp = flags & abi::kConvFlagBppMask; bpp == 8u || bpp == 16u)
            out.recipe.group_count = small_element_groups(id == abi::KernelId::DetileToLinear, out.job);
        out.recipe.buffer_ranges.push_back({0u, 0ull, uint64_t(src_byte_size), false});
        out.recipe.buffer_ranges.push_back({1u, 0ull, uint64_t(dst_byte_size), true});
    } else if (id == abi::KernelId::BcDecode) {
        out.recipe.buffer_ranges.push_back({0u, 0ull, uint64_t(src_byte_size), false});
    } else if (id == abi::KernelId::DepthStencilConvert) {
        if (src_class.aspect != abi::ViewAspect::Stencil && src_bda != 0ull) {
            out.recipe.buffer_ranges.push_back({0u, 0ull, uint64_t(src_byte_size), false});
        }
        out.recipe.buffer_ranges.push_back({1u, 0ull, uint64_t(dst_byte_size), true});
    }
    return out;
}

std::vector<uint32_t> make_stage_module_key(std::string_view glsl, const abi::StageCompileOptions &options) {
    std::vector<uint32_t> out;
    out.reserve(4 + (glsl.size() + 3) / 4);
    options.serialize(out);
    out.push_back(static_cast<uint32_t>(glsl.size()));
    for (size_t i = 0; i < glsl.size(); i += 4) {
        uint32_t w = 0;
        for (size_t b = 0; b < 4 && i + b < glsl.size(); ++b) {
            w |= static_cast<uint32_t>(static_cast<uint8_t>(glsl[i + b])) << (8u * b);
        }
        out.push_back(w);
    }
    return out;
}

namespace {
void append_code_words(std::vector<uint32_t> &out, const std::vector<uint8_t> &code) {
    out.push_back(static_cast<uint32_t>(code.size()));
    const size_t full = code.size() / 4;
    const size_t base = out.size();
    out.resize(base + (code.size() + 3) / 4, 0u);
    if (full) std::memcpy(out.data() + base, code.data(), full * 4);
    for (size_t b = full * 4; b < code.size(); ++b) {
        out[base + full] |= static_cast<uint32_t>(code[b]) << (8u * (b - full * 4));
    }
}

void append_used_textures(std::vector<uint32_t> &out, const StageSourceSnapshot &snap,
                          const std::vector<abi::TextureUseDesc> &textures, uint32_t sampler_mask = 0) {
    out.push_back(static_cast<uint32_t>(textures.size()));
    // Only gathers read how the format filters.
    uint32_t gathers = 0;
    const auto view = [&](abi::ViewClass view, uint32_t unit) {
        view.cube_linear_gather &= unit < 32 && (gathers >> unit & 1u);
        // Only multisampled loads differ between depth and color.
        if (!view.msaa) view.aspect = abi::ViewAspect::Color;
        return view.pack();
    };
    for (const auto &t : textures) if (t.gather && t.texture_unit < 32) gathers |= 1u << t.texture_unit;
    for (const auto &t : textures) {
        if (t.texture_unit < abi::kMaxTextureUnits) sampler_mask |= 1u << t.texture_unit;
        out.push_back(t.record_index);
        out.push_back(t.texture_unit);
        out.push_back(t.sampler_unit);
        out.push_back(view(t.view_class, t.texture_unit));
        out.push_back(t.comparison ? 1u : 0u);
    }
    out.push_back(sampler_mask);
    out.push_back(snap.has_texture_classes ? 2u : snap.has_sampler_dims ? 1u : 0u);
    for (uint32_t u = 0; u < abi::kMaxTextureUnits; ++u) {
        if (!(sampler_mask & (1u << u))) continue;
        if (snap.has_texture_classes) out.push_back(view(snap.texture_classes[u], u));
        else if (snap.has_sampler_dims) out.push_back(snap.sampler_dims[u]);
    }
}
} // namespace

std::array<uint32_t, 8> make_stage_module_digest(const TranslatedVs &stage, const abi::StageCompileOptions &options) {
    abi::StageCompileOptions resolved = options;
    resolved.emitter = resolve_emitter(options, stage.source_snapshot != nullptr);
    if (resolved.emitter != abi::SpirvEmitter::Direct || !stage.source_snapshot) {
        return hash_spirv_words(make_stage_module_key(stage.glsl, resolved));
    }
    const auto &snap = *stage.source_snapshot;
    std::vector<uint32_t> out;
    out.reserve(64 + (snap.code.size() + 3) / 4);
    out.push_back(0x53505631u);
    resolved.serialize(out);
    const uint32_t flags = (snap.is_vertex ? 1u : 0u) | (snap.register_draw ? 2u : 0u) | (snap.dispatched ? 4u : 0u) |
                           (snap.vertex_id ? 8u : 0u) | (snap.rectangle ? 16u : 0u) | (snap.points ? 32u : 0u) |
                           (static_cast<uint32_t>(snap.ring_stage) << 6u) | (snap.native_points ? 256u : 0u) |
                           (snap.vertex_point_size ? 512u : 0u) | (snap.clip_exports.key() << 10);
    out.push_back(flags);
    out.push_back(snap.copy_stride);
    const auto &caps = stage.reflection.caps;
    out.push_back(caps.working_registers);
    out.push_back(caps.block_mask);
    out.push_back((caps.uses_alu_constants ? 1u : 0u) | (caps.uses_ring_read ? 2u : 0u) |
                  (caps.uses_flow_constants ? 4u : 0u));
    out.push_back(static_cast<uint32_t>(stage.reflection.attribute_semantics.size()));
    out.push_back(static_cast<uint32_t>(stage.reflection.varyings.size()));
    for (const auto &v : stage.reflection.varyings) {
        out.push_back((v.param << 16u) | v.location);
    }
    append_used_textures(out, snap, stage.reflection.textures);
    append_code_words(out, snap.code);
    return hash_spirv_words(out);
}

std::array<uint32_t, 8> make_stage_module_digest(const TranslatedPs &stage, const abi::StageCompileOptions &options) {
    abi::StageCompileOptions resolved = options;
    resolved.emitter = resolve_emitter(options, stage.source_snapshot != nullptr);
    if (resolved.emitter != abi::SpirvEmitter::Direct || !stage.source_snapshot) {
        return hash_spirv_words(make_stage_module_key(stage.glsl, resolved));
    }
    const auto &snap = *stage.source_snapshot;
    std::vector<uint32_t> out;
    out.reserve(96 + (snap.code.size() + 3) / 4);
    out.push_back(0x53505632u);
    resolved.serialize(out);
    const uint32_t flags = (snap.register_draw ? 2u : 0u) | (snap.dispatched ? 4u : 0u) |
                           (snap.sample_shading ? 8u : 0u);
    out.push_back(flags);
    const auto &caps = stage.reflection.caps;
    out.push_back(caps.working_registers);
    out.push_back(caps.block_mask);
    out.push_back((caps.uses_alu_constants ? 1u : 0u) | (caps.uses_flow_constants ? 2u : 0u) |
                  (caps.uses_frag_coord ? 4u : 0u) | (caps.uses_frag_depth ? 8u : 0u) |
                  (caps.uses_discard ? 16u : 0u) | (caps.uses_sample_shading ? 32u : 0u) |
                  (caps.uses_front_face ? 64u : 0u));
    if (caps.uses_frag_coord) out.push_back((snap.regs[2] >> 10u) & 31u);
    if (caps.uses_front_face) out.push_back(snap.regs[3] & 0x1FF00u);
    const uint32_t input_count = std::min<uint32_t>(snap.regs[4], abi::kMaxAttributes);
    out.push_back(input_count);
    for (uint32_t n = 0; n < input_count; ++n) {
        const uint32_t cntl = snap.regs[5 + n];
        const uint32_t semantic = cntl & 0xFFu;
        uint32_t loc = UINT32_MAX;
        for (const auto &v : snap.vs_varyings) {
            if (v.semantic == semantic) { loc = v.location; break; }
        }
        out.push_back(loc);
        if (loc == UINT32_MAX) out.push_back(snap.register_draw ? ((cntl >> 8u) & 3u) : 1u);
    }
    out.push_back(static_cast<uint32_t>(stage.reflection.inputs.size()));
    for (const auto &in : stage.reflection.inputs) {
        out.push_back((in.location << 8u) | static_cast<uint32_t>(in.interpolation));
    }
    out.push_back(static_cast<uint32_t>(stage.reflection.outputs.size()));
    for (const auto &o : stage.reflection.outputs) {
        out.push_back((o.guest_cb_slot << 16u) | (o.location << 8u) | (o.index << 4u) | static_cast<uint32_t>(o.numeric));
    }
    append_used_textures(out, snap, stage.reflection.textures, stage.typed_constant_mask);
    append_code_words(out, snap.code);
    return hash_spirv_words(out);
}

std::array<uint32_t, 8> hash_spirv_words(std::span<const uint32_t> words) {
    static constexpr uint32_t kRound[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };
    auto rotr = [](uint32_t x, uint32_t n) { return (x >> n) | (x << (32u - n)); };
    std::array<uint32_t, 8> h{
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    const uint64_t bit_len = uint64_t(words.size()) * 32ull;
    const size_t total_words = ((words.size() + 3 + 15) / 16) * 16;
    std::array<uint32_t, 64> w{};
    for (size_t base = 0; base < total_words; base += 16) {
        for (size_t i = 0; i < 16; ++i) {
            size_t idx = base + i;
            if (idx < words.size()) w[i] = words[idx];
            else if (idx == words.size()) w[i] = 0x80000000u;
            else if (idx == total_words - 2) w[i] = static_cast<uint32_t>(bit_len >> 32);
            else if (idx == total_words - 1) w[i] = static_cast<uint32_t>(bit_len & 0xFFFFFFFFull);
            else w[i] = 0u;
        }
        for (size_t i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (size_t i = 0; i < 64; ++i) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = hh + S1 + ch + kRound[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    return h;
}

abi::VertexInputGplKey make_vertex_input_gpl_key(uint32_t primitive_topology_class,
                                                 uint32_t primitive_restart_enable,
                                                 uint32_t dynamic_state_mask) {
    abi::VertexInputGplKey key{};
    key.abi_version = abi::kShaderAbiVersion;
    key.primitive_topology_class = primitive_topology_class;
    key.primitive_restart_enable = primitive_restart_enable ? 1u : 0u;
    key.dynamic_state_mask = dynamic_state_mask;
    return key;
}

abi::PreRasterGplKey make_pre_raster_gpl_key(const abi::VsReflection &vs, const std::array<uint32_t, 8> &vs_hash,
                                             uint32_t spec_z_remap, uint32_t spec_z_clamp, uint32_t view_mask,
                                             uint32_t dynamic_state_mask, const PreRasterStaticState &static_state,
                                             uint32_t spec_soft_border) {
    abi::PreRasterGplKey key{};
    key.abi_version = abi::kShaderAbiVersion;
    key.vs_hash = vs_hash;
    key.spec_z_remap = spec_z_remap ? 1u : 0u;
    key.spec_z_clamp = spec_z_clamp ? 1u : 0u;
    key.spec_soft_border = spec_soft_border ? 1u : 0u;
    key.view_mask = view_mask;
    key.dynamic_state_mask = dynamic_state_mask;
    key.static_cull_mode = static_state.cull_mode;
    key.static_front_face = static_state.front_face;
    key.static_polygon_mode = static_state.polygon_mode;
    key.static_depth_clamp = static_state.depth_clamp ? 1u : 0u;
    key.static_depth_bias_enable = static_state.depth_bias_enable ? 1u : 0u;
    key.static_rasterizer_discard = static_state.rasterizer_discard ? 1u : 0u;
    key.static_provoking_last = static_state.provoking_last ? 1u : 0u;
    key.static_line_width = static_state.line_width;
    key.varyings = vs.varyings;
    return key;
}

PreRasterGplRecipe make_pre_raster_gpl_recipe(const abi::VsReflection &vs, const std::array<uint32_t, 8> &vs_hash,
                                              uint32_t spec_z_remap, uint32_t spec_z_clamp, uint32_t view_mask,
                                              uint32_t dynamic_state_mask, const PreRasterStaticState &static_state,
                                              uint32_t spec_soft_border) {
    PreRasterGplRecipe out{};
    out.key = make_pre_raster_gpl_key(vs, vs_hash, spec_z_remap, spec_z_clamp, view_mask, dynamic_state_mask, static_state, spec_soft_border);
    out.view_mask = view_mask;
    out.spec_values = {out.key.spec_z_remap, out.key.spec_z_clamp};
    out.output_components = vs.caps.built_in_components + vs.caps.declared_varying_components;
    return out;
}

abi::FragmentShaderGplKey make_fragment_shader_gpl_key(const abi::PsReflection &ps,
                                                       const std::array<uint32_t, 8> &ps_hash,
                                                       uint32_t view_mask, uint32_t dynamic_state_mask,
                                                       uint32_t depth_stencil_bits,
                                                       uint32_t multisample_samples,
                                                       uint32_t spec_alpha_test,
                                                       uint32_t spec_soft_border,
                                                       bool alpha_to_coverage) {
    abi::FragmentShaderGplKey key{};
    key.abi_version = abi::kShaderAbiVersion;
    key.ps_hash = ps_hash;
    key.spec_alpha_test = spec_alpha_test;
    key.spec_soft_border = spec_soft_border ? 1u : 0u;
    key.view_mask = view_mask;
    key.dynamic_state_mask = dynamic_state_mask;
    key.depth_stencil_state_bits = depth_stencil_bits;
    key.multisample_samples = ps.caps.uses_sample_shading ? multisample_samples : 0u;
    key.sample_shading_bits = ps.caps.uses_sample_shading ? 1u | (alpha_to_coverage ? 2u : 0u) : 0u;
    key.inputs = ps.inputs;
    key.outputs = ps.outputs;
    return key;
}

FragmentShaderGplRecipe make_fragment_shader_gpl_recipe(const abi::PsReflection &ps,
                                                        const std::array<uint32_t, 8> &ps_hash,
                                                        uint32_t view_mask, uint32_t dynamic_state_mask,
                                                        uint32_t depth_stencil_bits,
                                                        uint32_t multisample_samples,
                                                        uint32_t spec_alpha_test,
                                                        uint32_t spec_soft_border) {
    FragmentShaderGplRecipe out{};
    out.key = make_fragment_shader_gpl_key(ps, ps_hash, view_mask, dynamic_state_mask, depth_stencil_bits,
                                           multisample_samples, spec_alpha_test, spec_soft_border);
    out.view_mask = view_mask;
    out.include_multisample_state = ps.caps.uses_sample_shading;
    out.multisample_samples = out.key.multisample_samples;
    out.input_components = ps.caps.built_in_components + ps.caps.declared_varying_components;
    out.attachment_count = ps.attachment_count();
    return out;
}

abi::FragmentOutputGplKey make_fragment_output_gpl_key(
    const abi::PsReflection &ps, uint32_t color_attachment_count,
    std::span<const abi::FragmentOutputAttachmentKey> attachments, uint32_t depth_format,
    uint32_t stencil_format, uint32_t sample_count, bool sample_shading_enable,
    float min_sample_shading, bool logic_op_enable, uint32_t logic_op,
    uint32_t dynamic_state_mask, bool alpha_to_coverage) {
    abi::FragmentOutputGplKey key{};
    key.abi_version = abi::kShaderAbiVersion;
    key.dynamic_state_mask = dynamic_state_mask;
    key.sample_count = sample_count ? sample_count : 1u;
    key.sample_shading_enable = sample_shading_enable ? 1u : 0u;
    key.min_sample_shading = sample_shading_enable ? min_sample_shading : 0.0f;
    key.alpha_to_coverage = alpha_to_coverage ? 1u : 0u;
    key.logic_op_enable = logic_op_enable ? 1u : 0u;
    key.logic_op = logic_op_enable ? logic_op : 0u;
    key.color_attachment_count = std::min<uint32_t>(color_attachment_count, abi::kMaxColorOutputs);
    for (uint32_t i = 0; i < key.color_attachment_count && i < attachments.size(); ++i) {
        key.color_attachments[i] = attachments[i];
    }
    key.depth_format = depth_format;
    key.stencil_format = stencil_format;
    key.outputs = ps.outputs;
    return key;
}

abi::GplPairCompatibility check_gpl_pair_compatibility(const abi::VsReflection &vs, const abi::PsReflection &ps,
                                                       bool independent_interpolation_decoration,
                                                       uint32_t max_vs_out_components,
                                                       uint32_t max_ps_in_components) {
    abi::GplPairCompatibility res{};
    if (vs.abi_version != abi::kShaderAbiVersion || ps.abi_version != abi::kShaderAbiVersion) {
        res.diagnostic = "shader ABI version mismatch";
        return res;
    }
    const uint32_t vs_comp = vs.caps.built_in_components + vs.caps.declared_varying_components;
    const uint32_t ps_comp = ps.caps.built_in_components + ps.caps.declared_varying_components;
    if (max_vs_out_components && vs_comp > max_vs_out_components) {
        res.diagnostic = "VS output components exceed device limit";
        return res;
    }
    if (max_ps_in_components && ps_comp > max_ps_in_components) {
        res.diagnostic = "PS input components exceed device limit";
        return res;
    }
    for (const auto &in : ps.inputs) {
        bool loc_found = false;
        for (const auto &v : vs.varyings) {
            if (v.location == in.location) {
                loc_found = true;
                break;
            }
        }
        if (!loc_found) {
            res.diagnostic = "PS input location " + std::to_string(in.location) + " missing from VS outputs";
            return res;
        }
        if (!independent_interpolation_decoration && in.interpolation != abi::InterpolationMode::Perspective) {
            res.needs_monolithic_for_interpolation = true;
        }
    }
    res.interface_valid = true;
    res.gpl_linkable = !res.needs_monolithic_for_interpolation;
    if (res.needs_monolithic_for_interpolation) {
        res.diagnostic = "non-perspective PS interpolation requires monolithic pipeline without independentInterpolationDecoration";
    }
    return res;
}

} // namespace gx2
