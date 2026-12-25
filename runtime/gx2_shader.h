// Shader bytecode translation.
#pragma once
#include "gx2_shader_abi.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace gx2 {
namespace detail {
constexpr bool alu_kill(uint32_t op) {
    return (op >= 0x2C && op <= 0x2F) || op == 0x40 || op == 0x41 || (op >= 0x46 && op <= 0x49);
}
constexpr bool predicate_stack(uint32_t op) {
    return (op >= 0x24 && op <= 0x2B) || (op >= 0x4A && op <= 0x4F);
}
// Only consecutive MAX4 slots participate. A scalar instruction may follow the reduction.
template<class Read>
unsigned max4_width(unsigned remaining, Read word1) {
    unsigned width = 1;
    while (width < std::min(remaining, 4u) && ((word1(width) >> 7) & 0x7ff) == 0x53) ++width;
    return width;
}
// Full groups compare from W back to X. Short groups favor the earlier operand on unordered pairs.
template<class T, class Compare>
T max4(const std::array<T,4> &v, unsigned width, Compare pick) {
    if (width == 4) return pick(v[0], pick(v[1], pick(v[2], v[3], false), false), false);
    if (width == 3) return pick(pick(v[0], v[1], true), v[2], true);
    if (width == 2) return pick(v[0], v[1], true);
    return v[0];
}
bool shader_needs_dispatch(std::span<const uint8_t> code);
// VTX_FETCH uses a shader-computed index and the instruction's format.
constexpr abi::VertexFetch vertex_fetch(uint32_t w0, uint32_t w1, uint32_t w2) {
    const auto type = (w0 >> 5) & 3u;
    const auto fmt = (w1 >> 22) & 63u;
    const auto num = (w1 >> 28) & 3u;
    if ((w0 & (31u | (1u << 23))) || (w1 & ((1u << 7) | (1u << 21))) || (w2 >> 20) ||
        (type != 0 && type != 2) || num == 3 || !abi::kFetchFormatDescs[fmt] || fmt == 0x25 || fmt == 0x26) return {};
    const auto base = type == 0 ? abi::FetchIndexOffset::BaseVertex : abi::FetchIndexOffset::None;
    const auto format = abi::pack_fetch_format(fmt, abi::FetchNumFormat(num), (w1 >> 30) & 1u,
                                               (w2 >> 16) & 3u, true, abi::IndexMode::Vertex, w1 >> 31, base);
    return {((w0 >> 8) & 255u) - 160, format, w2 & 65535u, bool(w2 & (1u << 18))};
}
// Both queries return mip dimensions. GET_NUMBER_OF_SAMPLES puts the sample count in W.
constexpr bool tex_size_query(uint32_t op) { return op == 0x04 || op == 0x05; }
// These pixel TEX operations supply zero before destination selection.
constexpr bool tex_zero_result(uint32_t op, uint32_t w0, uint32_t w1) {
    return (op == 0x09 || op == 0x0a || op == 0x0d || op == 0x0e) && !(w0 & (1u << 23)) && !(w1 & (1u << 7));
}
void share_branch_pops(std::span<const uint8_t> code, uint32_t join, uint32_t &target, uint32_t &pop);
// SRC1_SEL 256..511 with SRC1_REL clear. NEG and ABS leave the exponent unchanged.
constexpr bool static_alu_multiplier(uint32_t w0) { return ((w0 >> 13) & 0x300u) == 0x100u; }
// GET_LERP_FACTORS always writes float one. The other zero-result operations use the texture type.
constexpr bool tex_typed_one(uint32_t op, uint32_t w1) {
    if (op == 9) return false;
    for (unsigned k = 0; k < 4; ++k)
        if (((w1 >> (9 + 3*k)) & 7u) == 5) return true;
    return false;
}
// TEX opcodes that sample with the SET_GRADIENTS_H/V values.
constexpr bool tex_gradients(uint32_t op) { return op == 0x14 || op == 0x16 || op == 0x1C || op == 0x1E; }
constexpr bool explicit_volume_lod(const abi::ViewClass &vc, uint32_t op) {
    return vc.dim == abi::ViewDim::D3 && vc.numeric == abi::NumericClass::Float && (op == 0x11 || op == 0x15);
}
constexpr bool implicit_lod_2d(const abi::ViewClass &vc, uint32_t op) {
    return vc.dim == abi::ViewDim::D2 && !vc.msaa && (op == 0x10 || op == 0x12 || op == 0x18 || op == 0x1A);
}
constexpr uint8_t texel_axes(const abi::ViewClass &vc, uint32_t op, uint32_t w1) {
    return vc.dim == abi::ViewDim::D2 && (op == 0x13 || op == 0x17) ? (~w1 >> 28) & 3u : 0;
}
constexpr bool tex_compare_level(uint32_t op) { return op == 0x19 || op == 0x1A || op == 0x1D || op == 0x1E; }
constexpr float tex_layer_offset(uint32_t w2) {
    const int bits = (w2 >> 10) & 31;
    return (bits >= 16 ? bits - 32 : bits) * 0.5f;
}
// SAMPLE through SAMPLE_LZ and the measured comparison forms through SAMPLE_C_LB.
constexpr bool tex_measured_bias(uint32_t op) { return (op >= 0x10 && op <= 0x13) || (op >= 0x18 && op <= 0x1A); }
constexpr float query_bias(uint32_t w1) { return float((int32_t(w1 << 4) >> 25) * 4); }
// Instruction LOD bias in word 1 bits 21-27, signed with 4 fraction bits. It adds to the LOD or bias operand.
constexpr float tex_lod_bias(uint32_t op, uint32_t w1) {
    const int bits = int((w1 >> 21) & 0x7Fu);
    // Negative SAMPLE_LZ biases stay on the base level, including its coordinate grid.
    if (op == 0x13 && bits >= 64) return 0.0f;
    return tex_measured_bias(op) ? float(bits >= 64 ? bits - 128 : bits) / 16.0f : 0.0f;
}
}

enum class RingStage { None, Export, Geometry, Copy };

enum SamplerDim : uint32_t { kSampler2D, kSampler2DArray, kSamplerCube, kSampler3D, kSampler2DMSAA, kSampler2DMSAARead, kSampler2DArrayMSAA, kSamplerCubeArray, kSamplerCount };

// Legacy SDL GPU path structs (kept until V5 cutover).
struct ShaderSource {
    const uint8_t *code;
    uint32_t size;
    // The shader structure's register words, in host byte order.
    const uint32_t *regs;
    // Byte size of each uniform block the shader declares.
    uint32_t block_sizes[16];
    bool vertex_id = false, rectangle = false, clip_disabled = false, zero_to_one = false;
    bool points = false;
    RingStage ring_stage = RingStage::None;
    uint32_t copy_stride = 0;
};

struct ShaderUse {
    uint32_t samplers = 0, blocks = 0, params = 0, colors = 0;
    uint32_t sampled = 0;
    uint32_t compare_samplers = 0, plain_samplers = 0;
    uint32_t sample_loads = 0;
    uint32_t streams = 0;
    bool ring_read = false;
    bool flow_constants = false;
    uint32_t block_entries[32]{};
    uint32_t referenced_entries[32]{};
    uint8_t sampler_ids[16]{};
    bool registers = false;
    bool flat = false;
    // How many uniform registers and working registers the shader can touch.
    uint32_t register_count = 0, working_registers = 1;
};

struct TranslatedProgram {
    std::string vertex, pixel, stream_compute;
    // Empty when the whole program translated.
    std::string error;
    std::vector<std::string> unsupported;
    ShaderUse vertex_use, pixel_use;
    // Attribute input n of the vertex shader takes the stream with this location.
    std::vector<uint32_t> attribute_semantics;
};

TranslatedProgram translate_program(const ShaderSource &vertex, const ShaderSource &pixel,
                                    const uint32_t sampler_dims[16], const uint32_t vertex_sampler_dims[16] = nullptr,
                                    uint32_t unsigned_color_targets = 0);

// Vulkan 1.3 ABI v1 separate stage translation inputs and outputs.
// POS1..3 pack the enabled miscellaneous and distance vectors in order.
struct ClipExports {
    uint8_t mask = 0, vectors = 0, cull = 0;
    bool used(unsigned bank) const { return (mask | cull) & (15u << (4 * bank)); }
    uint32_t culls() const { return std::popcount(cull); }
    uint32_t count() const { return std::popcount(mask); }
    uint32_t key() const { return mask | (uint32_t(vectors) << 8) | (uint32_t(cull) << 11); }
    uint32_t slot(uint32_t bank) const { return 61 + std::popcount(vectors & (bank ? 3u : 1u)); }
    bool handles(uint32_t index) const {
        return index > 60 && index <= 60u + std::popcount(vectors);
    }
};

struct VsTranslateInput {
    const uint8_t *code = nullptr;
    uint32_t size = 0;
    // Host-order register words: [4..11]=SPI_VS_OUT_ID, [16]=attr count, [17..48]=SQ_VTX_SEMANTIC.
    const uint32_t *regs = nullptr;
    uint32_t reg_count = 52;
    const uint32_t *sampler_dims = nullptr;
    const abi::ViewClass *texture_classes = nullptr;
    bool register_draw = true;
    bool vertex_id = false;
    bool rectangle = false;
    bool points = false;
    bool clip_disabled = false;
    bool zero_to_one = false;
    RingStage ring_stage = RingStage::None;
    uint32_t copy_stride = 0;
    // As abi::StageCompileOptions, which must match for the direct emitter.
    uint32_t clip_distances = 0;
    bool fragment_clip = false;
    bool native_points = false;
    bool vertex_point_size = false;
    ClipExports clip_exports{};
};

struct PsTranslateInput {
    const uint8_t *code = nullptr;
    uint32_t size = 0;
    // Host-order register words: [2]=SPI_PS_IN_CONTROL_0, [4]=input count, [5..36]=SPI_PS_INPUT_CNTL.
    const uint32_t *regs = nullptr;
    uint32_t reg_count = 41;
    std::span<const abi::VaryingDesc> vs_varyings{};
    const uint32_t *sampler_dims = nullptr;
    const abi::ViewClass *texture_classes = nullptr;
    const abi::NumericClass *color_output_classes = nullptr;
    bool register_draw = true;
    bool sample_shading = false;
    uint32_t dual_source_slots = 0;
    bool dispatched = false;
    // Clip distances interpolated from the vertex stage (abi::StageCompileOptions::fragment_clip).
    uint32_t clip_distances = 0;
};

// Immutable snapshot of stage translation inputs used by deferred direct SPIR-V emission.
struct StageSourceSnapshot {
    std::vector<uint8_t> code;
    std::array<uint32_t, 52> regs{};
    uint32_t reg_count = 0;
    std::array<uint32_t, abi::kMaxTextureUnits> sampler_dims{};
    bool has_sampler_dims = false;
    std::array<abi::ViewClass, abi::kMaxTextureUnits> texture_classes{};
    bool has_texture_classes = false;
    std::vector<abi::VaryingDesc> vs_varyings;
    std::array<abi::NumericClass, abi::kMaxColorOutputs> color_output_classes{};
    bool has_color_output_classes = false;
    bool is_vertex = true;
    bool register_draw = true;
    bool vertex_id = false;
    bool rectangle = false;
    bool points = false;
    bool clip_disabled = false;
    bool zero_to_one = false;
    RingStage ring_stage = RingStage::None;
    uint32_t copy_stride = 0;
    bool sample_shading = false;
    uint32_t dual_source_slots = 0;
    bool dispatched = false;
    bool native_points = false;
    bool vertex_point_size = false;
    ClipExports clip_exports{};
};

struct TranslatedVs {
    std::vector<uint32_t> spirv;
    std::array<uint32_t, 8> spirv_hash{};
    bool has_spirv_hash = false;
    // Names the stage's driver cache in the prepared set, when the SPIR-V came from there.
    std::optional<std::array<uint32_t, 8>> prepared;
    std::string glsl;
    abi::VsReflection reflection{};
    abi::StageCompileOptions compile_options{};
    std::shared_ptr<const StageSourceSnapshot> source_snapshot;
    std::string error;
    std::vector<std::string> unsupported;
};

struct TranslatedPs {
    std::vector<uint32_t> spirv;
    std::array<uint32_t, 8> spirv_hash{};
    bool has_spirv_hash = false;
    // Names the stage's driver cache in the prepared set, when the SPIR-V came from there.
    std::optional<std::array<uint32_t, 8>> prepared;
    std::string glsl;
    abi::PsReflection reflection{};
    // Units whose numeric class affects constants without requiring an image binding.
    uint16_t typed_constant_mask = 0;
    abi::StageCompileOptions compile_options{};
    std::shared_ptr<const StageSourceSnapshot> source_snapshot;
    std::string error;
    std::vector<std::string> unsupported;
};

struct StreamCaptureKernel {
    abi::KernelRecipe recipe{};
    abi::StageCapabilities caps{};
    abi::StageCompileOptions compile_options{};
    std::shared_ptr<const StageSourceSnapshot> source_snapshot;
    std::vector<uint32_t> attribute_semantics;
    std::vector<abi::VertexFetch> vertex_fetches;
    struct StaticExports {
        uint64_t words = 0;
        uint64_t export_ends = 0;
    };
    std::array<StaticExports,4> exports{};
    std::vector<std::string> unsupported;
    std::string glsl;
};

struct StreamCapturePlan {
    uint32_t vertex_count = 0;
    uint32_t primitives_needed = 0;
    uint32_t primitives_written = 0;
    uint32_t active_mask = 0;
    std::array<uint32_t, 4> start{};
    std::array<uint32_t, 4> stride{};
    uint32_t total_capture_words = 0;
};

// Stage GLSL + reflection builders (no shaderc dependency; implemented in gx2_shader.cpp).
TranslatedVs translate_vs_glsl(const VsTranslateInput &input, bool emit_glsl = true);
TranslatedPs translate_ps_glsl(const PsTranslateInput &input, bool emit_glsl = true);
StreamCaptureKernel translate_stream_capture_glsl(const VsTranslateInput &input, bool emit_glsl = true);
std::string translate_stream_compute_glsl(const VsTranslateInput &input, abi::KernelRecipe &recipe);

// Stream capture dispatch layout and guest publication targets (host-side metadata).
struct StreamCaptureTarget {
    uint32_t active_mask = 0;
    std::array<uint32_t, 4> start{};
    std::array<uint32_t, 4> stride{};
    std::array<uint64_t, 4> guest_address{};
    std::array<uint64_t, 4> written_words{};
};

struct StreamCaptureDispatch {
    abi::StreamCaptureJobRecord job{};
    abi::KernelRecipe recipe{};
};

struct ConversionDispatch {
    abi::ConversionJobRecord job{};
    abi::KernelRecipe recipe{};
};

struct FullscreenCopyRecipe {
    TranslatedVs vs;
    TranslatedPs ps;
};

struct PreRasterStaticState {
    uint32_t cull_mode = 0;
    uint32_t front_face = 0;
    uint32_t polygon_mode = 0;
    uint32_t depth_clamp = 0;
    uint32_t depth_bias_enable = 0;
    uint32_t rasterizer_discard = 0;
    uint32_t provoking_last = 0;
    float line_width = 1.0f;
};

struct PreRasterGplRecipe {
    abi::PreRasterGplKey key{};
    uint32_t view_mask = 0;
    std::array<uint32_t, 2> spec_ids{abi::kSpecIdZRemap, abi::kSpecIdZClamp};
    std::array<uint32_t, 2> spec_values{};
    uint32_t output_components = 0;
};

struct FragmentShaderGplRecipe {
    abi::FragmentShaderGplKey key{};
    uint32_t view_mask = 0;
    bool include_multisample_state = false;
    uint32_t multisample_samples = 0;
    uint32_t input_components = 0;
    uint32_t attachment_count = 0;
};

// Full Vulkan 1.3 / SPIR-V 1.5 translation and deferred stage compilation entry points (implemented in gx2_shader_vk.cpp).
void compile_stage(TranslatedVs &stage, const abi::StageCompileOptions &options = {});
void compile_stage(TranslatedPs &stage, const abi::StageCompileOptions &options = {});
void compile_stage(StreamCaptureKernel &kernel, const abi::StageCompileOptions &options = {});
TranslatedVs translate_vs(const VsTranslateInput &input, const abi::StageCompileOptions &options = {});
TranslatedPs translate_ps(const PsTranslateInput &input, const abi::StageCompileOptions &options = {});
StreamCaptureKernel translate_stream_capture_program(const VsTranslateInput &input, uint32_t vertex_count = 0,
                                                     uint32_t input_words_per_vertex = 0,
                                                     const StreamCaptureTarget *target = nullptr);
abi::KernelRecipe translate_stream_capture_kernel(const VsTranslateInput &input, uint32_t vertex_count = 0,
                                                  uint32_t input_words_per_vertex = 0,
                                                  const StreamCaptureTarget *target = nullptr);
StreamCapturePlan plan_stream_capture(uint32_t shader_stream_mask, uint64_t vertex_count,
                                      uint32_t per_primitive,
                                      const std::array<uint32_t, 4> &buffer_size_bytes,
                                      const std::array<uint32_t, 4> &buffer_stride_words,
                                      const std::array<uint32_t, 4> &already_written_words,
                                      uint32_t host_only_mask = 0);
abi::KernelRecipe build_conversion_kernel(abi::KernelId id, const abi::ViewClass &src_class = {},
                                          uint32_t dst_vk_format = 0);
// Texel conversion kernels for vk::TexelPipe, dispatched with ConversionJobRecord.
enum class TexelKernel : uint32_t {
    // Tiled packed 8 or 16-bit color elements of src_format to linear RGBA8 words, as
    // latte::expand_packed widens them.
    UnpackPacked,
    // Tiled depth elements of src_format (5, 0x0e, 0x11, 0x12 or 0x1c) to linear words of
    // TexelDepthOut dst_format and, with kConvFlagWriteStencil, the stencil bytes after them.
    UnpackDepth,
    // Linear depth words (src_format 0 float, 1 D24 unorm) and stencil bytes after them to linear
    // guest elements of dst_format, as the CPU depth copy packs them.
    PackDepth,
};
enum class TexelDepthOut : uint32_t { DepthStencilFloats = 0, Float = 1, Unorm24 = 2, DepthStencilUint = 3, StencilUint = 4 };
abi::KernelRecipe build_texel_kernel(TexelKernel kernel);
FullscreenCopyRecipe build_fullscreen_copy_recipe(abi::NumericClass numeric = abi::NumericClass::Float);

// Versioned module key, hash, job record packers, and GPL stage key/recipe builders (implemented in gx2_shader_vk.cpp).
std::vector<uint32_t> make_stage_module_key(std::string_view glsl, const abi::StageCompileOptions &options = {});
std::array<uint32_t, 8> make_stage_module_digest(const TranslatedVs &stage, const abi::StageCompileOptions &options = {});
std::array<uint32_t, 8> make_stage_module_digest(const TranslatedPs &stage, const abi::StageCompileOptions &options = {});
std::array<uint32_t, 8> hash_spirv_words(std::span<const uint32_t> words);
abi::StreamCaptureJobRecord pack_stream_capture_job(uint32_t vertex_count, uint32_t input_words_per_vertex,
                                                    uint64_t inputs_bda, uint64_t capture_bda,
                                                    uint32_t active_mask,
                                                    const std::array<uint32_t, 4> &start,
                                                    const std::array<uint32_t, 4> &stride);
void pack_stream_capture_dispatch(StreamCaptureDispatch &out, uint32_t shader_stream_mask, uint32_t vertex_count,
                                  uint32_t input_words_per_vertex, uint64_t inputs_bda, uint64_t capture_bda,
                                  const StreamCaptureTarget &target);
StreamCaptureDispatch pack_stream_capture_dispatch(uint32_t shader_stream_mask, uint32_t vertex_count,
                                                   uint32_t input_words_per_vertex,
                                                   uint64_t inputs_bda, uint64_t capture_bda,
                                                   const StreamCaptureTarget &target);
abi::ConversionJobRecord pack_conversion_job(abi::KernelId id, uint32_t width, uint32_t height,
                                             uint32_t depth_or_slice, uint32_t src_format, uint32_t dst_format,
                                             uint32_t flags, uint32_t src_pitch, uint32_t dst_pitch,
                                             uint32_t tile_mode, uint32_t swizzle,
                                             uint32_t padded_height, uint32_t tiled_slice_stride,
                                             uint32_t src_byte_size, uint32_t dst_byte_size,
                                             uint64_t src_bda, uint64_t dst_bda);
ConversionDispatch pack_conversion_dispatch(abi::KernelId id, uint32_t width, uint32_t height,
                                            uint32_t depth_or_slice, uint32_t src_format, uint32_t dst_format,
                                            uint32_t flags, uint32_t src_pitch, uint32_t dst_pitch,
                                            uint32_t tile_mode, uint32_t swizzle,
                                            uint32_t padded_height, uint32_t tiled_slice_stride,
                                            uint32_t src_byte_size, uint32_t dst_byte_size,
                                            uint64_t src_bda, uint64_t dst_bda,
                                            const abi::ViewClass &src_class = {},
                                            uint32_t dst_vk_format = 0);

abi::VertexInputGplKey make_vertex_input_gpl_key(uint32_t primitive_topology_class = 0,
                                                 uint32_t primitive_restart_enable = 0,
                                                 uint32_t dynamic_state_mask = 0);
abi::PreRasterGplKey make_pre_raster_gpl_key(const abi::VsReflection &vs, const std::array<uint32_t, 8> &vs_hash,
                                             uint32_t spec_z_remap, uint32_t spec_z_clamp, uint32_t view_mask = 0,
                                             uint32_t dynamic_state_mask = 0,
                                             const PreRasterStaticState &static_state = {},
                                             uint32_t spec_soft_border = 0);
PreRasterGplRecipe make_pre_raster_gpl_recipe(const abi::VsReflection &vs, const std::array<uint32_t, 8> &vs_hash,
                                              uint32_t spec_z_remap, uint32_t spec_z_clamp, uint32_t view_mask = 0,
                                              uint32_t dynamic_state_mask = 0,
                                              const PreRasterStaticState &static_state = {},
                                              uint32_t spec_soft_border = 0);
abi::FragmentShaderGplKey make_fragment_shader_gpl_key(const abi::PsReflection &ps,
                                                       const std::array<uint32_t, 8> &ps_hash,
                                                       uint32_t view_mask = 0, uint32_t dynamic_state_mask = 0,
                                                       uint32_t depth_stencil_bits = 0,
                                                       uint32_t multisample_samples = 0,
                                                       uint32_t spec_alpha_test = 0,
                                                       uint32_t spec_soft_border = 0,
                                                       bool alpha_to_coverage = false);
FragmentShaderGplRecipe make_fragment_shader_gpl_recipe(const abi::PsReflection &ps,
                                                        const std::array<uint32_t, 8> &ps_hash,
                                                        uint32_t view_mask = 0, uint32_t dynamic_state_mask = 0,
                                                        uint32_t depth_stencil_bits = 0,
                                                        uint32_t multisample_samples = 0,
                                                        uint32_t spec_alpha_test = 0,
                                                        uint32_t spec_soft_border = 0);
abi::FragmentOutputGplKey make_fragment_output_gpl_key(
    const abi::PsReflection &ps, uint32_t color_attachment_count,
    std::span<const abi::FragmentOutputAttachmentKey> attachments, uint32_t depth_format = 0,
    uint32_t stencil_format = 0, uint32_t sample_count = 1, bool sample_shading_enable = false,
    float min_sample_shading = 0.0f, bool logic_op_enable = false, uint32_t logic_op = 0,
    uint32_t dynamic_state_mask = 0, bool alpha_to_coverage = false);
abi::GplPairCompatibility check_gpl_pair_compatibility(const abi::VsReflection &vs, const abi::PsReflection &ps,
                                                       bool independent_interpolation_decoration,
                                                       uint32_t max_vs_out_components = 0,
                                                       uint32_t max_ps_in_components = 0);

} // namespace gx2
