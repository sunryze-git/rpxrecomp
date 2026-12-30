#include "gx2_vk_pipeline.h"
#include "gx2_vk_debug.h"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <cstring>

namespace gx2::vk {
namespace {
VkBlendFactor factor(uint32_t f, bool alpha) {
    constexpr VkBlendFactor values[] = {VK_BLEND_FACTOR_ZERO,
                                        VK_BLEND_FACTOR_ONE,
                                        VK_BLEND_FACTOR_SRC_COLOR,
                                        VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
                                        VK_BLEND_FACTOR_SRC_ALPHA,
                                        VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                                        VK_BLEND_FACTOR_DST_ALPHA,
                                        VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
                                        VK_BLEND_FACTOR_DST_COLOR,
                                        VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
                                        VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,
                                        VK_BLEND_FACTOR_SRC_ALPHA,
                                        VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                                        VK_BLEND_FACTOR_CONSTANT_COLOR,
                                        VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
                                        VK_BLEND_FACTOR_SRC1_COLOR,
                                        VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR,
                                        VK_BLEND_FACTOR_SRC1_ALPHA,
                                        VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA,
                                        VK_BLEND_FACTOR_CONSTANT_ALPHA,
                                        VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA};
    if (f >= std::size(values)) throw std::invalid_argument("unsupported GX2 blend factor");
    return alpha && f == 10 ? VK_BLEND_FACTOR_ONE : values[f];
}
VkBlendOp operation(uint32_t op) {
    constexpr VkBlendOp values[]{VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_MIN, VK_BLEND_OP_MAX,
                                 VK_BLEND_OP_REVERSE_SUBTRACT};
    if (op >= std::size(values)) throw std::invalid_argument("unsupported GX2 blend operation");
    return values[op];
}

template<class Cache, class Build>
PipelinePtr cached_library(std::mutex &lock, Cache &cache, std::vector<uint32_t> key, Build build) {
    std::shared_future<PipelinePtr> future;
    std::promise<PipelinePtr> promise;
    bool owner = false;
    {
        std::lock_guard guard(lock);
        auto [it, inserted] = cache.entries.try_emplace(key);
        it->second.last_used = ++cache.epoch;
        if (!inserted) {
            future = it->second.future;
        } else {
            future = promise.get_future().share();
            it->second.future = future;
            owner = true;
            if (cache.entries.size() > 8192) {
                auto victim = cache.entries.end();
                for (auto cur = cache.entries.begin(); cur != cache.entries.end(); ++cur) {
                    if (cur == it) continue;
                    if (victim == cache.entries.end() || cur->second.last_used < victim->second.last_used) victim = cur;
                }
                if (victim != cache.entries.end()) cache.entries.erase(victim);
            }
        }
    }
    if (!owner) return future.get();
    try {
        auto pipeline = build();
        promise.set_value(pipeline);
        return pipeline;
    } catch (...) {
        {
            std::lock_guard guard(lock);
            cache.entries.erase(key);
        }
        promise.set_exception(std::current_exception());
        throw;
    }
}

template<class Key>
std::vector<uint32_t> words(const Key &key) {
    std::vector<uint32_t> out;
    key.serialize(out);
    return out;
}

}

VkPrimitiveTopology topology_class(VkPrimitiveTopology topology) {
    switch (topology) {
    case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
    case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP:
    case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY;
    case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY;
    default: return topology;
    }
}

Module::Module(VkDevice device, const std::vector<uint32_t> &words) : device(device) {
    if (words.empty()) throw std::invalid_argument("empty Vulkan shader");
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = words.size() * sizeof(uint32_t);
    ci.pCode = words.data();
    check(vkCreateShaderModule(device, &ci, nullptr, &handle), "create shader module");
}
Module::~Module() { vkDestroyShaderModule(device, handle, nullptr); }

namespace {
bool enabled(const char *name) {
    const char *text = std::getenv(name);
    return text && text[0] == '1' && !text[1];
}

std::atomic<bool> &fast_math() {
    static std::atomic<bool> value{enabled("RECOMP_LATTE_FAST_MATH")};
    return value;
}

std::atomic<bool> &exact_math() {
    static std::atomic<bool> value{enabled("RECOMP_LATTE_EXACT_MULADD")};
    return value;
}
} // namespace

bool fast_shader_math() { return fast_math().load(std::memory_order_relaxed); }
bool exact_multiply_add() { return exact_math().load(std::memory_order_relaxed); }
void set_fast_shader_math(bool on) { fast_math().store(on, std::memory_order_relaxed); }
void set_exact_multiply_add(bool on) { exact_math().store(on, std::memory_order_relaxed); }

bool uses_second_source(const Blend &blend) {
    auto second = [](uint32_t value) { return value >= 15 && value <= 18; };
    return second(blend.color_src) || second(blend.color_dst) || second(blend.alpha_src) || second(blend.alpha_dst);
}

VkColorBlendEquationEXT make_blend_equation(const std::array<uint32_t, 6> &blend) {
    VkColorBlendEquationEXT eq{};
    eq.srcColorBlendFactor = factor(blend[0], false);
    eq.dstColorBlendFactor = factor(blend[1], false);
    eq.colorBlendOp = operation(blend[2]);
    eq.srcAlphaBlendFactor = factor(blend[3], true);
    eq.dstAlphaBlendFactor = factor(blend[4], true);
    eq.alphaBlendOp = operation(blend[5]);
    return eq;
}

VkLogicOp make_logic_op(uint32_t logic) {
    // GX2 ROP3 repeats the two-input truth table in both nibbles. Vulkan names
    // the truth table with the bit order reversed (COPY is 0xcc vs enum 3).
    const unsigned nibble = logic & 15u;
    return VkLogicOp((nibble & 1u) << 3 | (nibble & 2u) << 1 | (nibble & 4u) >> 1 | (nibble & 8u) >> 3);
}

PipelineState canonicalize_pipeline_state(const Device &device, PipelineState state) {
    if (device.eds3_blend) {
        for (auto &c : state.colors) {
            c.mask = 0;
            c.blend_enable = false;
            c.blend = {};
        }
    }
    if (device.eds3_alpha_to_coverage) state.alpha_to_coverage = false;
    if (device.eds3_logic_op) state.logic = 0xcc;
    if (device.eds3_depth_clamp) state.clamp_z = false;
    if (device.eds3_depth_clip_neg1_to_1) state.remap_z = false;
    if (device.eds3_provoking_vertex) state.provoking_last = false;
    if (!device.enabled.fillModeNonSolid) state.wireframe = false;
    return state;
}

std::shared_ptr<Module> PipelineFactory::cached_module(const std::array<uint32_t, 8> &hash,
                                                       const std::vector<uint32_t> &spirv) {
    {
        std::lock_guard guard(modules_lock);
        if (auto it = modules.find(hash); it != modules.end()) {
            it->second.last_used = ++module_epoch;
            return it->second.module;
        }
    }
    auto mod = std::make_shared<Module>(device.logical(), spirv);
    std::lock_guard guard(modules_lock);
    auto [it, inserted] = modules.try_emplace(hash, ModuleEntry{mod, ++module_epoch});
    if (!inserted) {
        it->second.last_used = ++module_epoch;
        return it->second.module;
    }
    if (modules.size() > 2048) {
        auto victim = modules.end();
        for (auto cur = modules.begin(); cur != modules.end(); ++cur) {
            if (cur == it) continue;
            if (victim == modules.end() || cur->second.last_used < victim->second.last_used) victim = cur;
        }
        if (victim != modules.end()) modules.erase(victim);
    }
    return mod;
}

PipelineFactory::Build PipelineFactory::build(const PipelineState &s, const TranslatedVs &vs, const TranslatedPs &ps,
                                              const Parallel &parallel, const StageCache &caches) {
    const auto &limits = device.properties.limits;
    const auto &v = vs.reflection.caps;
    const auto &p = ps.reflection.caps;
    if (v.built_in_components + v.declared_varying_components > limits.maxVertexOutputComponents ||
        p.built_in_components + p.declared_varying_components > limits.maxFragmentInputComponents ||
        s.color_count != ps.reflection.attachment_count() || s.color_count > s.colors.size())
        throw std::invalid_argument("GX2 shader interface exceeds device limits or differs from attachments");
    if (p.uses_dual_source_blend &&
        (!device.enabled.dualSrcBlend || s.color_count > limits.maxFragmentDualSrcAttachments))
        throw std::invalid_argument("unsupported GX2 dual-source draw");
    if ((s.logic != 0xcc && !device.enabled.logicOp) || (s.sample_shading && !device.enabled.sampleRateShading))
        throw std::invalid_argument("unsupported GX2 logic operation or sample shading");
    const bool dynamic_depth_clamp = device.eds3_depth_clamp;
    const bool dynamic_depth_clip_neg1_to_1 = device.eds3_depth_clip_neg1_to_1;
    const bool dynamic_provoking = device.eds3_provoking_vertex;
    const bool dynamic_blend = device.eds3_blend && s.color_count > 0;
    const bool dynamic_logic = device.eds3_logic_op;
    std::array<uint32_t, 3> vs_spec{device.depth_clip_control ? 0u : uint32_t(s.remap_z),
                                    s.clamp_z && !device.enabled.depthClamp, s.vs_soft_border};
    VkSpecializationMapEntry vs_offsets[] = {
        {abi::kSpecIdZRemap, 0, 4}, {abi::kSpecIdZClamp, 4, 4}, {abi::kSpecIdSoftBorder, 8, 4}};
    VkSpecializationInfo vs_specialize{3, vs_offsets, sizeof(vs_spec), vs_spec.data()};
    std::array<uint32_t, 2> ps_spec{s.alpha_test, s.ps_textures != PsTextureMode::Normal};
    VkSpecializationMapEntry ps_offsets[] = {{abi::kSpecIdAlphaTest, 0, 4}, {abi::kSpecIdSoftBorder, 4, 4}};
    VkSpecializationInfo ps_specialize{2, ps_offsets, sizeof(ps_spec), ps_spec.data()};
    VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                                 {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].pSpecializationInfo = &vs_specialize;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].pSpecializationInfo = &ps_specialize;
    stages[0].pName = stages[1].pName = "main";
    std::array<VkFormat, abi::kMaxColorOutputs> formats{};
    std::array<VkPipelineColorBlendAttachmentState, abi::kMaxColorOutputs> attachments{};
    for (unsigned i = 0; i < s.color_count; ++i) {
        const auto &c = s.colors[i];
        formats[i] = c.format;
        if (dynamic_blend) continue;
        auto &a = attachments[i];
        a.colorWriteMask = c.mask;
        if (!c.blend_enable) continue;
        if (!(device.optimal_features(c.format) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT))
            throw std::invalid_argument("GX2 requests blending on a non-blendable target");
        const auto eq = make_blend_equation(c.blend);
        a.blendEnable = true;
        a.srcColorBlendFactor = eq.srcColorBlendFactor;
        a.dstColorBlendFactor = eq.dstColorBlendFactor;
        a.colorBlendOp = eq.colorBlendOp;
        a.srcAlphaBlendFactor = eq.srcAlphaBlendFactor;
        a.dstAlphaBlendFactor = eq.dstAlphaBlendFactor;
        a.alphaBlendOp = eq.alphaBlendOp;
    }
    VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rendering.colorAttachmentCount = s.color_count;
    rendering.pColorAttachmentFormats = formats.data();
    rendering.depthAttachmentFormat = s.depth;
    rendering.stencilAttachmentFormat = s.stencil;
    VkPipelineVertexInputStateCreateInfo inputs{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = topology_class(s.primitive);
    VkPipelineViewportDepthClipControlCreateInfoEXT depth_clip_ctl{
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_DEPTH_CLIP_CONTROL_CREATE_INFO_EXT};
    depth_clip_ctl.negativeOneToOne = s.remap_z ? VK_TRUE : VK_FALSE;
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    if (device.depth_clip_control && !dynamic_depth_clip_neg1_to_1) viewport.pNext = &depth_clip_ctl;
    VkPipelineRasterizationProvokingVertexStateCreateInfoEXT provoking{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT};
    provoking.provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.lineWidth = 1;
    raster.polygonMode = s.wireframe ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
    raster.depthClampEnable = !dynamic_depth_clamp && s.clamp_z && device.enabled.depthClamp;
    if (!dynamic_provoking && s.provoking_last) raster.pNext = &provoking;
    VkPipelineRasterizationLineStateCreateInfoEXT line{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_EXT};
    const bool bresenham = device.bresenham_lines && ia.topology == VK_PRIMITIVE_TOPOLOGY_LINE_LIST &&
                           s.samples == VK_SAMPLE_COUNT_1_BIT && !s.sample_shading && !s.alpha_to_coverage;
    if (bresenham) {
        line.lineRasterizationMode = VK_LINE_RASTERIZATION_MODE_BRESENHAM_EXT;
        line.pNext = raster.pNext;
        raster.pNext = &line;
    }
    // XY clipping always stays on; this only states the Z clipping depth clamp implies. A dynamic
    // depth clamp keeps the implied rule.
    VkPipelineRasterizationDepthClipStateCreateInfoEXT depth_clip{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT};
    depth_clip.depthClipEnable = !raster.depthClampEnable;
    if (device.depth_clip_enable && !dynamic_depth_clamp) {
        depth_clip.pNext = raster.pNext;
        raster.pNext = &depth_clip;
    }
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = s.samples;
    ms.sampleShadingEnable = s.sample_shading;
    ms.minSampleShading = s.sample_shading ? 1.f : 0.f;
    ms.alphaToCoverageEnable = s.alpha_to_coverage;
    if (s.sample_mask != ~0u) ms.pSampleMask = &s.sample_mask;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = s.color_count;
    blend.pAttachments = attachments.data();
    blend.logicOpEnable = !dynamic_logic && (s.logic != 0xcc);
    blend.logicOp = dynamic_logic ? VK_LOGIC_OP_COPY : make_logic_op(s.logic);
    const std::array input_states{VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE};
    std::vector<VkDynamicState> vertex_states{VK_DYNAMIC_STATE_VIEWPORT,          VK_DYNAMIC_STATE_SCISSOR,
                                              VK_DYNAMIC_STATE_CULL_MODE,         VK_DYNAMIC_STATE_FRONT_FACE,
                                              VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_DEPTH_BIAS,
                                              VK_DYNAMIC_STATE_LINE_WIDTH};
    if (dynamic_depth_clamp) vertex_states.push_back(VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT);
    if (dynamic_depth_clip_neg1_to_1) vertex_states.push_back(VK_DYNAMIC_STATE_DEPTH_CLIP_NEGATIVE_ONE_TO_ONE_EXT);
    if (dynamic_provoking) vertex_states.push_back(VK_DYNAMIC_STATE_PROVOKING_VERTEX_MODE_EXT);
    const std::array fragment_states{VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,  VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
                                     VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,   VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
                                     VK_DYNAMIC_STATE_STENCIL_OP,         VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
                                     VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
    std::vector<VkDynamicState> output_states{VK_DYNAMIC_STATE_BLEND_CONSTANTS};
    if (device.eds3_alpha_to_coverage) output_states.push_back(VK_DYNAMIC_STATE_ALPHA_TO_COVERAGE_ENABLE_EXT);
    if (s.dynamic_sample_mask(device)) output_states.push_back(VK_DYNAMIC_STATE_SAMPLE_MASK_EXT);
    if (dynamic_blend) {
        output_states.push_back(VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT);
        output_states.push_back(VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT);
        output_states.push_back(VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT);
    }
    if (dynamic_logic) {
        output_states.push_back(VK_DYNAMIC_STATE_LOGIC_OP_ENABLE_EXT);
        output_states.push_back(VK_DYNAMIC_STATE_LOGIC_OP_EXT);
    }
    auto make = [&](VkGraphicsPipelineCreateInfo ci, std::span<const VkDynamicState> states,
                    const std::optional<StageDigest> &prepared = {}) {
        VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dynamic.dynamicStateCount = states.size();
        dynamic.pDynamicStates = states.data();
        ci.pDynamicState = &dynamic;
        const auto own = prepared ? (caches ? caches : stage_cache)(*prepared) : nullptr;
        return std::make_shared<Pipeline>(device, ci, own ? own->handle : device.pipeline_cache());
    };
    const auto layout = device.descriptors().graphics;
    const auto compatibility =
        check_gpl_pair_compatibility(vs.reflection, ps.reflection, device.independent_interpolation);
    if (!compatibility.interface_valid) throw std::invalid_argument(compatibility.diagnostic);
    const auto vs_hash = vs.has_spirv_hash ? vs.spirv_hash : hash_spirv_words(vs.spirv);
    const auto ps_hash = ps.has_spirv_hash ? ps.spirv_hash : hash_spirv_words(ps.spirv);
    if (!parallel || !device.fast_pipeline_link || !compatibility.gpl_linkable) {
        std::shared_ptr<Module> vertex, pixel;
        VkShaderModuleCreateInfo vs_mod_ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        VkShaderModuleCreateInfo ps_mod_ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        if (device.maintenance5) {
            if (vs.spirv.empty() || ps.spirv.empty()) throw std::invalid_argument("empty Vulkan shader");
            vs_mod_ci.codeSize = vs.spirv.size() * sizeof(uint32_t);
            vs_mod_ci.pCode = vs.spirv.data();
            stages[0].pNext = &vs_mod_ci;
            ps_mod_ci.codeSize = ps.spirv.size() * sizeof(uint32_t);
            ps_mod_ci.pCode = ps.spirv.data();
            stages[1].pNext = &ps_mod_ci;
        } else {
            vertex = cached_module(vs_hash, vs.spirv);
            pixel = cached_module(ps_hash, ps.spirv);
            stages[0].module = vertex->handle;
            stages[1].module = pixel->handle;
        }
        std::vector<VkDynamicState> states;
        states.reserve(input_states.size() + vertex_states.size() + fragment_states.size() + output_states.size());
        states.insert(states.end(), input_states.begin(), input_states.end());
        states.insert(states.end(), vertex_states.begin(), vertex_states.end());
        states.insert(states.end(), fragment_states.begin(), fragment_states.end());
        states.insert(states.end(), output_states.begin(), output_states.end());
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rendering};
        ci.stageCount = 2;
        ci.pStages = stages;
        ci.pVertexInputState = &inputs;
        ci.pInputAssemblyState = &ia;
        ci.pViewportState = &viewport;
        ci.pRasterizationState = &raster;
        ci.pMultisampleState = &ms;
        ci.pDepthStencilState = &ds;
        ci.pColorBlendState = &blend;
        ci.layout = layout;
        return {make(ci, states), {}};
    }

    auto library = [&](VkGraphicsPipelineCreateInfo ci, VkGraphicsPipelineLibraryFlagsEXT flags,
                       std::span<const VkDynamicState> states, const std::optional<StageDigest> &prepared = {}) {
        VkGraphicsPipelineLibraryCreateInfoEXT subset{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
        subset.flags = flags;
        subset.pNext = ci.pNext;
        ci.pNext = &subset;
        ci.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT;
        return make(ci, states, prepared);
    };
    PipelineLibraries parts;
    const uint32_t topology = ia.topology == VK_PRIMITIVE_TOPOLOGY_POINT_LIST  ? 1
                              : ia.topology == VK_PRIMITIVE_TOPOLOGY_LINE_LIST ? 2
                                                                               : 3;
    constexpr auto dynamic_mask = [](size_t count) { return (1u << count) - 1; };
    parts[0] = cached_library(
        libraries_lock, libraries[0],
        words(make_vertex_input_gpl_key(topology, false, dynamic_mask(input_states.size()))), [&] {
            VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
            ci.pVertexInputState = &inputs;
            ci.pInputAssemblyState = &ia;
            return library(ci, VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT, input_states);
        });
    PreRasterStaticState static_raster{};
    static_raster.polygon_mode = uint32_t(raster.polygonMode);
    static_raster.depth_clamp = dynamic_depth_clamp ? 0u : uint32_t(raster.depthClampEnable);
    static_raster.provoking_last = dynamic_provoking ? 0u : uint32_t(s.provoking_last);
    const uint32_t pre_dynamic_mask =
        dynamic_mask(7) | (dynamic_depth_clamp ? (1u << 7) : 0u) | (dynamic_provoking ? (1u << 8) : 0u) |
        (dynamic_depth_clip_neg1_to_1 ? (1u << 9) : 0u) | (device.depth_clip_control ? (1u << 10) : 0u);
    const uint32_t key_z_remap = dynamic_depth_clip_neg1_to_1 ? 0u : uint32_t(s.remap_z);
    auto pre_key = make_pre_raster_gpl_key(vs.reflection, vs_hash, key_z_remap, vs_spec[1], 0, pre_dynamic_mask,
                                           static_raster, vs_spec[2]);
    auto vertex = [&] {
        std::shared_ptr<Module> module;
        VkShaderModuleCreateInfo mod_ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        auto stage = stages[0];
        if (device.maintenance5) {
            if (vs.spirv.empty()) throw std::invalid_argument("empty Vulkan shader");
            mod_ci.codeSize = vs.spirv.size() * sizeof(uint32_t);
            mod_ci.pCode = vs.spirv.data();
            stage.pNext = &mod_ci;
        } else {
            module = cached_module(vs_hash, vs.spirv);
            stage.module = module->handle;
        }
        // Validation layers can temporarily clear ignored color formats in the caller's pNext chain.
        auto stage_rendering = rendering;
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &stage_rendering};
        ci.stageCount = 1;
        ci.pStages = &stage;
        ci.pViewportState = &viewport;
        ci.pRasterizationState = &raster;
        ci.layout = layout;
        return library(ci, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, vertex_states, vs.prepared);
    };
    const VkSampleCountFlags fragment_samples = s.sample_shading ? s.samples : 0;
    auto fragment_key = make_fragment_shader_gpl_key(ps.reflection, ps_hash, 0, dynamic_mask(fragment_states.size()), 0,
                                                     fragment_samples, ps_spec[0], ps_spec[1], s.alpha_to_coverage);
    auto fragment = [&] {
        std::shared_ptr<Module> module;
        VkShaderModuleCreateInfo mod_ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        auto stage = stages[1];
        if (device.maintenance5) {
            if (ps.spirv.empty()) throw std::invalid_argument("empty Vulkan shader");
            mod_ci.codeSize = ps.spirv.size() * sizeof(uint32_t);
            mod_ci.pCode = ps.spirv.data();
            stage.pNext = &mod_ci;
        } else {
            module = cached_module(ps_hash, ps.spirv);
            stage.module = module->handle;
        }
        auto stage_rendering = rendering;
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &stage_rendering};
        ci.stageCount = 1;
        ci.pStages = &stage;
        ci.pDepthStencilState = &ds;
        if (s.sample_shading) ci.pMultisampleState = &ms;
        ci.layout = layout;
        // The prepared set holds only the variant that tests alpha.
        const bool prepared = !ps.reflection.caps.uses_alpha_test || (s.alpha_test & abi::kAlphaTestEnable);
        return library(ci, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, fragment_states,
                       prepared ? ps.prepared : std::nullopt);
    };
    auto fragment_words = words(fragment_key);
    if (s.sample_shading) fragment_words.push_back(s.sample_mask);
    auto pre_words = words(pre_key);
    if (bresenham) pre_words.push_back(line.lineRasterizationMode);
    parallel([&] { parts[1] = cached_library(libraries_lock, libraries[1], std::move(pre_words), vertex); },
             [&] { parts[2] = cached_library(libraries_lock, libraries[2], std::move(fragment_words), fragment); });
    if (!parts[1] || !parts[2]) return {};
    std::array<abi::FragmentOutputAttachmentKey, abi::kMaxColorOutputs> output_attachments{};
    for (unsigned i = 0; i < s.color_count; ++i) {
        const auto &color = s.colors[i];
        if (dynamic_blend) output_attachments[i] = {uint32_t(color.format), 0u, false, {}};
        else output_attachments[i] = {uint32_t(color.format), color.mask, color.blend_enable, color.blend};
    }
    const uint32_t out_dynamic_mask = 1u | (dynamic_blend ? (7u << 1) : 0u) | (dynamic_logic ? (3u << 4) : 0u) |
                                      (s.dynamic_sample_mask(device) ? (1u << 7) : 0u) |
                                      (device.eds3_alpha_to_coverage ? (1u << 8) : 0u);
    auto output_key = make_fragment_output_gpl_key(
        ps.reflection, s.color_count, output_attachments, s.depth, s.stencil, s.samples, s.sample_shading,
        ms.minSampleShading, dynamic_logic ? false : bool(blend.logicOpEnable),
        dynamic_logic ? 0u : uint32_t(blend.logicOp), out_dynamic_mask, s.alpha_to_coverage);
    auto output_words = words(output_key);
    output_words.push_back(s.sample_mask);
    parts[3] = cached_library(libraries_lock, libraries[3], std::move(output_words), [&] {
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rendering};
        ci.pMultisampleState = &ms;
        ci.pColorBlendState = &blend;
        return library(ci, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT, output_states);
    });
    return {link(parts, false), parts};
}

PipelinePtr PipelineFactory::link(const PipelineLibraries &parts, bool optimize) {
    std::array<VkPipeline, 4> handles;
    std::ranges::transform(parts, handles.begin(), [](const auto &part) { return part->handle; });
    VkPipelineLibraryCreateInfoKHR libraries{VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR};
    libraries.libraryCount = handles.size();
    libraries.pLibraries = handles.data();
    VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &libraries};
    ci.layout = device.descriptors().graphics;
    if (optimize) ci.flags = VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT;
    return std::make_shared<Pipeline>(device, ci, device.pipeline_cache());
}

PipelineCache::PipelineCache(Device &device, std::span<const std::byte> data) : device(device) {
    VkPipelineCacheCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    info.initialDataSize = data.size();
    info.pInitialData = data.data();
    check(vkCreatePipelineCache(device.logical(), &info, nullptr, &handle), "create a pipeline cache");
}

PipelineCache::~PipelineCache() { vkDestroyPipelineCache(device.logical(), handle, nullptr); }

std::vector<std::byte> PipelineCache::data() const {
    size_t size = 0;
    check(vkGetPipelineCacheData(device.logical(), handle, &size, nullptr), "read a pipeline cache");
    std::vector<std::byte> out(size);
    check(vkGetPipelineCacheData(device.logical(), handle, &size, out.data()), "read a pipeline cache");
    out.resize(size);
    return out;
}

Pipeline::Pipeline(Device &device, const VkGraphicsPipelineCreateInfo &ci, VkPipelineCache cache) : device(device) {
    check(vkCreateGraphicsPipelines(device.logical(), cache, 1, &ci, nullptr, &handle), "create GX2 raster pipeline");
}

Pipeline::~Pipeline() { vkDestroyPipeline(device.logical(), handle, nullptr); }

bool DrawState::uses_blend_constants() const {
    auto constant = [](VkBlendFactor f) {
        return f == VK_BLEND_FACTOR_CONSTANT_COLOR || f == VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR ||
               f == VK_BLEND_FACTOR_CONSTANT_ALPHA || f == VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
    };
    for (unsigned i = 0; i < color_count; ++i) {
        if (!color_blend_enable[i]) continue;
        const auto &eq = color_blend_equation[i];
        if (constant(eq.srcColorBlendFactor) || constant(eq.dstColorBlendFactor) || constant(eq.srcAlphaBlendFactor) ||
            constant(eq.dstAlphaBlendFactor))
            return true;
    }
    return false;
}

void DrawState::record(const Device &device, VkCommandBuffer cmd, const DrawState *previous) const {
    auto same_f = [](float a, float b) { return std::bit_cast<uint32_t>(a) == std::bit_cast<uint32_t>(b); };
    if (!previous || !same_f(viewport.x, previous->viewport.x) || !same_f(viewport.y, previous->viewport.y) ||
        !same_f(viewport.width, previous->viewport.width) || !same_f(viewport.height, previous->viewport.height) ||
        !same_f(viewport.minDepth, previous->viewport.minDepth) ||
        !same_f(viewport.maxDepth, previous->viewport.maxDepth))
        vkCmdSetViewport(cmd, 0, 1, &viewport);
    if (!previous || scissor.offset.x != previous->scissor.offset.x || scissor.offset.y != previous->scissor.offset.y ||
        scissor.extent.width != previous->scissor.extent.width ||
        scissor.extent.height != previous->scissor.extent.height)
        vkCmdSetScissor(cmd, 0, 1, &scissor);
    if (!previous || cull != previous->cull) device.cmd_set_cull_mode(cmd, cull);
    if (!previous || front_face != previous->front_face) device.cmd_set_front_face(cmd, front_face);
    if (!previous || primitive != previous->primitive) device.cmd_set_primitive_topology(cmd, primitive);
    if (!previous) device.cmd_set_primitive_restart_enable(cmd, VK_FALSE);
    if (!previous || depth_test != previous->depth_test) device.cmd_set_depth_test_enable(cmd, depth_test);
    if (!previous || depth_write != previous->depth_write) device.cmd_set_depth_write_enable(cmd, depth_write);
    if (!previous || (depth_test && (!previous->depth_test || depth_compare != previous->depth_compare)))
        device.cmd_set_depth_compare_op(cmd, depth_compare);
    if (!previous || stencil_test != previous->stencil_test) device.cmd_set_stencil_test_enable(cmd, stencil_test);
    if (!previous || stencil_test) {
        const bool full = !previous || !previous->stencil_test;
        auto face = [&](VkStencilFaceFlags flags, const VkStencilOpState &s, const VkStencilOpState *prev) {
            if (full || s.failOp != prev->failOp || s.passOp != prev->passOp || s.depthFailOp != prev->depthFailOp ||
                s.compareOp != prev->compareOp)
                device.cmd_set_stencil_op(cmd, flags, s.failOp, s.passOp, s.depthFailOp, s.compareOp);
            if (full || s.compareMask != prev->compareMask) vkCmdSetStencilCompareMask(cmd, flags, s.compareMask);
            if (full || s.writeMask != prev->writeMask) vkCmdSetStencilWriteMask(cmd, flags, s.writeMask);
            if (full || s.reference != prev->reference) vkCmdSetStencilReference(cmd, flags, s.reference);
        };
        face(VK_STENCIL_FACE_FRONT_BIT, front, previous ? &previous->front : nullptr);
        face(VK_STENCIL_FACE_BACK_BIT, back, previous ? &previous->back : nullptr);
    }
    if (!previous || depth_bias != previous->depth_bias) device.cmd_set_depth_bias_enable(cmd, depth_bias);
    if (!previous ||
        (depth_bias && (!previous->depth_bias || absolute_bias != previous->absolute_bias ||
                        !same_f(bias_constant, previous->bias_constant) || !same_f(bias_clamp, previous->bias_clamp) ||
                        !same_f(bias_slope, previous->bias_slope)))) {
        if (absolute_bias) {
            VkDepthBiasRepresentationInfoEXT rep{VK_STRUCTURE_TYPE_DEPTH_BIAS_REPRESENTATION_INFO_EXT};
            rep.depthBiasRepresentation = device.depth_bias_representation;
            rep.depthBiasExact = rep.depthBiasRepresentation != VK_DEPTH_BIAS_REPRESENTATION_FLOAT_EXT;
            VkDepthBiasInfoEXT bias{VK_STRUCTURE_TYPE_DEPTH_BIAS_INFO_EXT, &rep, bias_constant, bias_clamp, bias_slope};
            device.cmd_set_depth_bias2(cmd, &bias);
        } else vkCmdSetDepthBias(cmd, bias_constant, bias_clamp, bias_slope);
    }
    if (!previous || !same_f(line_width, previous->line_width)) vkCmdSetLineWidth(cmd, line_width);
    if (!previous || (uses_blend_constants() && (!previous->uses_blend_constants() ||
                                                 std::memcmp(constants, previous->constants, sizeof(constants)) != 0)))
        vkCmdSetBlendConstants(cmd, constants);
    if (device.eds3_alpha_to_coverage && (!previous || alpha_to_coverage != previous->alpha_to_coverage))
        device.cmd_set_alpha_to_coverage_enable(cmd, alpha_to_coverage);
    if (device.eds3_depth_clamp && (!previous || depth_clamp != previous->depth_clamp))
        device.cmd_set_depth_clamp_enable(cmd, depth_clamp ? VK_TRUE : VK_FALSE);
    if (device.eds3_depth_clip_neg1_to_1 && (!previous || depth_clip_neg1_to_1 != previous->depth_clip_neg1_to_1))
        device.cmd_set_depth_clip_neg1_to_1(cmd, depth_clip_neg1_to_1 ? VK_TRUE : VK_FALSE);
    if (device.eds3_provoking_vertex && (!previous || provoking_last != previous->provoking_last))
        device.cmd_set_provoking_vertex_mode(cmd, provoking_last ? VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT
                                                                 : VK_PROVOKING_VERTEX_MODE_FIRST_VERTEX_EXT);
    if (device.eds3_logic_op) {
        if (!previous || logic_op_enable != previous->logic_op_enable)
            device.cmd_set_logic_op_enable(cmd, logic_op_enable ? VK_TRUE : VK_FALSE);
        if (!previous || (logic_op_enable && (!previous->logic_op_enable || logic_op != previous->logic_op)))
            device.cmd_set_logic_op(cmd, logic_op);
    }
    if (mask_samples && (!previous || mask_samples != previous->mask_samples || sample_mask != previous->sample_mask))
        device.cmd_set_sample_mask(cmd, mask_samples, &sample_mask);
    if (device.eds3_blend && color_count > 0) {
        const bool count_grew = !previous || color_count > previous->color_count;
        if (count_grew || std::memcmp(color_blend_enable.data(), previous->color_blend_enable.data(),
                                      color_count * sizeof(VkBool32)) != 0)
            device.cmd_set_color_blend_enable(cmd, 0, color_count, color_blend_enable.data());
        for (unsigned i = 0; i < color_count; ++i) {
            if (!color_blend_enable[i]) continue;
            const auto &eq = color_blend_equation[i];
            if (!previous || i >= previous->color_count || !previous->color_blend_enable[i] ||
                std::memcmp(&eq, &previous->color_blend_equation[i], sizeof(eq)) != 0)
                device.cmd_set_color_blend_equation(cmd, i, 1, &eq);
        }
        if (count_grew || std::memcmp(color_write_mask.data(), previous->color_write_mask.data(),
                                      color_count * sizeof(VkColorComponentFlags)) != 0)
            device.cmd_set_color_write_mask(cmd, 0, color_count, color_write_mask.data());
    }
}
}
