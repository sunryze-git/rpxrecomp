#include "gx2_vk_pipeline.h"
#include <algorithm>
#include <cstring>

namespace gx2::vk {
namespace {
VkBlendFactor factor(uint32_t f, bool alpha) {
    constexpr VkBlendFactor values[] = {
        VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
        VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
        VK_BLEND_FACTOR_DST_COLOR, VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,
        VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_CONSTANT_COLOR,
        VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR, VK_BLEND_FACTOR_SRC1_COLOR, VK_BLEND_FACTOR_ONE_MINUS_SRC1_COLOR,
        VK_BLEND_FACTOR_SRC1_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC1_ALPHA, VK_BLEND_FACTOR_CONSTANT_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA
    };
    if (f >= std::size(values)) throw std::invalid_argument("unsupported GX2 blend factor");
    return alpha && f == 10 ? VK_BLEND_FACTOR_ONE : values[f];
}
VkBlendOp operation(uint32_t op) {
    constexpr VkBlendOp values[]{VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_MIN, VK_BLEND_OP_MAX, VK_BLEND_OP_REVERSE_SUBTRACT};
    if (op >= std::size(values)) throw std::invalid_argument("unsupported GX2 blend operation");
    return values[op];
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

template<class Map, class Key, class Build>
PipelinePtr cached_library(std::mutex &lock, Map &cache, Key &&key, Build build) {
    {
        std::lock_guard guard(lock);
        if (auto it = cache.find(key); it != cache.end()) return it->second;
    }
    auto pipeline = build();
    std::lock_guard guard(lock);
    if (auto it = cache.find(key); it != cache.end()) return it->second;
    if (cache.size() >= 2048) cache.erase(cache.begin());
    cache.emplace(std::forward<Key>(key), pipeline);
    return pipeline;
}

template<class Key> std::vector<uint32_t> words(const Key &key) {
    std::vector<uint32_t> out;
    key.serialize(out);
    return out;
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

bool uses_second_source(const Blend &blend) {
    auto second = [](uint32_t value) { return value >= 15 && value <= 18; };
    return second(blend.color_src) || second(blend.color_dst) || second(blend.alpha_src) || second(blend.alpha_dst);
}

PipelineFactory::Build PipelineFactory::build(const PipelineState &s, const TranslatedVs &vs, const TranslatedPs &ps,
                                             bool allow_libraries) {
    const auto &limits = device.properties.limits;
    const auto &v = vs.reflection.caps;
    const auto &p = ps.reflection.caps;
    if (v.built_in_components + v.declared_varying_components > limits.maxVertexOutputComponents ||
        p.built_in_components + p.declared_varying_components > limits.maxFragmentInputComponents ||
        s.color_count != ps.reflection.attachment_count() || s.color_count > s.colors.size())
        throw std::invalid_argument("GX2 shader interface exceeds device limits or differs from attachments");
    if (p.uses_dual_source_blend && (!device.enabled.dualSrcBlend || s.color_count > limits.maxFragmentDualSrcAttachments))
        throw std::invalid_argument("unsupported GX2 dual-source draw");
    if ((s.logic != 0xcc && !device.enabled.logicOp) || (s.sample_shading && !device.enabled.sampleRateShading))
        throw std::invalid_argument("unsupported GX2 logic operation or sample shading");
    std::array<uint32_t, 2> spec{s.remap_z, s.clamp_z && !device.enabled.depthClamp};
    VkSpecializationMapEntry offsets[] = {{abi::kSpecIdZRemap, 0, 4}, {abi::kSpecIdZClamp, 4, 4}};
    VkSpecializationInfo specialize{2, offsets, sizeof(spec), spec.data()};
    VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                                  {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].pSpecializationInfo = &specialize;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[0].pName = stages[1].pName = "main";
    std::array<VkFormat, abi::kMaxColorOutputs> formats{};
    std::array<VkPipelineColorBlendAttachmentState, abi::kMaxColorOutputs> attachments{};
    for (unsigned i = 0; i < s.color_count; ++i) {
        const auto &c = s.colors[i];
        formats[i] = c.format;
        auto &a = attachments[i];
        a.colorWriteMask = c.mask;
        if (!c.blend_enable) continue;
        if (!(device.optimal_features(c.format) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT))
            throw std::invalid_argument("GX2 requests blending on a non-blendable target");
        a.blendEnable = true;
        a.srcColorBlendFactor = factor(c.blend[0], false);
        a.dstColorBlendFactor = factor(c.blend[1], false);
        a.colorBlendOp = operation(c.blend[2]);
        a.srcAlphaBlendFactor = factor(c.blend[3], true);
        a.dstAlphaBlendFactor = factor(c.blend[4], true);
        a.alphaBlendOp = operation(c.blend[5]);
    }
    VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    rendering.colorAttachmentCount = s.color_count;
    rendering.pColorAttachmentFormats = formats.data();
    rendering.depthAttachmentFormat = s.depth;
    rendering.stencilAttachmentFormat = s.stencil;
    VkPipelineVertexInputStateCreateInfo inputs{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = topology_class(s.primitive);
    VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    viewport.viewportCount = viewport.scissorCount = 1;
    VkPipelineRasterizationProvokingVertexStateCreateInfoEXT provoking{
        VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT};
    provoking.provokingVertexMode = VK_PROVOKING_VERTEX_MODE_LAST_VERTEX_EXT;
    VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    raster.lineWidth = 1;
    raster.depthClampEnable = s.clamp_z && device.enabled.depthClamp;
    if (s.provoking_last) raster.pNext = &provoking;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = s.samples;
    ms.sampleShadingEnable = s.sample_shading;
    ms.minSampleShading = s.sample_shading ? 1.f : 0.f;
    VkPipelineDepthStencilStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    VkPipelineColorBlendStateCreateInfo blend{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    blend.attachmentCount = s.color_count;
    blend.pAttachments = attachments.data();
    blend.logicOpEnable = s.logic != 0xcc;
    // GX2 ROP3 repeats the two-input truth table in both nibbles. Vulkan names
    // the truth table with the bit order reversed (COPY is 0xcc vs enum 3).
    const unsigned nibble = s.logic & 15;
    blend.logicOp = VkLogicOp((nibble & 1) << 3 | (nibble & 2) << 1 | (nibble & 4) >> 1 | (nibble & 8) >> 3);
    const std::array input_states{VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY, VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE};
    const std::array vertex_states{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE,
        VK_DYNAMIC_STATE_FRONT_FACE, VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_DEPTH_BIAS,
        VK_DYNAMIC_STATE_LINE_WIDTH};
    const std::array fragment_states{VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
        VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE};
    const std::array output_states{VK_DYNAMIC_STATE_BLEND_CONSTANTS};
    auto make = [&](VkGraphicsPipelineCreateInfo ci, std::span<const VkDynamicState> states) {
        VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dynamic.dynamicStateCount = states.size();
        dynamic.pDynamicStates = states.data();
        ci.pDynamicState = &dynamic;
        return std::make_shared<Pipeline>(device,ci);
    };
    const auto layout = device.descriptors().graphics;
    const auto compatibility = check_gpl_pair_compatibility(vs.reflection,ps.reflection,device.independent_interpolation);
    if (!compatibility.interface_valid) throw std::invalid_argument(compatibility.diagnostic);
    if (!allow_libraries || !device.fast_pipeline_link || !compatibility.gpl_linkable) {
        Module vertex(device.logical(), vs.spirv), pixel(device.logical(), ps.spirv);
        stages[0].module = vertex.handle;
        stages[1].module = pixel.handle;
        std::array<VkDynamicState,input_states.size()+vertex_states.size()+fragment_states.size()+output_states.size()> states;
        auto next = std::ranges::copy(input_states,states.begin()).out;
        next = std::ranges::copy(vertex_states,next).out;
        next = std::ranges::copy(fragment_states,next).out;
        std::ranges::copy(output_states,next);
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
        return {make(ci,states),{}};
    }

    auto library = [&](VkGraphicsPipelineCreateInfo ci, VkGraphicsPipelineLibraryFlagsEXT flags,
                       std::span<const VkDynamicState> states) {
        VkGraphicsPipelineLibraryCreateInfoEXT subset{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
        subset.flags = flags;
        subset.pNext = ci.pNext;
        ci.pNext = &subset;
        ci.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR | VK_PIPELINE_CREATE_RETAIN_LINK_TIME_OPTIMIZATION_INFO_BIT_EXT;
        return make(ci,states);
    };
    PipelineLibraries parts;
    const uint32_t topology = ia.topology == VK_PRIMITIVE_TOPOLOGY_POINT_LIST ? 1 :
                              ia.topology == VK_PRIMITIVE_TOPOLOGY_LINE_LIST ? 2 : 3;
    constexpr auto dynamic_mask = [](size_t count) { return (1u << count)-1; };
    parts[0] = cached_library(libraries_lock,libraries[0],words(make_vertex_input_gpl_key(topology,false,dynamic_mask(input_states.size()))),[&] {
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        ci.pVertexInputState = &inputs;
        ci.pInputAssemblyState = &ia;
        return library(ci,VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT,input_states);
    });
    PreRasterStaticState static_raster{};
    static_raster.depth_clamp = raster.depthClampEnable;
    static_raster.provoking_last = s.provoking_last;
    auto pre_key = make_pre_raster_gpl_key(vs.reflection,hash_spirv_words(vs.spirv),spec[0],spec[1],
                                          0,dynamic_mask(vertex_states.size()),static_raster);
    parts[1] = cached_library(libraries_lock,libraries[1],words(pre_key),[&] {
        Module module(device.logical(),vs.spirv);
        stages[0].module = module.handle;
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,&rendering};
        ci.stageCount = 1;
        ci.pStages = &stages[0];
        ci.pViewportState = &viewport;
        ci.pRasterizationState = &raster;
        ci.layout = layout;
        return library(ci,VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT,vertex_states);
    });
    const VkSampleCountFlags fragment_samples = s.sample_shading ? s.samples : 0;
    auto fragment_key = make_fragment_shader_gpl_key(ps.reflection,hash_spirv_words(ps.spirv),
                                                      0,dynamic_mask(fragment_states.size()),0,fragment_samples);
    parts[2] = cached_library(libraries_lock,libraries[2],words(fragment_key),[&] {
        Module module(device.logical(),ps.spirv);
        stages[1].module = module.handle;
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,&rendering};
        ci.stageCount = 1;
        ci.pStages = &stages[1];
        ci.pDepthStencilState = &ds;
        if (s.sample_shading) ci.pMultisampleState = &ms;
        ci.layout = layout;
        return library(ci,VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT,fragment_states);
    });
    std::array<abi::FragmentOutputAttachmentKey,abi::kMaxColorOutputs> output_attachments{};
    for (unsigned i = 0; i < s.color_count; ++i) {
        const auto &color = s.colors[i];
        output_attachments[i] = {uint32_t(color.format),color.mask,color.blend_enable,color.blend};
    }
    auto output_key = make_fragment_output_gpl_key(ps.reflection,s.color_count,output_attachments,s.depth,s.stencil,
        s.samples,s.sample_shading,ms.minSampleShading,blend.logicOpEnable,blend.logicOp,dynamic_mask(output_states.size()));
    parts[3] = cached_library(libraries_lock,libraries[3],words(output_key),[&] {
        VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,&rendering};
        ci.pMultisampleState = &ms;
        ci.pColorBlendState = &blend;
        return library(ci,VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT,output_states);
    });
    return {link(parts,false),parts};
}

PipelinePtr PipelineFactory::link(const PipelineLibraries &parts, bool optimize) {
    std::array<VkPipeline,4> handles;
    std::ranges::transform(parts,handles.begin(),[](const auto &part) { return part->handle; });
    VkPipelineLibraryCreateInfoKHR libraries{VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR};
    libraries.libraryCount = handles.size();
    libraries.pLibraries = handles.data();
    VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,&libraries};
    ci.layout = device.descriptors().graphics;
    if (optimize) ci.flags = VK_PIPELINE_CREATE_LINK_TIME_OPTIMIZATION_BIT_EXT;
    return std::make_shared<Pipeline>(device,ci);
}

Pipeline::Pipeline(Device &device, const VkGraphicsPipelineCreateInfo &ci) : device(device) {
    check(vkCreateGraphicsPipelines(device.logical(), device.pipeline_cache(), 1, &ci, nullptr, &handle), "create GX2 raster pipeline");
}

Pipeline::~Pipeline() { vkDestroyPipeline(device.logical(), handle, nullptr); }

void DrawState::record(VkCommandBuffer cmd, const DrawState *previous) const {
    auto changed = [this,previous](auto field) {
        return !previous || std::memcmp(&(this->*field), &(previous->*field), sizeof(this->*field)) != 0;
    };
    if (changed(&DrawState::viewport)) vkCmdSetViewport(cmd, 0, 1, &viewport);
    if (changed(&DrawState::scissor)) vkCmdSetScissor(cmd, 0, 1, &scissor);
    if (changed(&DrawState::cull)) vkCmdSetCullMode(cmd, cull);
    if (changed(&DrawState::front_face)) vkCmdSetFrontFace(cmd, front_face);
    if (changed(&DrawState::primitive)) vkCmdSetPrimitiveTopology(cmd, primitive);
    if (!previous) vkCmdSetPrimitiveRestartEnable(cmd, VK_FALSE);
    if (changed(&DrawState::depth_test)) vkCmdSetDepthTestEnable(cmd, depth_test);
    if (changed(&DrawState::depth_write)) vkCmdSetDepthWriteEnable(cmd, depth_write);
    if (changed(&DrawState::depth_compare)) vkCmdSetDepthCompareOp(cmd, depth_compare);
    if (changed(&DrawState::stencil_test)) vkCmdSetStencilTestEnable(cmd, stencil_test);
    auto face = [&](VkStencilFaceFlags flags, const VkStencilOpState &s) {
        vkCmdSetStencilOp(cmd, flags, s.failOp, s.passOp, s.depthFailOp, s.compareOp);
        vkCmdSetStencilCompareMask(cmd, flags, s.compareMask);
        vkCmdSetStencilWriteMask(cmd, flags, s.writeMask);
        vkCmdSetStencilReference(cmd, flags, s.reference);
    };
    if (changed(&DrawState::front)) face(VK_STENCIL_FACE_FRONT_BIT, front);
    if (changed(&DrawState::back)) face(VK_STENCIL_FACE_BACK_BIT, back);
    if (changed(&DrawState::depth_bias)) vkCmdSetDepthBiasEnable(cmd, depth_bias);
    if (changed(&DrawState::bias_constant) || changed(&DrawState::bias_clamp) || changed(&DrawState::bias_slope))
        vkCmdSetDepthBias(cmd, bias_constant, bias_clamp, bias_slope);
    if (changed(&DrawState::line_width)) vkCmdSetLineWidth(cmd, line_width);
    if (changed(&DrawState::constants)) vkCmdSetBlendConstants(cmd, constants);
}
}
