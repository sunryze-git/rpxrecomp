#pragma once
#include "gx2.h"
#include "gx2_vk_recorder.h"
#include <functional>
#include <future>
#include <map>

namespace gx2::vk {

struct ColorState {
    VkFormat format{};
    uint32_t mask{};
    std::array<uint32_t, 6> blend{};
    bool blend_enable{};
    auto operator<=>(const ColorState &) const = default;
};
enum class PsTextureMode : uint8_t { Normal, SoftBorder, MinorAxis };
struct PipelineState {
    std::array<ColorState, abi::kMaxColorOutputs> colors{};
    uint32_t color_count{}, logic = 0xcc;
    VkFormat depth{}, stencil{};
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    VkPrimitiveTopology primitive = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    bool remap_z{}, clamp_z{}, provoking_last{}, sample_shading{};
    // The kSpecIdAlphaTest value.
    uint32_t alpha_test{};
    uint32_t sample_mask = ~0u;
    bool alpha_to_coverage{}, vs_soft_border{};
    PsTextureMode ps_textures{};
    // Debug view; never stored in the pipeline archive.
    bool wireframe{};
    auto operator<=>(const PipelineState &) const = default;
    bool dynamic_sample_mask(const Device &device) const {
        return device.cmd_set_sample_mask && !sample_shading &&
               (samples == VK_SAMPLE_COUNT_2_BIT || samples == VK_SAMPLE_COUNT_4_BIT);
    }
};

bool uses_second_source(const Blend &blend);
VkPrimitiveTopology topology_class(VkPrimitiveTopology topology);
VkColorBlendEquationEXT make_blend_equation(const std::array<uint32_t, 6> &blend);
VkLogicOp make_logic_op(uint32_t logic);
PipelineState canonicalize_pipeline_state(const Device &device, PipelineState state);
// Shaders multiply with IEEE rules: RECOMP_LATTE_FAST_MATH=1.
bool fast_shader_math();
// MULADD and DOT4 round like the console: RECOMP_LATTE_EXACT_MULADD=1.
bool exact_multiply_add();
// Cafe selects these between titles. Command-line runs use the environment.
void set_fast_shader_math(bool on);
void set_exact_multiply_add(bool on);
class Module {
    VkDevice device;

public:
    VkShaderModule handle{};
    Module(VkDevice, const std::vector<uint32_t> &words);
    ~Module();
    Module(const Module &) = delete;
    Module &operator=(const Module &) = delete;
};
using StageDigest = std::array<uint32_t, 8>;

// A driver cache apart from the device's, which has a small limit.
class PipelineCache {
    Device &device;

public:
    VkPipelineCache handle{};
    explicit PipelineCache(Device &device, std::span<const std::byte> data = {});
    ~PipelineCache();
    PipelineCache(const PipelineCache &) = delete;
    PipelineCache &operator=(const PipelineCache &) = delete;
    std::vector<std::byte> data() const;
};
class Pipeline {
    Device &device;

public:
    VkPipeline handle{};
    Pipeline(Device &device, const VkGraphicsPipelineCreateInfo &, VkPipelineCache cache);
    ~Pipeline();
    Pipeline(const Pipeline &) = delete;
    Pipeline &operator=(const Pipeline &) = delete;
};

using PipelinePtr = std::shared_ptr<Pipeline>;
using PipelineLibraries = std::array<PipelinePtr, 4>;

class PipelineFactory {
    Device &device;
    struct LibraryEntry {
        std::shared_future<PipelinePtr> future;
        uint64_t last_used{};
    };
    struct LibraryCache {
        std::map<std::vector<uint32_t>, LibraryEntry> entries;
        uint64_t epoch{};
    };
    struct ModuleEntry {
        std::shared_ptr<Module> module;
        uint64_t last_used{};
    };
    std::mutex libraries_lock;
    std::array<LibraryCache, 4> libraries;
    std::mutex modules_lock;
    std::map<std::array<uint32_t, 8>, ModuleEntry> modules;
    uint64_t module_epoch{};
    std::shared_ptr<Module> cached_module(const std::array<uint32_t, 8> &hash, const std::vector<uint32_t> &spirv);

public:
    // The cache for the library of a stage in the prepared set, or null for the device's.
    using StageCache = std::function<std::shared_ptr<PipelineCache>(const StageDigest &)>;

private:
    const StageCache stage_cache;

public:
    explicit PipelineFactory(Device &device, StageCache stage_cache = {})
        : device(device), stage_cache(std::move(stage_cache)) {}
    struct Build {
        PipelinePtr pipeline;
        PipelineLibraries libraries;
    };
    // Parallel runs both functions, which compile a stage each. When it leaves one out there is no pipeline.
    // The caches replace those of the constructor.
    using Parallel = std::function<void(std::function<void()>, std::function<void()>)>;
    Build build(const PipelineState &, const TranslatedVs &, const TranslatedPs &, const Parallel &parallel = {},
                const StageCache &caches = {});
    PipelinePtr link(const PipelineLibraries &, bool optimize);
};

struct DrawState {
    VkViewport viewport{};
    VkRect2D scissor{};
    VkCullModeFlags cull{};
    VkFrontFace front_face{};
    VkPrimitiveTopology primitive = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    bool depth_test{}, depth_write{}, stencil_test{}, depth_bias{}, absolute_bias{};
    VkCompareOp depth_compare{};
    VkStencilOpState front{}, back{};
    float constants[4]{}, bias_constant{}, bias_clamp{}, bias_slope{}, line_width = 1;
    uint32_t color_count{};
    std::array<VkBool32, abi::kMaxColorOutputs> color_blend_enable{};
    std::array<VkColorBlendEquationEXT, abi::kMaxColorOutputs> color_blend_equation{};
    std::array<VkColorComponentFlags, abi::kMaxColorOutputs> color_write_mask{};
    bool depth_clamp{};
    bool depth_clip_neg1_to_1{};
    bool provoking_last{};
    bool logic_op_enable{}, alpha_to_coverage{};
    VkLogicOp logic_op = VK_LOGIC_OP_COPY;
    VkSampleCountFlagBits mask_samples{};
    VkSampleMask sample_mask = ~0u;
    bool uses_blend_constants() const;
    void record(const Device &device, VkCommandBuffer cmd, const DrawState *previous = nullptr) const;
};
}
