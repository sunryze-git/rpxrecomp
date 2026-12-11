#pragma once
#include "gx2.h"
#include "gx2_vk_recorder.h"
#include <map>

namespace gx2::vk {

struct ColorState {
    VkFormat format{};
    uint32_t mask{};
    std::array<uint32_t, 6> blend{};
    bool blend_enable{};
    auto operator<=>(const ColorState &) const = default;
};
struct PipelineState {
    std::array<ColorState, abi::kMaxColorOutputs> colors{};
    uint32_t color_count{}, logic = 0xcc;
    VkFormat depth{}, stencil{};
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    VkPrimitiveTopology primitive = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    bool remap_z{}, clamp_z{}, provoking_last{}, sample_shading{};
    auto operator<=>(const PipelineState &) const = default;
};

bool uses_second_source(const Blend &blend);
VkPrimitiveTopology topology_class(VkPrimitiveTopology topology);
class Module {
    VkDevice device;
public:
    VkShaderModule handle{};
    Module(VkDevice, const std::vector<uint32_t> &words);
    ~Module();
    Module(const Module &) = delete;
    Module &operator=(const Module &) = delete;
};
class Pipeline {
    Device &device;
public:
    VkPipeline handle{};
    Pipeline(Device &device, const VkGraphicsPipelineCreateInfo &);
    ~Pipeline();
    Pipeline(const Pipeline &) = delete;
    Pipeline &operator=(const Pipeline &) = delete;
};

using PipelinePtr = std::shared_ptr<Pipeline>;
using PipelineLibraries = std::array<PipelinePtr, 4>;

class PipelineFactory {
    Device &device;
    std::mutex libraries_lock;
    std::array<std::map<std::vector<uint32_t>,PipelinePtr>,4> libraries;
public:
    explicit PipelineFactory(Device &device) : device(device) {}
    struct Build { PipelinePtr pipeline; PipelineLibraries libraries; };
    Build build(const PipelineState &, const TranslatedVs &, const TranslatedPs &, bool allow_libraries = true);
    PipelinePtr link(const PipelineLibraries &, bool optimize);
};

struct DrawState {
    VkViewport viewport{};
    VkRect2D scissor{};
    VkCullModeFlags cull{};
    VkFrontFace front_face{};
    VkPrimitiveTopology primitive = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    bool depth_test{}, depth_write{}, stencil_test{}, depth_bias{};
    VkCompareOp depth_compare{};
    VkStencilOpState front{}, back{};
    float constants[4]{}, bias_constant{}, bias_clamp{}, bias_slope{}, line_width = 1;
    void record(VkCommandBuffer cmd, const DrawState *previous = nullptr) const;
};
}
