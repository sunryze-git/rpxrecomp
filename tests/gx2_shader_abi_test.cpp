// Shader ABI v2 validation, reflection, compute kernel, GPL key, and negative fixture tests.
#include "gx2_shader.h"
#include "gx2_shader_abi.h"
#include "gx2_shader_reflect.h"
#include "gx2_vk_texel_shaders.h"
#include "latte_formats.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <shaderc/shaderc.hpp>
#include <span>
#include <spirv/unified1/GLSL.std.450.h>
#include <spirv/unified1/spirv.hpp11>
#include <string>
#include <thread>
#include <type_traits>
#include <unistd.h>
#include <vector>
#include <vulkan/vulkan.h>

namespace fs = std::filesystem;

namespace {

bool float_matches(float got, float want) {
    if (std::isnan(want)) return std::isnan(got);
    if (std::isinf(want)) return got == want;
    return got == want || std::fabs(got - want) <= std::fabs(want) * 1e-6f;
}

#ifdef GX2_PRECOMPILED_TEXELS
#include "gx2_texel_spv.inc"
#endif

// Helpers to assemble R700 microcode words cleanly in host byte order.
struct ProgramBuilder {
    std::vector<uint32_t> words;

    uint32_t add_cf(uint32_t lo, uint32_t hi) {
        uint32_t pc = static_cast<uint32_t>(words.size() / 2);
        words.push_back(lo);
        words.push_back(hi);
        return pc;
    }

    // Reserves qword-aligned clause storage at end and returns qword address.
    uint32_t append_qwords(const std::vector<uint32_t> &clause_words) {
        assert(clause_words.size() % 2 == 0);
        uint32_t qaddr = static_cast<uint32_t>(words.size() / 2);
        words.insert(words.end(), clause_words.begin(), clause_words.end());
        return qaddr;
    }

    std::vector<uint8_t> bytes() const {
        std::vector<uint8_t> out(words.size() * 4);
        if (!words.empty()) std::memcpy(out.data(), words.data(), out.size());
        return out;
    }
};

constexpr uint32_t cf_alu(uint32_t slots) { return (8u << 26) | ((slots - 1u) << 18); }
constexpr uint32_t cf_tex(uint32_t count, bool end = false) {
    uint32_t c = count - 1u;
    return (1u << 23) | ((c & 7u) << 10) | (((c >> 3) & 1u) << 16) | (end ? (1u << 21) : 0u);
}
constexpr uint32_t cf_call_fs() { return (0x13u << 23); }
constexpr uint32_t cf_nop(bool end = false) { return end ? (1u << 21) : 0u; }
constexpr uint32_t cf_export_lo(uint32_t index, uint32_t type, uint32_t src_gpr) {
    return (index & 0x1FFFu) | ((type & 3u) << 13) | ((src_gpr & 0x7Fu) << 15);
}
constexpr uint32_t cf_export_hi(bool done, uint32_t sel0, uint32_t sel1, uint32_t sel2, uint32_t sel3) {
    uint32_t op = done ? 0x28u : 0x27u;
    return (op << 23) | (done ? (1u << 21) : 0u) | (sel0 & 7u) | ((sel1 & 7u) << 3) | ((sel2 & 7u) << 6) |
           ((sel3 & 7u) << 9);
}

// ALU OP2: dst_gpr.dst_chan = op(src0, src1)
constexpr uint32_t alu_w0(uint32_t src0_sel, uint32_t src0_chan, uint32_t src1_sel, uint32_t src1_chan, bool last) {
    return (src0_sel & 0x1FFu) | ((src0_chan & 3u) << 10) | ((src1_sel & 0x1FFu) << 13) | ((src1_chan & 3u) << 23) |
           (last ? (1u << 31) : 0u);
}
constexpr uint32_t alu_op2_w1(uint32_t op, uint32_t dst_gpr, uint32_t dst_chan, bool write = true) {
    return ((op & 0x7FFu) << 7) | (write ? (1u << 4) : 0u) | ((dst_gpr & 0x7Fu) << 21) | ((dst_chan & 3u) << 29);
}

// ALU OP3: dst_gpr.dst_chan = op(src0, src1, src2)
constexpr uint32_t alu_op3_w1(uint32_t op, uint32_t src2_sel, uint32_t dst_gpr, uint32_t dst_chan) {
    return (src2_sel & 0x1FFu) | ((op & 31u) << 13) | ((dst_gpr & 0x7Fu) << 21) | ((dst_chan & 3u) << 29);
}

// TEX instruction: 4 words (w0, w1, w2, 0)
void push_tex_sample(std::vector<uint32_t> &clause, uint32_t op, uint32_t unit, uint32_t sampler, uint32_t src_gpr,
                     uint32_t dst_gpr, bool normalized = true) {
    uint32_t w0 = (op & 31u) | ((unit & 0xFFu) << 8) | ((src_gpr & 0x7Fu) << 16);
    uint32_t w1 =
        (dst_gpr & 0x7Fu) | (0u << 9) | (1u << 12) | (2u << 15) | (3u << 18) | (normalized ? (0xFu << 28) : 0u);
    uint32_t w2 = ((sampler & 31u) << 15) | (0u << 20) | (1u << 23) | (2u << 26) | (3u << 29);
    clause.push_back(w0);
    clause.push_back(w1);
    clause.push_back(w2);
    clause.push_back(0u);
}

void run_spirv_val(const std::vector<uint32_t> &spirv, const char *label) {
    assert(!spirv.empty());
    char path[] = "/tmp/gx2_abi_XXXXXX.spv";
    int fd = mkstemps(path, 4);
    assert(fd >= 0);
    FILE *f = fdopen(fd, "wb");
    assert(f != nullptr);
    size_t written = std::fwrite(spirv.data(), sizeof(uint32_t), spirv.size(), f);
    assert(written == spirv.size());
    std::fclose(f);

    std::string cmd = std::string("spirv-val --target-env vulkan1.3 ") + path;
    int rc = std::system(cmd.c_str());
    std::remove(path);
    if (rc != 0) {
        std::fprintf(stderr, "spirv-val failed on %s (rc=%d)\n", label, rc);
        assert(false);
    }
}

std::vector<uint32_t> read_spv_file(const fs::path &path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    assert(in.good());
    auto size = static_cast<size_t>(in.tellg());
    assert(size >= 20 && size % 4 == 0);
    in.seekg(0);
    std::vector<uint32_t> words(size / 4);
    in.read(reinterpret_cast<char *>(words.data()), static_cast<std::streamsize>(size));
    assert(in.good());
    return words;
}

// Calls fn(op, inst) for each instruction. A callback that returns bool stops the walk with false.
template<typename F>
void for_each_inst(const std::vector<uint32_t> &spirv, F fn) {
    for (size_t pos = 5; pos < spirv.size() && spirv[pos] >> 16; pos += spirv[pos] >> 16) {
        const uint32_t *inst = spirv.data() + pos;
        const auto op = static_cast<spv::Op>(inst[0] & 0xffff);
        if constexpr (std::is_void_v<decltype(fn(op, inst))>) fn(op, inst);
        else if (!fn(op, inst)) return;
    }
}

uint32_t find_mem(const VkPhysicalDeviceMemoryProperties &mem, uint32_t type_bits, VkMemoryPropertyFlags req) {
    for (uint32_t i = 0; i < mem.memoryTypeCount; ++i)
        if ((type_bits & (1u << i)) && (mem.memoryTypes[i].propertyFlags & req) == req) return i;
    assert(false);
    return 0u;
}

VkPipeline make_compute_pipe(VkDevice dev, VkPipelineLayout layout, const std::vector<uint32_t> &spv) {
    VkShaderModuleCreateInfo sm_ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, spv.size() * 4, spv.data()};
    VkShaderModule sm = VK_NULL_HANDLE;
    assert(vkCreateShaderModule(dev, &sm_ci, nullptr, &sm) == VK_SUCCESS);
    VkPipelineShaderStageCreateInfo st_ci{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                          nullptr,
                                          0,
                                          VK_SHADER_STAGE_COMPUTE_BIT,
                                          sm,
                                          "main",
                                          nullptr};
    VkComputePipelineCreateInfo cp_ci{
        VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0, st_ci, layout, VK_NULL_HANDLE, -1};
    VkPipeline pipe = VK_NULL_HANDLE;
    assert(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cp_ci, nullptr, &pipe) == VK_SUCCESS);
    vkDestroyShaderModule(dev, sm, nullptr);
    return pipe;
}

VkSampler make_nearest_sampler(VkDevice dev) {
    VkSamplerCreateInfo ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                           nullptr,
                           0,
                           VK_FILTER_NEAREST,
                           VK_FILTER_NEAREST,
                           VK_SAMPLER_MIPMAP_MODE_NEAREST,
                           VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                           VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                           VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                           0.0f,
                           VK_FALSE,
                           1.0f,
                           VK_FALSE,
                           VK_COMPARE_OP_ALWAYS,
                           0.0f,
                           0.0f,
                           VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK,
                           VK_FALSE};
    VkSampler sampler = VK_NULL_HANDLE;
    assert(vkCreateSampler(dev, &ci, nullptr, &sampler) == VK_SUCCESS);
    return sampler;
}

// A Vulkan 1.3 device and queue with one command buffer, and a mapped buffer that has a device address.
struct TestGpu {
    VkInstance instance = VK_NULL_HANDLE;
    VkDevice dev = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties props{};
    VkPhysicalDeviceMemoryProperties mem_props{};
    VkQueue queue = VK_NULL_HANDLE;
    VkCommandPool cmd_pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory buf_mem = VK_NULL_HANDLE;
    uint8_t *mapped = nullptr;
    uint64_t bda = 0;
};

// `graphics` adds dynamic rendering and bindless descriptor features to buffer device addresses.
TestGpu create_test_gpu(VkQueueFlags queue_flags, bool graphics, VkDeviceSize buf_size) {
    TestGpu gpu;
    VkApplicationInfo app_info{
        VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "gx2_shader_abi_test", 1, "test", 1, VK_API_VERSION_1_3};
    VkInstanceCreateInfo inst_ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app_info, 0, nullptr, 0, nullptr};
    assert(vkCreateInstance(&inst_ci, nullptr, &gpu.instance) == VK_SUCCESS);

    uint32_t pd_count = 0;
    assert(vkEnumeratePhysicalDevices(gpu.instance, &pd_count, nullptr) == VK_SUCCESS && pd_count > 0);
    std::vector<VkPhysicalDevice> pds(pd_count);
    assert(vkEnumeratePhysicalDevices(gpu.instance, &pd_count, pds.data()) == VK_SUCCESS);

    VkPhysicalDevice phys = VK_NULL_HANDLE;
    uint32_t queue_family = UINT32_MAX;
    for (auto pd : pds) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(pd, &props);
        if (props.apiVersion < VK_API_VERSION_1_3) continue;
        VkPhysicalDeviceVulkan13Features vk13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, nullptr};
        VkPhysicalDeviceVulkan12Features vk12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &vk13};
        VkPhysicalDeviceFeatures2 feat2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &vk12, {}};
        vkGetPhysicalDeviceFeatures2(pd, &feat2);
        if (!vk12.bufferDeviceAddress) continue;
        if (graphics && (!vk12.runtimeDescriptorArray || !vk12.descriptorBindingPartiallyBound ||
                         !vk12.shaderSampledImageArrayNonUniformIndexing || !vk13.dynamicRendering))
            continue;
        uint32_t qf_count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &qf_count, nullptr);
        std::vector<VkQueueFamilyProperties> qfs(qf_count);
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &qf_count, qfs.data());
        for (uint32_t i = 0; i < qf_count; ++i) {
            if ((qfs[i].queueFlags & queue_flags) == queue_flags) {
                queue_family = i;
                break;
            }
        }
        if (queue_family == UINT32_MAX) continue;
        phys = pd;
        gpu.props = props;
        break;
    }
    assert(phys != VK_NULL_HANDLE);
    vkGetPhysicalDeviceMemoryProperties(phys, &gpu.mem_props);

    float q_prio = 1.0f;
    VkDeviceQueueCreateInfo q_ci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, queue_family, 1, &q_prio};
    VkPhysicalDeviceVulkan13Features en13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, nullptr};
    VkPhysicalDeviceVulkan12Features en12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &en13};
    en12.bufferDeviceAddress = VK_TRUE;
    if (graphics) {
        en13.dynamicRendering = VK_TRUE;
        en12.runtimeDescriptorArray = VK_TRUE;
        en12.descriptorBindingPartiallyBound = VK_TRUE;
        en12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
    }
    VkDeviceCreateInfo dev_ci{
        VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &en12, 0, 1, &q_ci, 0, nullptr, 0, nullptr, nullptr};
    assert(vkCreateDevice(phys, &dev_ci, nullptr, &gpu.dev) == VK_SUCCESS);
    vkGetDeviceQueue(gpu.dev, queue_family, 0, &gpu.queue);

    VkCommandPoolCreateInfo pool_ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                    VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, queue_family};
    assert(vkCreateCommandPool(gpu.dev, &pool_ci, nullptr, &gpu.cmd_pool) == VK_SUCCESS);
    VkCommandBufferAllocateInfo cmd_ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, gpu.cmd_pool,
                                       VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    assert(vkAllocateCommandBuffers(gpu.dev, &cmd_ai, &gpu.cmd) == VK_SUCCESS);

    VkBufferCreateInfo buf_ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                              nullptr,
                              0,
                              buf_size,
                              VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                                  VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                              VK_SHARING_MODE_EXCLUSIVE,
                              0,
                              nullptr};
    assert(vkCreateBuffer(gpu.dev, &buf_ci, nullptr, &gpu.buf) == VK_SUCCESS);
    VkMemoryRequirements buf_req{};
    vkGetBufferMemoryRequirements(gpu.dev, gpu.buf, &buf_req);
    VkMemoryAllocateFlagsInfo alloc_flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, nullptr,
                                          VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
    VkMemoryAllocateInfo buf_ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &alloc_flags, buf_req.size,
                                find_mem(gpu.mem_props, buf_req.memoryTypeBits,
                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
    assert(vkAllocateMemory(gpu.dev, &buf_ai, nullptr, &gpu.buf_mem) == VK_SUCCESS);
    assert(vkBindBufferMemory(gpu.dev, gpu.buf, gpu.buf_mem, 0) == VK_SUCCESS);
    void *ptr = nullptr;
    assert(vkMapMemory(gpu.dev, gpu.buf_mem, 0, buf_size, 0, &ptr) == VK_SUCCESS);
    gpu.mapped = static_cast<uint8_t *>(ptr);
    VkBufferDeviceAddressInfo bda_info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, gpu.buf};
    gpu.bda = vkGetBufferDeviceAddress(gpu.dev, &bda_info);
    return gpu;
}

void destroy_test_gpu(const TestGpu &gpu) {
    vkUnmapMemory(gpu.dev, gpu.buf_mem);
    vkDestroyBuffer(gpu.dev, gpu.buf, nullptr);
    vkFreeMemory(gpu.dev, gpu.buf_mem, nullptr);
    vkDestroyCommandPool(gpu.dev, gpu.cmd_pool, nullptr);
    vkDestroyDevice(gpu.dev, nullptr);
    vkDestroyInstance(gpu.instance, nullptr);
}

// What the conversion kernels bind: an empty set 0, one set 1 (source and destination) and a sampler.
struct ConversionBindings {
    std::array<VkDescriptorSetLayout, 2> set_layouts{};
    VkPipelineLayout pipe_layout = VK_NULL_HANDLE;
    VkDescriptorPool desc_pool = VK_NULL_HANDLE;
    VkDescriptorSet set1 = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
};

ConversionBindings create_conversion_bindings(VkDevice dev) {
    ConversionBindings b;
    VkDescriptorSetLayoutCreateInfo set0_ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 0,
                                            nullptr};
    std::array<VkDescriptorSetLayoutBinding, 2> set1_bindings{{
        {gx2::abi::kConversionSourceBinding, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT,
         nullptr},
        {gx2::abi::kConversionDestBinding, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    }};
    VkDescriptorSetLayoutCreateInfo set1_ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2,
                                            set1_bindings.data()};
    assert(vkCreateDescriptorSetLayout(dev, &set0_ci, nullptr, &b.set_layouts[0]) == VK_SUCCESS);
    assert(vkCreateDescriptorSetLayout(dev, &set1_ci, nullptr, &b.set_layouts[1]) == VK_SUCCESS);
    VkPushConstantRange pc_range{VK_SHADER_STAGE_COMPUTE_BIT, 0, gx2::abi::kPushConstantsSize};
    VkPipelineLayoutCreateInfo pl_ci{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 2, b.set_layouts.data(), 1, &pc_range};
    assert(vkCreatePipelineLayout(dev, &pl_ci, nullptr, &b.pipe_layout) == VK_SUCCESS);

    std::array<VkDescriptorPoolSize, 2> pool_sizes{{
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1},
    }};
    VkDescriptorPoolCreateInfo dp_ci{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1, 2, pool_sizes.data()};
    assert(vkCreateDescriptorPool(dev, &dp_ci, nullptr, &b.desc_pool) == VK_SUCCESS);
    VkDescriptorSetAllocateInfo ds_ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, b.desc_pool, 1,
                                      &b.set_layouts[1]};
    assert(vkAllocateDescriptorSets(dev, &ds_ai, &b.set1) == VK_SUCCESS);
    b.sampler = make_nearest_sampler(dev);
    return b;
}

void destroy_conversion_bindings(VkDevice dev, const ConversionBindings &b) {
    vkDestroySampler(dev, b.sampler, nullptr);
    vkDestroyDescriptorPool(dev, b.desc_pool, nullptr);
    vkDestroyPipelineLayout(dev, b.pipe_layout, nullptr);
    vkDestroyDescriptorSetLayout(dev, b.set_layouts[1], nullptr);
    vkDestroyDescriptorSetLayout(dev, b.set_layouts[0], nullptr);
}

// Build a sample VS that pulls 2 attributes, reads kcache block 0 + uniform reg 0,
// exports gl_Position, PARAM0 (semantic 0), and PARAM2 (semantic 5).
gx2::TranslatedVs build_sample_vs(bool compile = true) {
    ProgramBuilder pb;
    // CF PC 0: CALL_FS
    pb.add_cf(0, cf_call_fs());
    // CF PC 1: ALU clause (placeholder qaddr, 2 slots: R3 = R1 + C0, R4 = R2 * VR0)
    pb.add_cf(0, 0);
    // CF PC 2: EXPORT POS (type=1, idx=60, R3.xyzw)
    pb.add_cf(cf_export_lo(60, 1, 3), cf_export_hi(false, 0, 1, 2, 3));
    // CF PC 3: EXPORT PARAM0 (type=2, idx=0, R1.xyzw)
    pb.add_cf(cf_export_lo(0, 2, 1), cf_export_hi(false, 0, 1, 2, 3));
    // CF PC 4: EXPORT_DONE PARAM2 (type=2, idx=2, R4.xyzw)
    pb.add_cf(cf_export_lo(2, 2, 4), cf_export_hi(true, 0, 1, 2, 3));

    std::vector<uint32_t> alu = {
        // Group 0: R3.xyzw = R1.xyzw + kcache0[0].xyzw (select 128)
        alu_w0(1, 0, 128, 0, false),
        alu_op2_w1(0x00, 3, 0),
        alu_w0(1, 1, 128, 1, false),
        alu_op2_w1(0x00, 3, 1),
        alu_w0(1, 2, 128, 2, false),
        alu_op2_w1(0x00, 3, 2),
        alu_w0(1, 3, 128, 3, true),
        alu_op2_w1(0x00, 3, 3),
        // Group 1: R4.xyzw = R2.xyzw * VR0.xyzw (select 256)
        alu_w0(2, 0, 256, 0, false),
        alu_op2_w1(0x01, 4, 0),
        alu_w0(2, 1, 256, 1, false),
        alu_op2_w1(0x01, 4, 1),
        alu_w0(2, 2, 256, 2, false),
        alu_op2_w1(0x01, 4, 2),
        alu_w0(2, 3, 256, 3, true),
        alu_op2_w1(0x01, 4, 3),
    };
    uint32_t qaddr = pb.append_qwords(alu);
    // Patch CF PC 1 with qaddr, kcache_bank0 = 0, kcache_mode0 = 2 (LOCK_2), slots = 8.
    pb.words[2] = qaddr | (2u << 30);
    pb.words[3] = cf_alu(8);

    uint32_t vs_regs[52]{};
    // SPI_VS_OUT_ID_0: PARAM0=0, PARAM1=99, PARAM2=5, PARAM3=99
    vs_regs[4] = 0u | (99u << 8) | (5u << 16) | (99u << 24);
    vs_regs[16] = 2; // 2 vertex attributes
    vs_regs[17] = 0; // attr 0 semantic
    vs_regs[18] = 1; // attr 1 semantic

    auto code = pb.bytes();
    gx2::VsTranslateInput in{};
    in.code = code.data();
    in.size = static_cast<uint32_t>(code.size());
    in.regs = vs_regs;
    in.reg_count = 52;
    in.register_draw = true;
    in.vertex_id = true;
    return compile ? gx2::translate_vs(in) : gx2::translate_vs_glsl(in);
}

// Build a sample PS paired with build_sample_vs():
// R0 <- semantic 0 (perspective), R1 <- semantic 5 (flat), R2 <- semantic 42 (unmatched default (1,1,1,0)),
// samples tex unit 0 with sampler 0 into R3, exports CB0 (Float) and CB2 (UInt) and FragDepth.
gx2::TranslatedPs build_sample_ps(const gx2::abi::VsReflection &vs_ref, bool compile = true, bool use_register = false,
                                  uint32_t op = 0x10, const gx2::abi::ViewClass *views = nullptr) {
    ProgramBuilder pb;
    // CF PC 0: TEX (1 instruction)
    pb.add_cf(0, 0);
    // CF PC 1: ALU (R4 = R3 * R1)
    pb.add_cf(0, 0);
    // CF PC 2: EXPORT COLOR0 (type=0, idx=0, R4)
    pb.add_cf(cf_export_lo(0, 0, 4), cf_export_hi(false, 0, 1, 2, 3));
    // CF PC 3: EXPORT COLOR2 (type=0, idx=2, R2)
    pb.add_cf(cf_export_lo(2, 0, 2), cf_export_hi(false, 0, 1, 2, 3));
    // CF PC 4: EXPORT_DONE DEPTH (type=0, idx=61, R0)
    pb.add_cf(cf_export_lo(61, 0, 0), cf_export_hi(true, 0, 4, 4, 4));

    std::vector<uint32_t> tex;
    push_tex_sample(tex, op, 0, 0, 0, 3); // SAMPLE R3, R0, t0, s0
    uint32_t tex_qaddr = pb.append_qwords(tex);
    pb.words[0] = tex_qaddr;
    pb.words[1] = cf_tex(1, false);

    std::vector<uint32_t> alu = {
        alu_w0(3, 0, use_register ? 256 : 1, 0, false),
        alu_op2_w1(0x01, 4, 0),
        alu_w0(3, 1, 1, 1, false),
        alu_op2_w1(0x01, 4, 1),
        alu_w0(3, 2, 1, 2, false),
        alu_op2_w1(0x01, 4, 2),
        alu_w0(3, 3, 1, 3, true),
        alu_op2_w1(0x01, 4, 3),
    };
    uint32_t alu_qaddr = pb.append_qwords(alu);
    pb.words[2] = alu_qaddr;
    pb.words[3] = cf_alu(4);

    uint32_t ps_regs[41]{};
    ps_regs[2] = (1u << 8) | (5u << 10); // gl_FragCoord into R5
    ps_regs[4] = 3;                      // 3 SPI_PS_INPUT_CNTL entries
    ps_regs[5] = 0u;                     // semantic 0, perspective
    ps_regs[6] = 5u | (1u << 10);        // semantic 5, flat
    ps_regs[7] = 42u | (2u << 8);        // unmatched semantic 42, default (1,1,1,0)

    gx2::abi::NumericClass color_classes[8]{};
    color_classes[0] = gx2::abi::NumericClass::Float;
    color_classes[2] = gx2::abi::NumericClass::UInt;

    uint32_t dims[16]{};
    dims[0] = gx2::kSampler2D;

    auto code = pb.bytes();
    gx2::PsTranslateInput in{};
    in.code = code.data();
    in.size = static_cast<uint32_t>(code.size());
    in.regs = ps_regs;
    in.reg_count = 41;
    in.texture_classes = views;
    in.vs_varyings = vs_ref.varyings;
    in.sampler_dims = dims;
    in.color_output_classes = color_classes;
    in.register_draw = true;
    return compile ? gx2::translate_ps(in) : gx2::translate_ps_glsl(in);
}

void test_sample_vs_and_ps() {
    auto vs = build_sample_vs();
    assert(vs.error.empty());
    assert(!vs.spirv.empty());
    run_spirv_val(vs.spirv, "sample_vs");

    assert(vs.reflection.abi_version == gx2::abi::kShaderAbiVersion);
    assert((vs.reflection.attribute_semantics == std::vector<uint32_t>{0, 1}));
    assert(vs.reflection.varyings.size() == 2);
    assert(vs.reflection.varyings[0] == (gx2::abi::VaryingDesc{0, 0, 0}));
    assert(vs.reflection.varyings[1] == (gx2::abi::VaryingDesc{2, 5, 1}));
    assert(vs.reflection.find_location(0) == 0u);
    assert(vs.reflection.find_location(5) == 1u);
    assert(!vs.reflection.find_location(42).has_value());

    std::string diag;
    auto vs_mod = gx2::abi::reflect_spirv_module(vs.spirv);
    if (!gx2::abi::verify_spirv_abi(vs_mod, diag, &vs.reflection, nullptr, nullptr)) {
        std::fprintf(stderr, "VS ABI check failed: %s\n", diag.c_str());
        assert(false);
    }

    auto ps = build_sample_ps(vs.reflection);
    assert(ps.error.empty());
    assert(!ps.spirv.empty());
    run_spirv_val(ps.spirv, "sample_ps");

    assert(ps.reflection.abi_version == gx2::abi::kShaderAbiVersion);
    assert(ps.reflection.inputs.size() == 2);
    assert(ps.reflection.inputs[0] ==
           (gx2::abi::PsInputDesc{0, 0, gx2::abi::NumericClass::Float, gx2::abi::InterpolationMode::Perspective}));
    assert(ps.reflection.inputs[1] ==
           (gx2::abi::PsInputDesc{5, 1, gx2::abi::NumericClass::Float, gx2::abi::InterpolationMode::Flat}));
    assert(ps.reflection.outputs.size() == 2);
    assert(ps.reflection.outputs[0] == (gx2::abi::OutputDesc{0, 0, 0, gx2::abi::NumericClass::Float}));
    assert(ps.reflection.outputs[1] == (gx2::abi::OutputDesc{2, 2, 0, gx2::abi::NumericClass::UInt}));
    assert(ps.reflection.attachment_count() == 3);
    assert(ps.reflection.textures.size() == 1);
    assert(ps.reflection.textures[0].record_index == 0);
    assert(ps.reflection.textures[0].texture_unit == 0);
    assert(ps.reflection.textures[0].sampler_unit == 0);
    assert(ps.reflection.caps.uses_frag_coord);
    assert(ps.reflection.caps.uses_frag_depth);

    auto sampled = build_sample_ps(vs.reflection, false);
    gx2::abi::StageCompileOptions direct{};
    direct.emitter = gx2::abi::SpirvEmitter::Direct;
    gx2::compile_stage(sampled, direct);
    assert(sampled.error.empty());
    // A color and a depth view share a module only when they get the same code, which all but multisampled views do.
    unsigned compiled = 0, separate = 0;
    for (uint32_t op = 1; op < 32; ++op)
        for (auto dim :
             {gx2::abi::ViewDim::D2, gx2::abi::ViewDim::D2Array, gx2::abi::ViewDim::D3, gx2::abi::ViewDim::CubeArray})
            for (bool msaa : {false, true}) {
                std::array<gx2::TranslatedPs, 2> stages;
                for (unsigned depth = 0; depth < 2; ++depth) {
                    std::array<gx2::abi::ViewClass, 16> views{};
                    views[0].dim = dim;
                    views[0].msaa = msaa;
                    views[0].aspect = depth ? gx2::abi::ViewAspect::Depth : gx2::abi::ViewAspect::Color;
                    stages[depth] = build_sample_ps(vs.reflection, false, false, op, views.data());
                    gx2::compile_stage(stages[depth], direct);
                }
                const auto &[color, depth] = stages;
                if (!msaa) assert(color.error == depth.error);
                if (!color.error.empty() || !depth.error.empty()) continue;
                ++compiled;
                const bool same =
                    gx2::make_stage_module_digest(color, direct) == gx2::make_stage_module_digest(depth, direct);
                assert(same || msaa);
                assert(!same || color.spirv == depth.spirv);
                separate += color.spirv != depth.spirv;
            }
    assert(compiled > 50 && separate);
    const auto with_border = gx2::make_stage_module_digest(sampled, direct);
    const auto words = sampled.spirv.size();
    direct.omit_soft_border = true;
    assert(gx2::make_stage_module_digest(sampled, direct) != with_border);
    gx2::compile_stage(sampled, direct);
    assert(sampled.error.empty() && sampled.spirv.size() < words);
    run_spirv_val(sampled.spirv, "hardware_border_ps");
    const auto table_key = gx2::make_stage_module_digest(sampled, direct);
    const auto table_words = sampled.spirv;
    direct.texture_binding = gx2::abi::TextureBinding::PackedSlots;
    const auto packed_key = gx2::make_stage_module_digest(sampled, direct);
    assert(packed_key != table_key);
    gx2::compile_stage(sampled, direct);
    assert(sampled.error.empty() && sampled.spirv != table_words);
    run_spirv_val(sampled.spirv, "push_texture_slots_ps");
    auto combined = build_sample_ps(vs.reflection, false, true);
    assert(combined.reflection.caps.alu_vector_count == 1);
    auto combined_options = direct;
    combined_options.register_binding = gx2::abi::RegisterBinding::Push;
    gx2::compile_stage(combined, combined_options);
    assert(combined.error.empty());
    run_spirv_val(combined.spirv, "packed_slots_push_registers_ps");
    const auto combined_mod = gx2::abi::reflect_spirv_module(combined.spirv);
    assert(gx2::abi::verify_spirv_abi(combined_mod, diag, nullptr, &combined.reflection, nullptr));
    assert(std::ranges::any_of(combined_mod.structs, [](const auto &s) {
        return s.name == "Push" && s.members.size() == 12 && s.members[10].offset == 64 && s.members[11].offset == 72;
    }));
    const auto packed_words = sampled.spirv;
    direct.texture_binding = gx2::abi::TextureBinding::PushDescriptors;
    const auto fixed_key = gx2::make_stage_module_digest(sampled, direct);
    assert(fixed_key != table_key && fixed_key != packed_key);
    gx2::compile_stage(sampled, direct);
    assert(sampled.error.empty() && sampled.spirv != table_words && sampled.spirv != packed_words);
    run_spirv_val(sampled.spirv, "push_descriptors_ps");
    direct.texture_binding = gx2::abi::TextureBinding::Records;
    gx2::compile_stage(sampled, direct);
    // Fast math has its own module key, so exact and fast stages never share a cache entry.
    const auto exact = gx2::make_stage_module_digest(sampled, direct);
    const auto exact_words = sampled.spirv;
    direct.fast_math = true;
    assert(gx2::make_stage_module_digest(sampled, direct) != exact);
    gx2::compile_stage(sampled, direct);
    assert(sampled.error.empty() && sampled.spirv != exact_words);
    run_spirv_val(sampled.spirv, "fast_math_ps");
    direct.fast_math = false;
    // So do per-instruction NaN rules.
    direct.float_controls2 = true;
    assert(gx2::make_stage_module_digest(sampled, direct) != exact);
    gx2::compile_stage(sampled, direct);
    assert(sampled.error.empty() && sampled.spirv != exact_words);
    run_spirv_val(sampled.spirv, "float_controls2_ps");
    direct.float_controls2 = false;
    std::vector<uint32_t> exact_key;
    gx2::abi::StageCompileOptions{}.serialize(exact_key);
    assert(exact_key.size() == 3);
    auto vertex = build_sample_vs(false);
    direct.omit_soft_border = false;
    const auto generic = gx2::make_stage_module_digest(vertex, direct);
    direct.fetch_formats = {{0xc1e, 0xb08}, {0xc0e, 0xb20}};
    const auto fixed = gx2::make_stage_module_digest(vertex, direct);
    assert(fixed != generic);
    direct.fetch_formats[0].selectors = 0x688;
    assert(gx2::make_stage_module_digest(vertex, direct) != fixed);
    gx2::compile_stage(vertex, direct);
    assert(vertex.error.empty());
    run_spirv_val(vertex.spirv, "fixed_fetch_vs");
    const auto refs = gx2::make_stage_module_digest(vertex, direct);
    const auto ref_words = vertex.spirv;
    assert(gx2::abi::inline_blocks(vertex.reflection.caps).vectors == 1);
    auto banks = vertex.reflection.caps;
    banks.block_mask |= 1u << 7;
    banks.block_entries[7] = 255;
    assert(gx2::abi::inline_blocks(banks).vectors == 256);
    ++banks.block_entries[7];
    assert(!gx2::abi::inline_blocks(banks).mask);
    direct.inline_blocks = true;
    assert(gx2::make_stage_module_digest(vertex, direct) != refs);
    gx2::compile_stage(vertex, direct);
    assert(vertex.error.empty() && vertex.spirv != ref_words);
    run_spirv_val(vertex.spirv, "inline_blocks_vs");
    assert(vertex.reflection.caps.alu_vector_count == 1);
    const auto checked_key = gx2::make_stage_module_digest(vertex, direct);
    const auto checked_words = vertex.spirv;
    direct.register_binding = gx2::abi::RegisterBinding::Stage;
    const auto stage_key = gx2::make_stage_module_digest(vertex, direct);
    assert(stage_key != checked_key);
    gx2::compile_stage(vertex, direct);
    assert(vertex.error.empty() && vertex.spirv != checked_words);
    run_spirv_val(vertex.spirv, "stage_registers_vs");
    const auto stage_words = vertex.spirv;
    direct.register_binding = gx2::abi::RegisterBinding::Push;
    const auto push_key = gx2::make_stage_module_digest(vertex, direct);
    assert(push_key != stage_key && push_key != checked_key);
    gx2::compile_stage(vertex, direct);
    assert(vertex.error.empty() && vertex.spirv != checked_words && vertex.spirv != stage_words);
    run_spirv_val(vertex.spirv, "push_registers_vs");

    auto ps_mod = gx2::abi::reflect_spirv_module(ps.spirv);
    if (!gx2::abi::verify_spirv_abi(ps_mod, diag, nullptr, &ps.reflection, nullptr)) {
        std::fprintf(stderr, "PS ABI check failed: %s\n", diag.c_str());
        assert(false);
    }

    // Deferred compile_stage: translate_*_glsl + compile_stage matches translate_vs/ps byte-for-byte,
    // preserves upstream errors, and is safe across concurrent worker threads.
    auto vs_deferred = build_sample_vs(false);
    auto ps_deferred = build_sample_ps(vs_deferred.reflection, false);
    assert(vs_deferred.error.empty() && vs_deferred.spirv.empty() && !vs_deferred.glsl.empty());
    assert(ps_deferred.error.empty() && ps_deferred.spirv.empty() && !ps_deferred.glsl.empty());

    auto vs_single = vs_deferred;
    auto ps_single = ps_deferred;
    gx2::compile_stage(vs_single);
    gx2::compile_stage(ps_single);
    assert(vs_single.error.empty() && vs_single.spirv == vs.spirv);
    assert(ps_single.error.empty() && ps_single.spirv == ps.spirv);

    gx2::TranslatedVs err_vs;
    err_vs.error = "prior translation error";
    gx2::compile_stage(err_vs);
    assert(err_vs.error == "prior translation error" && err_vs.spirv.empty());

    auto run_worker = [&](int iters) {
        for (int i = 0; i < iters; ++i) {
            auto tv = vs_deferred;
            auto tp = ps_deferred;
            gx2::compile_stage(tv);
            gx2::compile_stage(tp);
            assert(tv.error.empty() && tv.spirv == vs.spirv);
            assert(tp.error.empty() && tp.spirv == ps.spirv);
        }
    };
    std::thread t0(run_worker, 8);
    std::thread t1(run_worker, 8);
    t0.join();
    t1.join();

    // Serialization must be prefixed with kShaderAbiVersion.
    std::vector<uint32_t> vs_ser, ps_ser;
    vs.reflection.serialize(vs_ser);
    ps.reflection.serialize(ps_ser);
    assert(!vs_ser.empty() && vs_ser[0] == gx2::abi::kShaderAbiVersion);
    assert(!ps_ser.empty() && ps_ser[0] == gx2::abi::kShaderAbiVersion);
    std::puts("gx2_shader_abi_test: sample VS/PS SPIR-V 1.5 validation, reflection, and threaded compile_stage passed");
}

void test_interpolation_and_conflicts() {
    ProgramBuilder pb;
    pb.add_cf(cf_export_lo(0, 0, 0), cf_export_hi(true, 0, 1, 2, 3));
    auto code = pb.bytes();

    uint32_t ps_regs[41]{};
    ps_regs[4] = 4;
    // Duplicate semantic 10 with same interpolation (LinearCentroid) -> must reuse one input var.
    // Semantic 11 -> PerspectiveSample (with sample_shading=true).
    // Semantic 12 -> Linear.
    std::vector<gx2::abi::VaryingDesc> varyings = {{0, 10, 0}, {1, 11, 1}, {2, 12, 2}};
    ps_regs[5] = 10u | (1u << 11) | (1u << 12); // linear + centroid
    ps_regs[6] = 10u | (1u << 11) | (1u << 12); // duplicate same location & interp
    ps_regs[7] = 11u;
    ps_regs[8] = 12u | (1u << 12);

    gx2::PsTranslateInput in{};
    in.code = code.data();
    in.size = static_cast<uint32_t>(code.size());
    in.regs = ps_regs;
    in.reg_count = 41;
    in.vs_varyings = varyings;
    in.register_draw = true;
    in.sample_shading = false;
    auto ok_ps = gx2::translate_ps(in);
    assert(ok_ps.error.empty());
    run_spirv_val(ok_ps.spirv, "interp_dedup");
    assert(ok_ps.reflection.inputs.size() == 3);
    assert(ok_ps.reflection.inputs[0].interpolation == gx2::abi::InterpolationMode::LinearCentroid);
    assert(ok_ps.reflection.inputs[2].interpolation == gx2::abi::InterpolationMode::Linear);
    std::string diag;
    assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(ok_ps.spirv), diag, nullptr, &ok_ps.reflection));

    // Sample shading mode.
    in.sample_shading = true;
    ps_regs[5] = 10u; // perspective sample
    ps_regs[6] = 10u;
    auto sample_ps = gx2::translate_ps(in);
    assert(sample_ps.error.empty());
    run_spirv_val(sample_ps.spirv, "interp_sample");
    assert(sample_ps.reflection.caps.uses_sample_shading);
    assert(sample_ps.reflection.inputs[0].interpolation == gx2::abi::InterpolationMode::PerspectiveSample);
    assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(sample_ps.spirv), diag, nullptr,
                                      &sample_ps.reflection));

    // Conflicting interpolation at the same location must fail before emission.
    in.sample_shading = false;
    ps_regs[5] = 10u;              // perspective
    ps_regs[6] = 10u | (1u << 10); // flat at same location!
    auto bad_ps = gx2::translate_ps(in);
    assert(!bad_ps.error.empty() && bad_ps.spirv.empty());
    std::puts("gx2_shader_abi_test: PS interpolation dedup, sample mode, and conflict diagnosis passed");
}

void test_duplicate_vs_semantics_and_bindless_views() {
    // Duplicate semantic 7 at PARAM1 and PARAM3 -> must resolve to lowest PARAM index (PARAM1 -> location 0).
    ProgramBuilder vs_pb;
    vs_pb.add_cf(cf_export_lo(1, 2, 0), cf_export_hi(false, 0, 1, 2, 3)); // PARAM1
    vs_pb.add_cf(cf_export_lo(3, 2, 0), cf_export_hi(false, 0, 1, 2, 3)); // PARAM3
    vs_pb.add_cf(cf_export_lo(60, 1, 0), cf_export_hi(true, 0, 1, 2, 3)); // POS
    uint32_t vs_regs[52]{};
    vs_regs[4] = (7u << 8) | (7u << 24); // PARAM1=7, PARAM3=7
    auto vs_code = vs_pb.bytes();
    gx2::VsTranslateInput vs_in{};
    vs_in.code = vs_code.data();
    vs_in.size = static_cast<uint32_t>(vs_code.size());
    vs_in.regs = vs_regs;
    vs_in.reg_count = 52;
    auto vs = gx2::translate_vs(vs_in);
    assert(vs.error.empty());
    run_spirv_val(vs.spirv, "dup_sem_vs");
    assert(vs.reflection.varyings.size() == 2);
    assert(vs.reflection.varyings[0] == (gx2::abi::VaryingDesc{1, 7, 0}));
    assert(vs.reflection.varyings[1] == (gx2::abi::VaryingDesc{3, 7, 1}));
    assert(vs.reflection.find_location(7) == 0u);

    // PS with multiple ViewClass types sharing binding 0.0: Float D2, UInt D2, SInt D2Array, MSAA D2, Depth compare.
    ProgramBuilder ps_pb;
    ps_pb.add_cf(0, 0);
    ps_pb.add_cf(cf_export_lo(0, 0, 1), cf_export_hi(true, 0, 1, 2, 3));
    std::vector<uint32_t> tex;
    push_tex_sample(tex, 0x10, 0, 0, 0, 1); // unit 0 Float D2
    push_tex_sample(tex, 0x03, 1, 0, 0, 2); // unit 1 UInt D2 LD (samplerless)
    push_tex_sample(tex, 0x03, 2, 0, 0, 3); // unit 2 SInt D2Array LD
    push_tex_sample(tex, 0x03, 3, 0, 0, 4); // unit 3 MSAA D2 LD
    push_tex_sample(tex, 0x18, 4, 1, 0, 5); // unit 4 Depth compare with sampler 1
    push_tex_sample(tex, 0x0F, 5, 0, 0, 6); // unit 5 GATHER4
    uint32_t tq = ps_pb.append_qwords(tex);
    ps_pb.words[0] = tq;
    ps_pb.words[1] = cf_tex(6, false);

    uint32_t ps_regs[41]{};
    gx2::abi::ViewClass vc[16]{};
    vc[0] = {gx2::abi::ViewDim::D2, gx2::abi::NumericClass::Float, gx2::abi::ViewAspect::Color, false};
    vc[1] = {gx2::abi::ViewDim::D2, gx2::abi::NumericClass::UInt, gx2::abi::ViewAspect::Stencil, false};
    vc[2] = {gx2::abi::ViewDim::D2Array, gx2::abi::NumericClass::SInt, gx2::abi::ViewAspect::Color, false};
    vc[3] = {gx2::abi::ViewDim::D2, gx2::abi::NumericClass::Float, gx2::abi::ViewAspect::Color, true};
    vc[4] = {gx2::abi::ViewDim::D2, gx2::abi::NumericClass::Float, gx2::abi::ViewAspect::Depth, false};
    vc[5] = vc[0];
    auto ps_code = ps_pb.bytes();
    gx2::PsTranslateInput ps_in{};
    ps_in.code = ps_code.data();
    ps_in.size = static_cast<uint32_t>(ps_code.size());
    ps_in.regs = ps_regs;
    ps_in.reg_count = 41;
    ps_in.texture_classes = vc;
    auto ps = gx2::translate_ps(ps_in);
    assert(ps.error.empty());
    run_spirv_val(ps.spirv, "multi_viewclass_ps");
    assert(ps.reflection.textures.size() == 6);
    assert(ps.reflection.textures[1].samplerless());
    assert(ps.reflection.textures[3].view_class.msaa);
    assert(ps.reflection.textures[4].comparison && ps.reflection.textures[4].sampler_unit == 1);
    assert(!ps.reflection.textures[0].native_texels && ps.reflection.textures[1].native_texels);
    assert(!ps.reflection.textures[4].native_texels && ps.reflection.textures[5].native_texels);
    std::string diag;
    assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(ps.spirv), diag, nullptr, &ps.reflection));
    std::puts("gx2_shader_abi_test: duplicate semantics and aliased bindless view classes passed");
}

void test_dual_source_flag() {
    ProgramBuilder ps_pb;
    ps_pb.add_cf(cf_export_lo(0, 0, 0), cf_export_hi(false, 0, 1, 2, 3));
    ps_pb.add_cf(cf_export_lo(1, 0, 1), cf_export_hi(true, 0, 1, 2, 3));
    auto code = ps_pb.bytes();
    uint32_t ps_regs[41]{};
    gx2::abi::NumericClass color_classes[8]{};
    color_classes[0] = gx2::abi::NumericClass::Float;
    color_classes[1] = gx2::abi::NumericClass::Float;

    gx2::PsTranslateInput in{};
    in.code = code.data();
    in.size = static_cast<uint32_t>(code.size());
    in.regs = ps_regs;
    in.reg_count = 41;
    in.color_output_classes = color_classes;
    in.register_draw = true;

    // Default: dual_source_slots == 0 must NOT treat export 1 as second source.
    assert(in.dual_source_slots == 0u);
    auto plain_ps = gx2::translate_ps(in);
    assert(plain_ps.error.empty());
    run_spirv_val(plain_ps.spirv, "dual_source_default_off");
    assert(!plain_ps.reflection.caps.uses_dual_source_blend);
    assert(plain_ps.reflection.outputs.size() == 2);
    assert(plain_ps.reflection.outputs[0] == (gx2::abi::OutputDesc{0, 0, 0, gx2::abi::NumericClass::Float}));
    assert(plain_ps.reflection.outputs[1] == (gx2::abi::OutputDesc{1, 1, 0, gx2::abi::NumericClass::Float}));
    std::string diag;
    assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(plain_ps.spirv), diag, nullptr,
                                      &plain_ps.reflection));

    // Explicit flag enabled: export 1 routes to location 0, index 1.
    in.dual_source_slots = 1u;
    auto ds_ps = gx2::translate_ps(in);
    assert(ds_ps.error.empty());
    run_spirv_val(ds_ps.spirv, "dual_source_explicit_on");
    assert(ds_ps.reflection.caps.uses_dual_source_blend);
    assert(ds_ps.reflection.outputs.size() == 2);
    assert(ds_ps.reflection.outputs[0] == (gx2::abi::OutputDesc{0, 0, 0, gx2::abi::NumericClass::Float}));
    assert(ds_ps.reflection.outputs[1] == (gx2::abi::OutputDesc{1, 0, 1, gx2::abi::NumericClass::Float}));
    assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(ds_ps.spirv), diag, nullptr, &ds_ps.reflection));
    std::puts("gx2_shader_abi_test: explicit dual-source flag passed");
}

void test_shader_cache_digests() {
    // Existing cache keys are SHA-256 of the words in big-endian order. Include the
    // padding boundary and a buffer large enough to require several updates.
    std::array<uint32_t, 1025> words;
    for (uint32_t i = 0; i < words.size(); ++i) words[i] = i + 1;
    const auto check = [&](size_t n, std::array<uint32_t, 8> expected) {
        assert(gx2::hash_spirv_words(std::span(words).first(n)) == expected);
    };
    check(0, {0xE3B0C442u, 0x98FC1C14u, 0x9AFBF4C8u, 0x996FB924u, 0x27AE41E4u, 0x649B934Cu, 0xA495991Bu, 0x7852B855u});
    check(4, {0xBAC02613u, 0xB6F9456Cu, 0x3B486CBDu, 0x9E93E575u, 0xC8A054A7u, 0xA6784AF9u, 0xE1669950u, 0xBAD5F6E2u});
    check(13, {0x8A86417Eu, 0x98EB2CBEu, 0x49440785u, 0x1DC18351u, 0x326F155Du, 0x54E10994u, 0x75C120BAu, 0xBE9DFD4Bu});
    check(14, {0xDD482152u, 0x2337506Fu, 0xA727F0C8u, 0xDE421DFBu, 0x5BE9F9C4u, 0x3B868DA3u, 0x2704869Fu, 0xEEE2B93Bu});
    check(1025,
          {0xF454877Bu, 0xC93BCB70u, 0xA5E98553u, 0xE18124ACu, 0xF9D135CDu, 0x8C308094u, 0x34B4062Eu, 0xEB5A5241u});
}

void test_compute_kernels_and_gpl_keys() {
    // StreamCapture kernel with attribute pulling + bounded capture writes + guest publication ranges.
    ProgramBuilder cs_pb;
    cs_pb.add_cf(0, cf_call_fs());
    cs_pb.add_cf(0, (0x20u << 23) | (0xFu << 12)); // MEM_STREAM0
    cs_pb.add_cf(0, (0x21u << 23) | (0xFu << 12)); // MEM_STREAM1
    cs_pb.add_cf(cf_export_lo(60, 1, 0), cf_export_hi(true, 0, 1, 2, 3));
    uint32_t vs_regs[52]{};
    vs_regs[16] = 1; // 1 vertex attribute
    vs_regs[17] = 0; // attr 0 semantic
    auto cs_code = cs_pb.bytes();
    gx2::VsTranslateInput vs_in{};
    vs_in.code = cs_code.data();
    vs_in.size = static_cast<uint32_t>(cs_code.size());
    vs_in.regs = vs_regs;
    vs_in.reg_count = 52;

    gx2::StreamCaptureTarget sc_target{};
    sc_target.active_mask = 0x3u;
    sc_target.start = {16u, 528u, 0u, 0u};
    sc_target.stride = {4u, 2u, 0u, 0u};
    sc_target.guest_address = {0x12000000ull, 0ull, 0ull, 0ull}; // stream 0 guest, stream 1 host-only
    sc_target.written_words = {32u, 8u, 0ull, 0ull};

    auto stream = gx2::translate_stream_capture_glsl(vs_in);
    assert(stream.recipe.error.empty());
    assert(stream.recipe.active_stream_mask == 0x3u);
    const auto &stream_glsl = stream.glsl;
    assert(stream_glsl.find("int(row0.x)") != std::string::npos);
    assert(stream_glsl.find("row0.w") != std::string::npos);
    assert(
        stream_glsl.find("pull_attribute(FetchRecordSpan(push.fetch_records).recs[n], local_vertex, local_instance)") !=
        std::string::npos);
    assert(stream_glsl.find("(job.active_mask & (1u << slot)) == 0u") != std::string::npos);

    auto stream_recipe = gx2::translate_stream_capture_program(vs_in, 128, 4, &sc_target).recipe;
    assert(stream_recipe.error.empty());
    run_spirv_val(stream_recipe.spirv, "stream_capture_kernel");
    assert(stream_recipe.abi_version == gx2::abi::kShaderAbiVersion);
    assert(stream_recipe.kernel_id == gx2::abi::KernelId::StreamCapture);
    assert(stream_recipe.record_version == gx2::abi::kStreamCaptureJobVersion);
    assert(stream_recipe.record_size == sizeof(gx2::abi::StreamCaptureJobRecord));
    assert(stream_recipe.active_stream_mask == 0x3u);
    assert(stream_recipe.buffer_ranges.size() == 3);
    assert(stream_recipe.buffer_ranges[0] == (gx2::abi::KernelBufferRange{0u, 0ull, 128ull * 4ull * 4ull, false}));
    assert(stream_recipe.buffer_ranges[1] ==
           (gx2::abi::KernelBufferRange{1u, 16ull * 4ull, 128ull * 4ull * 4ull, true}));
    assert(stream_recipe.buffer_ranges[2] ==
           (gx2::abi::KernelBufferRange{1u, 528ull * 4ull, 128ull * 2ull * 4ull, true}));
    assert(stream_recipe.publication_ranges.size() == 2);
    assert(stream_recipe.publication_ranges[0].stream_index == 0u);
    assert(stream_recipe.publication_ranges[0].capture_offset_bytes == 64ull);
    assert(stream_recipe.publication_ranges[0].size_bytes == 2048ull);
    assert(stream_recipe.publication_ranges[0].guest_address == 0x12000000ull + 32ull * 4ull);
    assert(stream_recipe.publication_ranges[0].cursor_offset_words == 32ull);
    assert(stream_recipe.publication_ranges[0].cursor_delta_words == 512ull);
    assert(stream_recipe.publication_ranges[0].invalidate_textures);
    assert(stream_recipe.publication_ranges[1].stream_index == 1u);
    assert(stream_recipe.publication_ranges[1].guest_address == 0ull);
    assert(!stream_recipe.publication_ranges[1].invalidate_textures);
    assert(stream_recipe.publication_ranges[1].cursor_delta_words == 256ull);
    std::string diag;
    assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(stream_recipe.spirv), diag, nullptr, nullptr,
                                      &stream_recipe));

    // Dispatch packer matches recipe bounds and masks inactive/zero-stride streams.
    auto sc_dispatch = gx2::pack_stream_capture_dispatch(stream_recipe.active_stream_mask, 128, 4, 0x100000000ull,
                                                         0x200000000ull, sc_target);
    assert(sc_dispatch.job.kernel_id == static_cast<uint32_t>(gx2::abi::KernelId::StreamCapture));
    assert(sc_dispatch.job.version == gx2::abi::kStreamCaptureJobVersion);
    assert(sc_dispatch.job.active_mask == 0x3u);
    assert(sc_dispatch.recipe.buffer_ranges == stream_recipe.buffer_ranges);
    assert(sc_dispatch.recipe.publication_ranges == stream_recipe.publication_ranges);

    // Base conversion kernels: ColorConvert, DetileToLinear, TileFromLinear, BcDecode, DepthStencilConvert.
    for (auto id :
         {gx2::abi::KernelId::ColorConvert, gx2::abi::KernelId::DetileToLinear, gx2::abi::KernelId::TileFromLinear,
          gx2::abi::KernelId::BcDecode, gx2::abi::KernelId::DepthStencilConvert}) {
        auto recipe = gx2::build_conversion_kernel(id);
        assert(recipe.error.empty());
#ifdef GX2_PRECOMPILED_TEXELS
        if (id == gx2::abi::KernelId::DetileToLinear)
            assert(std::ranges::equal(recipe.spirv, texel_shaders[gx2::vk::kDetile]));
        if (id == gx2::abi::KernelId::TileFromLinear)
            assert(std::ranges::equal(recipe.spirv, texel_shaders[gx2::vk::kTile]));
#endif
        run_spirv_val(recipe.spirv, "conversion_kernel");
        assert(recipe.abi_version == gx2::abi::kShaderAbiVersion);
        assert(recipe.record_version == gx2::abi::kConversionJobVersion);
        assert(recipe.record_size == sizeof(gx2::abi::ConversionJobRecord));
        assert(
            gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(recipe.spirv), diag, nullptr, nullptr, &recipe));
    }

    for (auto kernel : {gx2::TexelKernel::UnpackPacked, gx2::TexelKernel::UnpackDepth, gx2::TexelKernel::PackDepth}) {
        auto recipe = gx2::build_texel_kernel(kernel);
        assert(recipe.error.empty());
#ifdef GX2_PRECOMPILED_TEXELS
        constexpr std::array slots{gx2::vk::kUnpackPacked, gx2::vk::kUnpackDepth, gx2::vk::kPackDepth};
        assert(std::ranges::equal(recipe.spirv, texel_shaders[slots[size_t(kernel)]]));
#endif
        run_spirv_val(recipe.spirv, "texel_kernel");
        assert(
            gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(recipe.spirv), diag, nullptr, nullptr, &recipe));
    }

    // Native 8-bit and 16-bit elements + padded mip dispatch bounds.
    for (uint32_t bpp : {8u, 16u, 32u, 64u, 128u}) {
        uint32_t bpe = bpp / 8u;
        uint32_t w = 12u, h = 6u, padded_h = 16u, tiled_pitch = 32u, linear_pitch = 16u, slice = 2u;
        uint32_t slice_stride = tiled_pitch * padded_h * bpe;
        uint32_t tiled_bytes = (slice + 1u) * slice_stride;
        uint32_t linear_bytes = ((h - 1u) * linear_pitch + w) * bpe;
        auto detile_disp = gx2::pack_conversion_dispatch(
            gx2::abi::KernelId::DetileToLinear, w, h, slice, 0x1Au, 0x1Au, bpp, tiled_pitch, linear_pitch, 4u, 0x200u,
            padded_h, slice_stride, tiled_bytes, linear_bytes, 0x100000000ull, 0x200000000ull);
        assert(detile_disp.job.padded_height == padded_h);
        assert(detile_disp.job.tiled_slice_stride == slice_stride);
        assert(detile_disp.job.src_pitch == tiled_pitch);
        assert(detile_disp.job.dst_pitch == linear_pitch);
        assert(detile_disp.job.src_byte_size == tiled_bytes);
        assert(detile_disp.job.dst_byte_size == linear_bytes);
        assert((detile_disp.job.flags & gx2::abi::kConvFlagBppMask) == bpp);
        assert(detile_disp.recipe.buffer_ranges.size() == 2);
        assert(detile_disp.recipe.buffer_ranges[0] == (gx2::abi::KernelBufferRange{0u, 0ull, tiled_bytes, false}));
        assert(detile_disp.recipe.buffer_ranges[1] == (gx2::abi::KernelBufferRange{1u, 0ull, linear_bytes, true}));

        auto tile_disp = gx2::pack_conversion_dispatch(gx2::abi::KernelId::TileFromLinear, w, h, slice, 0x1Au, 0x1Au,
                                                       bpp | gx2::abi::kConvFlagDepthOrder, linear_pitch, tiled_pitch,
                                                       5u, 0x300u, padded_h, slice_stride, linear_bytes, tiled_bytes,
                                                       0x200000000ull, 0x100000000ull);
        assert(tile_disp.job.src_pitch == linear_pitch);
        assert(tile_disp.job.dst_pitch == tiled_pitch);
        assert(tile_disp.recipe.buffer_ranges[0] == (gx2::abi::KernelBufferRange{0u, 0ull, linear_bytes, false}));
        assert(tile_disp.recipe.buffer_ranges[1] == (gx2::abi::KernelBufferRange{1u, 0ull, tiled_bytes, true}));
    }

    // Per-pixel stencil DepthStencilConvert: both single-pass S8 BDA and ordered second-pass Stencil view.
    {
        gx2::abi::ViewClass depth_ms_vc{gx2::abi::ViewDim::D2Array, gx2::abi::NumericClass::Float,
                                        gx2::abi::ViewAspect::Depth, true};
        auto depth_k = gx2::build_conversion_kernel(gx2::abi::KernelId::DepthStencilConvert, depth_ms_vc);
        assert(depth_k.error.empty());
        run_spirv_val(depth_k.spirv, "ds_depth_ms_array");
        assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(depth_k.spirv), diag, nullptr, nullptr,
                                          &depth_k));

        auto ds_single_disp = gx2::pack_conversion_dispatch(gx2::abi::KernelId::DepthStencilConvert, 64, 32, 1, 0x11u,
                                                            0x11u, 0u, 64, 64, 0, 0, 32, 0, 64u * 32u, 64u * 32u * 4u,
                                                            0x300000000ull, 0x400000000ull, depth_ms_vc);
        assert(ds_single_disp.recipe.buffer_ranges.size() == 2);
        assert(ds_single_disp.recipe.buffer_ranges[0] == (gx2::abi::KernelBufferRange{0u, 0ull, 2048ull, false}));
        assert(ds_single_disp.recipe.buffer_ranges[1] == (gx2::abi::KernelBufferRange{1u, 0ull, 8192ull, true}));

        gx2::abi::ViewClass stencil_vc{gx2::abi::ViewDim::D2, gx2::abi::NumericClass::UInt,
                                       gx2::abi::ViewAspect::Stencil, false};
        auto stencil_k = gx2::build_conversion_kernel(gx2::abi::KernelId::DepthStencilConvert, stencil_vc);
        assert(stencil_k.error.empty());
        assert(stencil_k.set1_bindings[0].view_class == stencil_vc);
        run_spirv_val(stencil_k.spirv, "ds_stencil_pass2");
        assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(stencil_k.spirv), diag, nullptr, nullptr,
                                          &stencil_k));
    }

    // Integer colour round trip: UInt and SInt stay in integer types end-to-end.
    {
        gx2::abi::ViewClass uint_vc{gx2::abi::ViewDim::D2Array, gx2::abi::NumericClass::UInt,
                                    gx2::abi::ViewAspect::Color, false};
        auto uint_k =
            gx2::build_conversion_kernel(gx2::abi::KernelId::ColorConvert, uint_vc, VK_FORMAT_R32G32B32A32_UINT);
        assert(uint_k.error.empty());
        assert(uint_k.set1_bindings[0].view_class.numeric == gx2::abi::NumericClass::UInt);
        assert(uint_k.set1_bindings[1].view_class.numeric == gx2::abi::NumericClass::UInt);
        assert(uint_k.set1_bindings[1].vk_format == VK_FORMAT_R32G32B32A32_UINT);
        run_spirv_val(uint_k.spirv, "color_convert_uint");
        assert(
            gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(uint_k.spirv), diag, nullptr, nullptr, &uint_k));

        auto uint8_k = gx2::build_conversion_kernel(
            gx2::abi::KernelId::ColorConvert,
            {gx2::abi::ViewDim::D2, gx2::abi::NumericClass::UInt, gx2::abi::ViewAspect::Color, false},
            VK_FORMAT_R8G8B8A8_UINT);
        assert(uint8_k.error.empty());
        run_spirv_val(uint8_k.spirv, "color_convert_rgba8ui");
        assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(uint8_k.spirv), diag, nullptr, nullptr,
                                          &uint8_k));

        gx2::abi::ViewClass sint_vc{gx2::abi::ViewDim::D2, gx2::abi::NumericClass::SInt, gx2::abi::ViewAspect::Color,
                                    false};
        auto sint_k =
            gx2::build_conversion_kernel(gx2::abi::KernelId::ColorConvert, sint_vc, VK_FORMAT_R32G32B32A32_SINT);
        assert(sint_k.error.empty());
        assert(sint_k.set1_bindings[0].view_class.numeric == gx2::abi::NumericClass::SInt);
        assert(sint_k.set1_bindings[1].view_class.numeric == gx2::abi::NumericClass::SInt);
        run_spirv_val(sint_k.spirv, "color_convert_sint");
        assert(
            gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(sint_k.spirv), diag, nullptr, nullptr, &sint_k));
    }

    // Serialization of KernelRecipe includes active_stream_mask and publication_ranges prefixed with kShaderAbiVersion.
    {
        std::vector<uint32_t> k_ser;
        stream_recipe.serialize(k_ser);
        assert(!k_ser.empty() && k_ser[0] == gx2::abi::kShaderAbiVersion);
    }

    // GPL stage keys, module compile options, and pair compatibility checks prefixed with kShaderAbiVersion.
    gx2::abi::VsReflection vs_ref{};
    vs_ref.varyings = {{0, 0, 0}, {1, 5, 1}};
    vs_ref.caps.built_in_components = 8;
    vs_ref.caps.declared_varying_components = 8;
    gx2::abi::PsReflection ps_ref{};
    ps_ref.inputs = {{0, 0, gx2::abi::NumericClass::Float, gx2::abi::InterpolationMode::Perspective}};
    ps_ref.outputs = {{0, 0, 0, gx2::abi::NumericClass::Float}};
    ps_ref.caps.declared_varying_components = 4;
    std::array<uint32_t, 8> hash = gx2::hash_spirv_words(std::array<uint32_t, 4>{1u, 2u, 3u, 4u});
    gx2::PreRasterStaticState static_pr{};
    static_pr.cull_mode = 2;
    static_pr.provoking_last = 1;
    static_pr.line_width = 2.0f;
    auto pr_recipe = gx2::make_pre_raster_gpl_recipe(vs_ref, hash, 1, 0, 0, 0x10u, static_pr);
    auto fs_recipe = gx2::make_fragment_shader_gpl_recipe(ps_ref, hash, 0, 0, 0, 4);
    auto vi_key = gx2::make_vertex_input_gpl_key(3, 1, 0x3u);
    std::array<gx2::abi::FragmentOutputAttachmentKey, 1> fo_atts{{
        {VK_FORMAT_R8G8B8A8_UNORM, 0xFu, 1u, {1u, 5u, 0u, 1u, 5u, 0u}},
    }};
    auto fo_key = gx2::make_fragment_output_gpl_key(ps_ref, 1, fo_atts, VK_FORMAT_D24_UNORM_S8_UINT,
                                                    VK_FORMAT_D24_UNORM_S8_UINT, 4, false, 0.0f, false, 0, 0);
    std::vector<uint32_t> pr_words, fs_words, vi_words, fo_words;
    pr_recipe.key.serialize(pr_words);
    fs_recipe.key.serialize(fs_words);
    vi_key.serialize(vi_words);
    fo_key.serialize(fo_words);
    assert(pr_words[0] == gx2::abi::kShaderAbiVersion);
    assert(fs_words[0] == gx2::abi::kShaderAbiVersion);
    assert(vi_words[0] == gx2::abi::kShaderAbiVersion);
    assert(fo_words[0] == gx2::abi::kShaderAbiVersion);
    assert(pr_recipe.key.static_provoking_last == 1u);
    assert(pr_recipe.spec_values[0] == 1u && pr_recipe.spec_values[1] == 0u);
    assert(!fs_recipe.include_multisample_state && fs_recipe.multisample_samples == 0);
    // Alpha-to-mask offsets and alpha to coverage reach the fragment library keys.
    auto key_words = [](const auto &key) {
        std::vector<uint32_t> w;
        key.serialize(w);
        return w;
    };
    const uint32_t dither0 = gx2::abi::kAlphaToMaskDiscard | 0x7800u,
                   dither90 = gx2::abi::kAlphaToMaskDiscard | 0xC600u;
    assert(key_words(gx2::make_fragment_shader_gpl_key(ps_ref, hash, 0, 0, 0, 0, dither0)) !=
           key_words(gx2::make_fragment_shader_gpl_key(ps_ref, hash, 0, 0, 0, 0, dither90)));
    assert(key_words(gx2::make_fragment_output_gpl_key(ps_ref, 1, fo_atts, 0, 0, 4, false, 0.0f, false, 0, 0, true)) !=
           key_words(gx2::make_fragment_output_gpl_key(ps_ref, 1, fo_atts, 0, 0, 4, false, 0.0f, false, 0, 0, false)));

    auto mod_k0 =
        gx2::make_stage_module_key("void main(){}", {gx2::abi::kShaderAbiVersion, gx2::abi::ShaderOptLevel::Zero,
                                                     gx2::abi::SpirvEmitter::Shaderc});
    auto mod_k1 =
        gx2::make_stage_module_key("void main(){}", {gx2::abi::kShaderAbiVersion, gx2::abi::ShaderOptLevel::Performance,
                                                     gx2::abi::SpirvEmitter::Shaderc});
    auto mod_k2 = gx2::make_stage_module_key(
        "void main(){}", {gx2::abi::kShaderAbiVersion, gx2::abi::ShaderOptLevel::Zero, gx2::abi::SpirvEmitter::Direct});
    assert(mod_k0[0] == gx2::abi::kShaderAbiVersion && mod_k0 != mod_k1 && mod_k0 != mod_k2);

    auto compat_ok = gx2::check_gpl_pair_compatibility(vs_ref, ps_ref, false, 128, 128);
    assert(compat_ok.interface_valid && compat_ok.gpl_linkable && !compat_ok.needs_monolithic_for_interpolation);
    ps_ref.inputs.push_back({5, 1, gx2::abi::NumericClass::Float, gx2::abi::InterpolationMode::Flat});
    auto compat_no_indep = gx2::check_gpl_pair_compatibility(vs_ref, ps_ref, false, 128, 128);
    assert(compat_no_indep.interface_valid && !compat_no_indep.gpl_linkable &&
           compat_no_indep.needs_monolithic_for_interpolation);
    auto compat_indep = gx2::check_gpl_pair_compatibility(vs_ref, ps_ref, true, 128, 128);
    assert(compat_indep.interface_valid && compat_indep.gpl_linkable &&
           !compat_indep.needs_monolithic_for_interpolation);
    ps_ref.inputs.push_back({9, 7, gx2::abi::NumericClass::Float, gx2::abi::InterpolationMode::Perspective});
    auto compat_bad = gx2::check_gpl_pair_compatibility(vs_ref, ps_ref, true, 128, 128);
    assert(!compat_bad.interface_valid && !compat_bad.gpl_linkable);
    std::puts("gx2_shader_abi_test: compute kernels, job packers, and GPL keys passed");
}

void test_bc_decode_execution() {
    auto expand5 = [](uint32_t v) -> uint8_t { return static_cast<uint8_t>((v << 3) | (v >> 2)); };
    auto expand6 = [](uint32_t v) -> uint8_t { return static_cast<uint8_t>((v << 2) | (v >> 4)); };
    auto unpack_rgb565 = [&](uint16_t c) -> std::array<uint8_t, 3> {
        return {expand5((c >> 11) & 0x1Fu), expand6((c >> 5) & 0x3Fu), expand5(c & 0x1Fu)};
    };
    auto decode_alpha_block_spec = [](uint32_t w0, uint32_t w1, uint32_t texel) -> uint8_t {
        uint8_t a0 = static_cast<uint8_t>(w0 & 0xFFu);
        uint8_t a1 = static_cast<uint8_t>((w0 >> 8) & 0xFFu);
        uint64_t bits = (uint64_t(w1) << 32) | uint64_t(w0);
        uint32_t sel = static_cast<uint32_t>((bits >> (16u + texel * 3u)) & 7u);
        if (sel == 0u) return a0;
        if (sel == 1u) return a1;
        if (a0 > a1) {
            return static_cast<uint8_t>(std::lround(((8.0 - sel) * a0 + (sel - 1.0) * a1) / 7.0));
        }
        if (sel == 6u) return 0;
        if (sel == 7u) return 255;
        return static_cast<uint8_t>(std::lround(((6.0 - sel) * a0 + (sel - 1.0) * a1) / 5.0));
    };
    auto decode_bc_spec = [&](uint32_t fmt, uint32_t width, uint32_t height, uint32_t src_pitch,
                              const std::vector<uint8_t> &blocks) -> std::vector<uint8_t> {
        uint32_t base_fmt = fmt & 0x3Fu;
        uint32_t block_words = (base_fmt == 0x31u || base_fmt == 0x34u) ? 2u : 4u;
        uint32_t blocks_w = std::max(src_pitch, (width + 3u) >> 2u);
        auto read_u32 = [&](uint32_t word_idx) -> uint32_t {
            uint32_t v = 0;
            std::memcpy(&v, blocks.data() + size_t(word_idx) * 4u, 4);
            return v;
        };
        std::vector<uint8_t> out(size_t(width) * height * 4u, 0);
        for (uint32_t y = 0; y < height; ++y) {
            for (uint32_t x = 0; x < width; ++x) {
                uint32_t bx = x >> 2u, by = y >> 2u;
                uint32_t texel = (y & 3u) * 4u + (x & 3u);
                uint32_t bbase = (by * blocks_w + bx) * block_words;
                uint32_t cw0 = read_u32(bbase + (base_fmt == 0x31u ? 0u : 2u));
                uint32_t cw1 = read_u32(bbase + (base_fmt == 0x31u ? 1u : 3u));
                uint16_t c0 = static_cast<uint16_t>(cw0 & 0xFFFFu);
                uint16_t c1 = static_cast<uint16_t>((cw0 >> 16) & 0xFFFFu);
                auto rgb0 = unpack_rgb565(c0), rgb1 = unpack_rgb565(c1);
                uint32_t cidx = (cw1 >> (texel * 2u)) & 3u;
                bool allow_3color = (base_fmt == 0x31u);
                std::array<uint8_t, 4> rgba{0, 0, 0, 255};
                if (cidx == 0u) {
                    rgba = {rgb0[0], rgb0[1], rgb0[2], 255};
                } else if (cidx == 1u) {
                    rgba = {rgb1[0], rgb1[1], rgb1[2], 255};
                } else if (!allow_3color || c0 > c1) {
                    for (int ch = 0; ch < 3; ++ch) {
                        rgba[ch] = static_cast<uint8_t>(std::lround(
                            (cidx == 2u ? (2.0 * rgb0[ch] + rgb1[ch]) : (rgb0[ch] + 2.0 * rgb1[ch])) / 3.0));
                    }
                } else if (cidx == 2u) {
                    for (int ch = 0; ch < 3; ++ch) {
                        rgba[ch] = static_cast<uint8_t>(std::nearbyint(0.5 * (rgb0[ch] + rgb1[ch])));
                    }
                } else {
                    rgba = {0, 0, 0, 0};
                }
                if (base_fmt == 0x32u) {
                    uint32_t aw = read_u32(bbase + (texel < 8u ? 0u : 1u));
                    uint32_t a4 = (aw >> ((texel & 7u) * 4u)) & 0xFu;
                    rgba[3] = static_cast<uint8_t>((a4 << 4) | a4);
                } else if (base_fmt == 0x33u) {
                    rgba[3] = decode_alpha_block_spec(read_u32(bbase), read_u32(bbase + 1u), texel);
                }
                std::memcpy(out.data() + (size_t(y) * width + x) * 4u, rgba.data(), 4);
            }
        }
        return out;
    };

    // 64 KiB buffer: [0..255]=job, [256..4095]=blocks, [4096..]=readback.
    const TestGpu gpu = create_test_gpu(VK_QUEUE_COMPUTE_BIT, false, 65536);
    std::printf("gx2_shader_abi_test: executing BcDecode compute fixtures on Vulkan device: %s\n",
                gpu.props.deviceName);
    const ConversionBindings bind = create_conversion_bindings(gpu.dev);
    const VkDevice dev = gpu.dev;
    const VkQueue queue = gpu.queue;
    const VkCommandBuffer cmd = gpu.cmd;
    const VkBuffer buf = gpu.buf;
    uint8_t *const buf_bytes = gpu.mapped;
    const uint64_t buf_bda = gpu.bda;
    const VkPipelineLayout pipe_layout = bind.pipe_layout;
    const VkDescriptorSet set1 = bind.set1;
    const VkSampler sampler = bind.sampler;

    auto bc_kernel = gx2::build_conversion_kernel(gx2::abi::KernelId::BcDecode, {}, VK_FORMAT_R8G8B8A8_UNORM);
    assert(bc_kernel.error.empty());
    VkPipeline bc_pipe = make_compute_pipe(dev, pipe_layout, bc_kernel.spirv);

    gx2::abi::ViewClass srgb_sample_vc{gx2::abi::ViewDim::D2, gx2::abi::NumericClass::Float,
                                       gx2::abi::ViewAspect::Color, false};
    auto srgb_convert_kernel =
        gx2::build_conversion_kernel(gx2::abi::KernelId::ColorConvert, srgb_sample_vc, VK_FORMAT_R32G32B32A32_SFLOAT);
    assert(srgb_convert_kernel.error.empty());
    run_spirv_val(srgb_convert_kernel.spirv, "bc_srgb_color_convert");
    VkPipeline srgb_pipe = make_compute_pipe(dev, pipe_layout, srgb_convert_kernel.spirv);

    struct DecodedImageResult {
        std::vector<uint8_t> rgba8;
        std::vector<float> srgb_sampled_rgba32f;
    };

    auto run_bc = [&](uint32_t width, uint32_t height, uint32_t img_w, uint32_t img_h, uint32_t src_format,
                      uint32_t src_pitch, const std::vector<uint8_t> &blocks,
                      bool sample_srgb_view) -> DecodedImageResult {
        assert(256 + blocks.size() <= 4096);
        std::memcpy(buf_bytes + 256, blocks.data(), blocks.size());

        auto disp =
            gx2::pack_conversion_dispatch(gx2::abi::KernelId::BcDecode, width, height, 0u, src_format, 0u, 0u,
                                          src_pitch, img_w, 0u, 0u, height, 0u, static_cast<uint32_t>(blocks.size()),
                                          img_w * img_h * 4u, buf_bda + 256ull, 0ull, {}, VK_FORMAT_R8G8B8A8_UNORM);
        assert(disp.recipe.error.empty());
        std::memcpy(buf_bytes, &disp.job, sizeof(disp.job));

        std::array<VkFormat, 2> fmt_list{VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB};
        VkImageFormatListCreateInfo fmt_list_ci{VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO, nullptr, 2,
                                                fmt_list.data()};
        VkImageCreateInfo img_ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                 &fmt_list_ci,
                                 VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT,
                                 VK_IMAGE_TYPE_2D,
                                 VK_FORMAT_R8G8B8A8_UNORM,
                                 {img_w, img_h, 1},
                                 1,
                                 1,
                                 VK_SAMPLE_COUNT_1_BIT,
                                 VK_IMAGE_TILING_OPTIMAL,
                                 VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                 VK_SHARING_MODE_EXCLUSIVE,
                                 0,
                                 nullptr,
                                 VK_IMAGE_LAYOUT_UNDEFINED};
        VkImage img = VK_NULL_HANDLE;
        assert(vkCreateImage(dev, &img_ci, nullptr, &img) == VK_SUCCESS);
        VkMemoryRequirements img_req{};
        vkGetImageMemoryRequirements(dev, img, &img_req);
        VkMemoryAllocateInfo img_ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, img_req.size,
                                    find_mem(gpu.mem_props, img_req.memoryTypeBits, 0)};
        VkDeviceMemory img_mem = VK_NULL_HANDLE;
        assert(vkAllocateMemory(dev, &img_ai, nullptr, &img_mem) == VK_SUCCESS);
        assert(vkBindImageMemory(dev, img, img_mem, 0) == VK_SUCCESS);

        VkImageViewCreateInfo view_ci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                      nullptr,
                                      0,
                                      img,
                                      VK_IMAGE_VIEW_TYPE_2D,
                                      VK_FORMAT_R8G8B8A8_UNORM,
                                      {},
                                      {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkImageView storage_view = VK_NULL_HANDLE;
        assert(vkCreateImageView(dev, &view_ci, nullptr, &storage_view) == VK_SUCCESS);

        VkDescriptorImageInfo dst_info{VK_NULL_HANDLE, storage_view, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                   nullptr,
                                   set1,
                                   gx2::abi::kConversionDestBinding,
                                   0,
                                   1,
                                   VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                   &dst_info,
                                   nullptr,
                                   nullptr};
        vkUpdateDescriptorSets(dev, 1, &write, 0, nullptr);

        VkCommandBufferBeginInfo begin_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                            VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        assert(vkBeginCommandBuffer(cmd, &begin_info) == VK_SUCCESS);

        VkImageSubresourceRange sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageMemoryBarrier to_clear{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                      nullptr,
                                      0,
                                      VK_ACCESS_TRANSFER_WRITE_BIT,
                                      VK_IMAGE_LAYOUT_UNDEFINED,
                                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                      VK_QUEUE_FAMILY_IGNORED,
                                      VK_QUEUE_FAMILY_IGNORED,
                                      img,
                                      sub};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &to_clear);
        VkClearColorValue sentinel{{0xAA / 255.0f, 0x55 / 255.0f, 0x11 / 255.0f, 0x77 / 255.0f}};
        vkCmdClearColorImage(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &sentinel, 1, &sub);

        VkImageMemoryBarrier to_gen{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                    nullptr,
                                    VK_ACCESS_TRANSFER_WRITE_BIT,
                                    VK_ACCESS_SHADER_WRITE_BIT,
                                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                    VK_IMAGE_LAYOUT_GENERAL,
                                    VK_QUEUE_FAMILY_IGNORED,
                                    VK_QUEUE_FAMILY_IGNORED,
                                    img,
                                    sub};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &to_gen);

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bc_pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout, 1, 1, &set1, 0, nullptr);
        gx2::abi::PushConstants pc{};
        pc.job_records = gx2::abi::make_bda(buf_bda);
        vkCmdPushConstants(cmd, pipe_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        vkCmdDispatch(cmd, disp.recipe.group_count[0], disp.recipe.group_count[1], disp.recipe.group_count[2]);

        VkImageMemoryBarrier to_src{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                    nullptr,
                                    VK_ACCESS_SHADER_WRITE_BIT,
                                    VK_ACCESS_TRANSFER_READ_BIT,
                                    VK_IMAGE_LAYOUT_GENERAL,
                                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                    VK_QUEUE_FAMILY_IGNORED,
                                    VK_QUEUE_FAMILY_IGNORED,
                                    img,
                                    sub};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &to_src);

        VkBufferImageCopy copy_region{4096, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {img_w, img_h, 1}};
        vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &copy_region);
        assert(vkEndCommandBuffer(cmd) == VK_SUCCESS);

        VkSubmitInfo sub_info{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr};
        assert(vkQueueSubmit(queue, 1, &sub_info, VK_NULL_HANDLE) == VK_SUCCESS);
        assert(vkQueueWaitIdle(queue) == VK_SUCCESS);

        DecodedImageResult res{};
        res.rgba8.resize(size_t(img_w) * img_h * 4u);
        std::memcpy(res.rgba8.data(), buf_bytes + 4096, res.rgba8.size());

        if (sample_srgb_view) {
            VkImageViewUsageCreateInfo srgb_usage{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, nullptr,
                                                  VK_IMAGE_USAGE_SAMPLED_BIT};
            VkImageViewCreateInfo srgb_view_ci = view_ci;
            srgb_view_ci.pNext = &srgb_usage;
            srgb_view_ci.format = VK_FORMAT_R8G8B8A8_SRGB;
            VkImageView srgb_view = VK_NULL_HANDLE;
            assert(vkCreateImageView(dev, &srgb_view_ci, nullptr, &srgb_view) == VK_SUCCESS);

            VkImageCreateInfo lin_ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                     nullptr,
                                     0,
                                     VK_IMAGE_TYPE_2D,
                                     VK_FORMAT_R32G32B32A32_SFLOAT,
                                     {img_w, img_h, 1},
                                     1,
                                     1,
                                     VK_SAMPLE_COUNT_1_BIT,
                                     VK_IMAGE_TILING_OPTIMAL,
                                     VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                     VK_SHARING_MODE_EXCLUSIVE,
                                     0,
                                     nullptr,
                                     VK_IMAGE_LAYOUT_UNDEFINED};
            VkImage lin_img = VK_NULL_HANDLE;
            assert(vkCreateImage(dev, &lin_ci, nullptr, &lin_img) == VK_SUCCESS);
            VkMemoryRequirements lin_req{};
            vkGetImageMemoryRequirements(dev, lin_img, &lin_req);
            VkMemoryAllocateInfo lin_ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, lin_req.size,
                                        find_mem(gpu.mem_props, lin_req.memoryTypeBits, 0)};
            VkDeviceMemory lin_mem = VK_NULL_HANDLE;
            assert(vkAllocateMemory(dev, &lin_ai, nullptr, &lin_mem) == VK_SUCCESS);
            assert(vkBindImageMemory(dev, lin_img, lin_mem, 0) == VK_SUCCESS);
            VkImageViewCreateInfo lin_view_ci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                              nullptr,
                                              0,
                                              lin_img,
                                              VK_IMAGE_VIEW_TYPE_2D,
                                              VK_FORMAT_R32G32B32A32_SFLOAT,
                                              {},
                                              {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            VkImageView lin_view = VK_NULL_HANDLE;
            assert(vkCreateImageView(dev, &lin_view_ci, nullptr, &lin_view) == VK_SUCCESS);

            auto c_disp = gx2::pack_conversion_dispatch(gx2::abi::KernelId::ColorConvert, width, height, 0u, 0x1Au,
                                                        0x23u, 0u, img_w, img_w, 0u, 0u, height, 0u, 0u, 0u, 0ull, 0ull,
                                                        srgb_sample_vc, VK_FORMAT_R32G32B32A32_SFLOAT);
            std::memcpy(buf_bytes, &c_disp.job, sizeof(c_disp.job));

            VkDescriptorImageInfo src_info{sampler, srgb_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkDescriptorImageInfo ldst_info{VK_NULL_HANDLE, lin_view, VK_IMAGE_LAYOUT_GENERAL};
            std::array<VkWriteDescriptorSet, 2> cw{{
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set1, gx2::abi::kConversionSourceBinding, 0, 1,
                 VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &src_info, nullptr, nullptr},
                {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set1, gx2::abi::kConversionDestBinding, 0, 1,
                 VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ldst_info, nullptr, nullptr},
            }};
            vkUpdateDescriptorSets(dev, 2, cw.data(), 0, nullptr);

            assert(vkBeginCommandBuffer(cmd, &begin_info) == VK_SUCCESS);
            std::array<VkImageMemoryBarrier, 2> prep{{
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_READ_BIT,
                 VK_ACCESS_SHADER_READ_BIT, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, img, sub},
                {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_SHADER_WRITE_BIT,
                 VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                 lin_img, sub},
            }};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                                 nullptr, 0, nullptr, 2, prep.data());
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, srgb_pipe);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout, 1, 1, &set1, 0, nullptr);
            vkCmdPushConstants(cmd, pipe_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            vkCmdDispatch(cmd, c_disp.recipe.group_count[0], c_disp.recipe.group_count[1],
                          c_disp.recipe.group_count[2]);
            VkImageMemoryBarrier l_src{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                       nullptr,
                                       VK_ACCESS_SHADER_WRITE_BIT,
                                       VK_ACCESS_TRANSFER_READ_BIT,
                                       VK_IMAGE_LAYOUT_GENERAL,
                                       VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                       VK_QUEUE_FAMILY_IGNORED,
                                       VK_QUEUE_FAMILY_IGNORED,
                                       lin_img,
                                       sub};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                                 nullptr, 0, nullptr, 1, &l_src);
            VkBufferImageCopy l_copy{8192, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {img_w, img_h, 1}};
            vkCmdCopyImageToBuffer(cmd, lin_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &l_copy);
            assert(vkEndCommandBuffer(cmd) == VK_SUCCESS);
            assert(vkQueueSubmit(queue, 1, &sub_info, VK_NULL_HANDLE) == VK_SUCCESS);
            assert(vkQueueWaitIdle(queue) == VK_SUCCESS);

            res.srgb_sampled_rgba32f.resize(size_t(img_w) * img_h * 4u);
            std::memcpy(res.srgb_sampled_rgba32f.data(), buf_bytes + 8192,
                        res.srgb_sampled_rgba32f.size() * sizeof(float));

            vkDestroyImageView(dev, lin_view, nullptr);
            vkDestroyImage(dev, lin_img, nullptr);
            vkFreeMemory(dev, lin_mem, nullptr);
            vkDestroyImageView(dev, srgb_view, nullptr);
        }

        vkDestroyImageView(dev, storage_view, nullptr);
        vkDestroyImage(dev, img, nullptr);
        vkFreeMemory(dev, img_mem, nullptr);
        return res;
    };

    auto push_u32 = [](std::vector<uint8_t> &dst, uint32_t v) {
        uint8_t b[4];
        std::memcpy(b, &v, 4);
        dst.insert(dst.end(), b, b + 4);
    };

    // 1. BC1 opaque (c0 > c1) and punch-through (c0 <= c1: strict < and ==) across all index bits.
    {
        std::vector<uint8_t> bc1;
        // Block 0 (opaque: c0=0xF820 > c1=0x07DF): indices cycle 0,1,2,3 across row 0..3.
        push_u32(bc1, (0x07DFu << 16) | 0xF820u);
        push_u32(bc1, 0xE4E4E4E4u);
        // Block 1 (punch-through c0 < c1: c0=0x1082 < c1=0xE71C): indices cycle 0,1,2,3.
        push_u32(bc1, (0xE71Cu << 16) | 0x1082u);
        push_u32(bc1, 0xE4E4E4E4u);
        // Block 2 (punch-through c0 == c1=0x8410): indices 3,2,1,0 pattern.
        push_u32(bc1, (0x8410u << 16) | 0x8410u);
        push_u32(bc1, 0x1B1B1B1Bu);
        // Block 3 (opaque exact integer multiples c0=0xFFFF, c1=0x0000): indices 0,1,2,3.
        push_u32(bc1, (0x0000u << 16) | 0xFFFFu);
        push_u32(bc1, 0xE4E4E4E4u);

        auto got = run_bc(16, 4, 16, 4, 0x31u, 4, bc1, false);
        auto expected = decode_bc_spec(0x31u, 16, 4, 4, bc1);
        assert(got.rgba8 == expected);
        // Explicitly assert punch-through texel idx==3 in blocks 1 and 2 is (0,0,0,0).
        for (uint32_t x_idx : {7u, 8u}) {
            assert(got.rgba8[x_idx * 4 + 0] == 0 && got.rgba8[x_idx * 4 + 1] == 0 && got.rgba8[x_idx * 4 + 2] == 0 &&
                   got.rgba8[x_idx * 4 + 3] == 0);
        }
    }

    // 2. BC2 explicit 4-bit alpha (all 16 alpha nibbles 0..15) + 4-color RGB even with c0 <= c1.
    {
        std::vector<uint8_t> bc2;
        push_u32(bc2, 0x76543210u);               // alpha nibbles 0..7
        push_u32(bc2, 0xFEDCBA98u);               // alpha nibbles 8..15
        push_u32(bc2, (0xF800u << 16) | 0x001Fu); // c0 < c1; BC2 must stay 4-color opaque RGB.
        push_u32(bc2, 0xE4E4E4E4u);

        auto got = run_bc(4, 4, 4, 4, 0x32u, 1, bc2, false);
        auto expected = decode_bc_spec(0x32u, 4, 4, 1, bc2);
        assert(got.rgba8 == expected);
        // Verify texel 3 (idx=3) is not punch-through and texel 15 has alpha=255.
        assert(got.rgba8[3 * 4 + 3] == 0x33 && got.rgba8[3 * 4 + 0] > 0);
        assert(got.rgba8[15 * 4 + 3] == 0xFF);
    }

    // 3. BC3 interpolated alpha in both 8-value (a0 > a1) and 6-value (a0 <= a1) modes + 4-color RGB.
    {
        std::vector<uint8_t> bc3;
        // Block 0: 8-value mode (a0=248 > a1=10), indices cycling 0..7 twice across texels 0..15.
        uint64_t alpha_bits = 0;
        for (uint32_t t = 0; t < 16; ++t) alpha_bits |= uint64_t(t & 7u) << (t * 3u);
        uint32_t aw0 = (10u << 8) | 248u | static_cast<uint32_t>((alpha_bits & 0xFFFFull) << 16);
        uint32_t aw1 = static_cast<uint32_t>(alpha_bits >> 16);
        push_u32(bc3, aw0);
        push_u32(bc3, aw1);
        push_u32(bc3, (0xF81Fu << 16) | 0x07E0u); // c0 < c1; BC3 stays 4-color RGB.
        push_u32(bc3, 0xE4E4E4E4u);

        // Block 1: 6-value mode (a0=30 <= a1=230), indices 0..7 including sel 6 (-> 0) and sel 7 (-> 255).
        uint32_t bw0 = (230u << 8) | 30u | static_cast<uint32_t>((alpha_bits & 0xFFFFull) << 16);
        uint32_t bw1 = static_cast<uint32_t>(alpha_bits >> 16);
        push_u32(bc3, bw0);
        push_u32(bc3, bw1);
        push_u32(bc3, (0x001Fu << 16) | 0x001Fu); // c0 == c1; BC3 stays 4-color RGB.
        push_u32(bc3, 0xE4E4E4E4u);

        auto got = run_bc(8, 4, 8, 4, 0x33u, 2, bc3, false);
        auto expected = decode_bc_spec(0x33u, 8, 4, 2, bc3);
        assert(got.rgba8 == expected);
        // Check Block 1 texels (row 1, x=6,7 -> block1 texels 6,7 -> alpha 0 and 255).
        assert(got.rgba8[(1 * 8 + 6) * 4 + 3] == 0);
        assert(got.rgba8[(1 * 8 + 7) * 4 + 3] == 255);
    }

    // 4. Non-multiple-of-4 (5x3 with padded pitch=3 blocks) and 1x1 mip bounds checks.
    {
        std::vector<uint8_t> bc3_5x3;
        // 3 blocks in row 0: blocks 0 and 1 used, block 2 is pitch padding poison.
        push_u32(bc3_5x3, (10u << 8) | 250u);
        push_u32(bc3_5x3, 0u);
        push_u32(bc3_5x3, (0x001Fu << 16) | 0xF800u);
        push_u32(bc3_5x3, 0x55555555u);
        push_u32(bc3_5x3, (200u << 8) | 40u);
        push_u32(bc3_5x3, 0x24924924u);
        push_u32(bc3_5x3, (0xFFFFu << 16) | 0x07E0u);
        push_u32(bc3_5x3, 0xAAAAAAAAu);
        for (int k = 0; k < 4; ++k) push_u32(bc3_5x3, 0xFFFFFFFFu);

        auto got_bounded = run_bc(5, 3, 8, 8, 0x33u, 3, bc3_5x3, false);
        auto expected_5x3 = decode_bc_spec(0x33u, 5, 3, 3, bc3_5x3);
        for (uint32_t y = 0; y < 8; ++y) {
            for (uint32_t x = 0; x < 8; ++x) {
                const uint8_t *px = got_bounded.rgba8.data() + (y * 8 + x) * 4;
                if (x < 5 && y < 3) {
                    const uint8_t *ex = expected_5x3.data() + (y * 5 + x) * 4;
                    assert(std::memcmp(px, ex, 4) == 0);
                } else {
                    assert(px[0] == 0xAA && px[1] == 0x55 && px[2] == 0x11 && px[3] == 0x77);
                }
            }
        }

        std::vector<uint8_t> bc1_1x1;
        push_u32(bc1_1x1, (0x001Fu << 16) | 0x8410u);
        push_u32(bc1_1x1, 0u); // texel 0 picks c0
        auto got_1x1 = run_bc(1, 1, 4, 4, 0x31u, 0, bc1_1x1, false);
        auto exp_1x1 = decode_bc_spec(0x31u, 1, 1, 0, bc1_1x1);
        assert(std::memcmp(got_1x1.rgba8.data(), exp_1x1.data(), 4) == 0);
        assert(got_1x1.rgba8[4] == 0xAA && got_1x1.rgba8[16] == 0xAA);
    }

    // 5. sRGB formats (0x431 BC1_SRGB, 0x433 BC3_SRGB): raw bytes preserved, sRGB view decodes to linear.
    {
        auto srgb_to_linear = [](float c) -> float {
            return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
        };
        std::vector<uint8_t> bc1_srgb;
        // c0 has red=16 -> 8-bit sRGB 132 (0x84), alpha=255; idx 0 for all texels.
        push_u32(bc1_srgb, (0x0000u << 16) | 0x8000u);
        push_u32(bc1_srgb, 0u);
        auto got_srgb1 = run_bc(4, 4, 4, 4, 0x431u, 1, bc1_srgb, true);
        auto exp_srgb1 = decode_bc_spec(0x431u, 4, 4, 1, bc1_srgb);
        assert(got_srgb1.rgba8 == exp_srgb1);
        assert(got_srgb1.rgba8[0] == 132 && got_srgb1.rgba8[3] == 255);
        float expected_lin = srgb_to_linear(132.0f / 255.0f);
        assert(std::fabs(got_srgb1.srgb_sampled_rgba32f[0] - expected_lin) < 1e-3f);
        assert(std::fabs(got_srgb1.srgb_sampled_rgba32f[3] - 1.0f) < 1e-5f);

        std::vector<uint8_t> bc3_srgb;
        push_u32(bc3_srgb, (64u << 8) | 192u | 0x00080000u);
        push_u32(bc3_srgb, 0u);                        // texel 0->0 (192), texel 1->1 (64)
        push_u32(bc3_srgb, (0xFFFFu << 16) | 0x8000u); // c0 < c1 -> 4-color RGB in BC3
        push_u32(bc3_srgb, 0x00000008u);               // texel 0->0, texel 1->2
        auto got_srgb3 = run_bc(4, 4, 4, 4, 0x433u, 1, bc3_srgb, true);
        auto exp_srgb3 = decode_bc_spec(0x433u, 4, 4, 1, bc3_srgb);
        assert(got_srgb3.rgba8 == exp_srgb3);
        assert(got_srgb3.rgba8[0] == 132 && got_srgb3.rgba8[3] == 192);
        // Alpha stays linear (not sRGB-decoded) when sampled through R8G8B8A8_SRGB view.
        assert(std::fabs(got_srgb3.srgb_sampled_rgba32f[3] - (192.0f / 255.0f)) < 1e-3f);
    }

    vkDestroyPipeline(dev, srgb_pipe, nullptr);
    vkDestroyPipeline(dev, bc_pipe, nullptr);
    destroy_conversion_bindings(dev, bind);
    destroy_test_gpu(gpu);
    std::puts("gx2_shader_abi_test: BcDecode BC1/BC2/BC3/sRGB/bounds Vulkan compute fixtures passed");
}

void test_conversion_kernels_execution() {
    auto micro_tile_idx_ref = [](uint32_t x, uint32_t y, uint32_t bpp, bool depth_order) -> uint32_t {
        uint32_t x0 = x & 1u, x1 = (x >> 1u) & 1u, x2 = (x >> 2u) & 1u;
        uint32_t y0 = y & 1u, y1 = (y >> 1u) & 1u, y2 = (y >> 2u) & 1u;
        if (depth_order) return x0 | (y0 << 1u) | (x1 << 2u) | (y1 << 3u) | (x2 << 4u) | (y2 << 5u);
        if (bpp == 8u) return x0 | (x1 << 1u) | (x2 << 2u) | (y1 << 3u) | (y0 << 4u) | (y2 << 5u);
        if (bpp == 16u) return x0 | (x1 << 1u) | (x2 << 2u) | (y0 << 3u) | (y1 << 4u) | (y2 << 5u);
        if (bpp == 64u) return x0 | (y0 << 1u) | (x1 << 2u) | (x2 << 3u) | (y1 << 4u) | (y2 << 5u);
        if (bpp == 128u) return y0 | (x0 << 1u) | (x1 << 2u) | (x2 << 3u) | (y1 << 4u) | (y2 << 5u);
        return x0 | (x1 << 1u) | (y0 << 2u) | (x2 << 3u) | (y1 << 4u) | (y2 << 5u);
    };
    auto tiled_offset_ref = [&](uint32_t x, uint32_t y, uint32_t slice, uint32_t pitch, uint32_t slice_bytes,
                                uint32_t bpp, uint32_t tile_mode, uint32_t swizzle, bool depth_order) -> uint32_t {
        uint32_t bpe = bpp / 8u;
        if (tile_mode <= 1u || tile_mode == 16u) return slice * slice_bytes + (y * pitch + x) * bpe;
        uint32_t elem = micro_tile_idx_ref(x, y, bpp, depth_order);
        uint32_t within = elem * bpe;
        uint32_t micro_bytes = 64u * bpe;
        if (tile_mode == 2u || tile_mode == 3u) {
            uint32_t tx = x / 8u, ty = y / 8u, tiles_x = pitch / 8u;
            return slice * slice_bytes + (ty * tiles_x + tx) * micro_bytes + within;
        }
        uint32_t pipe = ((y >> 3u) ^ (x >> 3u)) & 1u;
        uint32_t bank = (((y >> 5u) ^ (x >> 3u)) & 1u) | ((((y >> 4u) ^ (x >> 4u)) & 1u) << 1u);
        uint32_t p_swz = (swizzle >> 8u) & 1u, b_swz = (swizzle >> 9u) & 3u;
        uint32_t bp = ((pipe + 2u * bank) ^ (p_swz + 2u * b_swz + slice * 2u)) & 7u;
        uint32_t macro_w = (tile_mode == 5u) ? 16u : (tile_mode == 6u) ? 8u : 32u;
        uint32_t macro_h = (tile_mode == 5u) ? 32u : (tile_mode == 6u) ? 64u : 16u;
        uint32_t mx = x / macro_w, my = y / macro_h, macros_x = pitch / macro_w;
        uint32_t tile_bytes = macro_w * macro_h * bpe;
        uint32_t tile_offset = (my * macros_x + mx) * tile_bytes;
        uint32_t total = within + ((tile_offset + slice * slice_bytes) >> 3u);
        return (total & 0xFFu) | (bp << 8u) | ((total & ~0xFFu) << 3u);
    };

    // 1 MiB buffer: [0..255]=job, [256..262143]=src/staging, [262144..786431]=dst, [786432..]=aux.
    const TestGpu gpu = create_test_gpu(VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT, false, 1u << 20);
    const ConversionBindings bind = create_conversion_bindings(gpu.dev);
    const VkDevice dev = gpu.dev;
    const VkQueue queue = gpu.queue;
    const VkCommandBuffer cmd = gpu.cmd;
    const VkBuffer buf = gpu.buf;
    uint8_t *const buf_bytes = gpu.mapped;
    const uint64_t buf_bda = gpu.bda;
    const VkPipelineLayout pipe_layout = bind.pipe_layout;
    const VkDescriptorSet set1 = bind.set1;
    const VkSampler sampler = bind.sampler;

    auto detile_k = gx2::build_conversion_kernel(gx2::abi::KernelId::DetileToLinear);
    auto tile_k = gx2::build_conversion_kernel(gx2::abi::KernelId::TileFromLinear);
    assert(detile_k.error.empty() && tile_k.error.empty());
    VkPipeline detile_pipe = make_compute_pipe(dev, pipe_layout, detile_k.spirv);
    VkPipeline tile_pipe = make_compute_pipe(dev, pipe_layout, tile_k.spirv);

    // 1. Live DetileToLinear + TileFromLinear round-trip across bpp=8/16/32/64/128, micro & macro tile modes, slice,
    // and depth_order.
    struct TilingCase {
        uint32_t bpp, tile_mode, w, h, tiled_pitch, padded_h, lin_pitch, slice, swizzle;
        bool depth_order;
    };
    const TilingCase tiling_cases[] = {
        {8u, 2u, 17u, 11u, 32u, 16u, 20u, 1u, 0x000u, false},   {16u, 4u, 37u, 19u, 64u, 32u, 40u, 1u, 0x300u, false},
        {32u, 5u, 19u, 35u, 32u, 64u, 24u, 2u, 0x200u, true},   {64u, 6u, 11u, 67u, 16u, 128u, 12u, 0u, 0x100u, false},
        {128u, 4u, 33u, 17u, 64u, 32u, 36u, 1u, 0x500u, false},
    };
    for (const auto &tc : tiling_cases) {
        uint32_t bpe = tc.bpp / 8u;
        uint32_t slice_bytes = tc.tiled_pitch * tc.padded_h * bpe;
        uint32_t tiled_bytes = (tc.slice + 1u) * slice_bytes;
        uint32_t linear_bytes = tc.h * tc.lin_pitch * bpe;
        assert(tiled_bytes <= 260000u && linear_bytes <= 260000u);

        std::vector<uint8_t> linear_ref(linear_bytes, 0xA5u);
        std::vector<uint8_t> tiled_ref(tiled_bytes, 0x3Cu);
        for (uint32_t y = 0; y < tc.h; ++y) {
            for (uint32_t x = 0; x < tc.w; ++x) {
                uint32_t lin_off = (y * tc.lin_pitch + x) * bpe;
                uint32_t til_off = tiled_offset_ref(x, y, tc.slice, tc.tiled_pitch, slice_bytes, tc.bpp, tc.tile_mode,
                                                    tc.swizzle, tc.depth_order);
                assert(til_off + bpe <= tiled_bytes);
                for (uint32_t b = 0; b < bpe; ++b) {
                    uint8_t val = static_cast<uint8_t>((x * 13u + y * 29u + tc.slice * 7u + b * 53u) & 0xFFu);
                    linear_ref[lin_off + b] = val;
                    tiled_ref[til_off + b] = val;
                }
            }
        }

        // Test DetileToLinear: src=tiled_ref -> dst=linear_out.
        std::memcpy(buf_bytes + 256, tiled_ref.data(), tiled_bytes);
        std::memset(buf_bytes + 262144, 0x5Au, linear_bytes);
        uint32_t flags = tc.bpp | (tc.depth_order ? gx2::abi::kConvFlagDepthOrder : 0u);
        auto detile_disp = gx2::pack_conversion_dispatch(
            gx2::abi::KernelId::DetileToLinear, tc.w, tc.h, tc.slice, 0x1Au, 0x1Au, flags, tc.tiled_pitch, tc.lin_pitch,
            tc.tile_mode, tc.swizzle, tc.padded_h, slice_bytes, tiled_bytes, linear_bytes, buf_bda + 256ull,
            buf_bda + 262144ull);
        std::memcpy(buf_bytes, &detile_disp.job, sizeof(detile_disp.job));

        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                    VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        assert(vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, detile_pipe);
        gx2::abi::PushConstants pc{};
        pc.job_records = gx2::abi::make_bda(buf_bda);
        vkCmdPushConstants(cmd, pipe_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        vkCmdDispatch(cmd, detile_disp.recipe.group_count[0], detile_disp.recipe.group_count[1], 1);
        assert(vkEndCommandBuffer(cmd) == VK_SUCCESS);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr};
        assert(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
        assert(vkQueueWaitIdle(queue) == VK_SUCCESS);

        for (uint32_t y = 0; y < tc.h; ++y) {
            for (uint32_t x = 0; x < tc.w; ++x) {
                uint32_t off = (y * tc.lin_pitch + x) * bpe;
                assert(std::memcmp(buf_bytes + 262144 + off, linear_ref.data() + off, bpe) == 0);
            }
        }

        // Test TileFromLinear: src=linear_ref -> dst=tiled_out (preserving untouched sentinel bytes!).
        std::memcpy(buf_bytes + 256, linear_ref.data(), linear_bytes);
        std::memset(buf_bytes + 262144, 0x3Cu, tiled_bytes);
        auto tile_disp = gx2::pack_conversion_dispatch(gx2::abi::KernelId::TileFromLinear, tc.w, tc.h, tc.slice, 0x1Au,
                                                       0x1Au, flags, tc.lin_pitch, tc.tiled_pitch, tc.tile_mode,
                                                       tc.swizzle, tc.padded_h, slice_bytes, linear_bytes, tiled_bytes,
                                                       buf_bda + 256ull, buf_bda + 262144ull);
        std::memcpy(buf_bytes, &tile_disp.job, sizeof(tile_disp.job));

        assert(vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, tile_pipe);
        vkCmdPushConstants(cmd, pipe_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        vkCmdDispatch(cmd, tile_disp.recipe.group_count[0], tile_disp.recipe.group_count[1], 1);
        assert(vkEndCommandBuffer(cmd) == VK_SUCCESS);
        assert(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
        assert(vkQueueWaitIdle(queue) == VK_SUCCESS);
        assert(std::memcmp(buf_bytes + 262144, tiled_ref.data(), tiled_bytes) == 0);
    }

    // 2. Live DepthStencilConvert execution for D16 (0x05), D24_S8 (0x11), D24F_S8 (0x12), D32F (0x0E), D32F_S8 (0x1C).
    {
        gx2::abi::ViewClass depth_vc{gx2::abi::ViewDim::D2, gx2::abi::NumericClass::Float, gx2::abi::ViewAspect::Depth,
                                     false};
        gx2::abi::ViewClass stencil_vc{gx2::abi::ViewDim::D2, gx2::abi::NumericClass::UInt,
                                       gx2::abi::ViewAspect::Stencil, false};
        auto ds_depth_k = gx2::build_conversion_kernel(gx2::abi::KernelId::DepthStencilConvert, depth_vc);
        auto ds_stencil_k = gx2::build_conversion_kernel(gx2::abi::KernelId::DepthStencilConvert, stencil_vc);
        assert(ds_depth_k.error.empty() && ds_stencil_k.error.empty());
        run_spirv_val(ds_depth_k.spirv, "ds_convert_depth");
        run_spirv_val(ds_stencil_k.spirv, "ds_convert_stencil");
        VkPipeline ds_depth_pipe = make_compute_pipe(dev, pipe_layout, ds_depth_k.spirv);
        VkPipeline ds_stencil_pipe = make_compute_pipe(dev, pipe_layout, ds_stencil_k.spirv);

        constexpr uint32_t kW = 5u, kH = 3u, kPitch = 6u;
        VkImageCreateInfo ds_ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                nullptr,
                                0,
                                VK_IMAGE_TYPE_2D,
                                VK_FORMAT_D32_SFLOAT_S8_UINT,
                                {kW, kH, 1},
                                1,
                                1,
                                VK_SAMPLE_COUNT_1_BIT,
                                VK_IMAGE_TILING_OPTIMAL,
                                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                VK_SHARING_MODE_EXCLUSIVE,
                                0,
                                nullptr,
                                VK_IMAGE_LAYOUT_UNDEFINED};
        VkImage ds_img = VK_NULL_HANDLE;
        assert(vkCreateImage(dev, &ds_ci, nullptr, &ds_img) == VK_SUCCESS);
        VkMemoryRequirements ds_req{};
        vkGetImageMemoryRequirements(dev, ds_img, &ds_req);
        VkMemoryAllocateInfo ds_mem_ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, ds_req.size,
                                       find_mem(gpu.mem_props, ds_req.memoryTypeBits, 0)};
        VkDeviceMemory ds_mem = VK_NULL_HANDLE;
        assert(vkAllocateMemory(dev, &ds_mem_ai, nullptr, &ds_mem) == VK_SUCCESS);
        assert(vkBindImageMemory(dev, ds_img, ds_mem, 0) == VK_SUCCESS);

        VkImageViewCreateInfo d_vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                    nullptr,
                                    0,
                                    ds_img,
                                    VK_IMAGE_VIEW_TYPE_2D,
                                    VK_FORMAT_D32_SFLOAT_S8_UINT,
                                    {},
                                    {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}};
        VkImageViewCreateInfo s_vci = d_vci;
        s_vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
        VkImageView d_view = VK_NULL_HANDLE, s_view = VK_NULL_HANDLE;
        assert(vkCreateImageView(dev, &d_vci, nullptr, &d_view) == VK_SUCCESS);
        assert(vkCreateImageView(dev, &s_vci, nullptr, &s_view) == VK_SUCCESS);

        std::vector<float> z_vals(kW * kH);
        std::vector<uint8_t> s_vals(kW * kH);
        for (uint32_t i = 0; i < kW * kH; ++i) {
            z_vals[i] = float(i) / float(kW * kH - 1u);
            s_vals[i] = static_cast<uint8_t>(0xA0u + i * 3u);
        }
        std::memcpy(buf_bytes + 256, z_vals.data(), z_vals.size() * 4u);
        std::memcpy(buf_bytes + 4096, s_vals.data(), s_vals.size());

        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                    VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        assert(vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS);
        VkImageSubresourceRange ds_sub{VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1};
        VkImageMemoryBarrier to_dst{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                    nullptr,
                                    0,
                                    VK_ACCESS_TRANSFER_WRITE_BIT,
                                    VK_IMAGE_LAYOUT_UNDEFINED,
                                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                    VK_QUEUE_FAMILY_IGNORED,
                                    VK_QUEUE_FAMILY_IGNORED,
                                    ds_img,
                                    ds_sub};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &to_dst);
        std::vector<VkBufferImageCopy> copies;
        for (uint32_t i = 0; i < kW * kH; ++i) {
            uint32_t x = i % kW, y = i / kW;
            copies.push_back({256ull + i * 4ull,
                              0,
                              0,
                              {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1},
                              {int32_t(x), int32_t(y), 0},
                              {1, 1, 1}});
            copies.push_back(
                {4096ull + i, 0, 0, {VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1}, {int32_t(x), int32_t(y), 0}, {1, 1, 1}});
        }
        vkCmdCopyBufferToImage(cmd, buf, ds_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, uint32_t(copies.size()),
                               copies.data());
        VkImageMemoryBarrier to_read{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                     nullptr,
                                     VK_ACCESS_TRANSFER_WRITE_BIT,
                                     VK_ACCESS_SHADER_READ_BIT,
                                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                     VK_QUEUE_FAMILY_IGNORED,
                                     VK_QUEUE_FAMILY_IGNORED,
                                     ds_img,
                                     ds_sub};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &to_read);
        assert(vkEndCommandBuffer(cmd) == VK_SUCCESS);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr};
        assert(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
        assert(vkQueueWaitIdle(queue) == VK_SUCCESS);

        auto run_ds = [&](VkPipeline pipe, VkImageView src_view, uint32_t dst_fmt, uint32_t flags, uint32_t dst_bytes) {
            VkDescriptorImageInfo di{sampler, src_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                   nullptr,
                                   set1,
                                   gx2::abi::kConversionSourceBinding,
                                   0,
                                   1,
                                   VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                   &di,
                                   nullptr,
                                   nullptr};
            vkUpdateDescriptorSets(dev, 1, &w, 0, nullptr);
            auto disp = gx2::pack_conversion_dispatch(gx2::abi::KernelId::DepthStencilConvert, kW, kH, 0u, 0u, dst_fmt,
                                                      flags, kW, kPitch, 0u, 0u, kH, 0u, 0u, dst_bytes, 0ull,
                                                      buf_bda + 262144ull, src_view == s_view ? stencil_vc : depth_vc);
            std::memcpy(buf_bytes, &disp.job, sizeof(disp.job));
            assert(vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout, 1, 1, &set1, 0, nullptr);
            gx2::abi::PushConstants pc{};
            pc.job_records = gx2::abi::make_bda(buf_bda);
            vkCmdPushConstants(cmd, pipe_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            vkCmdDispatch(cmd, disp.recipe.group_count[0], disp.recipe.group_count[1], 1);
            assert(vkEndCommandBuffer(cmd) == VK_SUCCESS);
            assert(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
            assert(vkQueueWaitIdle(queue) == VK_SUCCESS);
        };

        // 2a. D16 (0x05)
        std::memset(buf_bytes + 262144, 0x55, kPitch * kH * 2u);
        run_ds(ds_depth_pipe, d_view, 0x05u, gx2::abi::kConvFlagWriteDepth, kPitch * kH * 2u);
        for (uint32_t y = 0; y < kH; ++y) {
            for (uint32_t x = 0; x < kW; ++x) {
                uint16_t got = 0;
                std::memcpy(&got, buf_bytes + 262144 + (y * kPitch + x) * 2u, 2);
                uint16_t exp = static_cast<uint16_t>(std::lround(z_vals[y * kW + x] * 65535.0f));
                assert(std::abs(int(got) - int(exp)) <= 1);
            }
        }

        // 2b. D24F_S8 (0x12) with depth-only write then stencil pass2
        std::memset(buf_bytes + 262144, 0x77, kPitch * kH * 4u);
        run_ds(ds_depth_pipe, d_view, 0x12u, gx2::abi::kConvFlagWriteDepth, kPitch * kH * 4u);
        for (uint32_t y = 0; y < kH; ++y) {
            for (uint32_t x = 0; x < kW; ++x) {
                uint32_t w = 0;
                std::memcpy(&w, buf_bytes + 262144 + (y * kPitch + x) * 4u, 4);
                assert((w >> 24u) == 0x77u);
                assert((w & 0xFFFFFFu) == latte::pack_depth24_float(z_vals[y * kW + x]));
            }
        }
        run_ds(ds_stencil_pipe, s_view, 0x12u, gx2::abi::kConvFlagWriteStencil, kPitch * kH * 4u);
        for (uint32_t y = 0; y < kH; ++y) {
            for (uint32_t x = 0; x < kW; ++x) {
                uint32_t w = 0;
                std::memcpy(&w, buf_bytes + 262144 + (y * kPitch + x) * 4u, 4);
                assert((w >> 24u) == s_vals[y * kW + x]);
                assert((w & 0xFFFFFFu) == latte::pack_depth24_float(z_vals[y * kW + x]));
            }
        }

        // 2c. D32F_S8 (0x1C, 8 bytes/px) depth + stencil pass2
        std::memset(buf_bytes + 262144, 0xCC, kPitch * kH * 8u);
        run_ds(ds_depth_pipe, d_view, 0x1Cu, gx2::abi::kConvFlagWriteDepth, kPitch * kH * 8u);
        run_ds(ds_stencil_pipe, s_view, 0x1Cu, gx2::abi::kConvFlagWriteStencil, kPitch * kH * 8u);
        for (uint32_t y = 0; y < kH; ++y) {
            for (uint32_t x = 0; x < kW; ++x) {
                uint32_t w0 = 0, w1 = 0;
                size_t off = (y * kPitch + x) * 8u;
                std::memcpy(&w0, buf_bytes + 262144 + off, 4);
                std::memcpy(&w1, buf_bytes + 262144 + off + 4, 4);
                assert(w0 == std::bit_cast<uint32_t>(z_vals[y * kW + x]));
                assert((w1 & 0xFFu) == s_vals[y * kW + x]);
                assert((w1 >> 8u) == 0xCCCCCCu);
            }
        }

        // 2d. D32F (0x0E)
        std::memset(buf_bytes + 262144, 0, kPitch * kH * 4u);
        run_ds(ds_depth_pipe, d_view, 0x0Eu, gx2::abi::kConvFlagWriteDepth, kPitch * kH * 4u);
        for (uint32_t y = 0; y < kH; ++y) {
            for (uint32_t x = 0; x < kW; ++x) {
                uint32_t w = 0;
                std::memcpy(&w, buf_bytes + 262144 + (y * kPitch + x) * 4u, 4);
                assert(w == std::bit_cast<uint32_t>(z_vals[y * kW + x]));
            }
        }

        // 2e. Stencil-view DepthStencilConvert with depth-only flag must leave stencil untouched
        std::memset(buf_bytes + 262144, 0x5A, kPitch * kH * 4u);
        run_ds(ds_stencil_pipe, s_view, 0x11u, gx2::abi::kConvFlagWriteDepth, kPitch * kH * 4u);
        for (uint32_t y = 0; y < kH; ++y) {
            for (uint32_t x = 0; x < kW; ++x) {
                uint32_t w = 0;
                std::memcpy(&w, buf_bytes + 262144 + (y * kPitch + x) * 4u, 4);
                assert(w == 0x5A5A5A5Au);
            }
        }
        std::memset(buf_bytes + 262144, 0x5A, kPitch * kH * 8u);
        run_ds(ds_stencil_pipe, s_view, 0x1Cu, gx2::abi::kConvFlagWriteDepth, kPitch * kH * 8u);
        for (uint32_t y = 0; y < kH; ++y) {
            for (uint32_t x = 0; x < kW; ++x) {
                uint32_t w1 = 0;
                std::memcpy(&w1, buf_bytes + 262144 + (y * kPitch + x) * 8u + 4u, 4);
                assert(w1 == 0x5A5A5A5Au);
            }
        }

        vkDestroyImageView(dev, s_view, nullptr);
        vkDestroyImageView(dev, d_view, nullptr);
        vkDestroyImage(dev, ds_img, nullptr);
        vkFreeMemory(dev, ds_mem, nullptr);
        vkDestroyPipeline(dev, ds_stencil_pipe, nullptr);
        vkDestroyPipeline(dev, ds_depth_pipe, nullptr);
    }

    vkDestroyPipeline(dev, tile_pipe, nullptr);
    vkDestroyPipeline(dev, detile_pipe, nullptr);
    destroy_conversion_bindings(dev, bind);
    destroy_test_gpu(gpu);
    std::puts(
        "gx2_shader_abi_test: DetileToLinear, TileFromLinear, and DepthStencilConvert Vulkan execution fixtures passed");
}

void test_fullscreen_copy_recipe() {
    // 1. Validate SPIR-V 1.5, ABI compliance, and reflection for Float, SInt, and UInt variants.
    auto check_recipe = [](gx2::abi::NumericClass num, const char *label) {
        auto recipe = gx2::build_fullscreen_copy_recipe(num);
        assert(recipe.vs.error.empty() && recipe.ps.error.empty());
        assert(!recipe.vs.spirv.empty() && !recipe.ps.spirv.empty());
        run_spirv_val(recipe.vs.spirv, label);
        run_spirv_val(recipe.ps.spirv, label);

        std::string diag;
        auto vs_mod = gx2::abi::reflect_spirv_module(recipe.vs.spirv);
        if (!gx2::abi::verify_spirv_abi(vs_mod, diag, &recipe.vs.reflection)) {
            std::fprintf(stderr, "FullscreenCopy VS ABI failed (%s): %s\n", label, diag.c_str());
            assert(false);
        }
        auto ps_mod = gx2::abi::reflect_spirv_module(recipe.ps.spirv);
        if (!gx2::abi::verify_spirv_abi(ps_mod, diag, nullptr, &recipe.ps.reflection)) {
            std::fprintf(stderr, "FullscreenCopy PS ABI failed (%s): %s\n", label, diag.c_str());
            assert(false);
        }

        assert(recipe.vs.reflection.abi_version == gx2::abi::kShaderAbiVersion);
        assert(recipe.vs.reflection.attribute_semantics.empty());
        assert(recipe.vs.reflection.varyings.empty());
        assert(recipe.vs.reflection.caps.built_in_components == 4u);
        assert(recipe.vs.reflection.caps.uses_vertex_id);

        assert(recipe.ps.reflection.abi_version == gx2::abi::kShaderAbiVersion);
        assert(recipe.ps.reflection.inputs.empty());
        assert(recipe.ps.reflection.outputs.size() == 1);
        assert(recipe.ps.reflection.outputs[0] == (gx2::abi::OutputDesc{0u, 0u, 0u, num}));
        assert(recipe.ps.reflection.attachment_count() == 1u);
        assert(recipe.ps.reflection.textures.empty());
        assert(recipe.ps.reflection.caps.uses_frag_coord);
        assert(!recipe.ps.reflection.caps.uses_sample_shading);
        return recipe;
    };

    auto f_recipe = check_recipe(gx2::abi::NumericClass::Float, "fullscreen_copy_float");
    auto s_recipe = check_recipe(gx2::abi::NumericClass::SInt, "fullscreen_copy_sint");
    auto u_recipe = check_recipe(gx2::abi::NumericClass::UInt, "fullscreen_copy_uint");
    {
        auto bad = gx2::build_fullscreen_copy_recipe(static_cast<gx2::abi::NumericClass>(99));
        assert(!bad.vs.error.empty() && !bad.ps.error.empty() && bad.vs.spirv.empty() && bad.ps.spirv.empty());
    }

    // 2. Vulkan 1.3 execution test: single-sample -> 4x MSAA fullscreen copy + per-sample fetch readback.
    const TestGpu gpu = create_test_gpu(VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT, true, 65536);
    std::printf("gx2_shader_abi_test: executing FullscreenCopy 4x MSAA fixtures on Vulkan device: %s\n",
                gpu.props.deviceName);
    const VkDevice dev = gpu.dev;
    const VkQueue queue = gpu.queue;
    const VkCommandBuffer cmd = gpu.cmd;
    const VkBuffer buf = gpu.buf;
    uint8_t *const buf_bytes = gpu.mapped;
    const uint64_t buf_bda = gpu.bda;

    // Bindless set 0 layout matching ABI (binding 0: 16 sampled images, binding 1: 4 samplers, partially bound).
    std::array<VkDescriptorSetLayoutBinding, 2> set0_bindings{{
        {gx2::abi::kBindlessImageBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16,
         VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {gx2::abi::kBindlessSamplerBinding, VK_DESCRIPTOR_TYPE_SAMPLER, 4,
         VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    }};
    std::array<VkDescriptorBindingFlags, 2> set0_flags{VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT,
                                                       VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT};
    VkDescriptorSetLayoutBindingFlagsCreateInfo set0_bf{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, nullptr, 2, set0_flags.data()};
    VkDescriptorSetLayoutCreateInfo set0_ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, &set0_bf, 0, 2,
                                            set0_bindings.data()};
    VkDescriptorSetLayout set0_layout = VK_NULL_HANDLE;
    assert(vkCreateDescriptorSetLayout(dev, &set0_ci, nullptr, &set0_layout) == VK_SUCCESS);

    VkPushConstantRange pc_range{VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                 gx2::abi::kPushConstantsSize};
    VkPipelineLayoutCreateInfo pl_ci{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &set0_layout, 1, &pc_range};
    VkPipelineLayout pipe_layout = VK_NULL_HANDLE;
    assert(vkCreatePipelineLayout(dev, &pl_ci, nullptr, &pipe_layout) == VK_SUCCESS);

    std::array<VkDescriptorPoolSize, 2> pool_sizes{{
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16},
        {VK_DESCRIPTOR_TYPE_SAMPLER, 4},
    }};
    VkDescriptorPoolCreateInfo dp_ci{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1, 2, pool_sizes.data()};
    VkDescriptorPool desc_pool = VK_NULL_HANDLE;
    assert(vkCreateDescriptorPool(dev, &dp_ci, nullptr, &desc_pool) == VK_SUCCESS);
    VkDescriptorSetAllocateInfo ds_ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, desc_pool, 1,
                                      &set0_layout};
    VkDescriptorSet set0 = VK_NULL_HANDLE;
    assert(vkAllocateDescriptorSets(dev, &ds_ai, &set0) == VK_SUCCESS);

    auto compile_test_cs = [&](const char *ms_glsl_type, const char *conv_fn) -> VkPipeline {
        shaderc::Compiler comp;
        shaderc::CompileOptions opts;
        opts.SetTargetEnvironment(shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
        opts.SetTargetSpirv(shaderc_spirv_version_1_5);
        char glsl[1536];
        std::snprintf(glsl, sizeof(glsl),
                      "#version 450 core\n"
                      "#extension GL_EXT_buffer_reference : require\n"
                      "#extension GL_EXT_buffer_reference2 : require\n"
                      "#extension GL_EXT_buffer_reference_uvec2 : require\n"
                      "#extension GL_EXT_nonuniform_qualifier : require\n"
                      "#extension GL_EXT_samplerless_texture_functions : require\n"
                      "layout(local_size_x = 4, local_size_y = 4, local_size_z = 1) in;\n"
                      "layout(push_constant, std430) uniform Push {\n"
                      "    uvec2 vertex_stage; uvec2 fragment_stage; uvec2 compute_stage;\n"
                      "    uvec2 fetch_records; uvec2 job_records;\n"
                      "    uint fetch_record_count; int base_vertex; uint start_instance;\n"
                      "    uint copy_image_slot; uint reserved1; uint reserved2;\n"
                      "} push;\n"
                      "layout(buffer_reference, std430, buffer_reference_align = 4) buffer OutWords { uint w[]; };\n"
                      "layout(set = 0, binding = 0) uniform %s uMsImages[];\n"
                      "void main() {\n"
                      "    ivec2 c = ivec2(gl_GlobalInvocationID.xy);\n"
                      "    if (c.x >= 4 || c.y >= 4) return;\n"
                      "    OutWords out_buf = OutWords(push.job_records);\n"
                      "    for (int s = 0; s < 4; ++s) {\n"
                      "        uvec4 v = %s(texelFetch(uMsImages[push.copy_image_slot], c, s));\n"
                      "        uint base = (uint(c.y * 4 + c.x) * 4u + uint(s)) * 4u;\n"
                      "        out_buf.w[base + 0u] = v.x;\n"
                      "        out_buf.w[base + 1u] = v.y;\n"
                      "        out_buf.w[base + 2u] = v.z;\n"
                      "        out_buf.w[base + 3u] = v.w;\n"
                      "    }\n"
                      "}\n",
                      ms_glsl_type, conv_fn);
        auto res = comp.CompileGlslToSpv(glsl, shaderc_compute_shader, "ms_readback", opts);
        assert(res.GetCompilationStatus() == shaderc_compilation_status_success);
        std::vector<uint32_t> spv(res.cbegin(), res.cend());
        run_spirv_val(spv, "test_ms_readback");
        VkShaderModuleCreateInfo sm_ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, spv.size() * 4,
                                       spv.data()};
        VkShaderModule sm = VK_NULL_HANDLE;
        assert(vkCreateShaderModule(dev, &sm_ci, nullptr, &sm) == VK_SUCCESS);
        VkPipelineShaderStageCreateInfo st{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                           nullptr,
                                           0,
                                           VK_SHADER_STAGE_COMPUTE_BIT,
                                           sm,
                                           "main",
                                           nullptr};
        VkComputePipelineCreateInfo cp{
            VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, nullptr, 0, st, pipe_layout, VK_NULL_HANDLE, -1};
        VkPipeline pipe = VK_NULL_HANDLE;
        assert(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cp, nullptr, &pipe) == VK_SUCCESS);
        vkDestroyShaderModule(dev, sm, nullptr);
        return pipe;
    };

    auto make_gfx_pipe = [&](const gx2::FullscreenCopyRecipe &rec, VkFormat color_fmt) -> VkPipeline {
        VkShaderModuleCreateInfo vci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, rec.vs.spirv.size() * 4,
                                     rec.vs.spirv.data()};
        VkShaderModuleCreateInfo fci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, rec.ps.spirv.size() * 4,
                                     rec.ps.spirv.data()};
        VkShaderModule vs_m = VK_NULL_HANDLE, fs_m = VK_NULL_HANDLE;
        assert(vkCreateShaderModule(dev, &vci, nullptr, &vs_m) == VK_SUCCESS);
        assert(vkCreateShaderModule(dev, &fci, nullptr, &fs_m) == VK_SUCCESS);
        std::array<uint32_t, 2> spec{0u, 0u};
        std::array<VkSpecializationMapEntry, 2> spec_map{{
            {gx2::abi::kSpecIdZRemap, 0, 4},
            {gx2::abi::kSpecIdZClamp, 4, 4},
        }};
        VkSpecializationInfo spec_info{2, spec_map.data(), sizeof(spec), spec.data()};
        std::array<VkPipelineShaderStageCreateInfo, 2> stages{{
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs_m, "main",
             &spec_info},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs_m,
             "main", nullptr},
        }};
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr,
                                                  0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
        VkPipelineViewportStateCreateInfo vp{
            VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr};
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_4_BIT;
        ms.sampleShadingEnable = VK_FALSE;
        VkPipelineColorBlendAttachmentState ba{};
        ba.colorWriteMask =
            VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                                               nullptr,
                                               0,
                                               VK_FALSE,
                                               VK_LOGIC_OP_COPY,
                                               1,
                                               &ba,
                                               {}};
        std::array<VkDynamicState, 2> dyn_states{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2,
                                             dyn_states.data()};
        VkPipelineRenderingCreateInfo rend{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                           nullptr,
                                           0,
                                           1,
                                           &color_fmt,
                                           VK_FORMAT_UNDEFINED,
                                           VK_FORMAT_UNDEFINED};
        VkGraphicsPipelineCreateInfo gp_ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                                           &rend,
                                           0,
                                           2,
                                           stages.data(),
                                           &vi,
                                           &ia,
                                           nullptr,
                                           &vp,
                                           &rs,
                                           &ms,
                                           nullptr,
                                           &cb,
                                           &dyn,
                                           pipe_layout,
                                           VK_NULL_HANDLE,
                                           0,
                                           VK_NULL_HANDLE,
                                           -1};
        VkPipeline pipe = VK_NULL_HANDLE;
        assert(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp_ci, nullptr, &pipe) == VK_SUCCESS);
        vkDestroyShaderModule(dev, vs_m, nullptr);
        vkDestroyShaderModule(dev, fs_m, nullptr);
        return pipe;
    };

    auto run_copy_case = [&](const gx2::FullscreenCopyRecipe &rec, VkFormat fmt, const char *ms_glsl_type,
                             const char *conv_fn, uint32_t src_slot, const void *src_bytes, size_t src_size,
                             const VkClearColorValue &sentinel) -> std::vector<uint32_t> {
        std::memcpy(buf_bytes, src_bytes, src_size);
        std::memset(buf_bytes + 4096, 0xCC, 16 * 4 * 16);

        auto create_img = [&](VkSampleCountFlagBits samples, VkImageUsageFlags usage, VkImage &img, VkDeviceMemory &mem,
                              VkImageView &view) {
            VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                  nullptr,
                                  0,
                                  VK_IMAGE_TYPE_2D,
                                  fmt,
                                  {4, 4, 1},
                                  1,
                                  1,
                                  samples,
                                  VK_IMAGE_TILING_OPTIMAL,
                                  usage,
                                  VK_SHARING_MODE_EXCLUSIVE,
                                  0,
                                  nullptr,
                                  VK_IMAGE_LAYOUT_UNDEFINED};
            assert(vkCreateImage(dev, &ici, nullptr, &img) == VK_SUCCESS);
            VkMemoryRequirements req{};
            vkGetImageMemoryRequirements(dev, img, &req);
            VkMemoryAllocateInfo mai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, req.size,
                                     find_mem(gpu.mem_props, req.memoryTypeBits, 0)};
            assert(vkAllocateMemory(dev, &mai, nullptr, &mem) == VK_SUCCESS);
            assert(vkBindImageMemory(dev, img, mem, 0) == VK_SUCCESS);
            VkImageViewCreateInfo vci{
                VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, nullptr, 0, img, VK_IMAGE_VIEW_TYPE_2D, fmt, {},
                {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            assert(vkCreateImageView(dev, &vci, nullptr, &view) == VK_SUCCESS);
        };

        VkImage src_img = VK_NULL_HANDLE, ms_img = VK_NULL_HANDLE;
        VkDeviceMemory src_mem = VK_NULL_HANDLE, ms_mem = VK_NULL_HANDLE;
        VkImageView src_view = VK_NULL_HANDLE, ms_view = VK_NULL_HANDLE;
        create_img(VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, src_img,
                   src_mem, src_view);
        create_img(VK_SAMPLE_COUNT_4_BIT,
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                   ms_img, ms_mem, ms_view);

        uint32_t ms_slot = src_slot + 4u;
        std::array<VkDescriptorImageInfo, 2> img_infos{{
            {VK_NULL_HANDLE, src_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            {VK_NULL_HANDLE, ms_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
        }};
        std::array<VkWriteDescriptorSet, 2> writes{{
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set0, gx2::abi::kBindlessImageBinding, src_slot, 1,
             VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &img_infos[0], nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set0, gx2::abi::kBindlessImageBinding, ms_slot, 1,
             VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &img_infos[1], nullptr, nullptr},
        }};
        vkUpdateDescriptorSets(dev, 2, writes.data(), 0, nullptr);

        VkPipeline gfx_pipe = make_gfx_pipe(rec, fmt);
        VkPipeline cs_pipe = compile_test_cs(ms_glsl_type, conv_fn);

        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                    VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        assert(vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS);

        VkImageSubresourceRange sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        std::array<VkImageMemoryBarrier, 2> to_dst{{
            {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
             VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED,
             VK_QUEUE_FAMILY_IGNORED, src_img, sub},
            {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
             VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED,
             VK_QUEUE_FAMILY_IGNORED, ms_img, sub},
        }};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 2, to_dst.data());

        VkBufferImageCopy up{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {4, 4, 1}};
        vkCmdCopyBufferToImage(cmd, buf, src_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &up);
        vkCmdClearColorImage(cmd, ms_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &sentinel, 1, &sub);

        std::array<VkImageMemoryBarrier, 2> to_draw{{
            {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_QUEUE_FAMILY_IGNORED,
             VK_QUEUE_FAMILY_IGNORED, src_img, sub},
            {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT,
             VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_QUEUE_FAMILY_IGNORED,
             VK_QUEUE_FAMILY_IGNORED, ms_img, sub},
        }};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
                             0, nullptr, 0, nullptr, 2, to_draw.data());

        VkRenderingAttachmentInfo color_att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        color_att.imageView = ms_view;
        color_att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color_att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        color_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ri{
            VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, {{0, 0}, {4, 4}}, 1, 0, 1, &color_att, nullptr, nullptr};
        vkCmdBeginRendering(cmd, &ri);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gfx_pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, 0, 1, &set0, 0, nullptr);
        VkViewport viewport{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
        VkRect2D scissor{{0, 0}, {4, 4}};
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        gx2::abi::PushConstants pc{};
        pc.copy_image_slot = src_slot;
        vkCmdPushConstants(cmd, pipe_layout, VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc),
                           &pc);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRendering(cmd);

        VkImageMemoryBarrier to_cs{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                   nullptr,
                                   VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                   VK_ACCESS_SHADER_READ_BIT,
                                   VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                   VK_QUEUE_FAMILY_IGNORED,
                                   VK_QUEUE_FAMILY_IGNORED,
                                   ms_img,
                                   sub};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &to_cs);

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cs_pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout, 0, 1, &set0, 0, nullptr);
        pc.copy_image_slot = ms_slot;
        pc.job_records = gx2::abi::make_bda(buf_bda + 4096ull);
        vkCmdPushConstants(cmd, pipe_layout, VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc),
                           &pc);
        vkCmdDispatch(cmd, 1, 1, 1);
        assert(vkEndCommandBuffer(cmd) == VK_SUCCESS);

        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr};
        assert(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
        assert(vkQueueWaitIdle(queue) == VK_SUCCESS);

        std::vector<uint32_t> got_words(16 * 4 * 4);
        std::memcpy(got_words.data(), buf_bytes + 4096, got_words.size() * 4);

        vkDestroyPipeline(dev, cs_pipe, nullptr);
        vkDestroyPipeline(dev, gfx_pipe, nullptr);
        vkDestroyImageView(dev, ms_view, nullptr);
        vkDestroyImage(dev, ms_img, nullptr);
        vkFreeMemory(dev, ms_mem, nullptr);
        vkDestroyImageView(dev, src_view, nullptr);
        vkDestroyImage(dev, src_img, nullptr);
        vkFreeMemory(dev, src_mem, nullptr);
        return got_words;
    };

    // Float variant 1: R8G8B8A8_UNORM (quantization-exact round trip across all 4 samples).
    {
        std::vector<uint8_t> src_px(4 * 4 * 4);
        for (uint32_t i = 0; i < 16; ++i) {
            src_px[i * 4 + 0] = static_cast<uint8_t>(17u + i * 13u);
            src_px[i * 4 + 1] = static_cast<uint8_t>(220u - i * 9u);
            src_px[i * 4 + 2] = static_cast<uint8_t>(5u + i * 15u);
            src_px[i * 4 + 3] = static_cast<uint8_t>(255u - i * 7u);
        }
        VkClearColorValue sentinel{{0.0f, 1.0f, 0.0f, 1.0f}};
        auto got_words = run_copy_case(f_recipe, VK_FORMAT_R8G8B8A8_UNORM, "texture2DMS", "floatBitsToUint", 3u,
                                       src_px.data(), src_px.size(), sentinel);
        for (uint32_t i = 0; i < 16; ++i) {
            for (uint32_t s = 0; s < 4; ++s) {
                for (uint32_t c = 0; c < 4; ++c) {
                    float f = 0.0f;
                    uint32_t bits = got_words[(i * 4 + s) * 4 + c];
                    std::memcpy(&f, &bits, 4);
                    long rounded = std::lround(static_cast<double>(f) * 255.0);
                    assert(rounded == src_px[i * 4 + c]);
                }
            }
        }
    }

    // Float variant 2: R32G32B32A32_SFLOAT (bit-exact IEEE float round trip across all 4 samples).
    {
        std::vector<float> src_px(16 * 4);
        std::vector<uint32_t> exp_words(16 * 4 * 4);
        for (uint32_t i = 0; i < 16; ++i) {
            float v[4]{0.125f * float(i + 1), -2.5f + float(i) * 0.25f, 1024.5f - float(i), 1.0f};
            std::memcpy(src_px.data() + i * 4, v, sizeof(v));
            for (uint32_t s = 0; s < 4; ++s) std::memcpy(exp_words.data() + (i * 4 + s) * 4, v, sizeof(v));
        }
        VkClearColorValue sentinel{{-10.0f, -20.0f, -30.0f, -40.0f}};
        auto got_words = run_copy_case(f_recipe, VK_FORMAT_R32G32B32A32_SFLOAT, "texture2DMS", "floatBitsToUint", 2u,
                                       src_px.data(), src_px.size() * 4, sentinel);
        assert(got_words == exp_words);
    }

    // SInt variant: R32G32B32A32_SINT (including negative values across all 4 samples).
    {
        std::vector<int32_t> src_px(16 * 4);
        std::vector<uint32_t> exp_words(16 * 4 * 4);
        for (uint32_t i = 0; i < 16; ++i) {
            int32_t v[4]{
                -100000 + static_cast<int32_t>(i * 1234),
                static_cast<int32_t>(i) - 8,
                INT32_MAX - static_cast<int32_t>(i * 77),
                INT32_MIN + static_cast<int32_t>(i * 55),
            };
            std::memcpy(src_px.data() + i * 4, v, sizeof(v));
            for (uint32_t s = 0; s < 4; ++s) {
                std::memcpy(exp_words.data() + (i * 4 + s) * 4, v, sizeof(v));
            }
        }
        VkClearColorValue sentinel{};
        sentinel.int32[0] = -1;
        sentinel.int32[1] = -2;
        sentinel.int32[2] = -3;
        sentinel.int32[3] = -4;
        auto got_words = run_copy_case(s_recipe, VK_FORMAT_R32G32B32A32_SINT, "itexture2DMS", "uvec4", 4u,
                                       src_px.data(), src_px.size() * 4, sentinel);
        assert(got_words == exp_words);
    }

    // UInt variant: R32G32B32A32_UINT (including MSB-set values across all 4 samples).
    {
        std::vector<uint32_t> src_px(16 * 4);
        std::vector<uint32_t> exp_words(16 * 4 * 4);
        for (uint32_t i = 0; i < 16; ++i) {
            uint32_t v[4]{
                0x80000000u + i * 0x10203u,
                0xDEADBEEFu ^ (i * 17u),
                0xFFFFFFFFu - i,
                i * 997u,
            };
            std::memcpy(src_px.data() + i * 4, v, sizeof(v));
            for (uint32_t s = 0; s < 4; ++s) {
                std::memcpy(exp_words.data() + (i * 4 + s) * 4, v, sizeof(v));
            }
        }
        VkClearColorValue sentinel{};
        sentinel.uint32[0] = 0xCAFEBABEu;
        sentinel.uint32[1] = 1u;
        sentinel.uint32[2] = 2u;
        sentinel.uint32[3] = 3u;
        auto got_words = run_copy_case(u_recipe, VK_FORMAT_R32G32B32A32_UINT, "utexture2DMS", "uvec4", 5u,
                                       src_px.data(), src_px.size() * 4, sentinel);
        assert(got_words == exp_words);
    }

    vkDestroyDescriptorPool(dev, desc_pool, nullptr);
    vkDestroyPipelineLayout(dev, pipe_layout, nullptr);
    vkDestroyDescriptorSetLayout(dev, set0_layout, nullptr);
    destroy_test_gpu(gpu);
    std::puts("gx2_shader_abi_test: FullscreenCopy Float/SInt/UInt 4x MSAA Vulkan fixtures passed");
}

void test_negative_mismatched_offset() {
    // Take sample_vs SPIR-V, shift FetchRecord member 2 ("stride") Offset from 12 to 16 in OpMemberDecorate,
    // and assert verify_spirv_abi fails as required.
    auto vs = build_sample_vs();
    auto broken = vs.spirv;
    auto mod = gx2::abi::reflect_spirv_module(broken);
    uint32_t fetch_tid = 0;
    for (const auto &s : mod.structs) {
        if (s.name == "FetchRecord" && s.runtime_array_stride > 0) fetch_tid = s.type_id;
    }
    assert(fetch_tid != 0);

    bool patched = false;
    size_t pos = 5;
    while (pos < broken.size()) {
        uint16_t op = static_cast<uint16_t>(broken[pos] & 0xFFFFu);
        uint16_t wc = static_cast<uint16_t>(broken[pos] >> 16);
        if (op == 72 /* OpMemberDecorate */ && wc >= 5 && broken[pos + 1] == fetch_tid && broken[pos + 2] == 2 &&
            broken[pos + 3] == 35 /* Offset */ && broken[pos + 4] == 12) {
            broken[pos + 4] = 16; // Deliberate ABI offset mismatch!
            patched = true;
            break;
        }
        pos += wc;
    }
    assert(patched);

    std::string diag;
    auto broken_mod = gx2::abi::reflect_spirv_module(broken);
    bool ok = gx2::abi::verify_spirv_abi(broken_mod, diag, &vs.reflection, nullptr, nullptr);
    assert(!ok);
    assert(diag.find("ABI offset mismatch") != std::string::npos);
    std::puts("gx2_shader_abi_test: negative mismatched-offset check failed as intended");
}

void test_physical_pointer_parameter_alignment() {
    // Only the instruction sequence the reflector needs. Both accesses use parameter %3 directly.
    const uint32_t words[] = {
        0x07230203u,
        0x00010500u,
        0,
        6,
        0,
        (4u << 16) | 32,
        2,
        5349,
        1, // %2 = OpTypePointer PhysicalStorageBuffer %1
        (3u << 16) | 55,
        2,
        3, // %3 = OpFunctionParameter %2
        (4u << 16) | 61,
        1,
        4,
        3, // %4 = OpLoad %1 %3 without Aligned
        (5u << 16) | 62,
        3,
        4,
        2,
        2, // OpStore %3 %4 Aligned 2
        (6u << 16) | 61,
        1,
        5,
        3,
        2,
        4, // %5 = OpLoad %1 %3 Aligned 4
        (5u << 16) | 62,
        3,
        5,
        2,
        4, // OpStore %3 %5 Aligned 4
    };
    const auto reflected = gx2::abi::reflect_spirv_module(words);
    assert(reflected.error.empty());
    assert(reflected.unaligned_physical_mem_ops == 1);
    assert(reflected.invalid_alignment_physical_mem_ops == 1);
}

void test_float_expectation_edges() {
    const float inf = std::numeric_limits<float>::infinity();
    const float nan = std::numeric_limits<float>::quiet_NaN();
    assert(float_matches(inf, inf));
    assert(!float_matches(0.0f, inf));
    assert(!float_matches(-inf, inf));
    assert(float_matches(nan, nan));
    assert(!float_matches(0.0f, nan));
    assert(float_matches(1.0000005f, 1.0f));
}

void test_fetch_and_constant_blocks() {
    // Verify ABI pack helpers for packed/endian-swapped/integer/signed-base/step-rate/missing fetches.
    uint32_t f_packed = gx2::abi::pack_fetch_format(0x1Bu, gx2::abi::FetchNumFormat::Integer, true, 2u, true,
                                                    gx2::abi::IndexMode::Vertex);
    assert((f_packed & gx2::abi::kFetchDataFormatMask) == 0x1Bu);
    assert(((f_packed & gx2::abi::kFetchNumFormatMask) >> gx2::abi::kFetchNumFormatShift) == 1u);
    assert((f_packed & gx2::abi::kFetchSignedBit) != 0u);
    assert(((f_packed & gx2::abi::kFetchEndianMask) >> gx2::abi::kFetchEndianShift) == 2u);
    assert((f_packed & gx2::abi::kFetchEndianEnableBit) != 0u);
    assert(((f_packed & gx2::abi::kFetchIndexModeMask) >> gx2::abi::kFetchIndexModeShift) == 0u);
    assert((f_packed & gx2::abi::kFetchSrfNoZeroBit) == 0u);
    assert((gx2::abi::pack_fetch_format(0x1Au, gx2::abi::FetchNumFormat::Normalized, true, 0u, true,
                                        gx2::abi::IndexMode::Vertex, true) &
            gx2::abi::kFetchSrfNoZeroBit) != 0u);

    uint32_t f_inst_div = gx2::abi::pack_fetch_format(0x01u, gx2::abi::FetchNumFormat::Normalized, false, 1u, true,
                                                      gx2::abi::IndexMode::InstanceDivided);
    assert(((f_inst_div & gx2::abi::kFetchIndexModeMask) >> gx2::abi::kFetchIndexModeShift) == 1u);
    uint32_t f_inst_start = gx2::abi::pack_fetch_format(0x05u, gx2::abi::FetchNumFormat::Scaled, true, 3u, false,
                                                        gx2::abi::IndexMode::InstanceStart);
    assert(((f_inst_start & gx2::abi::kFetchIndexModeMask) >> gx2::abi::kFetchIndexModeShift) == 2u);
    uint32_t f_missing = gx2::abi::pack_fetch_format(0x00u, gx2::abi::FetchNumFormat::Integer, false, 0u, false,
                                                     gx2::abi::IndexMode::Missing);
    assert(((f_missing & gx2::abi::kFetchIndexModeMask) >> gx2::abi::kFetchIndexModeShift) == 3u);
    assert(gx2::abi::pack_fetch_selectors(0, 4, 6, 7) == (0u | (4u << 3) | (5u << 6) | (5u << 9)));

    // Build VS with 3 attributes, kcache bank 0 + bank 2, VTX_FETCH from constant block 131 (block 19),
    // and rectangle + point-sprite variants.
    ProgramBuilder pb;
    pb.add_cf(0, cf_call_fs());
    pb.add_cf(0, 0); // VTX_FETCH constant block 131
    pb.add_cf(0, 0); // ALU using kcache bank 0 and bank 2
    pb.add_cf(cf_export_lo(60, 1, 5), cf_export_hi(false, 0, 1, 2, 3));
    pb.add_cf(cf_export_lo(0, 2, 4), cf_export_hi(true, 0, 1, 2, 3));

    // VTX_FETCH from buffer 131 (w0: op=0, type=2<<5, unit=131<<8, src=1<<16)
    std::vector<uint32_t> cfetch = {
        0u | (2u << 5) | (131u << 8) | (1u << 16),
        4u | (0u << 9) | (1u << 12) | (2u << 15) | (3u << 18),
        32u,
        0u,
    };
    uint32_t cf_q = pb.append_qwords(cfetch);
    pb.words[2] = cf_q;
    pb.words[3] = cf_tex(1, false);

    // ALU: R5 = kcache0[0] + kcache1[0] (bank0=0, bank1=2, mode0=2, mode1=2)
    std::vector<uint32_t> alu = {
        alu_w0(128, 0, 160, 0, false), alu_op2_w1(0x00, 5, 0), alu_w0(128, 1, 160, 1, false), alu_op2_w1(0x00, 5, 1),
        alu_w0(128, 2, 160, 2, false), alu_op2_w1(0x00, 5, 2), alu_w0(128, 3, 160, 3, true),  alu_op2_w1(0x00, 5, 3),
    };
    uint32_t alu_q = pb.append_qwords(alu);
    pb.words[4] = alu_q | (0u << 22) | (2u << 26) | (2u << 30);
    pb.words[5] = cf_alu(4) | 2u;

    uint32_t vs_regs[52]{};
    vs_regs[4] = 12u; // PARAM0 semantic = 12
    vs_regs[16] = 3;  // 3 attributes
    vs_regs[17] = 0;
    vs_regs[18] = 1;
    vs_regs[19] = 2;

    auto code = pb.bytes();
    gx2::VsTranslateInput in{};
    in.code = code.data();
    in.size = static_cast<uint32_t>(code.size());
    in.regs = vs_regs;
    in.reg_count = 52;
    in.register_draw = true;
    in.vertex_id = true;
    in.rectangle = true;

    auto rect_vs = gx2::translate_vs(in);
    assert(rect_vs.error.empty());
    run_spirv_val(rect_vs.spirv, "fetch_blocks_rect_vs");
    assert(rect_vs.reflection.caps.block_mask == (1u | (1u << 2) | (1u << 19)));
    assert(rect_vs.reflection.caps.block_entries[19] == 4096u);
    const auto layout = gx2::abi::inline_blocks(rect_vs.reflection.caps);
    assert(layout.mask == (1u | (1u << 2)) && layout.vectors == 2);
    assert(rect_vs.glsl.find("read_guest_byte") != std::string::npos);
    assert(rect_vs.glsl.find("one_bits = (num_format == 1u) ? 0x00000001u : 0x3F800000u") != std::string::npos);
    assert(rect_vs.glsl.find("read_block(19u,") != std::string::npos);
    assert(rect_vs.glsl.find("st.step_rate0") != std::string::npos);
    std::string diag;
    assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(rect_vs.spirv), diag, &rect_vs.reflection));

    gx2::abi::StageCompileOptions direct{};
    direct.emitter = gx2::abi::SpirvEmitter::Direct;
    gx2::compile_stage(rect_vs, direct);
    assert(rect_vs.error.empty());
    const auto checked = rect_vs.spirv;
    direct.inline_blocks = true;
    gx2::compile_stage(rect_vs, direct);
    assert(rect_vs.error.empty() && rect_vs.spirv != checked);
    run_spirv_val(rect_vs.spirv, "mixed_blocks_rect_vs");
    assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(rect_vs.spirv), diag, &rect_vs.reflection));

    in.rectangle = false;
    in.points = true;
    auto pts_vs = gx2::translate_vs(in);
    assert(pts_vs.error.empty());
    run_spirv_val(pts_vs.spirv, "fetch_blocks_points_vs");
    assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(pts_vs.spirv), diag, &pts_vs.reflection));
    std::puts(
        "gx2_shader_abi_test: fetch lowering, signed base/step rates, integer defaults, and constant blocks passed");
}

void test_sparse_mrt_and_typed_sampling() {
    ProgramBuilder pb;
    pb.add_cf(0, 0);                                                   // TEX clause (8 typed ops)
    pb.add_cf(cf_export_lo(0, 0, 1), cf_export_hi(false, 0, 1, 2, 3)); // CB0
    pb.add_cf(cf_export_lo(3, 0, 2), cf_export_hi(false, 0, 1, 2, 3)); // CB3
    pb.add_cf(cf_export_lo(7, 0, 3), cf_export_hi(true, 0, 1, 2, 3));  // CB7

    std::vector<uint32_t> tex;
    push_tex_sample(tex, 0x10, 0, 0, 0, 1); // D2 Float
    push_tex_sample(tex, 0x10, 1, 1, 0, 2); // D2Array UInt
    push_tex_sample(tex, 0x10, 2, 2, 0, 3); // Cube Float
    push_tex_sample(tex, 0x10, 3, 3, 0, 4); // D3 SInt
    push_tex_sample(tex, 0x03, 4, 0, 0, 5); // MSAA D2 Float LD
    push_tex_sample(tex, 0x03, 5, 0, 0, 6); // MSAA D2Array UInt LD
    push_tex_sample(tex, 0x18, 6, 4, 0, 7); // Depth compare D2
    push_tex_sample(tex, 0x04, 7, 0, 0, 8); // RESINFO
    uint32_t tq = pb.append_qwords(tex);
    pb.words[0] = tq;
    pb.words[1] = cf_tex(8, false);

    uint32_t ps_regs[41]{};
    gx2::abi::ViewClass vc[16]{};
    vc[0] = {gx2::abi::ViewDim::D2, gx2::abi::NumericClass::Float, gx2::abi::ViewAspect::Color, false};
    vc[1] = {gx2::abi::ViewDim::D2Array, gx2::abi::NumericClass::UInt, gx2::abi::ViewAspect::Color, false};
    vc[2] = {gx2::abi::ViewDim::Cube, gx2::abi::NumericClass::Float, gx2::abi::ViewAspect::Color, false};
    vc[3] = {gx2::abi::ViewDim::D3, gx2::abi::NumericClass::SInt, gx2::abi::ViewAspect::Color, false};
    vc[4] = {gx2::abi::ViewDim::D2, gx2::abi::NumericClass::Float, gx2::abi::ViewAspect::Color, true};
    vc[5] = {gx2::abi::ViewDim::D2Array, gx2::abi::NumericClass::UInt, gx2::abi::ViewAspect::Color, true};
    vc[6] = {gx2::abi::ViewDim::D2, gx2::abi::NumericClass::Float, gx2::abi::ViewAspect::Depth, false};
    vc[7] = {gx2::abi::ViewDim::D2Array, gx2::abi::NumericClass::Float, gx2::abi::ViewAspect::Color, false};

    gx2::abi::NumericClass color_classes[8]{};
    color_classes[0] = gx2::abi::NumericClass::Float;
    color_classes[3] = gx2::abi::NumericClass::SInt;
    color_classes[7] = gx2::abi::NumericClass::UInt;

    auto code = pb.bytes();
    gx2::PsTranslateInput in{};
    in.code = code.data();
    in.size = static_cast<uint32_t>(code.size());
    in.regs = ps_regs;
    in.reg_count = 41;
    in.texture_classes = vc;
    in.color_output_classes = color_classes;
    in.register_draw = true;

    auto ps = gx2::translate_ps(in);
    assert(ps.error.empty());
    run_spirv_val(ps.spirv, "sparse_mrt_typed_sampling_ps");
    assert(ps.reflection.outputs.size() == 3);
    assert(ps.reflection.outputs[0] == (gx2::abi::OutputDesc{0, 0, 0, gx2::abi::NumericClass::Float}));
    assert(ps.reflection.outputs[1] == (gx2::abi::OutputDesc{3, 3, 0, gx2::abi::NumericClass::SInt}));
    assert(ps.reflection.outputs[2] == (gx2::abi::OutputDesc{7, 7, 0, gx2::abi::NumericClass::UInt}));
    assert(ps.reflection.attachment_count() == 8u);
    assert(ps.reflection.textures.size() == 8u);
    std::string diag;
    assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(ps.spirv), diag, nullptr, &ps.reflection));
    std::puts("gx2_shader_abi_test: sparse MRT outputs and typed bindless sampling passed");
}

// For each SPIR-V value, whether it is computed from an FClamp (bit 0) and from a Floor (bit 1) through
// arithmetic, selects, composites and extended instructions.
std::vector<uint8_t> clamp_floor_sources(const std::vector<uint32_t> &spirv) {
    static const std::set<spv::Op> kFlow = {spv::Op::OpFAdd,
                                            spv::Op::OpFSub,
                                            spv::Op::OpFMul,
                                            spv::Op::OpFDiv,
                                            spv::Op::OpSelect,
                                            spv::Op::OpPhi,
                                            spv::Op::OpCompositeExtract,
                                            spv::Op::OpCompositeConstruct,
                                            spv::Op::OpBitcast,
                                            spv::Op::OpCopyObject,
                                            spv::Op::OpExtInst};
    std::vector<uint8_t> from(spirv[3]);
    for_each_inst(spirv, [&](spv::Op op, const uint32_t *inst) {
        if (!kFlow.contains(op)) return;
        uint8_t f = 0;
        if (op == spv::Op::OpExtInst) f = (inst[4] == GLSLstd450FClamp ? 1 : 0) | (inst[4] == GLSLstd450Floor ? 2 : 0);
        for (uint32_t n = op == spv::Op::OpExtInst ? 5 : 3; n < (inst[0] >> 16); ++n)
            if (inst[n] < from.size()) f |= from[inst[n]];
        from[inst[2]] |= f;
    });
    return from;
}

void test_array_shadow_and_cube_index() {
    ProgramBuilder pb;
    pb.add_cf(0, 0);
    pb.add_cf(cf_export_lo(0, 0, 1), cf_export_hi(true, 0, 1, 2, 3));
    std::vector<uint32_t> tex;
    push_tex_sample(tex, 0x0E, 0, 0, 0, 0);
    push_tex_sample(tex, 0x10, 1, 1, 0, 2);
    push_tex_sample(tex, 0x18, 2, 2, 0, 3);
    push_tex_sample(tex, 0x1B, 2, 2, 0, 1);
    pb.words[0] = pb.append_qwords(tex);
    pb.words[1] = cf_tex(4);
    auto code = pb.bytes();
    uint32_t regs[41]{};
    gx2::abi::ViewClass vc[16]{};
    vc[1] = {gx2::abi::ViewDim::Cube, gx2::abi::NumericClass::Float, gx2::abi::ViewAspect::Color, false};
    vc[2] = {gx2::abi::ViewDim::D2Array, gx2::abi::NumericClass::Float, gx2::abi::ViewAspect::Depth, false};
    gx2::PsTranslateInput in{};
    in.code = code.data();
    in.size = static_cast<uint32_t>(code.size());
    in.regs = regs;
    in.reg_count = 41;
    in.texture_classes = vc;
    in.register_draw = true;
    for (auto emitter : {gx2::abi::SpirvEmitter::Direct, gx2::abi::SpirvEmitter::Shaderc}) {
        gx2::abi::StageCompileOptions options{};
        options.emitter = emitter;
        auto ps = gx2::translate_ps(in, options);
        assert(ps.error.empty());
        assert(ps.reflection.textures.size() == 2);
        assert(ps.reflection.textures[1].comparison);
        run_spirv_val(ps.spirv, "array_shadow_and_cube_index");
        if (emitter == gx2::abi::SpirvEmitter::Direct) {
            // Only the optional clamp feeds the comparison reference.
            const auto from = clamp_floor_sources(ps.spirv);
            bool implicit = false, explicit_lod = false;
            for_each_inst(ps.spirv, [&](spv::Op op, const uint32_t *inst) {
                if (op == spv::Op::OpImageSampleDrefImplicitLod || op == spv::Op::OpImageSampleDrefExplicitLod) {
                    assert(from[inst[5]] == 1);
                    implicit |= op == spv::Op::OpImageSampleDrefImplicitLod;
                    explicit_lod |= op == spv::Op::OpImageSampleDrefExplicitLod;
                }
            });
            assert(implicit && explicit_lod);
        } else {
            assert(ps.glsl.find("c.w = clamp(c.w, 0.0, 1.0);") != std::string::npos);
            assert(ps.glsl.find("unorm_dref") == std::string::npos);
        }
    }
}

// A vertex shader running one ALU clause and exporting R3.
std::vector<uint8_t> alu_clause_vs(const std::vector<uint32_t> &alu, uint32_t slots) {
    ProgramBuilder pb;
    pb.add_cf(0, cf_call_fs());
    pb.add_cf(0, 0);
    pb.add_cf(cf_export_lo(60, 1, 3), cf_export_hi(true, 0, 1, 2, 3));
    pb.words[2] = pb.append_qwords(alu);
    pb.words[3] = cf_alu(slots);
    return pb.bytes();
}

// Without register draws MOVA and MOVA_INT load AR.x from the same value they write to the destination, so
// MOVA rounds and MOVA_INT clamps as in register draws.
void test_mova_without_register_draw() {
    const std::vector<uint32_t> alu = {
        alu_w0(1, 0, 0, 0, true),
        alu_op2_w1(0x15, 3, 0), // MOVA R3.x, R1.x
        alu_w0(1, 1, 0, 0, true),
        alu_op2_w1(0x18, 3, 1), // MOVA_INT R3.y, R1.y
    };
    uint32_t vs_regs[52]{};
    vs_regs[16] = 1;
    auto code = alu_clause_vs(alu, 2);
    gx2::VsTranslateInput in{};
    in.code = code.data();
    in.size = static_cast<uint32_t>(code.size());
    in.regs = vs_regs;
    in.reg_count = 52;
    in.register_draw = false;
    const auto glsl = gx2::translate_vs_glsl(in);
    assert(glsl.error.empty());
    assert(glsl.glsl.find("R[3].x = t0;") != std::string::npos);
    assert(glsl.glsl.find("AR.x = floatBitsToInt(t0);") != std::string::npos);
    assert(glsl.glsl.find("AR.x = clamp(floatBitsToInt(t0), -256, 255);") != std::string::npos);
    assert(glsl.glsl.find("int(floor(") == std::string::npos);

    gx2::abi::StageCompileOptions options{};
    options.emitter = gx2::abi::SpirvEmitter::Direct;
    const auto vs = gx2::translate_vs(in, options);
    assert(vs.error.empty());
    run_spirv_val(vs.spirv, "mova_without_register_draw");
    // The old path loaded AR.x from floor(x) and skipped the AR clamp of MOVA_INT.
    std::vector<uint32_t> ext_op(vs.spirv[3]);
    bool clamped = false, floored = false;
    for_each_inst(vs.spirv, [&](spv::Op op, const uint32_t *inst) {
        if (op == spv::Op::OpExtInst) ext_op[inst[2]] = inst[4];
        if (op == spv::Op::OpExtInst && inst[4] == GLSLstd450SClamp) clamped = true;
        if (op == spv::Op::OpConvertFToS && ext_op[inst[3]] == GLSLstd450Floor) floored = true;
    });
    assert(clamped && !floored);
    std::puts("gx2_shader_abi_test: MOVA without register draws passed");
}

// Follows SPIR-V values back to the FMul and FAdd results they come from, through loads of the stores to
// the same variable element, bitcasts, selects and composites.
struct SpvValues {
    // Instructions with a result type and id that the trace reads; others end it.
    static inline const std::set<spv::Op> kTraced = {spv::Op::OpVariable,
                                                     spv::Op::OpAccessChain,
                                                     spv::Op::OpInBoundsAccessChain,
                                                     spv::Op::OpLoad,
                                                     spv::Op::OpFMul,
                                                     spv::Op::OpFAdd,
                                                     spv::Op::OpFSub,
                                                     spv::Op::OpBitcast,
                                                     spv::Op::OpCopyObject,
                                                     spv::Op::OpCompositeExtract,
                                                     spv::Op::OpCompositeConstruct,
                                                     spv::Op::OpCompositeInsert,
                                                     spv::Op::OpVectorShuffle,
                                                     spv::Op::OpSelect,
                                                     spv::Op::OpPhi,
                                                     spv::Op::OpExtInst};
    std::map<uint32_t, const uint32_t *> def;
    std::map<uint32_t, uint32_t> constant;
    std::set<uint32_t> no_contraction;
    std::map<uint32_t, uint32_t> fp_fast_math;
    std::multimap<std::string, uint32_t> stores;
    explicit SpvValues(const std::vector<uint32_t> &spirv) {
        for_each_inst(spirv, [&](spv::Op op, const uint32_t *inst) {
            if (op == spv::Op::OpDecorate && inst[2] == static_cast<uint32_t>(spv::Decoration::NoContraction))
                no_contraction.insert(inst[1]);
            if (op == spv::Op::OpDecorate && inst[2] == static_cast<uint32_t>(spv::Decoration::FPFastMathMode))
                fp_fast_math[inst[1]] = inst[3];
            if (op == spv::Op::OpConstant) constant[inst[2]] = inst[3];
            if (kTraced.contains(op)) def[inst[2]] = inst;
        });
        for_each_inst(spirv, [&](spv::Op op, const uint32_t *inst) {
            if (op == spv::Op::OpStore) stores.emplace(key(inst[1]), inst[2]);
        });
    }
    std::string key(uint32_t pointer) const {
        const auto it = def.find(pointer);
        if (it == def.end()) return "?" + std::to_string(pointer) + "|";
        const auto *inst = it->second;
        const auto op = static_cast<spv::Op>(inst[0] & 0xffff);
        if (op != spv::Op::OpAccessChain && op != spv::Op::OpInBoundsAccessChain)
            return "%" + std::to_string(pointer) + "|";
        std::string k = key(inst[3]);
        for (uint32_t n = 4; n < (inst[0] >> 16); ++n) {
            const auto c = constant.find(inst[n]);
            k += c == constant.end() ? "[*]" : "[" + std::to_string(c->second) + "]";
        }
        return k;
    }
    // The FMul and FAdd results `id` is computed from, without looking past them.
    std::set<uint32_t> sources(uint32_t id) const {
        std::set<uint32_t> found, seen;
        std::vector<uint32_t> work{id};
        while (!work.empty()) {
            const uint32_t v = work.back();
            work.pop_back();
            const auto it = def.find(v);
            if (!seen.insert(v).second || it == def.end()) continue;
            const auto *inst = it->second;
            const auto op = static_cast<spv::Op>(inst[0] & 0xffff);
            const uint32_t words = inst[0] >> 16;
            if (op == spv::Op::OpFMul || op == spv::Op::OpFAdd) {
                found.insert(v);
                continue;
            }
            if (op == spv::Op::OpLoad) {
                const std::string k = key(inst[3]);
                for (const auto &[stored, value] : stores)
                    if (stored.starts_with(k) || k.starts_with(stored)) work.push_back(value);
            } else if (op == spv::Op::OpBitcast || op == spv::Op::OpCopyObject || op == spv::Op::OpCompositeExtract) {
                work.push_back(inst[3]);
            } else if (op == spv::Op::OpSelect) {
                work.push_back(inst[4]);
                work.push_back(inst[5]);
            } else if (op == spv::Op::OpCompositeConstruct) {
                for (uint32_t n = 3; n < words; ++n) work.push_back(inst[n]);
            } else if (op == spv::Op::OpCompositeInsert || op == spv::Op::OpVectorShuffle) {
                work.push_back(inst[3]);
                work.push_back(inst[4]);
            } else if (op == spv::Op::OpPhi) {
                for (uint32_t n = 3; n < words; n += 2) work.push_back(inst[n]);
            }
        }
        return found;
    }
    spv::Op op(uint32_t id) const { return static_cast<spv::Op>(def.at(id)[0] & 0xffff); }
    // Whether some FAdd, NoContraction or not as `exact` says, reads an FMul with the same decoration.
    bool add_of_product(bool exact) const {
        for (const auto &[id, inst] : def) {
            if (op(id) != spv::Op::OpFAdd || no_contraction.contains(id) != exact) continue;
            for (uint32_t operand : {inst[3], inst[4]})
                for (uint32_t source : sources(operand))
                    if (op(source) == spv::Op::OpFMul && no_contraction.contains(source) == exact) return true;
        }
        return false;
    }
};

std::vector<uint32_t> dot4_alu(uint32_t op) {
    std::vector<uint32_t> dot;
    for (uint32_t c = 0; c < 4; ++c) dot.insert(dot.end(), {alu_w0(1, c, 1, c, c == 3), alu_op2_w1(op, 3, c)});
    return dot;
}

void test_static_alu_registers() {
    auto code = alu_clause_vs(
        {
            alu_w0(256, 0, 258, 0, false),
            alu_op2_w1(0x01, 3, 0),
            alu_w0(256, 1, 258, 1, true),
            alu_op2_w1(0x01, 3, 1),
            alu_w0(256, 2, 258, 0, true) | (1u << 22),
            alu_op2_w1(0x01, 3, 2),
            alu_w0(256, 3, 258, 0, true),
            alu_op3_w1(0x10, 249, 3, 3),
        },
        4);
    uint32_t regs[52]{};
    gx2::VsTranslateInput in{code.data(), uint32_t(code.size()), regs, 52};
    in.register_draw = true;
    auto vs = gx2::translate_vs_glsl(in);
    assert(vs.error.empty() && vs.reflection.caps.alu_vector_count == 256);
    for (const char *read :
         {"read_alu_reg(0)", "read_alu_reg(2)", "read_alu_reg(2 + AR.x)", "multiplier_mask(alu_reg_2)"}) {
        const auto first = vs.glsl.find(read);
        assert(first != std::string::npos && vs.glsl.find(read, first + 1) == std::string::npos);
    }
    assert(vs.glsl.find("alu_reg_0.y") != std::string::npos);
    assert(vs.glsl.find("alu_reg_2.x") != std::string::npos);
    assert(vs.glsl.find("read_alu_reg(2 + AR.x).x)") != std::string::npos);
    assert(vs.glsl.find("alu_mask_2.x") != vs.glsl.rfind("alu_mask_2.x"));
    for (auto emitter : {gx2::abi::SpirvEmitter::Direct, gx2::abi::SpirvEmitter::Shaderc}) {
        gx2::abi::StageCompileOptions options{};
        options.emitter = emitter;
        gx2::compile_stage(vs, options);
        assert(vs.error.empty());
        run_spirv_val(vs.spirv, "static_alu_registers");
    }
}

// ADD reading a MUL result and MULADD_IEEE round the product, so its FMul and the FAdd that reads it are
// NoContraction. The native MULADD and DOT4 may contract, so theirs are not.
void test_alu_contraction() {
    const uint32_t pv = 254;
    // R3.x = MUL(R1.x, R1.y), then R3.y = ADD(PV.x, R1.z).
    const auto mul_add = alu_clause_vs(
        {alu_w0(1, 0, 1, 1, true), alu_op2_w1(0x01, 3, 0), alu_w0(pv, 0, 1, 2, true), alu_op2_w1(0x00, 3, 1)}, 2);
    // R3.x = MULADD_IEEE(R1.x, R1.y, R1.z).
    const auto muladd_ieee = alu_clause_vs({alu_w0(1, 0, 1, 1, true), alu_op3_w1(0x14, 1u | (2u << 10), 3, 0)}, 1);
    // R3.x = MULADD(R1.x, R1.y, R1.z).
    const auto muladd = alu_clause_vs({alu_w0(1, 0, 1, 1, true), alu_op3_w1(0x10, 1u | (2u << 10), 3, 0)}, 1);
    // R3 = DOT4(R1, R1).
    const auto dot4 = alu_clause_vs(dot4_alu(0x50), 4);
    uint32_t vs_regs[52]{};
    vs_regs[16] = 1;
    for (auto emitter : {gx2::abi::SpirvEmitter::Direct, gx2::abi::SpirvEmitter::Shaderc}) {
        gx2::abi::StageCompileOptions options{};
        options.emitter = emitter;
        options.opt_level = gx2::abi::ShaderOptLevel::Performance;
        const auto compile = [&](const std::vector<uint8_t> &code) {
            gx2::VsTranslateInput in{};
            in.code = code.data();
            in.size = static_cast<uint32_t>(code.size());
            in.regs = vs_regs;
            in.reg_count = 52;
            in.register_draw = true;
            auto vs = gx2::translate_vs(in, options);
            assert(vs.error.empty());
            run_spirv_val(vs.spirv, "alu_contraction");
            return vs.spirv;
        };
        {
            const auto spirv = compile(mul_add);
            assert(SpvValues(spirv).add_of_product(true));
        }
        {
            const auto spirv = compile(muladd_ieee);
            assert(SpvValues(spirv).add_of_product(true));
        }
        for (const auto *code : {&muladd, &dot4}) {
            const auto spirv = compile(*code);
            const SpvValues values(spirv);
            assert(values.add_of_product(false) && !values.add_of_product(true));
        }
    }
    std::puts("gx2_shader_abi_test: ALU contraction passed");
}

// exact_muladd runs MULADD and DOT4 through the console's integer datapath, which adds a UMulExtended for
// its products. The option is part of the stage key.
void test_exact_muladd_option() {
    const std::vector<std::vector<uint8_t>> programs{
        alu_clause_vs({alu_w0(1, 0, 1, 1, true), alu_op3_w1(0x10, 1u | (2u << 10), 3, 0)}, 1),
        alu_clause_vs({alu_w0(1, 0, 1, 1, true), alu_op3_w1(0x14, 1u | (2u << 10), 3, 0)}, 1),
        alu_clause_vs({alu_w0(1, 0, 1, 1, true), alu_op3_w1(0x12, 1u | (2u << 10), 3, 0)}, 1),
        alu_clause_vs(dot4_alu(0x50), 4),
        alu_clause_vs(dot4_alu(0x51), 4),
    };
    const auto multiplies = [](const std::vector<uint32_t> &spirv) {
        size_t count = 0;
        for_each_inst(spirv, [&](spv::Op op, const uint32_t *) { count += op == spv::Op::OpUMulExtended; });
        return count;
    };
    uint32_t vs_regs[52]{};
    vs_regs[16] = 1;
    for (auto emitter : {gx2::abi::SpirvEmitter::Direct, gx2::abi::SpirvEmitter::Shaderc}) {
        for (const auto &code : programs) {
            size_t count[2]{};
            for (bool exact : {false, true}) {
                gx2::abi::StageCompileOptions options{};
                options.emitter = emitter;
                options.exact_muladd = exact;
                gx2::VsTranslateInput in{};
                in.code = code.data();
                in.size = static_cast<uint32_t>(code.size());
                in.regs = vs_regs;
                in.reg_count = 52;
                in.register_draw = true;
                auto vs = gx2::translate_vs(in, options);
                assert(vs.error.empty());
                run_spirv_val(vs.spirv, "exact_muladd");
                count[exact] = multiplies(vs.spirv);
            }
            assert(count[1] > count[0]);
        }
    }
    gx2::abi::StageCompileOptions native{}, exact{};
    exact.exact_muladd = true;
    std::vector<uint32_t> native_key, exact_key;
    native.serialize(native_key);
    exact.serialize(exact_key);
    assert(native_key != exact_key);
    std::puts("gx2_shader_abi_test: exact MULADD option passed");
}

// A constant operand of MUL, MULADD and DOT4 needs no zero test of its own, and a zero or subnormal one makes the
// product 0. The other operand keeps its test, also next to infinity and NaN.
void test_constant_multiplies() {
    struct Counts {
        int multiplies = 0, minimums = 0, magnitudes = 0, compares = 0, selects = 0, words = 0;
        bool operator==(const Counts &) const = default;
    };
    constexpr uint32_t kLit = 253, kNeg0 = 1u << 12, kNeg1 = 1u << 25, kAbs0 = 1, kAbs1 = 2;
    uint32_t vs_regs[52]{};
    vs_regs[16] = 1;
    for (bool float_controls2 : {false, true}) {
        gx2::abi::StageCompileOptions options{};
        options.emitter = gx2::abi::SpirvEmitter::Direct;
        options.float_controls2 = float_controls2;
        const auto count = [&](const std::vector<uint32_t> &alu) {
            const auto code = alu_clause_vs(alu, uint32_t(alu.size() / 2));
            gx2::VsTranslateInput in{};
            in.code = code.data();
            in.size = uint32_t(code.size());
            in.regs = vs_regs;
            in.reg_count = 52;
            in.register_draw = true;
            const auto vs = gx2::translate_vs(in, options);
            assert(vs.error.empty());
            run_spirv_val(vs.spirv, "constant_multiplies");
            Counts c;
            c.words = int(vs.spirv.size());
            for_each_inst(vs.spirv, [&](spv::Op op, const uint32_t *inst) {
                const uint32_t ext = op == spv::Op::OpExtInst ? inst[4] : 0;
                c.multiplies += op == spv::Op::OpFMul;
                c.minimums += ext == GLSLstd450NMin || ext == GLSLstd450UMin;
                c.magnitudes += ext == GLSLstd450FAbs || op == spv::Op::OpBitwiseAnd;
                c.compares += op == spv::Op::OpFOrdLessThan || op == spv::Op::OpULessThan;
                c.selects += op == spv::Op::OpSelect;
            });
            return c;
        };
        // What `alu` adds to a shader that only moves R1.x.
        const Counts move = count({alu_w0(1, 0, 0, 0, true), alu_op2_w1(0x19, 3, 0)});
        const auto added = [&](const std::vector<uint32_t> &alu) {
            Counts c = count(alu);
            c.multiplies -= move.multiplies;
            c.minimums -= move.minimums;
            c.magnitudes -= move.magnitudes;
            c.compares -= move.compares;
            c.selects -= move.selects;
            return c;
        };
        // `zero_sums` additions of a zero product give +0.0 for -0.0, with a select where no decoration can ask for it.
        const auto expect = [&](const Counts &c, int multiplies, int minimums, int magnitudes, int tests,
                                int zero_sums = 0) {
            assert(c.multiplies == multiplies && c.minimums == minimums && c.magnitudes == magnitudes);
            assert(c.compares == tests && c.selects == tests + (float_controls2 ? 0 : zero_sums));
        };
        const auto mul = [&](uint32_t w0, std::optional<uint32_t> literal = {}, uint32_t modifiers = 0) {
            std::vector<uint32_t> alu{w0, alu_op2_w1(0x01, 3, 0) | modifiers};
            if (literal) alu.insert(alu.end(), {*literal, 0});
            return added(alu);
        };
        const auto muladd = [&](uint32_t w0, std::optional<uint32_t> literal = {}) {
            std::vector<uint32_t> alu{w0, alu_op3_w1(0x10, 1, 3, 0)};
            if (literal) alu.insert(alu.end(), {*literal, 0});
            return added(alu);
        };
        const auto dot = [&](std::array<uint32_t, 4> sources) {
            std::vector<uint32_t> alu;
            for (uint32_t c = 0; c < 4; ++c)
                alu.insert(alu.end(), {alu_w0(1, c, sources[c], c, c == 3), alu_op2_w1(0x50, 3, c)});
            return added(alu);
        };
        const uint32_t right = alu_w0(1, 0, kLit, 0, true), left = alu_w0(kLit, 0, 1, 0, true);

        const auto dynamic = mul(alu_w0(1, 0, 1, 1, true));
        expect(dynamic, 1, 1, 2, 1);
        expect(muladd(alu_w0(1, 0, 1, 1, true)), 1, 1, 2, 1);
        // FLT_MIN, 1.0, -2.0, infinity and NaN: only the register is tested.
        for (uint32_t literal :
             {0x00800000u, 0x3F800000u, 0xC0000000u, 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0x7F812345u}) {
            for (uint32_t w0 : {right, left}) {
                expect(mul(w0, literal), 1, 0, 1, 1);
                expect(muladd(w0, literal), 1, 0, 1, 1);
                assert(mul(w0, literal).words < dynamic.words);
            }
            expect(mul(right | kNeg1, literal, kAbs1), 1, 0, 1, 1);
            expect(mul(left | kNeg0, literal, kAbs0), 1, 0, 1, 1);
        }
        for (uint32_t literal : {0u, 0x80000000u, 1u, 0x80000001u, 0x007FFFFFu, 0x807FFFFFu}) {
            for (uint32_t w0 : {right, left}) {
                expect(mul(w0, literal), 0, 0, 0, 0);
                expect(muladd(w0, literal), 0, 0, 0, 0, 1);
            }
            expect(mul(right | kNeg1, literal, kAbs1), 0, 0, 0, 0);
            expect(mul(left | kNeg0, literal, kAbs0), 0, 0, 0, 0);
        }
        // The inline constants 0.0, 1.0, integer 1 (subnormal), integer -1 (NaN) and 0.5.
        for (uint32_t zero : {248u, 250u}) expect(mul(alu_w0(1, 0, zero, 0, true)), 0, 0, 0, 0);
        for (uint32_t other : {249u, 251u, 252u}) expect(mul(alu_w0(1, 0, other, 0, true)), 1, 0, 1, 1);
        // Two constants leave one multiply that no driver may fuse with the addition of MULADD.
        expect(mul(alu_w0(249, 0, kLit, 0, true), 0x7F800000u), 1, 0, 0, 0);
        expect(muladd(alu_w0(249, 0, kLit, 0, true), 0x7F800000u), 1, 0, 0, 0);
        {
            const auto code = alu_clause_vs({alu_w0(249, 0, 252, 0, true), alu_op3_w1(0x10, 1, 3, 0)}, 1);
            gx2::VsTranslateInput in{};
            in.code = code.data();
            in.size = uint32_t(code.size());
            in.regs = vs_regs;
            in.reg_count = 52;
            in.register_draw = true;
            const auto vs = gx2::translate_vs(in, options);
            assert(vs.error.empty());
            run_spirv_val(vs.spirv, "constant_multiplies_no_contract");
            const SpvValues values(vs.spirv);
            bool found_add_of_protected_mul = false;
            for (const auto &[id, inst] : values.def) {
                if (values.op(id) != spv::Op::OpFAdd) continue;
                for (uint32_t operand : {inst[3], inst[4]})
                    for (uint32_t source : values.sources(operand))
                        if (values.op(source) == spv::Op::OpFMul && values.no_contraction.contains(source))
                            found_add_of_protected_mul = true;
            }
            assert(found_add_of_protected_mul);
        }
        if (float_controls2) {
            const auto code = alu_clause_vs({alu_w0(1, 0, 248, 0, true), alu_op3_w1(0x10, 1, 3, 0)}, 1);
            gx2::VsTranslateInput in{};
            in.code = code.data();
            in.size = uint32_t(code.size());
            in.regs = vs_regs;
            in.reg_count = 52;
            in.register_draw = true;
            const auto vs = gx2::translate_vs(in, options);
            assert(vs.error.empty());
            run_spirv_val(vs.spirv, "constant_multiplies_strict_zero_add");
            const SpvValues values(vs.spirv);
            bool found_strict_add = false;
            for (const auto &[id, inst] : values.def) {
                if (values.op(id) != spv::Op::OpFAdd) continue;
                const auto it = values.fp_fast_math.find(id);
                if (it != values.fp_fast_math.end() && it->second == uint32_t(spv::FPFastMathModeMask::MaskNone))
                    found_strict_add = true;
            }
            assert(found_strict_add);
        }
        // DOT4 decides per lane.
        expect(dot({1, 1, 1, 1}), 4, 4, 8, 4);
        expect(dot({1, 249, 252, 1}), 4, 2, 6, 4);
        expect(dot({1, 248, 249, 250}), 2, 1, 3, 2, 2);
    }
    std::puts("gx2_shader_abi_test: multiplies by constants passed");
}

// SIN and COS reduce their turns as x - roundEven(x) of the source itself before scaling by 2 pi. The old
// fract(x + 0.5) - 0.5 rounded x + 0.5 first, an error the Vulkan Sin and Cos precision hides in a render.
void test_sin_cos_reduction() {
    uint32_t vs_regs[52]{};
    vs_regs[16] = 1;
    const auto code = alu_clause_vs({alu_w0(1, 0, 0, 0, true), alu_op2_w1(0x6E, 3, 0), // SIN R3.x, R1.x
                                     alu_w0(1, 1, 0, 0, true), alu_op2_w1(0x6F, 3, 1)},
                                    2); // COS R3.y, R1.y
    gx2::VsTranslateInput in{};
    in.code = code.data();
    in.size = static_cast<uint32_t>(code.size());
    in.regs = vs_regs;
    in.reg_count = 52;
    in.register_draw = true;
    for (auto emitter : {gx2::abi::SpirvEmitter::Direct, gx2::abi::SpirvEmitter::Shaderc}) {
        gx2::abi::StageCompileOptions options{};
        options.emitter = emitter;
        options.opt_level = gx2::abi::ShaderOptLevel::Performance;
        const auto vs = gx2::translate_vs(in, options);
        assert(vs.error.empty());
        run_spirv_val(vs.spirv, "sin_cos_reduction");
        const SpvValues values(vs.spirv);
        const auto is = [&](uint32_t id, spv::Op op) { return values.def.contains(id) && values.op(id) == op; };
        const auto ext = [&](uint32_t id, uint32_t inst) {
            return is(id, spv::Op::OpExtInst) && values.def.at(id)[4] == inst;
        };
        const auto reduced = [&](uint32_t id) {
            if (!is(id, spv::Op::OpFSub)) return false;
            const auto *sub = values.def.at(id);
            return ext(sub[4], GLSLstd450RoundEven) && values.def.at(sub[4])[5] == sub[3];
        };
        unsigned found = 0;
        for (const auto &[id, inst] : values.def) {
            if (!ext(id, GLSLstd450Sin) && !ext(id, GLSLstd450Cos)) continue;
            assert(is(inst[5], spv::Op::OpFMul));
            const auto *scale = values.def.at(inst[5]);
            assert(reduced(scale[3]) || reduced(scale[4]));
            ++found;
        }
        assert(found == 2);
    }
    std::puts("gx2_shader_abi_test: SIN and COS reduction passed");
}

// Vertex positions are Invariant and MULADD_IEEE is never contracted, so pipelines that share a
// vertex shader agree on depth (Z prepass followed by EQUAL tests).
void test_vertex_depth_invariance() {
    std::vector<uint32_t> alu;
    for (uint32_t c = 0; c < 4; ++c) { // R3.c = MULADD_IEEE(R1.c, R1.c, R1.x)
        alu.push_back(alu_w0(1, c, 1, c, c == 3));
        alu.push_back(alu_op3_w1(0x14, 1, 3, c));
    }
    uint32_t vs_regs[52]{};
    vs_regs[16] = 1;
    auto code = alu_clause_vs(alu, 4);
    gx2::VsTranslateInput in{};
    in.code = code.data();
    in.size = static_cast<uint32_t>(code.size());
    in.regs = vs_regs;
    in.reg_count = 52;
    in.register_draw = true;
    struct Decorations {
        bool invariant_position = false, fmul = false, fadd = false;
    };
    const auto scan = [](const std::vector<uint32_t> &spirv) {
        std::vector<spv::Op> result_op(spirv[3]);
        std::vector<bool> no_contraction(spirv[3]);
        std::map<uint32_t, bool> position, invariant;
        for_each_inst(spirv, [&](spv::Op op, const uint32_t *inst) {
            if (op == spv::Op::OpDecorate && inst[2] == static_cast<uint32_t>(spv::Decoration::NoContraction))
                no_contraction[inst[1]] = true;
            if (op == spv::Op::OpMemberDecorate && inst[2] == 0) {
                if (inst[3] == static_cast<uint32_t>(spv::Decoration::BuiltIn) &&
                    inst[4] == static_cast<uint32_t>(spv::BuiltIn::Position))
                    position[inst[1]] = true;
                if (inst[3] == static_cast<uint32_t>(spv::Decoration::Invariant)) invariant[inst[1]] = true;
            }
            if (op == spv::Op::OpFMul || op == spv::Op::OpFAdd) result_op[inst[2]] = op;
        });
        Decorations d;
        for (const auto &[block, _] : position) d.invariant_position |= invariant.contains(block);
        for (uint32_t id = 0; id < spirv[3]; ++id) {
            d.fmul |= no_contraction[id] && result_op[id] == spv::Op::OpFMul;
            d.fadd |= no_contraction[id] && result_op[id] == spv::Op::OpFAdd;
        }
        return d;
    };
    for (auto emitter : {gx2::abi::SpirvEmitter::Direct, gx2::abi::SpirvEmitter::Shaderc}) {
        gx2::abi::StageCompileOptions options{};
        options.emitter = emitter;
        auto vs = gx2::translate_vs(in, options);
        assert(vs.error.empty());
        run_spirv_val(vs.spirv, "vertex_depth_invariance");
        const auto d = scan(vs.spirv);
        assert(d.invariant_position && d.fmul && d.fadd);
    }
}

// Check every Direct Dref uses the optional clamp without rounding to a depth code.
std::map<spv::Op, unsigned> count_texture_ops(const std::vector<uint32_t> &spirv) {
    std::map<spv::Op, unsigned> counts;
    const auto from = clamp_floor_sources(spirv);
    for_each_inst(spirv, [&](spv::Op op, const uint32_t *inst) {
        if (op == spv::Op::OpImageSampleDrefImplicitLod || op == spv::Op::OpImageSampleDrefExplicitLod)
            assert(from[inst[5]] == 1);
        ++counts[op];
    });
    return counts;
}

void test_shadow_lod_and_query_ops() {
    using gx2::abi::NumericClass;
    using gx2::abi::ViewAspect;
    using gx2::abi::ViewClass;
    using gx2::abi::ViewDim;
    gx2::abi::ViewClass vc[16]{};
    vc[0] = {ViewDim::D2, NumericClass::Float, ViewAspect::Depth, false};
    vc[1] = {ViewDim::D2Array, NumericClass::Float, ViewAspect::Depth, false};
    vc[2] = {ViewDim::Cube, NumericClass::Float, ViewAspect::Depth, false};
    vc[3] = {ViewDim::CubeArray, NumericClass::Float, ViewAspect::Depth, false};
    vc[4] = {ViewDim::D2, NumericClass::Float, ViewAspect::Color, false};
    vc[5] = {ViewDim::D2Array, NumericClass::UInt, ViewAspect::Color, false};
    vc[6] = {ViewDim::CubeArray, NumericClass::Float, ViewAspect::Color, false};
    struct Op {
        uint32_t op, unit;
    };
    auto program = [](std::span<const Op> ops, bool vertex) {
        // Clauses of at most eight instructions.
        ProgramBuilder pb;
        const size_t clauses = (ops.size() + 7) / 8;
        for (size_t c = 0; c < clauses; ++c) pb.add_cf(0, 0);
        pb.add_cf(cf_export_lo(vertex ? 60 : 0, vertex ? 1 : 0, 1), cf_export_hi(true, 0, 1, 2, 3));
        for (size_t c = 0; c < clauses; ++c) {
            std::vector<uint32_t> tex;
            const size_t first = c * 8, count = std::min<size_t>(8, ops.size() - first);
            for (size_t n = first; n < first + count; ++n)
                push_tex_sample(tex, ops[n].op, ops[n].unit + (vertex ? 160 : 0), ops[n].unit, 0, uint32_t(n + 1));
            pb.words[2 * c] = pb.append_qwords(tex);
            pb.words[2 * c + 1] = cf_tex(uint32_t(count));
        }
        return pb.bytes();
    };
    uint32_t regs[52]{};
    auto translate = [&](std::span<const Op> ops, bool vertex, gx2::abi::SpirvEmitter emitter) {
        auto code = program(ops, vertex);
        gx2::abi::StageCompileOptions options{};
        options.emitter = emitter;
        if (vertex) {
            gx2::VsTranslateInput in{};
            in.code = code.data();
            in.size = uint32_t(code.size());
            in.regs = regs;
            in.reg_count = 52;
            in.texture_classes = vc;
            auto vs = gx2::translate_vs(in, options);
            return std::pair{vs.error, vs.spirv};
        }
        gx2::PsTranslateInput in{};
        in.code = code.data();
        in.size = uint32_t(code.size());
        in.regs = regs;
        in.reg_count = 41;
        in.texture_classes = vc;
        in.register_draw = true;
        auto ps = gx2::translate_ps(in, options);
        return std::pair{ps.error, ps.spirv};
    };
    const Op pixel_ops[] = {
        {0x18, 2}, {0x1B, 2}, {0x1F, 2}, {0x18, 3}, {0x1B, 3}, {0x1C, 1}, {0x1F, 1}, {0x19, 0}, {0x1A, 0},
        {0x1D, 0}, {0x1E, 0}, {0x06, 4}, {0x06, 5}, {0x06, 6}, {0x15, 4}, {0x16, 4}, {0x17, 4},
    };
    const Op vertex_ops[] = {{0x18, 0}, {0x18, 1}, {0x18, 2}, {0x18, 3}, {0x1A, 0}, {0x1C, 1}, {0x06, 4}};
    const Op shadow[] = {{0x1B, 0}};
    auto code = program(shadow, false);
    gx2::PsTranslateInput in{};
    in.code = code.data();
    in.size = uint32_t(code.size());
    in.regs = regs;
    in.reg_count = 41;
    in.texture_classes = vc;
    in.register_draw = true;
    auto general = gx2::translate_ps_glsl(in);
    vc[0].unorm_shadow_rrrr = true;
    auto native = gx2::translate_ps_glsl(in);
    vc[0].unorm_shadow_rrrr = false;
    assert(general.error.empty() && native.error.empty());
    assert(general.glsl.find("compare_level_vk(") != std::string::npos);
    assert(native.glsl.find("compare_level_vk(") == std::string::npos);
    assert(native.glsl.find("c.w = clamp(c.w, 0.0, 1.0)") != std::string::npos);
    assert(native.glsl.find("uvec4 s = tr.map") == std::string::npos);
    for (auto emitter : {gx2::abi::SpirvEmitter::Direct, gx2::abi::SpirvEmitter::Shaderc}) {
        gx2::abi::StageCompileOptions options{};
        options.emitter = emitter;
        if (emitter == gx2::abi::SpirvEmitter::Direct) {
            options.omit_soft_border = true;
            options.texture_binding = gx2::abi::TextureBinding::PackedSlots;
        }
        assert(gx2::make_stage_module_digest(general, options) != gx2::make_stage_module_digest(native, options));
        gx2::compile_stage(general, options);
        gx2::compile_stage(native, options);
        assert(general.error.empty() && native.error.empty());
        assert(native.spirv.size() < general.spirv.size());
        run_spirv_val(native.spirv, "native_shadow");
    }
    for (auto emitter : {gx2::abi::SpirvEmitter::Direct, gx2::abi::SpirvEmitter::Shaderc}) {
        const bool direct = emitter == gx2::abi::SpirvEmitter::Direct;
        auto [ps_error, ps_spirv] = translate(pixel_ops, false, emitter);
        if (!ps_error.empty()) std::fprintf(stderr, "shadow/lod ps: %s\n", ps_error.c_str());
        assert(ps_error.empty());
        run_spirv_val(ps_spirv, direct ? "shadow_lod_ps_direct" : "shadow_lod_ps_shaderc");
        auto [vs_error, vs_spirv] = translate(vertex_ops, true, emitter);
        if (!vs_error.empty()) std::fprintf(stderr, "shadow/lod vs: %s\n", vs_error.c_str());
        assert(vs_error.empty());
        run_spirv_val(vs_spirv, direct ? "shadow_lod_vs_direct" : "shadow_lod_vs_shaderc");
        if (direct) {
            auto ps_ops = count_texture_ops(ps_spirv);
            assert(ps_ops[spv::Op::OpImageSampleDrefImplicitLod] == 3);
            assert(ps_ops[spv::Op::OpImageSampleDrefExplicitLod] == 8);
            // Cube queries use the sampler. Planar queries measure the two gradients.
            assert(ps_ops[spv::Op::OpImageQueryLod] >= 1);
            assert(ps_ops[spv::Op::OpDPdxFine] >= 2 && ps_ops[spv::Op::OpDPdyFine] >= 2);
            // Vertex compares use an explicit LOD, and GET_LOD has no derivatives to query.
            auto vs_ops = count_texture_ops(vs_spirv);
            assert(vs_ops[spv::Op::OpImageSampleDrefImplicitLod] == 0);
            assert(vs_ops[spv::Op::OpImageSampleDrefExplicitLod] == 6);
            assert(vs_ops[spv::Op::OpImageQueryLod] == 0);
        }
        // An LOD or bias for a compare needs src.z, which arrays and cubes use for coordinates.
        struct Reject {
            Op op;
            bool vertex;
            const char *error;
        };
        const Reject rejects[] = {
            {{0x19, 1}, false, "shadow sampler dimension or stage"},
            {{0x1A, 2}, false, "shadow sampler dimension or stage"},
            {{0x1C, 2}, false, "gradients for cube or multisample texture"},
            {{0x16, 6}, false, "gradients for cube or multisample texture"},
        };
        for (const auto &r : rejects) {
            auto error = translate(std::span(&r.op, 1), r.vertex, emitter).first;
            assert(error.find(r.error) != std::string::npos);
        }
    }
    std::puts("gx2_shader_abi_test: compare LOD/gradient, GET_LOD, cube and vertex shadow ops passed");
}

// Latte TEX offsets are in half texels; odd ones shift the coordinates instead of being dropped.
void test_half_texel_offsets() {
    using gx2::abi::NumericClass;
    using gx2::abi::ViewAspect;
    using gx2::abi::ViewDim;
    gx2::abi::ViewClass vc[16]{};
    vc[0] = {ViewDim::D2, NumericClass::Float, ViewAspect::Color, false};
    vc[1] = {ViewDim::D2, NumericClass::Float, ViewAspect::Depth, false};
    vc[2] = {ViewDim::D3, NumericClass::Float, ViewAspect::Color, false};
    vc[3] = {ViewDim::Cube, NumericClass::Float, ViewAspect::Color, false};
    struct Op {
        uint32_t op, unit;
        int x, y, z;
        bool normalized;
    };
    auto offset = [](int v) { return uint32_t(v) & 31u; };
    auto translate = [&](std::span<const Op> ops, bool with_offsets, gx2::abi::SpirvEmitter emitter,
                         bool minor = false) {
        ProgramBuilder pb;
        pb.add_cf(0, 0);
        pb.add_cf(cf_export_lo(0, 0, 1), cf_export_hi(true, 0, 1, 2, 3));
        std::vector<uint32_t> tex;
        for (size_t n = 0; n < ops.size(); ++n) {
            push_tex_sample(tex, ops[n].op, ops[n].unit, ops[n].unit, 0, uint32_t(n + 1), ops[n].normalized);
            if (with_offsets) tex[n * 4 + 2] |= offset(ops[n].x) | offset(ops[n].y) << 5 | offset(ops[n].z) << 10;
        }
        pb.words[0] = pb.append_qwords(tex);
        pb.words[1] = cf_tex(uint32_t(ops.size()));
        auto code = pb.bytes();
        uint32_t regs[41]{};
        gx2::abi::StageCompileOptions options{};
        options.emitter = emitter;
        options.minor_axis = minor;
        gx2::PsTranslateInput in{};
        in.code = code.data();
        in.size = uint32_t(code.size());
        in.regs = regs;
        in.reg_count = 41;
        in.texture_classes = vc;
        in.register_draw = true;
        return gx2::translate_ps(in, options);
    };
    auto approximated = [](const gx2::TranslatedPs &ps) {
        return std::find(ps.unsupported.begin(), ps.unsupported.end(), "PS cube TEX offset") != ps.unsupported.end();
    };
    auto has_float = [](const std::vector<uint32_t> &spirv, float value) {
        bool found = false;
        for_each_inst(spirv, [&](spv::Op op, const uint32_t *inst) {
            found = op == spv::Op::OpConstant && (inst[0] >> 16) == 4 && inst[3] == std::bit_cast<uint32_t>(value);
            return !found;
        });
        return found;
    };
    const Op ops[] = {
        {0x10, 0, 1, -1, 0, true},  // SAMPLE, +0.5 / -0.5 texel
        {0x18, 1, 1, 1, 0, true},   // SAMPLE_C, the PCF tap case
        {0x11, 2, 0, 0, -1, true},  // SAMPLE_L on a 3D texture, -0.5 texel in z
        {0x10, 0, -1, 0, 0, false}, // unnormalized SAMPLE
        {0x10, 0, 2, -2, 0, true},  // whole texels keep the constant offset
    };
    for (auto emitter : {gx2::abi::SpirvEmitter::Direct, gx2::abi::SpirvEmitter::Shaderc}) {
        const bool direct = emitter == gx2::abi::SpirvEmitter::Direct;
        auto ps = translate(ops, true, emitter);
        if (!ps.error.empty()) std::fprintf(stderr, "half texel offsets: %s\n", ps.error.c_str());
        assert(ps.error.empty() && !approximated(ps));
        run_spirv_val(ps.spirv, direct ? "half_texel_offset_direct" : "half_texel_offset_shaderc");
        auto minor = translate(ops, true, emitter, true);
        assert(minor.error.empty() && minor.reflection.textures == ps.reflection.textures);
        run_spirv_val(minor.spirv, direct ? "minor_axis_direct" : "minor_axis_shaderc");
        // The three textures with odd offsets ask for the sampler LOD limits in their records.
        assert(std::count_if(ps.reflection.textures.begin(), ps.reflection.textures.end(),
                             [](const auto &t) { return t.half_offset; }) == 3);
        const Op volume[] = {{0x11, 2}, {0x15, 2}, {0x13, 2}, {0x06, 2}};
        const auto mixed = translate(volume, false, emitter);
        assert(mixed.error.empty());
        run_spirv_val(mixed.spirv, direct ? "volume_lod_direct" : "volume_lod_shaderc");
        const auto &uses = mixed.reflection.textures;
        assert(uses.size() == 2 && uses[0].explicit_volume_lod && !uses[0].lod_query);
        assert(!uses[1].explicit_volume_lod && uses[1].lod_query);
        assert(count_texture_ops(mixed.spirv)[spv::Op::OpImageSampleExplicitLod] == 3);
        if (direct) {
            auto base = translate(ops, false, emitter);
            assert(base.error.empty());
            // SAMPLE_L already needs the level size for independent volume filtering.
            auto with = count_texture_ops(ps.spirv), without = count_texture_ops(base.spirv);
            auto flagged = count_texture_ops(minor.spirv);
            assert(with[spv::Op::OpDPdxFine] == 0 && flagged[spv::Op::OpDPdxFine] == 4);
            assert(flagged[spv::Op::OpImageSampleExplicitLod] == with[spv::Op::OpImageSampleExplicitLod] + 3);
            assert(flagged[spv::Op::OpImageSampleDrefExplicitLod] == with[spv::Op::OpImageSampleDrefExplicitLod] + 1);
            assert(with[spv::Op::OpImageQuerySizeLod] == without[spv::Op::OpImageQuerySizeLod] + 3);
            assert(with[spv::Op::OpImageQueryLevels] == without[spv::Op::OpImageQueryLevels] + 3);
            assert(with[spv::Op::OpImageQueryLod] == without[spv::Op::OpImageQueryLod] + 3);
            assert(with[spv::Op::OpFAdd] >= without[spv::Op::OpFAdd] + 7);
            assert(has_float(ps.spirv, 0.5f) && has_float(ps.spirv, -0.5f));
        } else {
            assert(ps.glsl.find("c.xy += vec2(0.5, -0.5) / vec2(textureSize(") != std::string::npos);
            assert(ps.glsl.find("c.xy += vec2(0.5, 0.5) / vec2(textureSize(") != std::string::npos);
            assert(ps.glsl.find("c.z += -0.5 / float(textureSize(") != std::string::npos);
            assert(ps.glsl.find("c.xy += vec2(-0.5, 0.0) / vec2(textureSize(") != std::string::npos);
            assert(ps.glsl.find("uint lod_lim = tr.map.y >> 8u;") != std::string::npos);
            assert(ps.glsl.find("minorAxis ? minorBiased :\n#endif\ntextureQueryLod(") != std::string::npos);
            assert(ps.glsl.find("clamp(volumeLod + float(int(tr.map.w) >> 20) / 64.0, lod_lo,") != std::string::npos);
            assert(ps.glsl.find("ivec2(1,-1)") != std::string::npos);
        }
        // Cube offsets are still approximated.
        const Op cube[] = {{0x10, 3, 1, 0, 0, true}};
        assert(approximated(translate(cube, true, emitter)));
    }
    std::puts("gx2_shader_abi_test: half texel TEX offsets passed");
}

// The module's declarations and the functions whose names start with one of `names`.
std::vector<uint32_t> functions_named(const std::vector<uint32_t> &spirv,
                                      std::initializer_list<std::string_view> names) {
    std::map<uint32_t, std::string> name_of;
    for_each_inst(spirv, [&](spv::Op op, const uint32_t *inst) {
        if (op == spv::Op::OpName) name_of[inst[1]] = reinterpret_cast<const char *>(inst + 2);
    });
    std::vector<uint32_t> out(spirv.begin(), spirv.begin() + 5);
    bool keep = true;
    for_each_inst(spirv, [&](spv::Op op, const uint32_t *inst) {
        if (op == spv::Op::OpFunction) {
            const std::string &name = name_of[inst[2]];
            keep = std::any_of(names.begin(), names.end(), [&](std::string_view n) { return name.starts_with(n); });
        }
        if (keep) out.insert(out.end(), inst, inst + (inst[0] >> 16));
    });
    return out;
}

// The software border rounds uv * size before it adds the texel offset, so no FAdd of its texel positions
// reads a contractable FMul.
void test_border_position_contraction() {
    gx2::abi::ViewClass vc[16]{};
    vc[0] = {gx2::abi::ViewDim::D2, gx2::abi::NumericClass::Float, gx2::abi::ViewAspect::Color, false};
    for (auto emitter : {gx2::abi::SpirvEmitter::Direct, gx2::abi::SpirvEmitter::Shaderc}) {
        ProgramBuilder pb;
        pb.add_cf(0, 0);
        pb.add_cf(cf_export_lo(0, 0, 1), cf_export_hi(true, 0, 1, 2, 3));
        std::vector<uint32_t> tex;
        push_tex_sample(tex, 0x10, 0, 0, 0, 1, true);
        tex[2] |= 2u | (uint32_t(-2) & 31u) << 5;
        pb.words[0] = pb.append_qwords(tex);
        pb.words[1] = cf_tex(1);
        auto code = pb.bytes();
        uint32_t regs[41]{};
        gx2::abi::StageCompileOptions options{};
        options.emitter = emitter;
        gx2::PsTranslateInput in{};
        in.code = code.data();
        in.size = uint32_t(code.size());
        in.regs = regs;
        in.reg_count = 41;
        in.texture_classes = vc;
        in.register_draw = true;
        const auto ps = gx2::translate_ps(in, options);
        assert(ps.error.empty());
        const auto border = functions_named(ps.spirv, {"border_coord", "border_level_vk"});
        assert(border.size() > ps.spirv.size() / 8 && !SpvValues(border).add_of_product(false));
    }
    std::puts("gx2_shader_abi_test: border texel positions passed");
}

// Integer 2D views read their custom border through the software border where the device has no hardware one.
void test_integer_soft_border() {
    using gx2::abi::NumericClass;
    gx2::abi::ViewClass vc[16]{};
    vc[0] = {gx2::abi::ViewDim::D2, NumericClass::UInt, gx2::abi::ViewAspect::Color, false};
    vc[1] = {gx2::abi::ViewDim::D2, NumericClass::SInt, gx2::abi::ViewAspect::Color, false};
    for (auto emitter : {gx2::abi::SpirvEmitter::Direct, gx2::abi::SpirvEmitter::Shaderc}) {
        ProgramBuilder pb;
        pb.add_cf(0, 0);
        pb.add_cf(cf_export_lo(0, 0, 1), cf_export_hi(true, 0, 1, 2, 3));
        std::vector<uint32_t> tex;
        push_tex_sample(tex, 0x10, 0, 0, 0, 1, true);
        push_tex_sample(tex, 0x11, 1, 1, 0, 2, true);
        pb.words[0] = pb.append_qwords(tex);
        pb.words[1] = cf_tex(2);
        auto code = pb.bytes();
        uint32_t regs[41]{};
        gx2::abi::StageCompileOptions options{};
        options.emitter = emitter;
        gx2::PsTranslateInput in{};
        in.code = code.data();
        in.size = uint32_t(code.size());
        in.regs = regs;
        in.reg_count = 41;
        in.texture_classes = vc;
        in.register_draw = true;
        const auto ps = gx2::translate_ps(in, options);
        assert(ps.error.empty());
        const bool direct = emitter == gx2::abi::SpirvEmitter::Direct;
        run_spirv_val(ps.spirv, direct ? "integer_soft_border_direct" : "integer_soft_border_shaderc");
        for (const char *name : {"border_level_vk_U", "border_level_vk_S"})
            assert(!direct || functions_named(ps.spirv, {name}).size() > functions_named(ps.spirv, {}).size());
        for (const char *call :
             {"t = border_point_vk_U(tr.image_slot, c.xy,", "t = border_point_vk_S(tr.image_slot, c.xy,"})
            assert(direct || ps.glsl.find(call) != std::string::npos);
    }
    std::puts("gx2_shader_abi_test: integer soft borders passed");
}

// GATHER4 reads its mode from the texture record: a view component, or the tap average for float views.
void test_gather4_modes() {
    using gx2::abi::NumericClass;
    using gx2::abi::ViewAspect;
    using gx2::abi::ViewDim;
    gx2::abi::ViewClass vc[16]{};
    vc[0] = {ViewDim::D2, NumericClass::Float, ViewAspect::Color, false};
    vc[1] = {ViewDim::D2, NumericClass::UInt, ViewAspect::Color, false};
    vc[2] = {ViewDim::D2, NumericClass::Float, ViewAspect::Color, false};
    ProgramBuilder pb;
    pb.add_cf(0, 0);
    pb.add_cf(cf_export_lo(0, 0, 1), cf_export_hi(true, 0, 1, 2, 3));
    std::vector<uint32_t> tex;
    push_tex_sample(tex, 0x0F, 0, 0, 0, 1);
    push_tex_sample(tex, 0x0F, 1, 1, 0, 2);
    push_tex_sample(tex, 0x10, 2, 2, 0, 3);
    push_tex_sample(tex, 0x10, 0, 0, 0, 4);
    pb.words[0] = pb.append_qwords(tex);
    pb.words[1] = cf_tex(4);
    auto code = pb.bytes();
    uint32_t regs[41]{};
    for (auto emitter : {gx2::abi::SpirvEmitter::Direct, gx2::abi::SpirvEmitter::Shaderc}) {
        const bool direct = emitter == gx2::abi::SpirvEmitter::Direct;
        gx2::abi::StageCompileOptions options{};
        options.emitter = emitter;
        gx2::PsTranslateInput in{};
        in.code = code.data();
        in.size = uint32_t(code.size());
        in.regs = regs;
        in.reg_count = 41;
        in.texture_classes = vc;
        in.register_draw = true;
        auto ps = gx2::translate_ps(in, options);
        if (!ps.error.empty()) std::fprintf(stderr, "gather4 modes: %s\n", ps.error.c_str());
        assert(ps.error.empty());
        const auto &uses = ps.reflection.textures;
        assert(uses.size() == 4 && uses[0].gather && uses[1].gather && !uses[2].gather && !uses[3].gather);
        assert(uses[0].texture_unit == uses[3].texture_unit && uses[0].record_index != uses[3].record_index);
        run_spirv_val(ps.spirv, direct ? "gather4_modes_direct" : "gather4_modes_shaderc");
        if (direct) {
            // Each gather picks one of four components; only the float one can average or filter all four, and
            // only it has a software border helper, which averages its own four taps. Both pick the nearest tap.
            auto ops = count_texture_ops(ps.spirv);
            assert(ops[spv::Op::OpSwitch] == 2 && ops[spv::Op::OpImageGather] == 24 && ops[spv::Op::OpDot] == 8);
        } else {
            assert(ps.glsl.find("case 4u: tg = vec4(dot(") != std::string::npos);
            assert(ps.glsl.find("case 4u:") == ps.glsl.rfind("case 4u:"));
            assert(ps.glsl.find(", 0).zxyw; break;") != std::string::npos);
            const auto border_call = ps.glsl.find("t = border_gather_vk(tr.image_slot, c.xy, ivec2(0), tr.map.x >> 8");
            assert(border_call != std::string::npos && border_call == ps.glsl.rfind("t = border_gather_vk("));
        }
    }
    std::puts("gx2_shader_abi_test: GATHER4 modes passed");
}

void test_view_class_keys() {
    using namespace gx2::abi;
    std::array<bool, 2048> seen{};
    for (auto dim : {ViewDim::D2, ViewDim::D2Array, ViewDim::Cube, ViewDim::D3, ViewDim::CubeArray})
        for (auto numeric : {NumericClass::Float, NumericClass::SInt, NumericClass::UInt})
            for (auto aspect : {ViewAspect::Color, ViewAspect::Depth, ViewAspect::Stencil})
                for (unsigned flags = 0; flags < 16; ++flags) {
                    ViewClass view{
                        dim, numeric, aspect, bool(flags & 1), bool(flags & 2), bool(flags & 4), bool(flags & 8)};
                    if (!view.is_valid()) continue;
                    const auto key = view.pack();
                    assert(key < seen.size() && !seen[key]);
                    seen[key] = true;
                }
}

void test_cube_array_sampling() {
    ProgramBuilder pb;
    pb.add_cf(0, 0);
    pb.add_cf(cf_export_lo(0, 0, 2), cf_export_hi(true, 0, 1, 2, 3));
    std::vector<uint32_t> tex;
    push_tex_sample(tex, 0x0E, 1, 0, 127, 0);
    tex[2] = (tex[2] & ~(7u << 20)) | (1u << 20);
    push_tex_sample(tex, 0x13, 1, 0, 0, 2);
    push_tex_sample(tex, 0x04, 1, 0, 0, 3);
    pb.words[0] = pb.append_qwords(tex);
    pb.words[1] = cf_tex(3);
    auto code = pb.bytes();
    uint32_t regs[52]{};
    gx2::abi::ViewClass vc[16]{};
    vc[1].dim = gx2::abi::ViewDim::CubeArray;
    assert(vc[1].is_valid() && vc[1].pack() != gx2::abi::ViewClass{}.pack());
    gx2::PsTranslateInput in{};
    in.code = code.data();
    in.size = static_cast<uint32_t>(code.size());
    in.regs = regs;
    in.reg_count = 41;
    in.texture_classes = vc;
    for (auto emitter : {gx2::abi::SpirvEmitter::Direct, gx2::abi::SpirvEmitter::Shaderc}) {
        gx2::abi::StageCompileOptions options{};
        options.emitter = emitter;
        for (auto numeric :
             {gx2::abi::NumericClass::Float, gx2::abi::NumericClass::SInt, gx2::abi::NumericClass::UInt}) {
            vc[1].numeric = numeric;
            auto ps = gx2::translate_ps(in, options);
            if (!ps.error.empty()) std::fprintf(stderr, "cube array: %s\n", ps.error.c_str());
            assert(ps.error.empty() && ps.unsupported.empty());
            assert(ps.reflection.textures.size() == 2);
            assert(ps.reflection.textures[0].view_class == vc[1]);
            run_spirv_val(ps.spirv, "cube_array_sampling");
        }
    }
    for (uint32_t n = 0; n < 3; ++n) tex[n * 4] = (tex[n * 4] & ~0xFF00u) | (161u << 8);
    pb.words.resize(4);
    pb.words[2] = cf_export_lo(60, 1, 2);
    pb.words[0] = pb.append_qwords(tex);
    code = pb.bytes();
    gx2::VsTranslateInput vin{};
    vin.code = code.data();
    vin.size = static_cast<uint32_t>(code.size());
    vin.regs = regs;
    vin.texture_classes = vc;
    uint32_t dims[16]{};
    dims[1] = gx2::kSamplerCubeArray;
    vin.sampler_dims = dims;
    for (auto emitter : {gx2::abi::SpirvEmitter::Direct, gx2::abi::SpirvEmitter::Shaderc}) {
        gx2::abi::StageCompileOptions options{};
        options.emitter = emitter;
        for (bool typed : {true, false}) {
            vin.texture_classes = typed ? vc : nullptr;
            auto vs = gx2::translate_vs(vin, options);
            assert(vs.error.empty() && vs.unsupported.empty());
            run_spirv_val(vs.spirv, "cube_array_vertex_sampling");
        }
    }
}

void test_msaa_depth_fetch_sample_zero() {
    ProgramBuilder pb;
    pb.add_cf(0, 0);
    pb.add_cf(cf_export_lo(0, 0, 1), cf_export_hi(false, 0, 1, 2, 3));
    pb.add_cf(cf_export_lo(1, 0, 2), cf_export_hi(true, 0, 1, 2, 3));

    std::vector<uint32_t> tex;
    push_tex_sample(tex, 0x03, 0, 0, 0, 1); // MSAA D2Array depth LD
    push_tex_sample(tex, 0x03, 1, 0, 0, 2); // MSAA D2 color LD
    uint32_t tq = pb.append_qwords(tex);
    pb.words[0] = tq;
    pb.words[1] = cf_tex(2, false);

    uint32_t ps_regs[41]{};
    gx2::abi::ViewClass vc[16]{};
    vc[0] = {gx2::abi::ViewDim::D2Array, gx2::abi::NumericClass::Float, gx2::abi::ViewAspect::Depth, true};
    vc[1] = {gx2::abi::ViewDim::D2, gx2::abi::NumericClass::Float, gx2::abi::ViewAspect::Color, true};
    gx2::abi::NumericClass color_classes[8]{};

    auto code = pb.bytes();
    gx2::PsTranslateInput in{};
    in.code = code.data();
    in.size = static_cast<uint32_t>(code.size());
    in.regs = ps_regs;
    in.reg_count = 41;
    in.texture_classes = vc;
    in.color_output_classes = color_classes;
    in.register_draw = true;

    auto ps = gx2::translate_ps_glsl(in);
    assert(ps.error.empty());
    std::vector<std::string> fetches;
    for (size_t pos = ps.glsl.find("texelFetch("); pos != std::string::npos; pos = ps.glsl.find("texelFetch(", pos + 1))
        fetches.push_back(ps.glsl.substr(pos, ps.glsl.find(';', pos) - pos));
    assert(fetches.size() == 2);
    auto contains = [](const std::string &s, const char *part) { return s.find(part) != std::string::npos; };
    assert(contains(fetches[0], "c.z), 0)") && !contains(fetches[0], "c.w"));
    assert(contains(fetches[1], "c.w)"));
    gx2::compile_stage(ps);
    assert(ps.error.empty());
    run_spirv_val(ps.spirv, "msaa_depth_fetch_ps");
    std::puts("gx2_shader_abi_test: MSAA depth fetch reads sample 0, color keeps the guest sample");
}

void test_msaa_color_filtered_use() {
    ProgramBuilder pb;
    pb.add_cf(0, 0);
    pb.add_cf(cf_export_lo(0, 0, 1), cf_export_hi(false, 0, 1, 2, 3));
    pb.add_cf(cf_export_lo(1, 0, 2), cf_export_hi(true, 0, 1, 2, 3));

    std::vector<uint32_t> tex;
    push_tex_sample(tex, 0x03, 0, 0, 0, 1); // sample-indexed LD keeps the multisample view
    push_tex_sample(tex, 0x10, 0, 0, 0, 2); // filtered SAMPLE on the same unit
    uint32_t tq = pb.append_qwords(tex);
    pb.words[0] = tq;
    pb.words[1] = cf_tex(2, false);

    uint32_t ps_regs[41]{};
    gx2::abi::ViewClass vc[16]{};
    vc[0] = {gx2::abi::ViewDim::D2, gx2::abi::NumericClass::Float, gx2::abi::ViewAspect::Color, true};
    gx2::abi::NumericClass color_classes[8]{};

    auto code = pb.bytes();
    gx2::PsTranslateInput in{};
    in.code = code.data();
    in.size = static_cast<uint32_t>(code.size());
    in.regs = ps_regs;
    in.reg_count = 41;
    in.texture_classes = vc;
    in.color_output_classes = color_classes;
    in.register_draw = true;

    auto ps = gx2::translate_ps(in);
    assert(ps.error.empty());
    run_spirv_val(ps.spirv, "msaa_color_filtered_ps");
    assert(ps.reflection.textures.size() == 2u);
    const auto &fetch = ps.reflection.textures[0];
    const auto &filtered = ps.reflection.textures[1];
    assert(fetch.texture_unit == 0u && fetch.samplerless() && fetch.view_class.msaa);
    assert(filtered.texture_unit == 0u && !filtered.samplerless() && !filtered.view_class.msaa);
    assert(filtered.view_class.dim == gx2::abi::ViewDim::D2);
    std::string diag;
    assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(ps.spirv), diag, nullptr, &ps.reflection));
    std::puts("gx2_shader_abi_test: filtered MSAA color use reflects a single-sample view");
}

// Appends a four word fetch from the ring buffer, `word_off` words into the element.
void ring_fetch(std::vector<uint32_t> &q, uint32_t src_gpr, uint32_t src_chan, uint32_t dst_gpr,
                uint32_t word_off = 0) {
    uint32_t w0 = (159u << 8) | (2u << 5) | (src_gpr << 16) | (src_chan << 24);
    uint32_t w1 = dst_gpr | (0x688u << 9) | (0x23u << 22);
    uint32_t w2 = word_off * 4u;
    q.push_back(w0);
    q.push_back(w1);
    q.push_back(w2);
    q.push_back(0u);
}

void test_stream_capture_plan_and_reflection() {
    // 1. Overflow and capacity planning semantics matching gx2_gpu.cpp.
    {
        std::array<uint32_t, 4> sizes{64u, 32u, 0u, 0u}; // 16 dwords, 8 dwords
        std::array<uint32_t, 4> strides{4u, 2u, 0u, 0u};
        std::array<uint32_t, 4> written{4u, 0u, 0u,
                                        0u}; // stream 0 has 12 dwords = 3 verts left; stream 1 has 4 verts left
        auto p = gx2::plan_stream_capture(0x3u, 6u, 3u, sizes, strides, written);
        assert(p.primitives_needed == 2u);
        assert(p.vertex_count == 3u); // Clamped by stream 0 remaining capacity (3 verts)
        assert(p.primitives_written == 1u);
        assert(p.active_mask == 0x3u);
        assert(p.start[0] == 0u && p.start[1] == 12u);
        assert(p.total_capture_words == 18u);

        // Partial primitive clamping: 5 vertices fits in buffer, per_primitive=3 -> clamped to 3.
        std::array<uint32_t, 4> sizes2{80u, 0u, 0u, 0u}; // 20 dwords = 5 verts at stride 4
        std::array<uint32_t, 4> written2{0u, 0u, 0u, 0u};
        auto p2 = gx2::plan_stream_capture(0x1u, 6u, 3u, sizes2, strides, written2);
        assert(p2.primitives_needed == 2u);
        assert(p2.vertex_count == 3u);
        assert(p2.primitives_written == 1u);

        // Full buffer overflow: written >= capacity -> 0 vertices, primitives_needed still counted.
        std::array<uint32_t, 4> written_full{64u, 0u, 0u, 0u};
        auto p3 = gx2::plan_stream_capture(0x1u, 6u, 3u, sizes2, strides, written_full);
        assert(p3.primitives_needed == 2u);
        assert(p3.vertex_count == 0u);
        assert(p3.primitives_written == 0u);
        assert(p3.total_capture_words == 0u);

        // Host-only slot ignores already_written_words for capacity calculation.
        std::array<uint32_t, 4> gs_sizes{192u, 48u, 0u, 0u}; // 48 dwords, 12 dwords
        std::array<uint32_t, 4> gs_strides{12u, 3u, 0u, 0u};
        std::array<uint32_t, 4> gs_written{0u, 48u, 0u, 0u};
        auto p_gs = gx2::plan_stream_capture(0x3u, 4u, 1u, gs_sizes, gs_strides, gs_written, 0x2u);
        assert(p_gs.vertex_count == 4u);
        assert(p_gs.start[0] == 0u && p_gs.start[1] == 48u);
        assert(p_gs.total_capture_words == 60u);
    }

    // 2. StreamCaptureKernel metadata for ES, GS, Copy, and deferred compile_stage.
    // Export shader: CALL_FS, MEM_RING (slot 0), EXPORT_DONE POS.
    ProgramBuilder es_pb;
    es_pb.add_cf(0, cf_call_fs());
    es_pb.add_cf((3u << 30) | (1u << 15), (0x26u << 23) | (1u << 21) | 0xFFFFu); // MEM_RING R1.xyzw + eop
    uint32_t es_regs[52]{};
    es_regs[16] = 1;
    es_regs[17] = 5;
    auto es_code = es_pb.bytes();
    gx2::VsTranslateInput es_in{};
    es_in.code = es_code.data();
    es_in.size = static_cast<uint32_t>(es_code.size());
    es_in.regs = es_regs;
    es_in.reg_count = 52;
    es_in.ring_stage = gx2::RingStage::Export;
    auto es_k = gx2::translate_stream_capture_glsl(es_in);
    assert(es_k.recipe.error.empty() && es_k.recipe.spirv.empty());
    assert(es_k.recipe.active_stream_mask == 1u);
    assert(es_k.caps.stream_mask == 1u);
    assert((es_k.attribute_semantics == std::vector<uint32_t>{5u}));
    gx2::compile_stage(es_k);
    assert(es_k.recipe.error.empty() && !es_k.recipe.spirv.empty());
    run_spirv_val(es_k.recipe.spirv, "es_stream_capture");
    std::string diag;
    assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(es_k.recipe.spirv), diag, nullptr, nullptr,
                                      &es_k.recipe));

    // Geometry shader: VTX_FETCH unit 159 + TEX + MEM_RING + EMIT_VERTEX + CUT_VERTEX.
    // Deliberately leave regs[16] = 2 to verify Geometry forces attribute_semantics empty.
    ProgramBuilder gs_pb;
    gs_pb.add_cf(0, 0);                                             // PC 0: VTX_FETCH unit 159
    gs_pb.add_cf(0, 0);                                             // PC 1: TEX sample unit 0
    gs_pb.add_cf((3u << 30) | (2u << 15), (0x26u << 23) | 0xFFFFu); // PC 2: MEM_RING R2.xyzw
    gs_pb.add_cf(0, (0x16u << 23));                                 // PC 3: EMIT_CUT_VERTEX
    gs_pb.add_cf(0, (0x17u << 23) | (1u << 21));                    // PC 4: CUT_VERTEX + eop
    std::vector<uint32_t> gs_fetch;
    ring_fetch(gs_fetch, 0, 0, 2);
    uint32_t gfq = gs_pb.append_qwords(gs_fetch);
    gs_pb.words[0] = gfq;
    gs_pb.words[1] = 2u << 23; // VTX_FETCH clause
    std::vector<uint32_t> gs_tex;
    push_tex_sample(gs_tex, 0x10, 0, 0, 2, 2);
    uint32_t gtq = gs_pb.append_qwords(gs_tex);
    gs_pb.words[2] = gtq;
    gs_pb.words[3] = cf_tex(1);
    uint32_t gs_regs[52]{};
    gs_regs[16] = 2;
    gs_regs[17] = 0;
    gs_regs[18] = 1;
    gx2::abi::ViewClass gs_vc[16]{};
    gs_vc[0] = {gx2::abi::ViewDim::D2, gx2::abi::NumericClass::Float, gx2::abi::ViewAspect::Color, false};
    auto gs_code = gs_pb.bytes();
    gx2::VsTranslateInput gs_in{};
    gs_in.code = gs_code.data();
    gs_in.size = static_cast<uint32_t>(gs_code.size());
    gs_in.regs = gs_regs;
    gs_in.reg_count = 52;
    gs_in.texture_classes = gs_vc;
    gs_in.ring_stage = gx2::RingStage::Geometry;
    auto gs_k = gx2::translate_stream_capture_program(gs_in);
    assert(gs_k.recipe.error.empty());
    run_spirv_val(gs_k.recipe.spirv, "gs_stream_capture");
    assert(gs_k.attribute_semantics.empty());
    assert(gs_k.caps.uses_ring_read);
    assert(gs_k.caps.block_mask == (1u << 15));
    assert(gs_k.caps.block_entries[15] == (1u << 20));
    assert(gs_k.caps.stream_mask == 0x3u);
    assert(gs_k.recipe.uses_bindless_set0 && gs_k.recipe.textures.size() == 1u);
    assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(gs_k.recipe.spirv), diag, nullptr, nullptr,
                                      &gs_k.recipe));

    // Copy shader: both raster VS and stream-out compute kernel.
    ProgramBuilder copy_pb;
    copy_pb.add_cf(0, 0);                                     // PC 0: VTX_FETCH unit 159
    copy_pb.add_cf((1u << 15), (0x20u << 23) | (0x3u << 12)); // PC 1: MEM_STREAM0 R1.xy
    copy_pb.add_cf(cf_export_lo(60, 1, 1), cf_export_hi(false, 0, 1, 2, 3));
    copy_pb.add_cf(cf_export_lo(0, 2, 1), cf_export_hi(true, 0, 1, 2, 3));
    std::vector<uint32_t> copy_fetch;
    ring_fetch(copy_fetch, 0, 0, 1);
    uint32_t cfq = copy_pb.append_qwords(copy_fetch);
    copy_pb.words[0] = cfq;
    copy_pb.words[1] = 2u << 23;
    uint32_t copy_regs[52]{};
    copy_regs[4] = 7u; // PARAM0 semantic = 7
    copy_regs[16] = 2; // Deliberately non-zero; Copy must ignore attribute_semantics
    auto copy_code = copy_pb.bytes();
    gx2::VsTranslateInput copy_in{};
    copy_in.code = copy_code.data();
    copy_in.size = static_cast<uint32_t>(copy_code.size());
    copy_in.regs = copy_regs;
    copy_in.reg_count = 52;
    copy_in.ring_stage = gx2::RingStage::Copy;
    copy_in.copy_stride = 4u;
    copy_in.vertex_id = true;
    auto copy_vs = gx2::translate_vs(copy_in);
    assert(copy_vs.error.empty());
    run_spirv_val(copy_vs.spirv, "copy_vs");
    assert(copy_vs.reflection.attribute_semantics.empty());
    assert(copy_vs.reflection.caps.uses_ring_read);
    assert(!gx2::abi::inline_blocks(copy_vs.reflection.caps).mask);
    assert(copy_vs.reflection.caps.stream_mask == 1u);
    assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(copy_vs.spirv), diag, &copy_vs.reflection));

    auto copy_cs = gx2::translate_stream_capture_program(copy_in);
    assert(copy_cs.recipe.error.empty());
    run_spirv_val(copy_cs.recipe.spirv, "copy_cs");
    assert(copy_cs.attribute_semantics.empty());
    assert(copy_cs.caps.uses_ring_read);
    assert(copy_cs.caps.stream_mask == 1u);
    assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(copy_cs.recipe.spirv), diag, nullptr, nullptr,
                                      &copy_cs.recipe));
    std::puts("gx2_shader_abi_test: StreamCapture plan, reflection, ES/GS/Copy SPIR-V 1.5 passed");
}

void test_stream_capture_and_geometry_execution() {
    VkApplicationInfo app_info{
        VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "gx2_shader_abi_test", 1, "test", 1, VK_API_VERSION_1_3};
    VkInstanceCreateInfo inst_ci{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app_info, 0, nullptr, 0, nullptr};
    VkInstance instance = VK_NULL_HANDLE;
    assert(vkCreateInstance(&inst_ci, nullptr, &instance) == VK_SUCCESS);

    uint32_t pd_count = 0;
    assert(vkEnumeratePhysicalDevices(instance, &pd_count, nullptr) == VK_SUCCESS && pd_count > 0);
    std::vector<VkPhysicalDevice> pds(pd_count);
    assert(vkEnumeratePhysicalDevices(instance, &pd_count, pds.data()) == VK_SUCCESS);

    VkPhysicalDevice phys = VK_NULL_HANDLE;
    uint32_t queue_family = UINT32_MAX;
    VkPhysicalDeviceProperties chosen_props{};
    for (auto pd : pds) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(pd, &props);
        if (props.apiVersion < VK_API_VERSION_1_3) continue;
        VkPhysicalDeviceVulkan13Features vk13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, nullptr};
        VkPhysicalDeviceVulkan12Features vk12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &vk13};
        VkPhysicalDeviceFeatures2 feat2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &vk12, {}};
        vkGetPhysicalDeviceFeatures2(pd, &feat2);
        if (!vk12.bufferDeviceAddress || !vk12.runtimeDescriptorArray || !vk12.descriptorBindingPartiallyBound ||
            !vk13.dynamicRendering)
            continue;
        uint32_t qf_count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &qf_count, nullptr);
        std::vector<VkQueueFamilyProperties> qfs(qf_count);
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &qf_count, qfs.data());
        for (uint32_t i = 0; i < qf_count; ++i) {
            if ((qfs[i].queueFlags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) ==
                (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT)) {
                queue_family = i;
                break;
            }
        }
        if (queue_family == UINT32_MAX) continue;
        phys = pd;
        chosen_props = props;
        break;
    }
    assert(phys != VK_NULL_HANDLE);
    std::printf("gx2_shader_abi_test: executing StreamCapture & ES/GS/Copy fixtures on Vulkan device: %s\n",
                chosen_props.deviceName);

    VkPhysicalDeviceMemoryProperties mem_props{};
    vkGetPhysicalDeviceMemoryProperties(phys, &mem_props);
    float q_prio = 1.0f;
    VkDeviceQueueCreateInfo q_ci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, nullptr, 0, queue_family, 1, &q_prio};
    VkPhysicalDeviceVulkan13Features en13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, nullptr};
    en13.dynamicRendering = VK_TRUE;
    VkPhysicalDeviceVulkan12Features en12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &en13};
    en12.bufferDeviceAddress = VK_TRUE;
    en12.runtimeDescriptorArray = VK_TRUE;
    en12.descriptorBindingPartiallyBound = VK_TRUE;
    VkPhysicalDeviceFeatures enabled_features{};
    VkPhysicalDeviceFeatures available{};
    vkGetPhysicalDeviceFeatures(phys, &available);
    enabled_features.imageCubeArray = available.imageCubeArray;
    VkDeviceCreateInfo dev_ci{
        VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &en12, 0, 1, &q_ci, 0, nullptr, 0, nullptr, nullptr};
    dev_ci.pEnabledFeatures = &enabled_features;
    uint32_t extension_count = 0;
    assert(vkEnumerateDeviceExtensionProperties(phys, nullptr, &extension_count, nullptr) == VK_SUCCESS);
    std::vector<VkExtensionProperties> extensions(extension_count);
    assert(vkEnumerateDeviceExtensionProperties(phys, nullptr, &extension_count, extensions.data()) == VK_SUCCESS);
    const char *controls2_name = VK_KHR_SHADER_FLOAT_CONTROLS_2_EXTENSION_NAME;
    VkPhysicalDeviceShaderFloatControls2FeaturesKHR controls2{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT_CONTROLS_2_FEATURES_KHR};
    if (std::ranges::any_of(extensions, [&](const auto &e) { return !std::strcmp(e.extensionName, controls2_name); })) {
        VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &controls2, {}};
        vkGetPhysicalDeviceFeatures2(phys, &features);
    }
    const bool has_controls2 = controls2.shaderFloatControls2;
    if (has_controls2) {
        en13.pNext = &controls2;
        dev_ci.enabledExtensionCount = 1;
        dev_ci.ppEnabledExtensionNames = &controls2_name;
    }
    VkDevice dev = VK_NULL_HANDLE;
    assert(vkCreateDevice(phys, &dev_ci, nullptr, &dev) == VK_SUCCESS);

    VkQueue queue = VK_NULL_HANDLE;
    vkGetDeviceQueue(dev, queue_family, 0, &queue);
    VkCommandPoolCreateInfo pool_ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                    VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, queue_family};
    VkCommandPool cmd_pool = VK_NULL_HANDLE;
    assert(vkCreateCommandPool(dev, &pool_ci, nullptr, &cmd_pool) == VK_SUCCESS);
    VkCommandBufferAllocateInfo cmd_ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cmd_pool,
                                       VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    assert(vkAllocateCommandBuffers(dev, &cmd_ai, &cmd) == VK_SUCCESS);

    // 1 MiB host-visible BDA buffer to cover large >64 KiB ring offsets (> 4096 vec4s).
    constexpr VkDeviceSize kBufSize = 1u << 20;
    VkBufferCreateInfo buf_ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                              nullptr,
                              0,
                              kBufSize,
                              VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
                                  VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                              VK_SHARING_MODE_EXCLUSIVE,
                              0,
                              nullptr};
    VkBuffer buf = VK_NULL_HANDLE;
    assert(vkCreateBuffer(dev, &buf_ci, nullptr, &buf) == VK_SUCCESS);
    VkMemoryRequirements buf_req{};
    vkGetBufferMemoryRequirements(dev, buf, &buf_req);
    uint32_t host_mem = find_mem(mem_props, buf_req.memoryTypeBits,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateFlagsInfo alloc_flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, nullptr,
                                          VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT, 0};
    VkMemoryAllocateInfo buf_ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &alloc_flags, buf_req.size, host_mem};
    VkDeviceMemory buf_mem = VK_NULL_HANDLE;
    assert(vkAllocateMemory(dev, &buf_ai, nullptr, &buf_mem) == VK_SUCCESS);
    assert(vkBindBufferMemory(dev, buf, buf_mem, 0) == VK_SUCCESS);
    void *buf_ptr = nullptr;
    assert(vkMapMemory(dev, buf_mem, 0, kBufSize, 0, &buf_ptr) == VK_SUCCESS);
    uint8_t *buf_bytes = static_cast<uint8_t *>(buf_ptr);
    VkBufferDeviceAddressInfo bda_info{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, buf};
    uint64_t buf_bda = vkGetBufferDeviceAddress(dev, &bda_info);

    std::array<VkDescriptorSetLayoutBinding, 2> set0_bindings{{
        {gx2::abi::kBindlessImageBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16,
         VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {gx2::abi::kBindlessSamplerBinding, VK_DESCRIPTOR_TYPE_SAMPLER, 4,
         VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    }};
    std::array<VkDescriptorBindingFlags, 2> set0_flags{VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT,
                                                       VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT};
    VkDescriptorSetLayoutBindingFlagsCreateInfo set0_bf{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, nullptr, 2, set0_flags.data()};
    VkDescriptorSetLayoutCreateInfo set0_ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, &set0_bf, 0, 2,
                                            set0_bindings.data()};
    VkDescriptorSetLayout set0_layout = VK_NULL_HANDLE;
    assert(vkCreateDescriptorSetLayout(dev, &set0_ci, nullptr, &set0_layout) == VK_SUCCESS);

    VkPushConstantRange pc_range{VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                 gx2::abi::kPushConstantsSize};
    VkPipelineLayoutCreateInfo pl_ci{
        VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &set0_layout, 1, &pc_range};
    VkPipelineLayout pipe_layout = VK_NULL_HANDLE;
    assert(vkCreatePipelineLayout(dev, &pl_ci, nullptr, &pipe_layout) == VK_SUCCESS);

    std::array<VkDescriptorPoolSize, 2> pool_sizes{{
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16},
        {VK_DESCRIPTOR_TYPE_SAMPLER, 4},
    }};
    VkDescriptorPoolCreateInfo dp_ci{
        VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1, 2, pool_sizes.data()};
    VkDescriptorPool desc_pool = VK_NULL_HANDLE;
    assert(vkCreateDescriptorPool(dev, &dp_ci, nullptr, &desc_pool) == VK_SUCCESS);
    VkDescriptorSetAllocateInfo ds_ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, desc_pool, 1,
                                      &set0_layout};
    VkDescriptorSet set0 = VK_NULL_HANDLE;
    assert(vkAllocateDescriptorSets(dev, &ds_ai, &set0) == VK_SUCCESS);

    auto dispatch_compute = [&](VkPipeline pipe, const gx2::abi::PushConstants &pc, uint32_t gx) {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                    VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        assert(vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout, 0, 1, &set0, 0, nullptr);
        vkCmdPushConstants(cmd, pipe_layout, VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc),
                           &pc);
        vkCmdDispatch(cmd, gx, 1, 1);
        assert(vkEndCommandBuffer(cmd) == VK_SUCCESS);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr};
        assert(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
        assert(vkQueueWaitIdle(queue) == VK_SUCCESS);
    };

    // 1. Plain Stream-Out: FetchRecord vertex pulling (base_vertex = -1), missing attribute default (0,0,0,1),
    //    sparse MEM_STREAM0 (offset=1, stride=4) + MEM_STREAM1 preserving sentinel 0x55555555.
    {
        ProgramBuilder pb;
        pb.add_cf(0, cf_call_fs());
        pb.add_cf(1u | (1u << 15), (0x20u << 23) | (3u << 12) | 1u);   // MEM_STREAM0: base=1, R1.xy, size=2
        pb.add_cf(0u | (2u << 15), (0x21u << 23) | (0xFu << 12) | 3u); // MEM_STREAM1: base=0, R2.xyzw, size=4
        pb.add_cf(cf_export_lo(60, 1, 1), cf_export_hi(true, 0, 1, 2, 3));
        uint32_t regs[52]{};
        regs[16] = 2; // attr0 pulled, attr1 missing (fetch_record_count=1 -> must default to (0,0,0,1))
        regs[17] = 0;
        regs[18] = 1;
        auto code = pb.bytes();
        gx2::VsTranslateInput vin{};
        vin.code = code.data();
        vin.size = static_cast<uint32_t>(code.size());
        vin.regs = regs;
        vin.reg_count = 52;
        vin.register_draw = true;
        vin.vertex_id = true;
        auto sc = gx2::translate_stream_capture_program(vin);
        assert(sc.recipe.error.empty());
        run_spirv_val(sc.recipe.spirv, "plain_so_exec");
        assert((sc.attribute_semantics == std::vector<uint32_t>{0u, 1u}));
        VkPipeline so_pipe = make_compute_pipe(dev, pipe_layout, sc.recipe.spirv);

        std::memset(buf_bytes, 0, 65536);
        uint32_t kJobOff = 0, kFetchOff = 256, kInOff = 512, kVtxOff = 1024, kCapOff = 4096;
        float vtx_xy[6] = {-1.0f, 0.5f, 3.0f, -0.25f, 0.75f, 2.5f};
        std::memcpy(buf_bytes + kVtxOff, vtx_xy, sizeof(vtx_xy));

        gx2::abi::FetchRecord frec{};
        frec.address = gx2::abi::make_bda(buf_bda + kVtxOff);
        frec.byte_length = sizeof(vtx_xy);
        frec.stride = 8u;
        frec.format = gx2::abi::pack_fetch_format(0x1Eu, gx2::abi::FetchNumFormat::Normalized, false, 0u, true,
                                                  gx2::abi::IndexMode::Vertex);
        frec.selectors = gx2::abi::pack_fetch_selectors(0, 1, 4, 5);
        std::memcpy(buf_bytes + kFetchOff, &frec, sizeof(frec));

        std::array<uint32_t, 12> in_rows{
            1u, 0u, 0u, 0u, 2u, 0u, 0u, 0u, 3u, 0u, 0u, 0u,
        };
        std::memcpy(buf_bytes + kInOff, in_rows.data(), sizeof(in_rows));

        std::vector<uint32_t> cap_init(512, 0x55555555u);
        std::memcpy(buf_bytes + kCapOff, cap_init.data(), cap_init.size() * 4u);

        gx2::StreamCaptureTarget target{};
        target.active_mask = 0x3u;
        target.start = {4u, 32u, 0u, 0u};
        target.stride = {4u, 2u, 0u, 0u};
        auto disp = gx2::pack_stream_capture_dispatch(sc.recipe.active_stream_mask, 3u, 4u, buf_bda + kInOff,
                                                      buf_bda + kCapOff, target);
        std::memcpy(buf_bytes + kJobOff, &disp.job, sizeof(disp.job));

        gx2::abi::PushConstants pc{};
        pc.fetch_records = gx2::abi::make_bda(buf_bda + kFetchOff);
        pc.fetch_record_count = 1u;
        pc.base_vertex = -1;
        pc.job_records = gx2::abi::make_bda(buf_bda + kJobOff);
        dispatch_compute(so_pipe, pc, disp.recipe.group_count[0]);

        const uint32_t *cap_out = reinterpret_cast<const uint32_t *>(buf_bytes + kCapOff);
        for (uint32_t g = 0; g < 4u; ++g) assert(cap_out[g] == 0x55555555u);
        for (uint32_t v = 0; v < 3u; ++v) {
            uint32_t b0 = 4u + v * 4u;
            assert(cap_out[b0 + 0u] == 0x55555555u);
            assert(cap_out[b0 + 1u] == std::bit_cast<uint32_t>(vtx_xy[v * 2u + 0u]));
            assert(cap_out[b0 + 2u] == std::bit_cast<uint32_t>(vtx_xy[v * 2u + 1u]));
            assert(cap_out[b0 + 3u] == 0x55555555u);

            uint32_t b1 = 32u + v * 2u;
            assert(cap_out[b1 + 0u] == 0u);
            assert(cap_out[b1 + 1u] == 0u);
        }
        assert(cap_out[38] == 0x55555555u && cap_out[39] == 0x55555555u);

        // Verify missing attr 1 actually wrote W = 1.0f (0x3F800000) when stride allows word 3 (fails without
        // vec4(0,0,0,1) default!).
        target.stride[1] = 4u;
        auto disp2 = gx2::pack_stream_capture_dispatch(sc.recipe.active_stream_mask, 3u, 4u, buf_bda + kInOff,
                                                       buf_bda + kCapOff, target);
        std::memcpy(buf_bytes + kJobOff, &disp2.job, sizeof(disp2.job));
        dispatch_compute(so_pipe, pc, disp2.recipe.group_count[0]);
        for (uint32_t v = 0; v < 3u; ++v) {
            uint32_t b1 = 32u + v * 4u;
            assert(cap_out[b1 + 0u] == 0u);
            assert(cap_out[b1 + 1u] == 0u);
            assert(cap_out[b1 + 2u] == 0u);
            assert(cap_out[b1 + 3u] == gx2::abi::kLaneOneFloatBits);
        }
        vkDestroyPipeline(dev, so_pipe, nullptr);
    }

    // Runs a one-vertex stream-capture kernel whose ALU clause is `alu` and returns the captured words of
    // registers first_reg .. first_reg+reg_count-1 (4 words each). R1 holds the fetched position and R2 the
    // missing attribute (0,0,0,1).
    auto run_alu_kernel = [&](int emitter, const std::vector<uint32_t> &alu, uint32_t slots, uint32_t first_reg,
                              uint32_t reg_count, const char *label, const ProgramBuilder *program = nullptr,
                              const gx2::abi::ViewClass *texture_classes = nullptr,
                              std::span<const uint32_t> constants = {}) {
        ProgramBuilder pb;
        if (program) pb = *program;
        else {
            pb.add_cf(0, cf_call_fs());
            pb.add_cf(0, 0); // ALU, patched below
            for (uint32_t k = 0; k < reg_count; ++k)
                pb.add_cf((k * 4u) | ((first_reg + k) << 15), (0x20u << 23) | (0xFu << 12) | 3u);
            pb.add_cf(cf_export_lo(60, 1, 1), cf_export_hi(true, 0, 1, 2, 3));
            pb.words[2] = pb.append_qwords(alu);
            pb.words[3] = cf_alu(slots);
        }
        uint32_t regs[52]{};
        regs[16] = 2;
        regs[17] = 0;
        regs[18] = 1;
        auto code = pb.bytes();
        gx2::VsTranslateInput vin{};
        vin.code = code.data();
        vin.size = static_cast<uint32_t>(code.size());
        vin.regs = regs;
        vin.reg_count = 52;
        vin.texture_classes = texture_classes;
        vin.register_draw = true;
        vin.vertex_id = true;
        auto sc = gx2::translate_stream_capture_glsl(vin);
        gx2::abi::StageCompileOptions options{};
        // Emitters 2 and 3 are the direct and shaderc emitters with fast math, 4 is direct with float_controls2.
        const bool direct = emitter == 1 || emitter == 2 || emitter == 4;
        options.emitter = direct ? gx2::abi::SpirvEmitter::Direct : gx2::abi::SpirvEmitter::Shaderc;
        options.fast_math = emitter == 2 || emitter == 3;
        options.float_controls2 = emitter == 4;
        gx2::compile_stage(sc, options);
        if (!sc.recipe.error.empty()) std::fprintf(stderr, "%s: %s\n", label, sc.recipe.error.c_str());
        assert(sc.recipe.error.empty());
        run_spirv_val(sc.recipe.spirv, (std::string(label) + (direct ? "_direct" : "_shaderc")).c_str());
        VkPipeline pipe = make_compute_pipe(dev, pipe_layout, sc.recipe.spirv);

        std::memset(buf_bytes, 0, 65536);
        uint32_t kJobOff = 0, kFetchOff = 256, kInOff = 512, kVtxOff = 1024, kCapOff = 4096;
        float vtx_xy[2] = {-1.0f, 0.5f};
        std::memcpy(buf_bytes + kVtxOff, vtx_xy, sizeof(vtx_xy));
        gx2::abi::FetchRecord frec{};
        frec.address = gx2::abi::make_bda(buf_bda + kVtxOff);
        frec.byte_length = sizeof(vtx_xy);
        frec.stride = 8u;
        frec.format = gx2::abi::pack_fetch_format(0x1Eu, gx2::abi::FetchNumFormat::Normalized, false, 0u, true,
                                                  gx2::abi::IndexMode::Vertex);
        frec.selectors = gx2::abi::pack_fetch_selectors(0, 1, 4, 5);
        std::memcpy(buf_bytes + kFetchOff, &frec, sizeof(frec));
        std::array<uint32_t, 4> in_row{1u, 0u, 0u, 0u};
        std::memcpy(buf_bytes + kInOff, in_row.data(), sizeof(in_row));
        gx2::StreamCaptureTarget target{};
        target.active_mask = 0x1u;
        target.start = {0u, 0u, 0u, 0u};
        target.stride = {reg_count * 4u, 0u, 0u, 0u};
        auto disp = gx2::pack_stream_capture_dispatch(sc.recipe.active_stream_mask, 1u, 4u, buf_bda + kInOff,
                                                      buf_bda + kCapOff, target);
        std::memcpy(buf_bytes + kJobOff, &disp.job, sizeof(disp.job));
        gx2::abi::PushConstants pc{};
        pc.fetch_records = gx2::abi::make_bda(buf_bda + kFetchOff);
        pc.fetch_record_count = 1u;
        pc.base_vertex = -1;
        pc.job_records = gx2::abi::make_bda(buf_bda + kJobOff);
        gx2::abi::StageData stage{};
        if (!constants.empty()) {
            stage.alu_constants = gx2::abi::make_bda(buf_bda + 8704);
            stage.alu_vector_count = constants.size() / 4;
            std::memcpy(buf_bytes + 8704, constants.data(), constants.size_bytes());
        }
        if (texture_classes) {
            gx2::abi::TextureRecord records[2]{};
            for (auto &record : records) {
                record.sampler_slot = 0;
                for (uint32_t c = 0; c < 4; ++c) record.map[c] = c;
            }
            stage.textures = gx2::abi::make_bda(buf_bda + 8448);
            std::memcpy(buf_bytes + 8448, records, sizeof(records));
        }
        if (texture_classes || !constants.empty()) {
            std::memcpy(buf_bytes + 8192, &stage, sizeof(stage));
            pc.compute_stage = gx2::abi::make_bda(buf_bda + 8192);
        }
        dispatch_compute(pipe, pc, disp.recipe.group_count[0]);
        vkDestroyPipeline(dev, pipe, nullptr);
        const uint32_t *captured = reinterpret_cast<const uint32_t *>(buf_bytes + kCapOff);
        return std::vector<uint32_t>(captured, captured + reg_count * 4u);
    };

    // Reuse the same multiplier lanes for MUL and MULADD. A zero exponent on either side wins over NaN and infinity.
    for (int emitter : {0, 1}) {
        const uint32_t constants[] = {0x7f800000u, 0xffc00001u, 0x80000000u, 0x007fffffu, 0x80000001u, 0u,
                                      0x7f800000u, 0x7fc00001u, 0x40000000u, 0x40400000u, 0x40800000u, 0x40a00000u};
        std::vector<uint32_t> alu;
        for (uint32_t c = 0; c < 4; ++c)
            alu.insert(alu.end(), {alu_w0(257, c, 256, c, c == 3), alu_op2_w1(0x01, 3, c)});
        for (uint32_t c = 0; c < 4; ++c)
            alu.insert(alu.end(), {alu_w0(257, c, 256, c, c == 3), alu_op3_w1(0x10, 249, 4, c)});
        for (uint32_t c = 0; c < 4; ++c)
            alu.insert(alu.end(), {alu_w0(249, 0, 258, c, c == 3), alu_op3_w1(0x10, 249, 5, c)});
        const auto out = run_alu_kernel(emitter, alu, 12, 3, 3, "dx9_constants", nullptr, nullptr, constants);
        for (uint32_t c = 0; c < 4; ++c) {
            assert(out[c] == 0);
            assert(out[4 + c] == 0x3f800000u);
            assert(std::bit_cast<float>(out[8 + c]) == float(c + 3));
        }
    }

    // Constant source modifiers (NEG/ABS) must preserve exact raw bits, including NaN payloads and signs,
    // under both exact and fast-math translation.
    for (int emitter : {1, 2}) {
        constexpr std::array<uint32_t, 4> raw_lits{0x80000000u, 0x80000001u, 0x7F812345u, 0xFF812345u};
        std::vector<uint32_t> alu;
        for (uint32_t m = 0; m < 4; ++m) {
            const bool negate = (m & 1) != 0;
            const bool absolute = (m & 2) != 0;
            for (uint32_t c = 0; c < 4; ++c) {
                const uint32_t w0 = alu_w0(253, c, 0, 0, c == 3) | (negate ? 1u << 12 : 0);
                const uint32_t w1 = alu_op2_w1(0x19, 3 + m, c) | (absolute ? 1u : 0);
                alu.insert(alu.end(), {w0, w1});
            }
            alu.insert(alu.end(), raw_lits.begin(), raw_lits.end());
        }
        const auto out = run_alu_kernel(emitter, alu, uint32_t(alu.size() / 2), 3, 4, "constant_modifiers");
        for (uint32_t m = 0; m < 4; ++m) {
            const bool negate = (m & 1) != 0;
            const bool absolute = (m & 2) != 0;
            for (uint32_t c = 0; c < 4; ++c) {
                const uint32_t want = (absolute ? raw_lits[c] & 0x7FFFFFFFu : raw_lits[c]) ^ (negate ? 0x80000000u : 0);
                assert(out[m * 4 + c] == want);
            }
        }
    }

    // Every edge value times every constant edge value, against the host and against the same multiply with both
    // operands in registers.
    for (int emitter : {1, 4}) {
        if (emitter == 4 && !has_controls2) {
            std::puts("gx2_shader_abi_test: no shaderFloatControls2, constant multiplies ran without it");
            continue;
        }
        constexpr uint32_t f1 = 0x3F800000u, f3 = 0x40400000u;
        constexpr std::array<uint32_t, 14> values{0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u, 0x007FFFFFu,
                                                  0x807FFFFFu, 0x00800000u, 0x3F800000u, 0xC0000000u, 0x7F7FFFFFu,
                                                  0x7F800000u, 0xFF800000u, 0x7FC00000u, 0x7F812345u};
        const auto product = [](uint32_t a, uint32_t b) {
            return !(a & 0x7F800000u) || !(b & 0x7F800000u) ? 0.f : std::bit_cast<float>(a) * std::bit_cast<float>(b);
        };
        const auto check = [&](const char *op, uint32_t a, uint32_t b, uint32_t got, float want) {
            if (std::isnan(want) ? std::isnan(std::bit_cast<float>(got)) : got == std::bit_cast<uint32_t>(want)) return;
            std::fprintf(stderr, "%s emitter %d %08X * %08X: %08X, expected %08X\n", op, emitter, a, b, got,
                         std::bit_cast<uint32_t>(want));
            assert(false);
        };
        for (uint32_t literal : values) {
            // c0 to c3 hold the values, c4 the constant and the addends, c5 ones.
            std::vector<uint32_t> constants(values.begin(), values.end());
            constants.insert(constants.end(), {f1, f1, literal, f3, 0x80000000u, 0, f1, f1, f1, f1});
            // R3 to R6 use the literal and R7 to R10 the register. Odd registers have the constant on the left.
            const auto run = [&](const char *op, bool negate, bool absolute, int addend) {
                std::vector<uint32_t> alu;
                for (uint32_t reg = 0; reg < 8; ++reg) {
                    const uint32_t constant = reg < 4 ? 253 : 260, values_reg = 256 + reg % 4;
                    const bool on_left = reg & 1;
                    for (uint32_t c = 0; c < 4; ++c) {
                        const uint32_t w0 = on_left
                                                ? alu_w0(constant, 0, values_reg, c, c == 3) | (negate ? 1u << 12 : 0)
                                                : alu_w0(values_reg, c, constant, 0, c == 3) | (negate ? 1u << 25 : 0);
                        const uint32_t w1 = addend ? alu_op3_w1(0x10, 260, 3 + reg, c) | (uint32_t(addend) << 10)
                                                   : alu_op2_w1(0x01, 3 + reg, c) | (absolute ? on_left ? 1 : 2 : 0);
                        alu.insert(alu.end(), {w0, w1});
                    }
                    if (reg < 4) alu.insert(alu.end(), {literal, 0});
                }
                const auto out = run_alu_kernel(emitter, alu, uint32_t(alu.size() / 2), 3, 8, "constant_multiply",
                                                nullptr, nullptr, constants);
                const uint32_t b = (absolute ? literal & 0x7FFFFFFFu : literal) ^ (negate ? 0x80000000u : 0);
                for (uint32_t k = 0; k < 32; ++k) {
                    if (k % 16 >= values.size()) continue;
                    float want = product(values[k % 16], b);
                    if (addend) want += std::bit_cast<float>(constants[16 + addend]);
                    check(op, values[k % 16], b, out[k], want);
                }
            };
            for (bool negate : {false, true}) {
                for (bool absolute : {false, true}) run("MUL", negate, absolute, 0);
                for (int addend : {1, 2}) run("MULADD", negate, false, addend);
            }

            // (v, 1, v, 1) . (constant, n, 0, n): R3 to R6 with constants in the shader, R7 to R10 with registers.
            // n is 1, or 0 with the constant negated: then a product that underflows to -0.0 still sums to +0.0.
            std::vector<uint32_t> alu;
            for (bool ones : {true, false}) {
                alu.clear();
                for (uint32_t k = 0; k < 32; ++k) {
                    if (k % 16 >= values.size()) continue;
                    const bool in_shader = k < 16;
                    const uint32_t v = 256 + k % 16 / 4, lane = k % 4;
                    const uint32_t zero = in_shader ? 248 : 260, n = !ones ? zero : in_shader ? 249 : 261;
                    const uint32_t w0[4] = {alu_w0(v, lane, in_shader ? 253 : 260, 0, false) | (ones ? 0 : 1u << 25),
                                            alu_w0(261, 1, n, 3, false), alu_w0(v, lane, zero, 3, false),
                                            alu_w0(261, 3, n, 3, true)};
                    for (uint32_t c = 0; c < 4; ++c)
                        alu.insert(alu.end(), {w0[c], alu_op2_w1(0x50, 3 + k / 4, c, c == lane)});
                    if (in_shader) alu.insert(alu.end(), {literal, 0});
                }
                const auto dots = run_alu_kernel(emitter, alu, uint32_t(alu.size() / 2), 3, 8, "constant_dot", nullptr,
                                                 nullptr, constants);
                const uint32_t b = literal ^ (ones ? 0 : 0x80000000u);
                for (uint32_t k = 0; k < 32; ++k)
                    if (k % 16 < values.size())
                        check("DOT4", values[k % 16], b, dots[k], product(values[k % 16], b) + (ones ? 2.f : 0.f));
            }

            // Two literals: three values per group next to `literal`, MUL in R3 to R7 and MULADD in R8 to R12.
            alu.clear();
            for (uint32_t k = 0; k < 30; k += 3) {
                for (uint32_t c = 0; c < 3; ++c)
                    alu.insert(alu.end(), {alu_w0(253, c, 253, 3, c == 2),
                                           k < 15 ? alu_op2_w1(0x01, 3 + k / 3, c)
                                                  : alu_op3_w1(0x10, 260, 3 + k / 3, c) | (1u << 10)});
                for (uint32_t c = 0; c < 3; ++c) alu.push_back(values[(k % 15 + c) % values.size()]);
                alu.push_back(literal);
            }
            const auto pairs = run_alu_kernel(emitter, alu, uint32_t(alu.size() / 2), 3, 10, "constant_pair", nullptr,
                                              nullptr, constants);
            for (uint32_t k = 0; k < 30; ++k) {
                const uint32_t a = values[k % 15 % values.size()];
                const float want = product(a, literal);
                check(k < 15 ? "MUL of literals" : "MULADD of literals", a, literal, pairs[k / 3 * 4 + k % 3],
                      k < 15 ? want : want + 3.f);
            }
        }
    }

    // 1b. DX9 multiply semantics: MUL, MULADD and DOT4 give 0 * x = 0 (also for x = inf), their IEEE
    //     variants keep NaN, and the *_CLAMPED transcendentals saturate. R2 is the missing attribute (0,0,0,1).
    //     Emitters 2 and 3 use fast math, where every multiply follows IEEE.
    for (int emitter = 0; emitter < 4; ++emitter) {
        constexpr uint32_t kInf = 0x7F800000u;
        const uint32_t results[6] = {3, 4, 5, 6, 7, 8};
        std::vector<uint32_t> alu;
        auto lit = [&](uint32_t x, uint32_t y) {
            alu.push_back(x);
            alu.push_back(y);
        };
        for (uint32_t c = 0; c < 4; ++c) { // R3 = R2 * inf (MUL)
            alu.push_back(alu_w0(2, c, 253, 0, c == 3));
            alu.push_back(alu_op2_w1(0x01, 3, c));
        }
        lit(kInf, 0u);
        for (uint32_t c = 0; c < 4; ++c) { // R4 = R2 * inf (MUL_IEEE)
            alu.push_back(alu_w0(2, c, 253, 0, c == 3));
            alu.push_back(alu_op2_w1(0x02, 4, c));
        }
        lit(kInf, 0u);
        alu.push_back(alu_w0(2, 0, 253, 0, false)); // R5.x = MULADD(R2.x, inf, 0)
        alu.push_back(alu_op3_w1(0x10, 248, 5, 0));
        alu.push_back(alu_w0(2, 0, 253, 0, true)); // R5.y = MULADD_IEEE(R2.x, inf, 0)
        alu.push_back(alu_op3_w1(0x14, 248, 5, 1));
        lit(kInf, 0u);
        for (uint32_t dot_op : {0x50u, 0x51u}) { // R6 / R7 = dot(R2, (inf, inf, inf, 2))
            for (uint32_t c = 0; c < 4; ++c) {
                alu.push_back(alu_w0(2, c, 253, c == 3 ? 1 : 0, c == 3));
                alu.push_back(alu_op2_w1(dot_op, dot_op == 0x50 ? 6 : 7, c));
            }
            lit(kInf, std::bit_cast<uint32_t>(2.0f));
        }
        uint32_t clamped_ops[3] = {0x64, 0x62, 0x67}; // RECIP, LOG, RECIPSQRT (clamped) of R2.x = 0
        for (uint32_t c = 0; c < 3; ++c) {
            alu.push_back(alu_w0(2, 0, 0, 0, true));
            alu.push_back(alu_op2_w1(clamped_ops[c], 8, c));
        }
        auto out_words = run_alu_kernel(emitter, alu, 4 + 1 + 4 + 1 + 2 + 1 + 4 + 1 + 4 + 1 + 3, 3, 6, "dx9_mul_exec");
        const float *out = reinterpret_cast<const float *>(out_words.data());
        const float inf = std::bit_cast<float>(kInf), fmax = std::numeric_limits<float>::max();
        const char *names[] = {"shaderc", "direct", "direct fast", "shaderc fast"};
        auto expect = [&](uint32_t reg, uint32_t chan, float want) {
            float got = out[reg * 4u + chan];
            bool same = std::isnan(want) ? std::isnan(got) : got == want;
            if (!same)
                std::fprintf(stderr, "dx9 mul %s: R%u.%c = %g, want %g\n", names[emitter], results[reg], "xyzw"[chan],
                             got, want);
            assert(same);
        };
        const float nan = std::numeric_limits<float>::quiet_NaN();
        const float dx9_zero = emitter >= 2 ? nan : 0.0f;
        for (uint32_t c = 0; c < 3; ++c) expect(0, c, dx9_zero); // MUL: 0 * inf = 0
        expect(0, 3, inf);
        for (uint32_t c = 0; c < 3; ++c) expect(1, c, nan); // MUL_IEEE: 0 * inf = NaN
        expect(1, 3, inf);
        expect(2, 0, dx9_zero);                                                   // MULADD
        expect(2, 1, nan);                                                        // MULADD_IEEE
        for (uint32_t c = 0; c < 4; ++c) expect(3, c, emitter >= 2 ? nan : 2.0f); // DOT4 skips the 0 * inf terms
        for (uint32_t c = 0; c < 4; ++c) expect(4, c, nan);                       // DOT4_IEEE
        expect(5, 0, fmax);                                                       // RECIP_CLAMPED(0)
        expect(5, 1, -fmax);                                                      // LOG_CLAMPED(0)
        expect(5, 2, fmax);                                                       // RECIPSQRT_CLAMPED(0)
    }

    // 1c. The clamped transcendentals replace only infinities (R600/R700 ISA, external): RECIP and RECIPSQRT map
    //     +-inf to +-FLT_MAX, LOG maps only -inf to -FLT_MAX, and NaN and out-of-domain results stay NaN.
    for (int emitter = 0; emitter < 2; ++emitter) {
        const float inf = std::numeric_limits<float>::infinity(), fmax = std::numeric_limits<float>::max();
        const float nan = std::numeric_limits<float>::quiet_NaN();
        struct Row {
            float in, recip, log, rsq;
        };
        const Row rows[] = {
            {nan, nan, nan, nan},      {-1.0f, -1.0f, nan, nan},     {inf, 0.0f, inf, 0.0f},    {-inf, -0.0f, nan, nan},
            {0.0f, fmax, -fmax, fmax}, {-0.0f, -fmax, -fmax, -fmax}, {4.0f, 0.25f, 2.0f, 0.5f},
        };
        constexpr uint32_t kRows = sizeof(rows) / sizeof(rows[0]);
        // The special inputs are built at run time (constants would be folded by the compiler):
        // R12.x = +0 (R1.x + 1.0), R12.y = +inf, R12.z = NaN (0 * inf), R12.w = -inf, R13.x = -0.
        std::vector<uint32_t> alu = {
            alu_w0(1, 0, 249, 0, true),
            alu_op2_w1(0x00, 12, 0),
            alu_w0(12, 0, 0, 0, true),
            alu_op2_w1(0x66, 12, 1),
            alu_w0(12, 0, 12, 1, false),
            alu_op2_w1(0x02, 12, 2),
            alu_w0(12, 1, 0, 0, true) | (1u << 12),
            alu_op2_w1(0x19, 12, 3),
            alu_w0(12, 0, 0, 0, true) | (1u << 12),
            alu_op2_w1(0x19, 13, 0),
        };
        // (register, channel) of each input row; the last row (4.0) is a literal.
        const uint32_t sources[kRows][2] = {{12, 2}, {1, 0}, {12, 1}, {12, 3}, {12, 0}, {13, 0}, {253, 0}};
        for (uint32_t r = 0; r < kRows; ++r) {
            for (uint32_t c = 0; c < 3; ++c) { // R(14+r).xyz = RECIP, LOG, RECIPSQRT (clamped) of the input
                alu.push_back(alu_w0(sources[r][0], sources[r][1], 0, 0, c == 2));
                alu.push_back(alu_op2_w1(c == 0 ? 0x64 : c == 1 ? 0x62 : 0x67, 14 + r, c));
            }
        }
        alu.push_back(std::bit_cast<uint32_t>(rows[kRows - 1].in));
        alu.push_back(0u);
        auto out_words = run_alu_kernel(emitter, alu, 1 + 1 + 2 + 1 + kRows * 3 + 1, 14, kRows, "clamped_exec");
        const float *out = reinterpret_cast<const float *>(out_words.data());
        for (uint32_t r = 0; r < kRows; ++r) {
            const float want[3] = {rows[r].recip, rows[r].log, rows[r].rsq};
            for (uint32_t c = 0; c < 3; ++c) {
                float got = out[r * 4u + c];
                bool same = float_matches(got, want[c]);
                if (!same)
                    std::fprintf(stderr, "clamped %s: op %u of %g = %g, want %g\n", emitter ? "direct" : "shaderc", c,
                                 rows[r].in, got, want[c]);
                assert(same);
            }
        }
    }

    // 1e. MOVA writes the rounded integer to its destination and PV and loads AR from it, also when it overwrites
    //     its own source. GPR indexing reads AR.x, so the MOVAs write x.
    for (int emitter = 0; emitter < 2; ++emitter) {
        const uint32_t f7 = std::bit_cast<uint32_t>(7.0f), f9 = std::bit_cast<uint32_t>(9.0f);
        const uint32_t pv = 254, lit = 253, rel = 1u << 9;
        const std::vector<uint32_t> alu = {
            alu_w0(lit, 0, 0, 0, false),
            alu_op2_w1(0x19, 11, 0), // R11.x = 7.0
            alu_w0(lit, 1, 0, 0, false),
            alu_op2_w1(0x19, 5, 1), // R5.y = 9.0
            alu_w0(lit, 2, 0, 0, false),
            alu_op2_w1(0x19, 20, 0), // R20.x = 2.5
            alu_w0(lit, 3, 0, 0, true),
            alu_op2_w1(0x19, 21, 3), // R21.w = -3.5
            f7,
            f9,
            std::bit_cast<uint32_t>(2.5f),
            std::bit_cast<uint32_t>(-3.5f),
            alu_w0(20, 0, 0, 0, true),
            alu_op2_w1(0x15, 20, 0), // MOVA R20.x, R20.x
            alu_w0(pv, 0, 0, 0, true),
            alu_op2_w1(0x19, 20, 2), // R20.z = PV.x
            alu_w0(8, 0, 0, 0, true) | rel,
            alu_op2_w1(0x19, 20, 1), // R20.y = R[8 + AR].x
            alu_w0(21, 3, 0, 0, true),
            alu_op2_w1(0x15, 21, 0), // MOVA R21.x, R21.w
            alu_w0(8, 1, 0, 0, true) | rel,
            alu_op2_w1(0x19, 21, 1), // R21.y = R[8 + AR].y
            alu_w0(lit, 0, 0, 0, true),
            alu_op2_w1(0x18, 21, 2), // MOVA_INT R21.z, 300
            300u,
            0u,
        };
        const auto got = run_alu_kernel(emitter, alu, 4 + 2 + 6 + 1, 20, 2, "mova_exec");
        const uint32_t want[8] = {3u, f7, 3u, 0u, 0xFFFFFFFDu, f9, 300u, std::bit_cast<uint32_t>(-3.5f)};
        for (uint32_t k = 0; k < 8; ++k) {
            if (got[k] != want[k])
                std::fprintf(stderr, "mova %s: word %u = %08x, want %08x\n", emitter ? "direct" : "shaderc", k, got[k],
                             want[k]);
            assert(got[k] == want[k]);
        }
    }

    // 1d. ASHR_INT, LSHR_INT and LSHL_INT shift by the low 5 bits of the count, as measured on the console.
    for (int emitter = 0; emitter < 2; ++emitter) {
        constexpr uint32_t kShiftValue = 0x80000001u;
        const uint32_t counts[] = {0u, 31u, 32u, 33u, 0xFFFFFFFFu};
        constexpr uint32_t kRows = sizeof(counts) / sizeof(counts[0]);
        // Counts and value are built at run time as R12.x (= 0) + literal so the shifts are not constant folded:
        // R20.xyzw = counts 0..3, R21.x = count 4, R21.y = value.
        std::vector<uint32_t> alu = {
            alu_w0(1, 0, 249, 0, true),
            alu_op2_w1(0x00, 12, 0),
            alu_w0(12, 0, 253, 0, false),
            alu_op2_w1(0x34, 20, 0),
            alu_w0(12, 0, 253, 1, false),
            alu_op2_w1(0x34, 20, 1),
            alu_w0(12, 0, 253, 2, false),
            alu_op2_w1(0x34, 20, 2),
            alu_w0(12, 0, 253, 3, true),
            alu_op2_w1(0x34, 20, 3),
            counts[0],
            counts[1],
            counts[2],
            counts[3],
            alu_w0(12, 0, 253, 0, false),
            alu_op2_w1(0x34, 21, 0),
            alu_w0(12, 0, 253, 1, true),
            alu_op2_w1(0x34, 21, 1),
            counts[4],
            kShiftValue,
        };
        for (uint32_t r = 0; r < kRows; ++r) {
            for (uint32_t c = 0; c < 3; ++c) { // R(22+r).xyz = ASHR, LSHR, LSHL of the value by count r
                alu.push_back(alu_w0(21, 1, r < 4 ? 20 : 21, r < 4 ? r : 0, c == 2));
                alu.push_back(alu_op2_w1(0x70 + c, 22 + r, c));
            }
        }
        auto out_words = run_alu_kernel(emitter, alu, 1 + (4 + 2) + (2 + 1) + kRows * 3, 22, kRows, "shift_exec");
        for (uint32_t r = 0; r < kRows; ++r) {
            uint32_t n = counts[r];
            const uint32_t want[3] = {uint32_t(int32_t(kShiftValue) >> (n & 31u)), kShiftValue >> (n & 31u),
                                      kShiftValue << (n & 31u)};
            for (uint32_t c = 0; c < 3; ++c) {
                if (out_words[r * 4u + c] != want[c])
                    std::fprintf(stderr, "shift %s: op %u count %u = %08x, want %08x\n", emitter ? "direct" : "shaderc",
                                 c, n, out_words[r * 4u + c], want[c]);
                assert(out_words[r * 4u + c] == want[c]);
            }
        }
    }

    // CUBE keeps a signed major axis; output modifiers affect xyz but preserve the face in w.
    for (int emitter = 0; emitter < 2; ++emitter) {
        struct CubeCase {
            float direction[3], result[4];
            uint32_t z_axis = 2;
        };
        const CubeCase directions[] = {
            {{4, 2, -1}, {-2, 1, 8, 0}},
            {{-4, 2, -1}, {-2, -1, -8, 1}},
            {{1, 4, 2}, {2, 1, 8, 2}},
            {{1, -4, 2}, {-2, 1, -8, 3}},
            {{1, 2, 4}, {-2, 1, 8, 4}},
            {{1, 2, -4}, {-2, -1, -8, 5}},
            // Ties go to z, then y, then x.
            {{0, 0, 0}, {0, 0, 0, 4}},
            {{1, 1, 0}, {0, 1, 2, 2}},
            {{1, 1, 1}, {-1, 1, 2, 4}},
            // Slot W chooses X for its second operand. Slot X still projects the original Z.
            {{1, 2, 4}, {4, 1, 4, 2}, 0},
        };
        struct Modifier {
            uint32_t omod;
            bool clamp;
            float scale;
        };
        // A clause holds up to 128 doublewords and each direction needs 13.
        for (auto cases : {std::span(directions).first(9), std::span(directions).subspan(9)})
            for (const auto &modifier :
                 {Modifier{0, false, 1}, {1, false, 2}, {2, false, 4}, {3, false, 0.5f}, {1, true, 2}}) {
                std::vector<uint32_t> alu;
                for (uint32_t r = 0; r < std::size(cases); ++r) {
                    for (uint32_t c = 0; c < 3; ++c) {
                        alu.push_back(alu_w0(253, c, 0, 0, c == 2));
                        alu.push_back(alu_op2_w1(0x19, 12, c));
                    }
                    for (float value : cases[r].direction) alu.push_back(std::bit_cast<uint32_t>(value));
                    alu.push_back(0u);
                    constexpr uint32_t src0[] = {2, 2, 0, 1}, src1[] = {1, 0, 2, 2};
                    for (uint32_t c = 0; c < 4; ++c) {
                        alu.push_back(alu_w0(12, src0[c], 12, c == 3 ? cases[r].z_axis : src1[c], c == 3));
                        alu.push_back(alu_op2_w1(0x52, 20 + r * 2, c, c != 1) | (modifier.omod << 5) |
                                      (modifier.clamp ? 1u << 31 : 0u));
                    }
                    for (uint32_t c = 0; c < 4; ++c) {
                        alu.push_back(alu_w0(254, c, 0, 0, c == 3));
                        alu.push_back(alu_op2_w1(0x19, 21 + r * 2, c));
                    }
                }
                auto out = run_alu_kernel(emitter, alu, static_cast<uint32_t>(alu.size() / 2), 20, std::size(cases) * 2,
                                          "cube_exec");
                for (uint32_t r = 0; r < std::size(cases); ++r) {
                    for (uint32_t c = 0; c < 4; ++c) {
                        float want = cases[r].result[c];
                        if (c < 3) {
                            want *= modifier.scale;
                            if (modifier.clamp) want = std::clamp(want, 0.0f, 1.0f);
                        }
                        float gpr = std::bit_cast<float>(out[r * 8 + c]);
                        float pv = std::bit_cast<float>(out[r * 8 + 4 + c]);
                        if (gpr != (c == 1 ? 0.0f : want) || pv != want)
                            std::fprintf(stderr, "cube %s face %u omod %u clamp %u .%c: GPR %g PV %g, want %g\n",
                                         emitter ? "direct" : "shaderc", r, modifier.omod, modifier.clamp, "xyzw"[c],
                                         gpr, pv, want);
                        assert(gpr == (c == 1 ? 0.0f : want) && pv == want);
                    }
                }
            }
    }

    // 2. Full ES -> GS -> Copy (+ Stream-Out + Graphics render pass) on Vulkan, including >64 KiB ring offsets.
    {
        VkImageCreateInfo tex_ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                 nullptr,
                                 0,
                                 VK_IMAGE_TYPE_2D,
                                 VK_FORMAT_R8G8B8A8_UNORM,
                                 {1, 1, 1},
                                 1,
                                 1,
                                 VK_SAMPLE_COUNT_1_BIT,
                                 VK_IMAGE_TILING_OPTIMAL,
                                 VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                 VK_SHARING_MODE_EXCLUSIVE,
                                 0,
                                 nullptr,
                                 VK_IMAGE_LAYOUT_UNDEFINED};
        VkImage tex_img = VK_NULL_HANDLE;
        assert(vkCreateImage(dev, &tex_ci, nullptr, &tex_img) == VK_SUCCESS);
        VkMemoryRequirements tex_req{};
        vkGetImageMemoryRequirements(dev, tex_img, &tex_req);
        VkMemoryAllocateInfo tex_ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, tex_req.size,
                                    find_mem(mem_props, tex_req.memoryTypeBits, 0)};
        VkDeviceMemory tex_mem = VK_NULL_HANDLE;
        assert(vkAllocateMemory(dev, &tex_ai, nullptr, &tex_mem) == VK_SUCCESS);
        assert(vkBindImageMemory(dev, tex_img, tex_mem, 0) == VK_SUCCESS);
        VkImageViewCreateInfo tv_ci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                    nullptr,
                                    0,
                                    tex_img,
                                    VK_IMAGE_VIEW_TYPE_2D,
                                    VK_FORMAT_R8G8B8A8_UNORM,
                                    {},
                                    {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkImageView tex_view = VK_NULL_HANDLE;
        assert(vkCreateImageView(dev, &tv_ci, nullptr, &tex_view) == VK_SUCCESS);
        VkSamplerCreateInfo samp_ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                    nullptr,
                                    0,
                                    VK_FILTER_NEAREST,
                                    VK_FILTER_NEAREST,
                                    VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                    VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                    VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                    VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                    0.0f,
                                    VK_FALSE,
                                    1.0f,
                                    VK_FALSE,
                                    VK_COMPARE_OP_ALWAYS,
                                    0.0f,
                                    0.0f,
                                    VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK,
                                    VK_FALSE};
        VkSampler sampler = VK_NULL_HANDLE;
        assert(vkCreateSampler(dev, &samp_ci, nullptr, &sampler) == VK_SUCCESS);

        std::array<uint8_t, 4> green_px{0u, 255u, 0u, 255u};
        std::memcpy(buf_bytes + 4096, green_px.data(), 4);
        {
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                        VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
            assert(vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS);
            VkImageSubresourceRange sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkImageMemoryBarrier to_dst{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                        nullptr,
                                        0,
                                        VK_ACCESS_TRANSFER_WRITE_BIT,
                                        VK_IMAGE_LAYOUT_UNDEFINED,
                                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                        VK_QUEUE_FAMILY_IGNORED,
                                        VK_QUEUE_FAMILY_IGNORED,
                                        tex_img,
                                        sub};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                                 0, nullptr, 1, &to_dst);
            VkBufferImageCopy reg{4096, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {1, 1, 1}};
            vkCmdCopyBufferToImage(cmd, buf, tex_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &reg);
            VkImageMemoryBarrier to_ro{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                       nullptr,
                                       VK_ACCESS_TRANSFER_WRITE_BIT,
                                       VK_ACCESS_SHADER_READ_BIT,
                                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                       VK_QUEUE_FAMILY_IGNORED,
                                       VK_QUEUE_FAMILY_IGNORED,
                                       tex_img,
                                       sub};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                                 0, nullptr, 1, &to_ro);
            assert(vkEndCommandBuffer(cmd) == VK_SUCCESS);
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr};
            assert(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
            assert(vkQueueWaitIdle(queue) == VK_SUCCESS);
        }
        VkDescriptorImageInfo img_di{VK_NULL_HANDLE, tex_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        VkDescriptorImageInfo smp_di{sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
        std::array<VkWriteDescriptorSet, 2> dw{{
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set0, gx2::abi::kBindlessImageBinding, 0, 1,
             VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &img_di, nullptr, nullptr},
            {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set0, gx2::abi::kBindlessSamplerBinding, 0, 1,
             VK_DESCRIPTOR_TYPE_SAMPLER, &smp_di, nullptr, nullptr},
        }};
        vkUpdateDescriptorSets(dev, 2, dw.data(), 0, nullptr);

        // ES: CALL_FS -> MEM_RING R1.xyzw (stride 4 dwords per vertex).
        ProgramBuilder es_pb;
        es_pb.add_cf(0, cf_call_fs());
        es_pb.add_cf((3u << 30) | (1u << 15), (0x26u << 23) | (1u << 21) | 0xFFFFu);
        uint32_t es_regs[52]{};
        es_regs[16] = 1;
        es_regs[17] = 0;
        auto es_code = es_pb.bytes();
        gx2::VsTranslateInput es_in{es_code.data(), static_cast<uint32_t>(es_code.size()), es_regs, 52};
        es_in.register_draw = true;
        es_in.vertex_id = true;
        es_in.ring_stage = gx2::RingStage::Export;
        auto es_k = gx2::translate_stream_capture_program(es_in);
        assert(es_k.recipe.error.empty());
        VkPipeline es_pipe = make_compute_pipe(dev, pipe_layout, es_k.recipe.spirv);

        // GS: TEX sample t0 -> R3, then for i=0..2: ring_fetch(R0.xyw) -> R2, ALU R2.z=kcache0[0].x R2.w=R3.g,
        // MEM_RING, EMIT/EMIT_CUT, plus one extra EMIT_VERTEX (overflow past stride[1]=3), then CUT_VERTEX + eop.
        ProgramBuilder gs_pb;
        gs_pb.add_cf(0, 0); // PC 0: TEX t0 -> R3
        for (uint32_t i = 0; i < 3; ++i) {
            gs_pb.add_cf(0, 0); // PC 1 + i*4 + 0: ring fetch -> R2
            gs_pb.add_cf(0, 0); // PC 1 + i*4 + 1: ALU
            gs_pb.add_cf((3u << 30) | (2u << 15) | (4u * i), (0x26u << 23) | 0xFFFFu); // PC 1 + i*4 + 2: MEM_RING
            gs_pb.add_cf(0, (i == 2 ? 0x16u : 0x15u) << 23); // PC 1 + i*4 + 3: EMIT / EMIT_CUT
        }
        gs_pb.add_cf(0, 0x15u << 23);                // PC 13: extra EMIT (must be clamped by stride[1]=3)
        gs_pb.add_cf(0, (0x17u << 23) | (1u << 21)); // PC 14: CUT + eop

        std::vector<uint32_t> gs_tex;
        push_tex_sample(gs_tex, 0x10, 0, 0, 0, 3);
        uint32_t gtq = gs_pb.append_qwords(gs_tex);
        gs_pb.words[0] = gtq;
        gs_pb.words[1] = cf_tex(1);

        for (uint32_t i = 0; i < 3; ++i) {
            uint32_t cf_base = 1u + i * 4u;
            std::vector<uint32_t> rf;
            ring_fetch(rf, 0, i == 2 ? 3u : i, 2);
            uint32_t fq = gs_pb.append_qwords(rf);
            gs_pb.words[cf_base * 2 + 0] = fq;
            gs_pb.words[cf_base * 2 + 1] = 2u << 23;

            std::vector<uint32_t> alu = {
                alu_w0(128, 0, 0, 0, false),
                alu_op2_w1(0x19, 2, 2),
                alu_w0(3, 1, 0, 0, true),
                alu_op2_w1(0x19, 2, 3),
            };
            uint32_t aq = gs_pb.append_qwords(alu);
            gs_pb.words[(cf_base + 1u) * 2 + 0] = aq | (2u << 30);
            gs_pb.words[(cf_base + 1u) * 2 + 1] = cf_alu(2);
        }
        uint32_t gs_regs[52]{};
        gx2::abi::ViewClass gs_vc[16]{};
        gs_vc[0] = {gx2::abi::ViewDim::D2, gx2::abi::NumericClass::Float, gx2::abi::ViewAspect::Color, false};
        auto gs_code = gs_pb.bytes();
        gx2::VsTranslateInput gs_in{gs_code.data(), static_cast<uint32_t>(gs_code.size()), gs_regs, 52, nullptr, gs_vc};
        gs_in.register_draw = true;
        gs_in.vertex_id = true;
        gs_in.ring_stage = gx2::RingStage::Geometry;
        auto gs_k = gx2::translate_stream_capture_program(gs_in);
        assert(gs_k.recipe.error.empty());
        run_spirv_val(gs_k.recipe.spirv, "gs_exec_kernel");
        assert(gs_k.caps.block_mask == ((1u << 0) | (1u << 15)));
        assert(gs_k.caps.uses_ring_read && gs_k.recipe.uses_bindless_set0);
        VkPipeline gs_pipe = make_compute_pipe(dev, pipe_layout, gs_k.recipe.spirv);

        // Copy shader: fetch from ring (BlockRef[15]) -> R1; MEM_STREAM0 R1.xy; EXPORT POS R1.xyzw; EXPORT PARAM0 (0,
        // R1.w, 0, 1).
        ProgramBuilder copy_pb;
        copy_pb.add_cf(0, 0);                                                    // PC 0: VTX_FETCH unit 159 -> R1
        copy_pb.add_cf(0, 0);                                                    // PC 1: ALU R2 = vec4(0, R1.w, 0, 1)
        copy_pb.add_cf(1u << 15, (0x20u << 23) | (0x3u << 12) | 1u);             // PC 2: MEM_STREAM0 R1.xy, size=2
        copy_pb.add_cf(cf_export_lo(60, 1, 1), cf_export_hi(false, 0, 1, 2, 3)); // PC 3: POS = R1
        copy_pb.add_cf(cf_export_lo(0, 2, 2), cf_export_hi(true, 0, 1, 2, 3));   // PC 4: PARAM0 = R2
        std::vector<uint32_t> cf_q;
        ring_fetch(cf_q, 0, 0, 1);
        uint32_t cq = copy_pb.append_qwords(cf_q);
        copy_pb.words[0] = cq;
        copy_pb.words[1] = 2u << 23;
        std::vector<uint32_t> copy_alu = {
            alu_w0(248, 0, 0, 0, false), alu_op2_w1(0x19, 2, 0), alu_w0(1, 3, 0, 0, false),  alu_op2_w1(0x19, 2, 1),
            alu_w0(248, 0, 0, 0, false), alu_op2_w1(0x19, 2, 2), alu_w0(249, 0, 0, 0, true), alu_op2_w1(0x19, 2, 3),
        };
        uint32_t caq = copy_pb.append_qwords(copy_alu);
        copy_pb.words[2] = caq;
        copy_pb.words[3] = cf_alu(4);
        uint32_t copy_regs[52]{};
        copy_regs[4] = 0u;
        auto copy_code = copy_pb.bytes();
        gx2::VsTranslateInput copy_in{copy_code.data(), static_cast<uint32_t>(copy_code.size()), copy_regs, 52};
        copy_in.register_draw = true;
        copy_in.vertex_id = true;
        copy_in.ring_stage = gx2::RingStage::Copy;
        copy_in.copy_stride = 4u;
        copy_in.zero_to_one = true;
        auto copy_vs = gx2::translate_vs(copy_in);
        auto copy_cs = gx2::translate_stream_capture_program(copy_in);
        assert(copy_vs.error.empty() && copy_cs.recipe.error.empty());
        run_spirv_val(copy_vs.spirv, "copy_exec_vs");
        run_spirv_val(copy_cs.recipe.spirv, "copy_exec_cs");
        VkPipeline copy_cs_pipe = make_compute_pipe(dev, pipe_layout, copy_cs.recipe.spirv);

        ProgramBuilder ps_pb;
        ps_pb.add_cf(cf_export_lo(0, 0, 0), cf_export_hi(true, 0, 1, 2, 3));
        uint32_t ps_regs[41]{};
        ps_regs[4] = 1;
        ps_regs[5] = 0u;
        gx2::abi::NumericClass cc[8]{};
        auto ps_code = ps_pb.bytes();
        gx2::PsTranslateInput pin{ps_code.data(),
                                  static_cast<uint32_t>(ps_code.size()),
                                  ps_regs,
                                  41,
                                  copy_vs.reflection.varyings,
                                  nullptr,
                                  nullptr,
                                  cc,
                                  true};
        auto copy_ps = gx2::translate_ps(pin);
        assert(copy_ps.error.empty());
        run_spirv_val(copy_ps.spirv, "copy_exec_ps");

        std::memset(buf_bytes, 0, kBufSize);
        float tri_xy[6] = {-1.0f, -1.0f, 3.0f, -1.0f, -1.0f, 3.0f};
        std::memcpy(buf_bytes + 4096, tri_xy, sizeof(tri_xy));
        gx2::abi::FetchRecord es_frec{};
        es_frec.address = gx2::abi::make_bda(buf_bda + 4096);
        es_frec.byte_length = sizeof(tri_xy);
        es_frec.stride = 8u;
        es_frec.format = gx2::abi::pack_fetch_format(0x1Eu, gx2::abi::FetchNumFormat::Normalized, false, 0u, true,
                                                     gx2::abi::IndexMode::Vertex);
        es_frec.selectors = gx2::abi::pack_fetch_selectors(0, 1, 4, 5);
        std::memcpy(buf_bytes + 1280, &es_frec, sizeof(es_frec));

        std::array<uint32_t, 12> es_in_rows{0u, 0u, 0u, 0u, 1u, 0u, 0u, 0u, 2u, 0u, 0u, 0u};
        std::memcpy(buf_bytes + 2048, es_in_rows.data(), sizeof(es_in_rows));
        uint32_t kEsRingOff = 8192;
        gx2::StreamCaptureTarget es_t{};
        es_t.active_mask = 1u;
        es_t.start = {0u, 0u, 0u, 0u};
        es_t.stride = {4u, 0u, 0u, 0u};
        auto es_disp = gx2::pack_stream_capture_dispatch(es_k.recipe.active_stream_mask, 3u, 4u, buf_bda + 2048,
                                                         buf_bda + kEsRingOff, es_t);
        std::memcpy(buf_bytes, &es_disp.job, sizeof(es_disp.job));
        gx2::abi::PushConstants pc{};
        pc.fetch_records = gx2::abi::make_bda(buf_bda + 1280);
        pc.fetch_record_count = 1u;
        pc.job_records = gx2::abi::make_bda(buf_bda);
        dispatch_compute(es_pipe, pc, es_disp.recipe.group_count[0]);

        // Place ES ring items at vec4 index 5000 (> 4096) inside a >80 KiB BlockRef[15] to test large ring reads!
        uint32_t kLargeRingOff = 32768;
        uint32_t kHighVecBase = 5000u;
        std::memcpy(buf_bytes + kLargeRingOff + kHighVecBase * 16u, buf_bytes + kEsRingOff, 48u);

        float depth_val[4] = {0.25f, 0.0f, 0.0f, 0.0f};
        std::memcpy(buf_bytes + 1536, depth_val, sizeof(depth_val));

        gx2::abi::TextureRecord tex_rec{};
        tex_rec.image_slot = 0u;
        tex_rec.sampler_slot = 0u;
        tex_rec.map[0] = 0u;
        tex_rec.map[1] = 1u;
        tex_rec.map[2] = 2u;
        tex_rec.map[3] = 3u;
        std::memcpy(buf_bytes + 1024, &tex_rec, sizeof(tex_rec));

        std::array<gx2::abi::BlockRef, 32> blocks{};
        blocks[0].address = gx2::abi::make_bda(buf_bda + 1536);
        blocks[0].vector_count = 1u;
        blocks[15].address = gx2::abi::make_bda(buf_bda + kLargeRingOff);
        blocks[15].vector_count = kHighVecBase + 4u; // 5004 vec4s (> 4096)
        std::memcpy(buf_bytes + 512, blocks.data(), sizeof(blocks));

        gx2::abi::StageData gs_st{};
        gs_st.blocks = gx2::abi::make_bda(buf_bda + 512);
        gs_st.textures = gx2::abi::make_bda(buf_bda + 1024);
        std::memcpy(buf_bytes + 256, &gs_st, sizeof(gs_st));

        uint32_t dw_base = kHighVecBase * 4u;
        std::array<uint32_t, 8> gs_in_row{dw_base + 0u, dw_base + 4u, 0u, dw_base + 8u, 0u, 0u, 0u, 0u};
        std::memcpy(buf_bytes + 2048, gs_in_row.data(), sizeof(gs_in_row));

        uint32_t kGsOutOff = 600000;
        std::memset(buf_bytes + kGsOutOff, 0, 256);
        reinterpret_cast<uint32_t *>(buf_bytes + kGsOutOff)[15] = 0xCAFEBABEu;
        gx2::StreamCaptureTarget gs_t{};
        gs_t.active_mask = 0x3u;
        gs_t.start = {0u, 12u, 0u, 0u};
        gs_t.stride = {12u, 3u, 0u, 0u};
        auto gs_disp = gx2::pack_stream_capture_dispatch(gs_k.recipe.active_stream_mask, 1u, 8u, buf_bda + 2048,
                                                         buf_bda + kGsOutOff, gs_t);
        std::memcpy(buf_bytes, &gs_disp.job, sizeof(gs_disp.job));
        pc = {};
        pc.compute_stage = gx2::abi::make_bda(buf_bda + 256);
        pc.job_records = gx2::abi::make_bda(buf_bda);
        dispatch_compute(gs_pipe, pc, gs_disp.recipe.group_count[0]);

        const uint32_t *gs_out = reinterpret_cast<const uint32_t *>(buf_bytes + kGsOutOff);
        for (uint32_t v = 0; v < 3u; ++v) {
            assert(gs_out[v * 4u + 0u] == std::bit_cast<uint32_t>(tri_xy[v * 2u + 0u]));
            assert(gs_out[v * 4u + 1u] == std::bit_cast<uint32_t>(tri_xy[v * 2u + 1u]));
            assert(gs_out[v * 4u + 2u] == std::bit_cast<uint32_t>(0.25f));
            assert(gs_out[v * 4u + 3u] == std::bit_cast<uint32_t>(1.0f));
        }
        assert(gs_out[12] == 1u && gs_out[13] == 1u && gs_out[14] == 2u);
        assert(gs_out[15] == 0xCAFEBABEu);

        std::memcpy(buf_bytes + kLargeRingOff + kHighVecBase * 16u, gs_out, 48u);
        uint32_t kCopySoOff = 604096;
        std::memset(buf_bytes + kCopySoOff, 0x77, 64);
        gx2::StreamCaptureTarget copy_t{};
        copy_t.active_mask = 1u;
        copy_t.start = {0u, 0u, 0u, 0u};
        copy_t.stride = {2u, 0u, 0u, 0u};
        auto copy_disp = gx2::pack_stream_capture_dispatch(copy_cs.recipe.active_stream_mask, 3u, 0u, 0ull,
                                                           buf_bda + kCopySoOff, copy_t);
        std::memcpy(buf_bytes, &copy_disp.job, sizeof(copy_disp.job));
        pc = {};
        pc.compute_stage = gx2::abi::make_bda(buf_bda + 256);
        pc.job_records = gx2::abi::make_bda(buf_bda);
        pc.base_vertex = static_cast<int32_t>(kHighVecBase);
        dispatch_compute(copy_cs_pipe, pc, copy_disp.recipe.group_count[0]);
        const uint32_t *copy_so = reinterpret_cast<const uint32_t *>(buf_bytes + kCopySoOff);
        for (uint32_t v = 0; v < 3u; ++v) {
            assert(copy_so[v * 2u + 0u] == std::bit_cast<uint32_t>(tri_xy[v * 2u + 0u]));
            assert(copy_so[v * 2u + 1u] == std::bit_cast<uint32_t>(tri_xy[v * 2u + 1u]));
        }

        VkImageCreateInfo fb_ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                nullptr,
                                0,
                                VK_IMAGE_TYPE_2D,
                                VK_FORMAT_R8G8B8A8_UNORM,
                                {16, 16, 1},
                                1,
                                1,
                                VK_SAMPLE_COUNT_1_BIT,
                                VK_IMAGE_TILING_OPTIMAL,
                                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                VK_SHARING_MODE_EXCLUSIVE,
                                0,
                                nullptr,
                                VK_IMAGE_LAYOUT_UNDEFINED};
        VkImage fb_img = VK_NULL_HANDLE;
        assert(vkCreateImage(dev, &fb_ci, nullptr, &fb_img) == VK_SUCCESS);
        VkMemoryRequirements fb_req{};
        vkGetImageMemoryRequirements(dev, fb_img, &fb_req);
        VkMemoryAllocateInfo fb_ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, fb_req.size,
                                   find_mem(mem_props, fb_req.memoryTypeBits, 0)};
        VkDeviceMemory fb_mem = VK_NULL_HANDLE;
        assert(vkAllocateMemory(dev, &fb_ai, nullptr, &fb_mem) == VK_SUCCESS);
        assert(vkBindImageMemory(dev, fb_img, fb_mem, 0) == VK_SUCCESS);
        VkImageViewCreateInfo fbv_ci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                     nullptr,
                                     0,
                                     fb_img,
                                     VK_IMAGE_VIEW_TYPE_2D,
                                     VK_FORMAT_R8G8B8A8_UNORM,
                                     {},
                                     {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        VkImageView fb_view = VK_NULL_HANDLE;
        assert(vkCreateImageView(dev, &fbv_ci, nullptr, &fb_view) == VK_SUCCESS);

        VkShaderModule vs_mod = VK_NULL_HANDLE, ps_mod = VK_NULL_HANDLE;
        {
            VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0,
                                        copy_vs.spirv.size() * 4, copy_vs.spirv.data()};
            assert(vkCreateShaderModule(dev, &ci, nullptr, &vs_mod) == VK_SUCCESS);
            ci.codeSize = copy_ps.spirv.size() * 4;
            ci.pCode = copy_ps.spirv.data();
            assert(vkCreateShaderModule(dev, &ci, nullptr, &ps_mod) == VK_SUCCESS);
        }
        std::array<VkPipelineShaderStageCreateInfo, 2> stages{{
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs_mod,
             "main", nullptr},
            {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, ps_mod,
             "main", nullptr},
        }};
        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr,
                                                  0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
        VkPipelineViewportStateCreateInfo vp{
            VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr};
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                  nullptr,
                                                  0,
                                                  VK_FALSE,
                                                  VK_FALSE,
                                                  VK_POLYGON_MODE_FILL,
                                                  VK_CULL_MODE_NONE,
                                                  VK_FRONT_FACE_COUNTER_CLOCKWISE,
                                                  VK_FALSE,
                                                  0,
                                                  0,
                                                  0,
                                                  1.0f};
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, nullptr, 0,
                                                VK_SAMPLE_COUNT_1_BIT};
        VkPipelineColorBlendAttachmentState cba{};
        cba.colorWriteMask = 0xF;
        VkPipelineColorBlendStateCreateInfo cb{
            VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0, VK_FALSE, VK_LOGIC_OP_COPY, 1, &cba};
        std::array<VkDynamicState, 2> dyn_states{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2,
                                             dyn_states.data()};
        VkFormat color_fmt = VK_FORMAT_R8G8B8A8_UNORM;
        VkPipelineRenderingCreateInfo rend_ci{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                              nullptr,
                                              0,
                                              1,
                                              &color_fmt,
                                              VK_FORMAT_UNDEFINED,
                                              VK_FORMAT_UNDEFINED};
        VkGraphicsPipelineCreateInfo gp_ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                                           &rend_ci,
                                           0,
                                           2,
                                           stages.data(),
                                           &vi,
                                           &ia,
                                           nullptr,
                                           &vp,
                                           &rs,
                                           &ms,
                                           nullptr,
                                           &cb,
                                           &dyn,
                                           pipe_layout,
                                           VK_NULL_HANDLE,
                                           0,
                                           VK_NULL_HANDLE,
                                           -1};
        VkPipeline gfx_pipe = VK_NULL_HANDLE;
        assert(vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1, &gp_ci, nullptr, &gfx_pipe) == VK_SUCCESS);

        gx2::abi::StageData vs_st{}, ps_st{};
        vs_st.blocks = gx2::abi::make_bda(buf_bda + 512);
        vs_st.viewport[0] = 1.0f;
        vs_st.viewport[1] = 1.0f;
        ps_st.alpha[0] = 7.0f;
        std::memcpy(buf_bytes + 256, &vs_st, sizeof(vs_st));
        std::memcpy(buf_bytes + 384, &ps_st, sizeof(ps_st));

        {
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                        VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
            assert(vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS);
            VkImageSubresourceRange sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkImageMemoryBarrier to_att{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                        nullptr,
                                        0,
                                        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                        VK_IMAGE_LAYOUT_UNDEFINED,
                                        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                        VK_QUEUE_FAMILY_IGNORED,
                                        VK_QUEUE_FAMILY_IGNORED,
                                        fb_img,
                                        sub};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &to_att);

            VkRenderingAttachmentInfo att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
            att.imageView = fb_view;
            att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            att.clearValue.color = {{1.0f, 0.0f, 0.0f, 1.0f}};
            VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.renderArea = {{0, 0}, {16, 16}};
            ri.layerCount = 1;
            ri.colorAttachmentCount = 1;
            ri.pColorAttachments = &att;
            vkCmdBeginRendering(cmd, &ri);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, gfx_pipe);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe_layout, 0, 1, &set0, 0, nullptr);
            VkViewport viewport{0.0f, 0.0f, 16.0f, 16.0f, 0.0f, 1.0f};
            VkRect2D scissor{{0, 0}, {16, 16}};
            vkCmdSetViewport(cmd, 0, 1, &viewport);
            vkCmdSetScissor(cmd, 0, 1, &scissor);
            pc = {};
            pc.vertex_stage = gx2::abi::make_bda(buf_bda + 256);
            pc.fragment_stage = gx2::abi::make_bda(buf_bda + 384);
            vkCmdPushConstants(cmd, pipe_layout, VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT, 0,
                               sizeof(pc), &pc);
            vkCmdDraw(cmd, 3u, 1u, kHighVecBase, 0u);
            vkCmdEndRendering(cmd);

            VkImageMemoryBarrier to_src{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                        nullptr,
                                        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                        VK_ACCESS_TRANSFER_READ_BIT,
                                        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                        VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                        VK_QUEUE_FAMILY_IGNORED,
                                        VK_QUEUE_FAMILY_IGNORED,
                                        fb_img,
                                        sub};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                                 0, nullptr, 0, nullptr, 1, &to_src);
            VkBufferImageCopy rd{608192, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {16, 16, 1}};
            vkCmdCopyImageToBuffer(cmd, fb_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &rd);
            assert(vkEndCommandBuffer(cmd) == VK_SUCCESS);
            VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr};
            assert(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
            assert(vkQueueWaitIdle(queue) == VK_SUCCESS);
        }

        const uint8_t *fb_px = buf_bytes + 608192;
        for (size_t i = 0; i < 16u * 16u; ++i) {
            assert(fb_px[i * 4 + 0] == 0u && fb_px[i * 4 + 1] == 255u && fb_px[i * 4 + 2] == 0u &&
                   fb_px[i * 4 + 3] == 255u);
        }

        vkDestroyPipeline(dev, gfx_pipe, nullptr);
        vkDestroyShaderModule(dev, ps_mod, nullptr);
        vkDestroyShaderModule(dev, vs_mod, nullptr);
        vkDestroyImageView(dev, fb_view, nullptr);
        vkDestroyImage(dev, fb_img, nullptr);
        vkFreeMemory(dev, fb_mem, nullptr);
        vkDestroyPipeline(dev, copy_cs_pipe, nullptr);
        vkDestroyPipeline(dev, gs_pipe, nullptr);
        vkDestroyPipeline(dev, es_pipe, nullptr);

        if (enabled_features.imageCubeArray) {
            VkImageCreateInfo cube_ci = tex_ci;
            cube_ci.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
            cube_ci.arrayLayers = 12;
            VkImage cube_image = VK_NULL_HANDLE;
            assert(vkCreateImage(dev, &cube_ci, nullptr, &cube_image) == VK_SUCCESS);
            VkMemoryRequirements cube_req{};
            vkGetImageMemoryRequirements(dev, cube_image, &cube_req);
            VkMemoryAllocateInfo cube_ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, cube_req.size,
                                         find_mem(mem_props, cube_req.memoryTypeBits, 0)};
            VkDeviceMemory cube_memory = VK_NULL_HANDLE;
            assert(vkAllocateMemory(dev, &cube_ai, nullptr, &cube_memory) == VK_SUCCESS);
            assert(vkBindImageMemory(dev, cube_image, cube_memory, 0) == VK_SUCCESS);
            VkImageViewCreateInfo cube_vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                          nullptr,
                                          0,
                                          cube_image,
                                          VK_IMAGE_VIEW_TYPE_CUBE_ARRAY,
                                          VK_FORMAT_R8G8B8A8_UNORM,
                                          {},
                                          {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 12}};
            VkImageView cube_view = VK_NULL_HANDLE;
            assert(vkCreateImageView(dev, &cube_vi, nullptr, &cube_view) == VK_SUCCESS);
            for (uint32_t layer = 0; layer < 12; ++layer) {
                const uint8_t color[] = {uint8_t((layer % 6 + 1) * 16), uint8_t(layer < 6 ? 32 : 160),
                                         uint8_t(layer < 6 ? 64 : 192), 255};
                std::memcpy(buf_bytes + 4096 + layer * 4, color, sizeof(color));
            }
            VkCommandBufferBeginInfo cube_bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                             VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
            assert(vkBeginCommandBuffer(cmd, &cube_bi) == VK_SUCCESS);
            VkImageSubresourceRange cube_range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 12};
            VkImageMemoryBarrier cube_dst{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                          nullptr,
                                          0,
                                          VK_ACCESS_TRANSFER_WRITE_BIT,
                                          VK_IMAGE_LAYOUT_UNDEFINED,
                                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                          VK_QUEUE_FAMILY_IGNORED,
                                          VK_QUEUE_FAMILY_IGNORED,
                                          cube_image,
                                          cube_range};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                                 0, nullptr, 1, &cube_dst);
            VkBufferImageCopy cube_copy{4096, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 12}, {0, 0, 0}, {1, 1, 1}};
            vkCmdCopyBufferToImage(cmd, buf, cube_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cube_copy);
            VkImageMemoryBarrier cube_ro{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                         nullptr,
                                         VK_ACCESS_TRANSFER_WRITE_BIT,
                                         VK_ACCESS_SHADER_READ_BIT,
                                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                         VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                         VK_QUEUE_FAMILY_IGNORED,
                                         VK_QUEUE_FAMILY_IGNORED,
                                         cube_image,
                                         cube_range};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                                 nullptr, 0, nullptr, 1, &cube_ro);
            assert(vkEndCommandBuffer(cmd) == VK_SUCCESS);
            VkSubmitInfo cube_submit{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr};
            assert(vkQueueSubmit(queue, 1, &cube_submit, VK_NULL_HANDLE) == VK_SUCCESS);
            assert(vkQueueWaitIdle(queue) == VK_SUCCESS);
            VkDescriptorImageInfo cube_di{VK_NULL_HANDLE, cube_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            VkWriteDescriptorSet cube_write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                            nullptr,
                                            set0,
                                            gx2::abi::kBindlessImageBinding,
                                            0,
                                            1,
                                            VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE,
                                            &cube_di,
                                            nullptr,
                                            nullptr};
            vkUpdateDescriptorSets(dev, 1, &cube_write, 0, nullptr);
            gx2::abi::ViewClass cube_classes[16]{};
            cube_classes[0].dim = cube_classes[1].dim = gx2::abi::ViewDim::CubeArray;
            for (int emitter = 0; emitter < 2; ++emitter) {
                for (uint32_t face = 0; face < 6; ++face) {
                    ProgramBuilder pb;
                    pb.add_cf(0, cf_call_fs());
                    for (uint32_t pc = 1; pc <= 6; ++pc) pb.add_cf(0, 0);
                    pb.add_cf(0, (0x0Eu << 23) | 1u);
                    pb.add_cf(0, 0);
                    pb.add_cf(0, 0);
                    for (uint32_t r = 0; r < 5; ++r)
                        pb.add_cf((r * 4u) | ((20 + r) << 15), (0x20u << 23) | (0xFu << 12) | 3u);
                    pb.add_cf(cf_export_lo(60, 1, 1), cf_export_hi(true, 0, 1, 2, 3));
                    std::vector<uint32_t> init;
                    for (uint32_t c = 0; c < 4; ++c) {
                        init.push_back(alu_w0(253, c, 0, 0, c == 3));
                        init.push_back(alu_op2_w1(0x19, 10, c));
                    }
                    for (float value : {1.5f, 1.5f, float(face), 0.0f}) init.push_back(std::bit_cast<uint32_t>(value));
                    init.insert(init.end(), {alu_w0(248, 0, 0, 0, false), alu_op2_w1(0x19, 12, 0),
                                             alu_w0(249, 0, 0, 0, true), alu_op2_w1(0x19, 12, 1)});
                    pb.words[2] = pb.append_qwords(init);
                    pb.words[3] = cf_alu(init.size() / 2);
                    auto clause = [&](uint32_t pc, const std::vector<uint32_t> &words) {
                        pb.words[pc * 2] = pb.append_qwords(words);
                        pb.words[pc * 2 + 1] = cf_tex(words.size() / 4);
                    };
                    std::vector<uint32_t> words;
                    push_tex_sample(words, 0x13, 160, 0, 10, 20);
                    clause(2, words);
                    words.clear();
                    push_tex_sample(words, 0x0E, 160, 0, 12, 0);
                    words[2] = (words[2] & ~(7u << 20)) | (1u << 20);
                    clause(3, words);
                    words.clear();
                    push_tex_sample(words, 0x13, 160, 0, 10, 21);
                    push_tex_sample(words, 0x13, 161, 0, 10, 22);
                    clause(4, words);
                    pb.words[10] = pb.append_qwords({alu_w0(248, 0, 249, 0, true), alu_op2_w1(0x21, 3, 0, false) | 4u});
                    pb.words[11] = 9u << 26;
                    words.clear();
                    push_tex_sample(words, 0x0E, 160, 0, 12, 0);
                    clause(6, words);
                    words.clear();
                    push_tex_sample(words, 0x13, 160, 0, 10, 23);
                    clause(8, words);
                    words.clear();
                    push_tex_sample(words, 0x0E, 160, 0, 12, 0);
                    push_tex_sample(words, 0x13, 160, 0, 10, 24);
                    clause(9, words);
                    auto captured = run_alu_kernel(emitter, {}, 0, 0, 5, "cube_array_exec", &pb, cube_classes);
                    for (uint32_t r = 0; r < 5; ++r) {
                        bool second_cube = r == 1 || r == 3;
                        const float want[] = {(face + 1) * 16 / 255.0f, (second_cube ? 160 : 32) / 255.0f,
                                              (second_cube ? 192 : 64) / 255.0f, 1.0f};
                        for (uint32_t c = 0; c < 4; ++c) {
                            float got = std::bit_cast<float>(captured[r * 4 + c]);
                            if (std::abs(got - want[c]) >= 0.00001f)
                                std::fprintf(stderr, "cube array %s face %u sample %u .%c: %g, want %g\n",
                                             emitter ? "direct" : "shaderc", face, r, "xyzw"[c], got, want[c]);
                            assert(std::abs(got - want[c]) < 0.00001f);
                        }
                    }
                }
            }
            vkDestroyImageView(dev, cube_view, nullptr);
            vkDestroyImage(dev, cube_image, nullptr);
            vkFreeMemory(dev, cube_memory, nullptr);
        }
        vkDestroySampler(dev, sampler, nullptr);
        vkDestroyImageView(dev, tex_view, nullptr);
        vkDestroyImage(dev, tex_img, nullptr);
        vkFreeMemory(dev, tex_mem, nullptr);
    }

    vkDestroyDescriptorPool(dev, desc_pool, nullptr);
    vkDestroyPipelineLayout(dev, pipe_layout, nullptr);
    vkDestroyDescriptorSetLayout(dev, set0_layout, nullptr);
    vkUnmapMemory(dev, buf_mem);
    vkDestroyBuffer(dev, buf, nullptr);
    vkFreeMemory(dev, buf_mem, nullptr);
    vkDestroyCommandPool(dev, cmd_pool, nullptr);
    vkDestroyDevice(dev, nullptr);
    vkDestroyInstance(instance, nullptr);
    std::puts("gx2_shader_abi_test: StreamCapture & ES/GS/Copy Vulkan execution fixtures passed");
}

// What both Direct vs Shaderc tests draw with: a 4x4 sampled texture, an RGBA8 target and the bindless set.
struct ParityRig {
    TestGpu gpu;
    VkImage tex_img = VK_NULL_HANDLE, fb_img = VK_NULL_HANDLE;
    VkDeviceMemory t_mem = VK_NULL_HANDLE, f_mem = VK_NULL_HANDLE;
    VkImageView tex_view = VK_NULL_HANDLE, fb_view = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl0 = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkDescriptorPool dp = VK_NULL_HANDLE;
    VkDescriptorSet ds0 = VK_NULL_HANDLE;
};

ParityRig create_parity_rig(uint32_t fb_size) {
    ParityRig rig;
    rig.gpu = create_test_gpu(VK_QUEUE_GRAPHICS_BIT, true, 256u * 1024u);
    const TestGpu &gpu = rig.gpu;
    const VkDevice dev = gpu.dev;

    VkImageCreateInfo img_ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                             nullptr,
                             0,
                             VK_IMAGE_TYPE_2D,
                             VK_FORMAT_R8G8B8A8_UNORM,
                             {4, 4, 1},
                             1,
                             1,
                             VK_SAMPLE_COUNT_1_BIT,
                             VK_IMAGE_TILING_OPTIMAL,
                             VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                             VK_SHARING_MODE_EXCLUSIVE,
                             0,
                             nullptr,
                             VK_IMAGE_LAYOUT_UNDEFINED};
    assert(vkCreateImage(dev, &img_ci, nullptr, &rig.tex_img) == VK_SUCCESS);
    img_ci.extent = {fb_size, fb_size, 1};
    img_ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    assert(vkCreateImage(dev, &img_ci, nullptr, &rig.fb_img) == VK_SUCCESS);
    VkMemoryRequirements t_req{}, f_req{};
    vkGetImageMemoryRequirements(dev, rig.tex_img, &t_req);
    vkGetImageMemoryRequirements(dev, rig.fb_img, &f_req);
    VkMemoryAllocateInfo t_ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, t_req.size,
                              find_mem(gpu.mem_props, t_req.memoryTypeBits, 0)};
    VkMemoryAllocateInfo f_ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, nullptr, f_req.size,
                              find_mem(gpu.mem_props, f_req.memoryTypeBits, 0)};
    assert(vkAllocateMemory(dev, &t_ai, nullptr, &rig.t_mem) == VK_SUCCESS);
    assert(vkAllocateMemory(dev, &f_ai, nullptr, &rig.f_mem) == VK_SUCCESS);
    assert(vkBindImageMemory(dev, rig.tex_img, rig.t_mem, 0) == VK_SUCCESS);
    assert(vkBindImageMemory(dev, rig.fb_img, rig.f_mem, 0) == VK_SUCCESS);
    VkImageViewCreateInfo iv_ci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                nullptr,
                                0,
                                rig.tex_img,
                                VK_IMAGE_VIEW_TYPE_2D,
                                VK_FORMAT_R8G8B8A8_UNORM,
                                {},
                                {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    assert(vkCreateImageView(dev, &iv_ci, nullptr, &rig.tex_view) == VK_SUCCESS);
    iv_ci.image = rig.fb_img;
    assert(vkCreateImageView(dev, &iv_ci, nullptr, &rig.fb_view) == VK_SUCCESS);
    rig.sampler = make_nearest_sampler(dev);

    std::array<VkDescriptorSetLayoutBinding, 2> b0{{
        {gx2::abi::kBindlessImageBinding, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16u, VK_SHADER_STAGE_ALL, nullptr},
        {gx2::abi::kBindlessSamplerBinding, VK_DESCRIPTOR_TYPE_SAMPLER, 16u, VK_SHADER_STAGE_ALL, nullptr},
    }};
    VkDescriptorBindingFlags bf0[2]{VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT,
                                    VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT};
    VkDescriptorSetLayoutBindingFlagsCreateInfo bfi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
                                                    nullptr, 2, bf0};
    VkDescriptorSetLayoutCreateInfo dsl0_ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, &bfi, 0, 2, b0.data()};
    assert(vkCreateDescriptorSetLayout(dev, &dsl0_ci, nullptr, &rig.dsl0) == VK_SUCCESS);
    VkPushConstantRange pcr{VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT, 0,
                            sizeof(gx2::abi::PushConstants)};
    VkPipelineLayoutCreateInfo pl_ci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &rig.dsl0, 1, &pcr};
    assert(vkCreatePipelineLayout(dev, &pl_ci, nullptr, &rig.pl) == VK_SUCCESS);
    std::array<VkDescriptorPoolSize, 2> dps{
        {{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16u}, {VK_DESCRIPTOR_TYPE_SAMPLER, 16u}}};
    VkDescriptorPoolCreateInfo dp_ci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1, 2, dps.data()};
    assert(vkCreateDescriptorPool(dev, &dp_ci, nullptr, &rig.dp) == VK_SUCCESS);
    VkDescriptorSetAllocateInfo dsa_i{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, rig.dp, 1, &rig.dsl0};
    assert(vkAllocateDescriptorSets(dev, &dsa_i, &rig.ds0) == VK_SUCCESS);
    VkDescriptorImageInfo d_img{VK_NULL_HANDLE, rig.tex_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkDescriptorImageInfo d_smp{rig.sampler, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
    std::array<VkWriteDescriptorSet, 2> dw{{
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, rig.ds0, gx2::abi::kBindlessImageBinding, 0u, 1u,
         VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &d_img, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, rig.ds0, gx2::abi::kBindlessSamplerBinding, 0u, 1u,
         VK_DESCRIPTOR_TYPE_SAMPLER, &d_smp, nullptr, nullptr},
    }};
    vkUpdateDescriptorSets(dev, 2, dw.data(), 0, nullptr);
    return rig;
}

VkPipeline make_parity_pipe(const ParityRig &rig, const std::vector<uint32_t> &vs_spv,
                            const std::vector<uint32_t> &ps_spv) {
    VkShaderModule vm = VK_NULL_HANDLE, pm = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, vs_spv.size() * 4,
                                vs_spv.data()};
    assert(vkCreateShaderModule(rig.gpu.dev, &ci, nullptr, &vm) == VK_SUCCESS);
    ci.codeSize = ps_spv.size() * 4;
    ci.pCode = ps_spv.data();
    assert(vkCreateShaderModule(rig.gpu.dev, &ci, nullptr, &pm) == VK_SUCCESS);
    std::array<VkPipelineShaderStageCreateInfo, 2> st{{
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vm, "main",
         nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, pm, "main",
         nullptr},
    }};
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0,
                                              VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
    VkPipelineViewportStateCreateInfo vp{
        VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr};
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                              nullptr,
                                              0,
                                              VK_FALSE,
                                              VK_FALSE,
                                              VK_POLYGON_MODE_FILL,
                                              VK_CULL_MODE_NONE,
                                              VK_FRONT_FACE_COUNTER_CLOCKWISE,
                                              VK_FALSE,
                                              0,
                                              0,
                                              0,
                                              1.0f};
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, nullptr, 0,
                                            VK_SAMPLE_COUNT_1_BIT};
    VkPipelineColorBlendAttachmentState cba{};
    cba.colorWriteMask = 0xF;
    VkPipelineColorBlendStateCreateInfo cb{
        VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, nullptr, 0, VK_FALSE, VK_LOGIC_OP_COPY, 1, &cba};
    std::array<VkDynamicState, 2> dyn_s{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0, 2,
                                         dyn_s.data()};
    VkFormat fmt = VK_FORMAT_R8G8B8A8_UNORM;
    VkPipelineRenderingCreateInfo rend{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                                       nullptr,
                                       0,
                                       1,
                                       &fmt,
                                       VK_FORMAT_UNDEFINED,
                                       VK_FORMAT_UNDEFINED};
    VkGraphicsPipelineCreateInfo gp{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                                    &rend,
                                    0,
                                    2,
                                    st.data(),
                                    &vi,
                                    &ia,
                                    nullptr,
                                    &vp,
                                    &rs,
                                    &ms,
                                    nullptr,
                                    &cb,
                                    &dyn,
                                    rig.pl,
                                    VK_NULL_HANDLE,
                                    0,
                                    VK_NULL_HANDLE,
                                    -1};
    VkPipeline p = VK_NULL_HANDLE;
    assert(vkCreateGraphicsPipelines(rig.gpu.dev, VK_NULL_HANDLE, 1, &gp, nullptr, &p) == VK_SUCCESS);
    vkDestroyShaderModule(rig.gpu.dev, pm, nullptr);
    vkDestroyShaderModule(rig.gpu.dev, vm, nullptr);
    return p;
}

void destroy_parity_rig(const ParityRig &rig) {
    const VkDevice dev = rig.gpu.dev;
    vkDestroyDescriptorPool(dev, rig.dp, nullptr);
    vkDestroyPipelineLayout(dev, rig.pl, nullptr);
    vkDestroyDescriptorSetLayout(dev, rig.dsl0, nullptr);
    vkDestroySampler(dev, rig.sampler, nullptr);
    vkDestroyImageView(dev, rig.fb_view, nullptr);
    vkDestroyImageView(dev, rig.tex_view, nullptr);
    vkDestroyImage(dev, rig.fb_img, nullptr);
    vkDestroyImage(dev, rig.tex_img, nullptr);
    vkFreeMemory(dev, rig.t_mem, nullptr);
    vkFreeMemory(dev, rig.f_mem, nullptr);
    destroy_test_gpu(rig.gpu);
}

void test_direct_vs_shaderc_vulkan_parity() {
    // Compare live Vulkan 1.3 draw output of Shaderc vs Direct SPIR-V across:
    // Case A: Vertex FetchRecord pulling (pos + UNORM8x4 color), kcache cbuffer scale,
    //         VS MUL, PS bindless 2D SAMPLE texture, and PS KILLE conditional discard.
    // Case B: Dispatch control-flow mode (CF CALL/RETURN) drawing a tinted quad.

    ProgramBuilder vs_a_pb;
    vs_a_pb.add_cf(0u, cf_call_fs());
    vs_a_pb.add_cf(0, 0);
    vs_a_pb.add_cf(cf_export_lo(60, 1, 1), cf_export_hi(false, 0, 1, 2, 3));
    vs_a_pb.add_cf(cf_export_lo(0, 2, 3), cf_export_hi(true, 0, 1, 2, 3));
    std::vector<uint32_t> vs_a_alu = {
        alu_w0(2, 0, 128, 0, false), alu_op2_w1(0x01, 3, 0), alu_w0(2, 1, 128, 1, false), alu_op2_w1(0x01, 3, 1),
        alu_w0(2, 2, 128, 2, false), alu_op2_w1(0x01, 3, 2), alu_w0(2, 3, 128, 3, true),  alu_op2_w1(0x01, 3, 3),
    };
    uint32_t vs_a_alu_q = vs_a_pb.append_qwords(vs_a_alu);
    vs_a_pb.words[2] = vs_a_alu_q | (2u << 30);
    vs_a_pb.words[3] = cf_alu(4);
    uint32_t vs_a_regs[52]{};
    vs_a_regs[4] = 0u | (99u << 8) | (99u << 16) | (99u << 24);
    vs_a_regs[16] = 2u;
    vs_a_regs[17] = 0u;
    vs_a_regs[18] = 1u;
    auto vs_a_code = vs_a_pb.bytes();
    gx2::VsTranslateInput vs_a_in{};
    vs_a_in.code = vs_a_code.data();
    vs_a_in.size = static_cast<uint32_t>(vs_a_code.size());
    vs_a_in.regs = vs_a_regs;
    vs_a_in.reg_count = 52u;
    vs_a_in.register_draw = true;

    ProgramBuilder ps_a_pb;
    ps_a_pb.add_cf(0, 0);
    ps_a_pb.add_cf(0, 0);
    ps_a_pb.add_cf(cf_export_lo(0, 0, 2), cf_export_hi(true, 0, 1, 2, 3));
    std::vector<uint32_t> ps_a_tex;
    push_tex_sample(ps_a_tex, 0x10, 0, 0, 0, 1);
    uint32_t ps_a_tq = ps_a_pb.append_qwords(ps_a_tex);
    ps_a_pb.words[0] = ps_a_tq;
    ps_a_pb.words[1] = cf_tex(1, false);
    float k_thresh = 0.25f;
    uint32_t k_bits = std::bit_cast<uint32_t>(k_thresh);
    // Group 0: R2.xyzw = R1.xyzw * R0.xyzw (4 slots)
    // Group 1: R3.x = SETGE(R0.x, literal k_bits) [op 0x0A] (1 inst + 1 literal = 2 slots)
    // Group 2: KILLE R3.x, 0.0 (src1=248) [op 0x2C] (1 slot) -> total 7 slots
    std::vector<uint32_t> ps_a_alu = {
        alu_w0(1, 0, 0, 0, false),
        alu_op2_w1(0x01, 2, 0),
        alu_w0(1, 1, 0, 1, false),
        alu_op2_w1(0x01, 2, 1),
        alu_w0(1, 2, 0, 2, false),
        alu_op2_w1(0x01, 2, 2),
        alu_w0(1, 3, 0, 3, true),
        alu_op2_w1(0x01, 2, 3),
        alu_w0(0, 0, 253, 0, true),
        alu_op2_w1(0x0A, 3, 0),
        k_bits,
        0u,
        alu_w0(3, 0, 248, 0, true),
        alu_op2_w1(0x2C, 3, 0, false),
    };
    uint32_t ps_a_aq = ps_a_pb.append_qwords(ps_a_alu);
    ps_a_pb.words[2] = ps_a_aq;
    ps_a_pb.words[3] = cf_alu(7);
    uint32_t ps_a_regs[41]{};
    ps_a_regs[4] = 1u;
    ps_a_regs[5] = 0u;
    uint32_t ps_a_dims[16]{};
    ps_a_dims[0] = gx2::kSampler2D;
    gx2::abi::NumericClass cc_a[8]{};
    auto ps_a_code = ps_a_pb.bytes();

    ProgramBuilder vs_b_pb;
    vs_b_pb.add_cf(0u, cf_call_fs());                                        // CF0: pull attributes into R1
    vs_b_pb.add_cf(5u, (0x12u << 23));                                       // CF1: CALL addr=5
    vs_b_pb.add_cf(cf_export_lo(60, 1, 1), cf_export_hi(false, 0, 1, 2, 3)); // CF2: POS R1
    vs_b_pb.add_cf(cf_export_lo(0, 2, 2), cf_export_hi(true, 0, 1, 2, 3));   // CF3: PARAM0 R2 DONE
    vs_b_pb.add_cf(0u, cf_nop(true));                                        // CF4: NOP DONE
    vs_b_pb.add_cf(0u, 0u);                                                  // CF5: ALU R2 = (0.25, 0.5, 0.75, 1.0)
    vs_b_pb.add_cf(0u, (0x14u << 23));                                       // CF6: RETURN
    std::vector<uint32_t> vs_b_alu = {
        alu_w0(253, 0, 249, 0, false),  alu_op2_w1(0x19, 2, 0),         alu_w0(253, 1, 249, 0, false),
        alu_op2_w1(0x19, 2, 1),         alu_w0(253, 2, 249, 0, false),  alu_op2_w1(0x19, 2, 2),
        alu_w0(249, 0, 249, 0, true),   alu_op2_w1(0x19, 2, 3),         std::bit_cast<uint32_t>(0.25f),
        std::bit_cast<uint32_t>(0.50f), std::bit_cast<uint32_t>(0.75f), 0u,
    };
    uint32_t vs_b_aq = vs_b_pb.append_qwords(vs_b_alu);
    vs_b_pb.words[10] = vs_b_aq;
    vs_b_pb.words[11] = cf_alu(6);
    uint32_t vs_b_regs[52]{};
    vs_b_regs[4] = 0u | (99u << 8) | (99u << 16) | (99u << 24);
    vs_b_regs[16] = 1u;
    vs_b_regs[17] = 0u;
    auto vs_b_code = vs_b_pb.bytes();
    gx2::VsTranslateInput vs_b_in{};
    vs_b_in.code = vs_b_code.data();
    vs_b_in.size = static_cast<uint32_t>(vs_b_code.size());
    vs_b_in.regs = vs_b_regs;
    vs_b_in.reg_count = 52u;
    vs_b_in.register_draw = true;

    ProgramBuilder ps_b_pb;
    ps_b_pb.add_cf(cf_export_lo(0, 0, 0), cf_export_hi(true, 0, 1, 2, 3));
    uint32_t ps_b_regs[41]{};
    ps_b_regs[4] = 1u;
    ps_b_regs[5] = 0u;
    auto ps_b_code = ps_b_pb.bytes();

    gx2::abi::StageCompileOptions opt_s{}, opt_d{};
    opt_s.emitter = gx2::abi::SpirvEmitter::Shaderc;
    opt_d.emitter = gx2::abi::SpirvEmitter::Direct;

    auto vs_a_s = gx2::translate_vs(vs_a_in, opt_s), vs_a_d = gx2::translate_vs(vs_a_in, opt_d);
    assert(vs_a_s.error.empty() && vs_a_d.error.empty());
    run_spirv_val(vs_a_s.spirv, "parity_vs_a_shaderc");
    run_spirv_val(vs_a_d.spirv, "parity_vs_a_direct");
    std::string diag;
    assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(vs_a_d.spirv), diag, &vs_a_d.reflection));

    gx2::PsTranslateInput ps_a_in{ps_a_code.data(),
                                  uint32_t(ps_a_code.size()),
                                  ps_a_regs,
                                  41,
                                  vs_a_s.reflection.varyings,
                                  ps_a_dims,
                                  nullptr,
                                  cc_a,
                                  true};
    auto ps_a_s = gx2::translate_ps(ps_a_in, opt_s), ps_a_d = gx2::translate_ps(ps_a_in, opt_d);
    assert(ps_a_s.error.empty() && ps_a_d.error.empty());
    run_spirv_val(ps_a_s.spirv, "parity_ps_a_shaderc");
    run_spirv_val(ps_a_d.spirv, "parity_ps_a_direct");
    assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(ps_a_d.spirv), diag, nullptr, &ps_a_d.reflection));

    auto vs_b_s = gx2::translate_vs(vs_b_in, opt_s), vs_b_d = gx2::translate_vs(vs_b_in, opt_d);
    assert(vs_b_s.error.empty() && vs_b_d.error.empty());
    assert(vs_b_d.glsl.find("switch (pc)") != std::string::npos);
    run_spirv_val(vs_b_s.spirv, "parity_vs_b_shaderc");
    run_spirv_val(vs_b_d.spirv, "parity_vs_b_direct");
    assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(vs_b_d.spirv), diag, &vs_b_d.reflection));

    gx2::PsTranslateInput ps_b_in{ps_b_code.data(),
                                  uint32_t(ps_b_code.size()),
                                  ps_b_regs,
                                  41,
                                  vs_b_s.reflection.varyings,
                                  nullptr,
                                  nullptr,
                                  cc_a,
                                  true};
    auto ps_b_s = gx2::translate_ps(ps_b_in, opt_s), ps_b_d = gx2::translate_ps(ps_b_in, opt_d);
    assert(ps_b_s.error.empty() && ps_b_d.error.empty());
    run_spirv_val(ps_b_d.spirv, "parity_ps_b_direct");

    const ParityRig rig = create_parity_rig(16);
    const VkDevice dev = rig.gpu.dev;
    const VkQueue queue = rig.gpu.queue;
    const VkCommandBuffer cmd = rig.gpu.cmd;
    const VkBuffer buf = rig.gpu.buf;
    uint8_t *const mapped = rig.gpu.mapped;
    const uint64_t bda = rig.gpu.bda;
    const VkImage fb_img = rig.fb_img;
    const VkImageView fb_view = rig.fb_view;
    const VkPipelineLayout pl = rig.pl;
    const VkDescriptorSet ds0 = rig.ds0;
    const VkImage tex_img = rig.tex_img;

    float scale_v4[4] = {1.0f, 0.5f, 1.0f, 1.0f};
    std::memcpy(mapped + 0x1000, scale_v4, sizeof(scale_v4));
    float quad_pos[6 * 4] = {
        -1.f, -1.f, 0.f, 1.f, 1.f, -1.f, 0.f, 1.f, 1.f,  1.f, 0.f, 1.f,
        -1.f, -1.f, 0.f, 1.f, 1.f, 1.f,  0.f, 1.f, -1.f, 1.f, 0.f, 1.f,
    };
    std::memcpy(mapped + 0x2000, quad_pos, sizeof(quad_pos));
    uint8_t quad_col[6 * 4] = {
        0, 255, 128, 255, 255, 255, 128, 255, 255, 255, 128, 255,
        0, 255, 128, 255, 255, 255, 128, 255, 0,   255, 128, 255,
    };
    std::memcpy(mapped + 0x3000, quad_col, sizeof(quad_col));
    std::array<gx2::abi::BlockRef, 32> blocks{};
    blocks[0].address = gx2::abi::make_bda(bda + 0x1000);
    blocks[0].vector_count = 1u;
    std::memcpy(mapped + 0x0400, blocks.data(), sizeof(blocks));
    gx2::abi::TextureRecord tex_rec{};
    tex_rec.image_slot = 0u;
    tex_rec.sampler_slot = 0u;
    tex_rec.map[0] = 0u;
    tex_rec.map[1] = 1u;
    tex_rec.map[2] = 2u;
    tex_rec.map[3] = 3u;
    std::memcpy(mapped + 0x0800, &tex_rec, sizeof(tex_rec));
    gx2::abi::StageData vs_st{}, ps_st{};
    vs_st.blocks = gx2::abi::make_bda(bda + 0x0400);
    vs_st.viewport[0] = 1.0f;
    vs_st.viewport[1] = 1.0f;
    ps_st.textures = gx2::abi::make_bda(bda + 0x0800);
    ps_st.alpha[0] = 7.0f;
    std::memcpy(mapped + 0x0000, &vs_st, sizeof(vs_st));
    std::memcpy(mapped + 0x0200, &ps_st, sizeof(ps_st));
    gx2::abi::FetchRecord frecs[2]{};
    frecs[0].address = gx2::abi::make_bda(bda + 0x2000);
    frecs[0].byte_length = sizeof(quad_pos);
    frecs[0].stride = 16u;
    frecs[0].format = gx2::abi::pack_fetch_format(0x23u, gx2::abi::FetchNumFormat::Scaled, false, 0u, true,
                                                  gx2::abi::IndexMode::Vertex);
    frecs[0].selectors = gx2::abi::pack_fetch_selectors(0, 1, 2, 3);
    frecs[1].address = gx2::abi::make_bda(bda + 0x3000);
    frecs[1].byte_length = sizeof(quad_col);
    frecs[1].stride = 4u;
    frecs[1].format = gx2::abi::pack_fetch_format(0x1Au, gx2::abi::FetchNumFormat::Normalized, false, 0u, true,
                                                  gx2::abi::IndexMode::Vertex);
    frecs[1].selectors = gx2::abi::pack_fetch_selectors(0, 1, 2, 3);
    std::memcpy(mapped + 0x0900, frecs, sizeof(frecs));
    uint8_t texels[4 * 4 * 4]{};
    for (int i = 0; i < 16; ++i) {
        texels[i * 4 + 0] = 255;
        texels[i * 4 + 1] = 255;
        texels[i * 4 + 2] = 128;
        texels[i * 4 + 3] = 255;
    }
    std::memcpy(mapped + 0x4000, texels, sizeof(texels));

    VkPipeline pipe_a_s = make_parity_pipe(rig, vs_a_s.spirv, ps_a_s.spirv);
    VkPipeline pipe_a_d = make_parity_pipe(rig, vs_a_d.spirv, ps_a_d.spirv);
    VkPipeline pipe_b_s = make_parity_pipe(rig, vs_b_s.spirv, ps_b_s.spirv);
    VkPipeline pipe_b_d = make_parity_pipe(rig, vs_b_d.spirv, ps_b_d.spirv);

    auto run_draw = [&](VkPipeline pipe, uint32_t fetch_cnt, uint32_t readback_off, int32_t base_vertex = 0,
                        uint32_t start_instance = 0, uint32_t instances = 1) {
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                    VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        assert(vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS);
        VkImageSubresourceRange sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (readback_off == 0x5000u) {
            VkImageMemoryBarrier to_dst{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                        nullptr,
                                        0,
                                        VK_ACCESS_TRANSFER_WRITE_BIT,
                                        VK_IMAGE_LAYOUT_UNDEFINED,
                                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                        VK_QUEUE_FAMILY_IGNORED,
                                        VK_QUEUE_FAMILY_IGNORED,
                                        tex_img,
                                        sub};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                                 0, nullptr, 1, &to_dst);
            VkBufferImageCopy cp_tex{0x4000, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {4, 4, 1}};
            vkCmdCopyBufferToImage(cmd, buf, tex_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp_tex);
            VkImageMemoryBarrier to_ro{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                       nullptr,
                                       VK_ACCESS_TRANSFER_WRITE_BIT,
                                       VK_ACCESS_SHADER_READ_BIT,
                                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                       VK_QUEUE_FAMILY_IGNORED,
                                       VK_QUEUE_FAMILY_IGNORED,
                                       tex_img,
                                       sub};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
                                 nullptr, 0, nullptr, 1, &to_ro);
        }
        VkImageMemoryBarrier to_att{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                    nullptr,
                                    0,
                                    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                    VK_IMAGE_LAYOUT_UNDEFINED,
                                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    VK_QUEUE_FAMILY_IGNORED,
                                    VK_QUEUE_FAMILY_IGNORED,
                                    fb_img,
                                    sub};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
                             0, nullptr, 0, nullptr, 1, &to_att);
        VkRenderingAttachmentInfo att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        att.imageView = fb_view;
        att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att.clearValue.color = {{1.0f, 0.0f, 0.0f, 1.0f}};
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {16, 16}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &att;
        vkCmdBeginRendering(cmd, &ri);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &ds0, 0, nullptr);
        VkViewport vp{0.0f, 0.0f, 16.0f, 16.0f, 0.0f, 1.0f};
        VkRect2D sc{{0, 0}, {16, 16}};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &sc);
        gx2::abi::PushConstants pc{};
        pc.vertex_stage = gx2::abi::make_bda(bda + 0x0000);
        pc.fragment_stage = gx2::abi::make_bda(bda + 0x0200);
        pc.fetch_records = gx2::abi::make_bda(bda + 0x0900);
        pc.fetch_record_count = fetch_cnt;
        pc.base_vertex = base_vertex;
        pc.start_instance = start_instance;
        vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        vkCmdDraw(cmd, 6u, instances, 0u, 0u);
        vkCmdEndRendering(cmd);
        VkImageMemoryBarrier to_src{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                    nullptr,
                                    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                    VK_ACCESS_TRANSFER_READ_BIT,
                                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                    VK_QUEUE_FAMILY_IGNORED,
                                    VK_QUEUE_FAMILY_IGNORED,
                                    fb_img,
                                    sub};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &to_src);
        VkBufferImageCopy rd{readback_off, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {16, 16, 1}};
        vkCmdCopyImageToBuffer(cmd, fb_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &rd);
        assert(vkEndCommandBuffer(cmd) == VK_SUCCESS);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr};
        assert(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
        assert(vkQueueWaitIdle(queue) == VK_SUCCESS);
        assert(vkResetCommandBuffer(cmd, 0) == VK_SUCCESS);
    };

    run_draw(pipe_a_s, 2u, 0x5000u);
    run_draw(pipe_a_d, 2u, 0x6000u);
    run_draw(pipe_b_s, 1u, 0x7000u);
    run_draw(pipe_b_d, 1u, 0x8000u);

    const uint8_t *px_as = mapped + 0x5000, *px_ad = mapped + 0x6000;
    const size_t right_idx = (8u * 16u + 15u) * 4u;
    if (!(px_ad[0] == 255u && px_ad[1] == 0u && px_ad[2] == 0u && px_ad[3] == 255u) ||
        !(px_ad[right_idx + 0] >= 245u && std::abs(int(px_ad[right_idx + 1]) - 128) <= 2 &&
          std::abs(int(px_ad[right_idx + 2]) - 64) <= 2 && px_ad[right_idx + 3] == 255u) ||
        std::memcmp(px_as, px_ad, 16u * 16u * 4u) != 0) {
        std::fprintf(stderr,
                     "Case A px_as[0]=(%u,%u,%u,%u) px_ad[0]=(%u,%u,%u,%u) | "
                     "px_as[right]=(%u,%u,%u,%u) px_ad[right]=(%u,%u,%u,%u)\n",
                     px_as[0], px_as[1], px_as[2], px_as[3], px_ad[0], px_ad[1], px_ad[2], px_ad[3], px_as[right_idx],
                     px_as[right_idx + 1], px_as[right_idx + 2], px_as[right_idx + 3], px_ad[right_idx],
                     px_ad[right_idx + 1], px_ad[right_idx + 2], px_ad[right_idx + 3]);
        assert(false);
    }

    const uint8_t *px_bs = mapped + 0x7000, *px_bd = mapped + 0x8000;
    assert(std::abs(int(px_bd[0]) - 64) <= 1 && std::abs(int(px_bd[1]) - 128) <= 1 &&
           std::abs(int(px_bd[2]) - 191) <= 1 && px_bd[3] == 255u);
    assert(std::memcmp(px_bs, px_bd, 16u * 16u * 4u) == 0);

    auto compare_fetch = [&](int32_t base = 0, uint32_t start = 0, uint32_t instances = 1) {
        std::memcpy(mapped + 0x0900, frecs, sizeof(frecs));
        auto fixed = opt_d;
        for (const auto &rec : frecs) fixed.fetch_formats.push_back({rec.format, rec.selectors});
        auto stage = gx2::translate_vs(vs_a_in, fixed);
        assert(stage.error.empty() && stage.spirv.size() < vs_a_d.spirv.size());
        run_spirv_val(stage.spirv, "parity_vs_fixed");
        auto pipe = make_parity_pipe(rig, stage.spirv, ps_a_d.spirv);
        run_draw(pipe_a_d, 2u, 0x5000u, base, start, instances);
        run_draw(pipe, 2u, 0x6000u, base, start, instances);
        assert(std::memcmp(px_as, px_ad, 16u * 16u * 4u) == 0);
        vkDestroyPipeline(dev, pipe, nullptr);
    };
    compare_fetch();
    compare_fetch(-1);
    compare_fetch(1);
    compare_fetch(INT32_MAX);
    frecs[1].selectors = gx2::abi::pack_fetch_selectors(2, 1, 4, 5);
    frecs[1].divisor = 1;
    frecs[1].format = gx2::abi::pack_fetch_format(0x1a, gx2::abi::FetchNumFormat::Normalized, false, 0, true,
                                                  gx2::abi::IndexMode::InstanceDivided);
    compare_fetch(0, 2, 2);
    compare_fetch(0, UINT32_MAX, 2);
    compare_fetch(0, 1u << 30);
    for (uint32_t format : {0x1a, 0x19, 0x1b, 0x0f, 0x10, 0x20}) {
        frecs[1].format = gx2::abi::pack_fetch_format(format, gx2::abi::FetchNumFormat::Normalized, true, format & 3,
                                                      true, gx2::abi::IndexMode::InstanceDivided);
        compare_fetch();
    }
    frecs[0].byte_length -= 1;
    compare_fetch();

    vkDestroyPipeline(dev, pipe_b_d, nullptr);
    vkDestroyPipeline(dev, pipe_b_s, nullptr);
    vkDestroyPipeline(dev, pipe_a_d, nullptr);
    vkDestroyPipeline(dev, pipe_a_s, nullptr);
    destroy_parity_rig(rig);
    std::puts("gx2_shader_abi_test: Direct vs Shaderc live Vulkan 1.3 draw parity passed");
}

void test_direct_vs_shaderc_control_flow_parity() {
    // Differential GPU control-flow checks comparing Shaderc vs Direct on live Vulkan 1.3.
    // Pass-through fullscreen VS pulling float4 pos from FetchRecord[0].
    ProgramBuilder vs_pb;
    vs_pb.add_cf(0u, cf_call_fs());
    vs_pb.add_cf(cf_export_lo(60, 1, 1), cf_export_hi(true, 0, 1, 2, 3));
    uint32_t vs_regs[52]{};
    vs_regs[16] = 1u;
    vs_regs[17] = 0u;
    auto vs_code = vs_pb.bytes();
    gx2::VsTranslateInput vs_in{
        vs_code.data(), uint32_t(vs_code.size()), vs_regs, 52u, nullptr, nullptr, true, false, false, false, false,
        false,          gx2::RingStage::None,     0u};

    gx2::abi::StageCompileOptions opt_s{}, opt_d{};
    opt_s.emitter = gx2::abi::SpirvEmitter::Shaderc;
    opt_d.emitter = gx2::abi::SpirvEmitter::Direct;
    auto vs_s = gx2::translate_vs(vs_in, opt_s);
    auto vs_d = gx2::translate_vs(vs_in, opt_d);
    assert(vs_s.error.empty() && vs_d.error.empty());

    auto make_ps_base = [&](ProgramBuilder &pb, const char *label) {
        uint32_t ps_regs[41]{};
        gx2::abi::NumericClass cc[8]{};
        auto code = pb.bytes();
        gx2::PsTranslateInput pin{
            code.data(), uint32_t(code.size()), ps_regs, 41u, vs_s.reflection.varyings, nullptr, nullptr, cc, true};
        auto s = gx2::translate_ps(pin, opt_s);
        auto d = gx2::translate_ps(pin, opt_d);
        assert(s.error.empty() && d.error.empty());
        run_spirv_val(s.spirv, label);
        run_spirv_val(d.spirv, label);
        std::string diag;
        assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(d.spirv), diag, nullptr, &d.reflection));
        return std::make_pair(std::move(s), std::move(d));
    };

    // Structural guard against unconditional infinite loops (every OpLoopMerge merge label
    // must be targeted by at least one branch or switch inside a function).
    auto has_all_loops_bounded = [](const std::vector<uint32_t> &spv) {
        std::vector<uint32_t> loop_merges;
        std::vector<uint32_t> branch_targets;
        for_each_inst(spv, [&](spv::Op op, const uint32_t *inst) {
            const uint32_t wc = inst[0] >> 16;
            if (op == spv::Op::OpLoopMerge && wc >= 3) {
                loop_merges.push_back(inst[1]);
            } else if (op == spv::Op::OpBranch && wc >= 2) {
                branch_targets.push_back(inst[1]);
            } else if (op == spv::Op::OpBranchConditional && wc >= 4) {
                branch_targets.push_back(inst[2]);
                branch_targets.push_back(inst[3]);
            } else if (op == spv::Op::OpSwitch && wc >= 3) {
                branch_targets.push_back(inst[2]);
                for (uint32_t k = 4; k < wc; k += 2) branch_targets.push_back(inst[k]);
            }
        });
        for (uint32_t m : loop_merges) {
            if (std::find(branch_targets.begin(), branch_targets.end(), m) == branch_targets.end()) return false;
        }
        return true;
    };

    // Case 1: DX10 loop without an exit must cap cleanly via dispatch (not hang GPU).
    // CF0: ALU (R2 = (0, 1, 0, 1))
    // CF1: EXPORT COLOR0 R2 (not done)
    // CF2: LOOP_START_DX10 (addr=5 -> end=4)
    // CF3: ALU (R1.x = R1.x + 1.0)
    // CF4: END_LOOP (addr=3, cond=0)
    // CF5: EXPORT_DONE COLOR0 R3 (zeros) -> never reached once loop hits 1,048,576 steps.
    ProgramBuilder cf1_pb;
    cf1_pb.add_cf(0u, 0u);
    cf1_pb.add_cf(cf_export_lo(0, 0, 2), cf_export_hi(false, 0, 1, 2, 3));
    cf1_pb.add_cf(5u, (6u << 23));
    cf1_pb.add_cf(0u, 0u);
    cf1_pb.add_cf(3u, (5u << 23));
    cf1_pb.add_cf(cf_export_lo(0, 0, 3), cf_export_hi(true, 0, 1, 2, 3));
    std::vector<uint32_t> cf1_alu_out = {
        alu_w0(248, 0, 248, 0, false), alu_op2_w1(0x19, 2, 0), alu_w0(249, 0, 248, 0, false), alu_op2_w1(0x19, 2, 1),
        alu_w0(248, 0, 248, 0, false), alu_op2_w1(0x19, 2, 2), alu_w0(249, 0, 248, 0, true),  alu_op2_w1(0x19, 2, 3),
    };
    uint32_t cf1_oq = cf1_pb.append_qwords(cf1_alu_out);
    cf1_pb.words[0] = cf1_oq;
    cf1_pb.words[1] = cf_alu(4);
    std::vector<uint32_t> cf1_alu_loop = {
        alu_w0(1, 0, 249, 0, true),
        alu_op2_w1(0x00, 1, 0),
    };
    uint32_t cf1_lq = cf1_pb.append_qwords(cf1_alu_loop);
    cf1_pb.words[6] = cf1_lq;
    cf1_pb.words[7] = cf_alu(1);
    auto [ps1_s, ps1_d] = make_ps_base(cf1_pb, "cf_dx10_no_exit");
    assert(has_all_loops_bounded(ps1_s.spirv));
    if (!has_all_loops_bounded(ps1_d.spirv)) {
        std::fprintf(stderr, "DX10 exitless loop emitted unbounded SPIR-V backedge in Direct emitter\n");
        assert(false);
    }

    // Live Vulkan 1.3 execution comparison across control-flow shaders
    const ParityRig rig = create_parity_rig(4);
    const VkDevice dev = rig.gpu.dev;
    const VkQueue queue = rig.gpu.queue;
    const VkCommandBuffer cmd = rig.gpu.cmd;
    const VkBuffer buf = rig.gpu.buf;
    uint8_t *const mapped = rig.gpu.mapped;
    const uint64_t bda = rig.gpu.bda;
    const VkImage fb_img = rig.fb_img;
    const VkImageView fb_view = rig.fb_view;
    const VkPipelineLayout pl = rig.pl;
    const VkDescriptorSet ds0 = rig.ds0;

    float quad_pos[6 * 4] = {
        -1.f, -1.f, 0.f, 1.f, 1.f, -1.f, 0.f, 1.f, 1.f,  1.f, 0.f, 1.f,
        -1.f, -1.f, 0.f, 1.f, 1.f, 1.f,  0.f, 1.f, -1.f, 1.f, 0.f, 1.f,
    };
    std::memcpy(mapped + 0x1000, quad_pos, sizeof(quad_pos));
    gx2::abi::FetchRecord frec{};
    frec.address = gx2::abi::make_bda(bda + 0x1000);
    frec.byte_length = sizeof(quad_pos);
    frec.stride = 16u;
    frec.format = gx2::abi::pack_fetch_format(0x23u, gx2::abi::FetchNumFormat::Scaled, false, 0u, true,
                                              gx2::abi::IndexMode::Vertex);
    frec.selectors = gx2::abi::pack_fetch_selectors(0, 1, 2, 3);
    std::memcpy(mapped + 0x0400, &frec, sizeof(frec));
    gx2::abi::StageData vs_st{}, ps_st{};
    vs_st.viewport[0] = 1.0f;
    vs_st.viewport[1] = 1.0f;
    ps_st.alpha[0] = 7.0f;
    std::memcpy(mapped + 0x0000, &vs_st, sizeof(vs_st));
    std::memcpy(mapped + 0x0200, &ps_st, sizeof(ps_st));

    auto run_pair = [&](const gx2::TranslatedVs &vs, const gx2::TranslatedPs &ps, uint32_t out_off) {
        VkPipeline pipe = make_parity_pipe(rig, vs.spirv, ps.spirv);

        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                    VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        assert(vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS);
        VkImageSubresourceRange sub{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkImageMemoryBarrier to_att{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                    nullptr,
                                    0,
                                    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                    VK_IMAGE_LAYOUT_UNDEFINED,
                                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    VK_QUEUE_FAMILY_IGNORED,
                                    VK_QUEUE_FAMILY_IGNORED,
                                    fb_img,
                                    sub};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
                             0, nullptr, 0, nullptr, 1, &to_att);
        VkRenderingAttachmentInfo att{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        att.imageView = fb_view;
        att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att.clearValue.color = {{0.0f, 0.0f, 0.0f, 0.0f}};
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {4, 4}};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &att;
        vkCmdBeginRendering(cmd, &ri);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl, 0, 1, &ds0, 0, nullptr);
        VkViewport vp_v{0.0f, 0.0f, 4.0f, 4.0f, 0.0f, 1.0f};
        VkRect2D sc{{0, 0}, {4, 4}};
        vkCmdSetViewport(cmd, 0, 1, &vp_v);
        vkCmdSetScissor(cmd, 0, 1, &sc);
        gx2::abi::PushConstants pc{};
        pc.vertex_stage = gx2::abi::make_bda(bda + 0x0000);
        pc.fragment_stage = gx2::abi::make_bda(bda + 0x0200);
        pc.fetch_records = gx2::abi::make_bda(bda + 0x0400);
        pc.fetch_record_count = 1u;
        vkCmdPushConstants(cmd, pl, VK_SHADER_STAGE_ALL_GRAPHICS | VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        vkCmdDraw(cmd, 6u, 1u, 0u, 0u);
        vkCmdEndRendering(cmd);
        VkImageMemoryBarrier to_src{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                                    nullptr,
                                    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                    VK_ACCESS_TRANSFER_READ_BIT,
                                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                    VK_QUEUE_FAMILY_IGNORED,
                                    VK_QUEUE_FAMILY_IGNORED,
                                    fb_img,
                                    sub};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &to_src);
        VkBufferImageCopy rd{out_off, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {4, 4, 1}};
        vkCmdCopyImageToBuffer(cmd, fb_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &rd);
        assert(vkEndCommandBuffer(cmd) == VK_SUCCESS);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &cmd, 0, nullptr};
        assert(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS);
        assert(vkQueueWaitIdle(queue) == VK_SUCCESS);
        assert(vkResetCommandBuffer(cmd, 0) == VK_SUCCESS);
        vkDestroyPipeline(dev, pipe, nullptr);
    };

    run_pair(vs_s, ps1_s, 0x2000u);
    run_pair(vs_d, ps1_d, 0x2100u);
    assert(mapped[0x2100] == 0u && mapped[0x2101] == 255u && mapped[0x2102] == 0u && mapped[0x2103] == 255u);
    assert(std::memcmp(mapped + 0x2000, mapped + 0x2100, 4u * 4u * 4u) == 0);

    // Case 2: POP restores active mask BEFORE condition evaluation.
    // CF0: PUSH (0x0B) -> pushes stk[0]=true, forces dispatch()
    // CF1: ALU_ELSE_AFTER (a=15) -> R2=(0,1,0,1), then act = stk[0] && !act = false
    // CF2: POP (0x0E, pop=1, cond=0) -> restores act=true, then evaluates cond (must be true)
    // CF3: EXPORT_DONE COLOR0 R2
    ProgramBuilder cf2_pb;
    cf2_pb.add_cf(0u, (0x0Bu << 23));
    cf2_pb.add_cf(0u, 0u);
    cf2_pb.add_cf(0u, (0x0Eu << 23) | 1u);
    cf2_pb.add_cf(cf_export_lo(0, 0, 2), cf_export_hi(true, 0, 1, 2, 3));
    uint32_t cf2_aq = cf2_pb.append_qwords(cf1_alu_out);
    cf2_pb.words[2] = cf2_aq;
    cf2_pb.words[3] = (15u << 26) | ((4u - 1u) << 18);
    auto [ps2_s, ps2_d] = make_ps_base(cf2_pb, "cf_pop_inactive_lane");
    run_pair(vs_s, ps2_s, 0x2200u);
    run_pair(vs_d, ps2_d, 0x2300u);
    if (mapped[0x2300] != 0u || mapped[0x2301] != 255u || mapped[0x2302] != 0u || mapped[0x2303] != 255u ||
        std::memcmp(mapped + 0x2200, mapped + 0x2300, 4u * 4u * 4u) != 0) {
        std::fprintf(stderr, "Case 2 POP parity failed: shaderc=(%u,%u,%u,%u) direct=(%u,%u,%u,%u)\n", mapped[0x2200],
                     mapped[0x2201], mapped[0x2202], mapped[0x2203], mapped[0x2300], mapped[0x2301], mapped[0x2302],
                     mapped[0x2303]);
        assert(false);
    }

    // The inner JUMP folds the outer join's two POPs into its own count.
    for (uint32_t skip : {0u, 1u}) {
        ProgramBuilder pb;
        for (unsigned i = 0; i < 3; ++i) pb.add_cf(9, (9u << 26) | (3u << 18));
        pb.add_cf(6, (0x0Au << 23) | 1u);
        pb.add_cf(8, (0x0Au << 23) | (skip << 8) | 3u);
        pb.add_cf(13, 10u << 26); // Set red on fallthrough and pop one mask.
        pb.add_cf(0, (0x0Eu << 23) | 1u);
        pb.add_cf(0, (0x0Eu << 23) | 1u);
        pb.add_cf(cf_export_lo(0, 0, 2), cf_export_hi(true, 0, 1, 2, 3));
        pb.append_qwords(cf1_alu_out);
        pb.append_qwords({alu_w0(249, 0, 248, 0, true), alu_op2_w1(0x19, 2, 0)});
        auto [s, d] = make_ps_base(pb, "cf_shared_pops");
        assert(s.glsl.find("switch (pc)") == std::string::npos);
        run_pair(vs_s, s, 0x2200u);
        run_pair(vs_d, d, 0x2300u);
        assert(mapped[0x2300] == (skip ? 0 : 255) && mapped[0x2301] == 255 && mapped[0x2303] == 255);
        assert(std::memcmp(mapped + 0x2200, mapped + 0x2300, 4u * 4u * 4u) == 0);

        pb.words[13] |= 1u << 8; // A conditional POP cannot be shared.
        auto fallback = make_ps_base(pb, "cf_conditional_pop");
        assert(fallback.first.glsl.find("switch (pc)") != std::string::npos);
    }

    // Case 3: Nested PUSH/POP + ELSE + POP_JUMP + predicated ALU.
    // CF0: ALU_PUSH_BEFORE (a=9): PRED_SETGT(1,0, upd_pred=1); pred MOV R2.x=0.5, R2.w=1.0; !pred MOV R2.x=1.0
    // (skipped) CF1: ALU_PUSH_BEFORE (a=9): PRED_SETGT(0,1, upd_exec=1) -> pushes act=true, act=false CF2: ALU (a=8):
    // R2.z=1.0 (inactive -> skipped) CF3: ELSE (0x0D, target=5, pop=0) -> restores act=true CF4: ALU (a=8): R2.y=1.0
    // CF5: POP_JUMP (0x0F, target=7, pop=1, cond=FALSE(1)) -> pops first, then !(false) jumps to 7
    // CF6: ALU (a=8): R2.x=1.0 (skipped by CF5 jump)
    // CF7: POP (0x0E, pop=1) -> pops outer PUSH
    // CF8: EXPORT_DONE COLOR0 R2 -> expected (128, 255, 0, 255)
    ProgramBuilder cf3_pb;
    cf3_pb.add_cf(0u, 0u);
    cf3_pb.add_cf(0u, 0u);
    cf3_pb.add_cf(0u, 0u);
    cf3_pb.add_cf(5u, (0x0Du << 23));
    cf3_pb.add_cf(0u, 0u);
    cf3_pb.add_cf(7u, (0x0Fu << 23) | (1u << 8) | 1u);
    cf3_pb.add_cf(0u, 0u);
    cf3_pb.add_cf(0u, (0x0Eu << 23) | 1u);
    cf3_pb.add_cf(cf_export_lo(0, 0, 2), cf_export_hi(true, 0, 1, 2, 3));
    auto pred_w0 = [](uint32_t s0, uint32_t c0, uint32_t s1, uint32_t c1, uint32_t psel, bool last) {
        return alu_w0(s0, c0, s1, c1, last) | (psel << 29);
    };
    std::vector<uint32_t> cf3_alu0 = {
        alu_w0(249, 0, 248, 0, true),       alu_op2_w1(0x21, 3, 0, false) | 8u, // PRED_SETGT(1.0, 0.0) update_pred
        pred_w0(252, 0, 248, 0, 3u, false), alu_op2_w1(0x19, 2, 0),             // if (pred) R2.x = 0.5
        pred_w0(249, 0, 248, 0, 2u, false), alu_op2_w1(0x19, 2, 0),             // if (!pred) R2.x = 1.0 (skipped)
        pred_w0(249, 0, 248, 0, 3u, true),  alu_op2_w1(0x19, 2, 3),             // if (pred) R2.w = 1.0
    };
    uint32_t cf3_q0 = cf3_pb.append_qwords(cf3_alu0);
    cf3_pb.words[0] = cf3_q0;
    cf3_pb.words[1] = (9u << 26) | ((4u - 1u) << 18);
    std::vector<uint32_t> cf3_alu1 = {
        alu_w0(248, 0, 249, 0, true),
        alu_op2_w1(0x21, 3, 0, false) | 4u, // PRED_SETGT(0.0, 1.0) update_exec -> act=false
    };
    uint32_t cf3_q1 = cf3_pb.append_qwords(cf3_alu1);
    cf3_pb.words[2] = cf3_q1;
    cf3_pb.words[3] = (9u << 26);
    std::vector<uint32_t> cf3_alu_z = {alu_w0(249, 0, 248, 0, true), alu_op2_w1(0x19, 2, 2)};
    cf3_pb.words[4] = cf3_pb.append_qwords(cf3_alu_z);
    cf3_pb.words[5] = cf_alu(1);
    std::vector<uint32_t> cf3_alu_y = {alu_w0(249, 0, 248, 0, true), alu_op2_w1(0x19, 2, 1)};
    cf3_pb.words[8] = cf3_pb.append_qwords(cf3_alu_y);
    cf3_pb.words[9] = cf_alu(1);
    std::vector<uint32_t> cf3_alu_x = {alu_w0(249, 0, 248, 0, true), alu_op2_w1(0x19, 2, 0)};
    cf3_pb.words[12] = cf3_pb.append_qwords(cf3_alu_x);
    cf3_pb.words[13] = cf_alu(1);
    auto [ps3_s, ps3_d] = make_ps_base(cf3_pb, "cf_nested_push_else_pred");
    run_pair(vs_s, ps3_s, 0x2400u);
    run_pair(vs_d, ps3_d, 0x2500u);
    assert(std::abs(int(mapped[0x2500]) - 128) <= 1 && mapped[0x2501] == 255u && mapped[0x2502] == 0u &&
           mapped[0x2503] == 255u);
    assert(std::memcmp(mapped + 0x2400, mapped + 0x2500, 4u * 4u * 4u) == 0);

    // Case 4: DX10 Loop with ALU_CONTINUE + ALU_BREAK + CF_LOOP_CONTINUE + CF_LOOP_BREAK.
    // Outer loop: iterates R1.x by +0.25:
    //   iter1 (R1.x=0.25): ALU_CONTINUE triggers (0.25 > 0.3 false) -> skips R2.z += 0.25
    //   iter2 (R1.x=0.50): ALU_CONTINUE not taken, R2.z += 0.25, ALU_BREAK not taken (0.6 > 0.50 true)
    //   iter3 (R1.x=0.75): R2.z += 0.25, ALU_BREAK triggers (0.6 > 0.75 false) -> exits loop!
    // Inner loop (afterward): R2.y=0.5, CF_LOOP_CONTINUE once (via pred push/else) then CF_LOOP_BREAK!
    // Expected color: (0.75, 0.5, 0.5, 1.0) -> (~191, ~128, ~128, 255).
    ProgramBuilder cf4_pb;
    cf4_pb.add_cf(0u, 0u);                 // CF0: init R2.w=1.0
    cf4_pb.add_cf(7u, (6u << 23));         // CF1: LOOP_DX10 (addr=7 -> end=6)
    cf4_pb.add_cf(0u, 0u);                 // CF2: ALU R1.x += 0.25
    cf4_pb.add_cf(0u, 0u);                 // CF3: ALU_CONTINUE (R1.x > 0.3)
    cf4_pb.add_cf(0u, 0u);                 // CF4: ALU R2.z += 0.25
    cf4_pb.add_cf(0u, 0u);                 // CF5: ALU_BREAK (0.6 > R1.x)
    cf4_pb.add_cf(2u, (5u << 23));         // CF6: END_LOOP (addr=2)
    cf4_pb.add_cf(13u, (6u << 23));        // CF7: inner LOOP_DX10 (addr=13 -> end=12)
    cf4_pb.add_cf(0u, 0u);                 // CF8: ALU_PUSH_BEFORE: R2.y+=0.25; PRED(R2.y > 0.3)
    cf4_pb.add_cf(12u, (8u << 23));        // CF9: CF_LOOP_CONTINUE if (R2.y < 0.3) -> 1st pass only
    cf4_pb.add_cf(0u, (0x0Eu << 23) | 1u); // CF10: POP
    cf4_pb.add_cf(12u, (9u << 23));        // CF11: CF_LOOP_BREAK (unconditional on 2nd pass)
    cf4_pb.add_cf(8u, (5u << 23));         // CF12: END_LOOP (addr=8)
    cf4_pb.add_cf(0u, 0u);                 // CF13: ALU R2.x = R1.x
    cf4_pb.add_cf(cf_export_lo(0, 0, 2), cf_export_hi(true, 0, 1, 2, 3)); // CF14: EXPORT_DONE COLOR0 R2
    std::vector<uint32_t> cf4_a0 = {alu_w0(249, 0, 248, 0, true), alu_op2_w1(0x19, 2, 3)};
    cf4_pb.words[0] = cf4_pb.append_qwords(cf4_a0);
    cf4_pb.words[1] = cf_alu(1);
    std::vector<uint32_t> cf4_a2 = {alu_w0(1, 0, 253, 0, true), alu_op2_w1(0x00, 1, 0), std::bit_cast<uint32_t>(0.25f),
                                    0u};
    cf4_pb.words[4] = cf4_pb.append_qwords(cf4_a2);
    cf4_pb.words[5] = cf_alu(2);
    std::vector<uint32_t> cf4_a3 = {alu_w0(1, 0, 253, 0, true), alu_op2_w1(0x21, 3, 0, false) | 4u,
                                    std::bit_cast<uint32_t>(0.30f), 0u};
    cf4_pb.words[6] = cf4_pb.append_qwords(cf4_a3);
    cf4_pb.words[7] = (13u << 26) | (1u << 18);
    std::vector<uint32_t> cf4_a4 = {alu_w0(2, 2, 253, 0, true), alu_op2_w1(0x00, 2, 2), std::bit_cast<uint32_t>(0.25f),
                                    0u};
    cf4_pb.words[8] = cf4_pb.append_qwords(cf4_a4);
    cf4_pb.words[9] = cf_alu(2);
    std::vector<uint32_t> cf4_a5 = {alu_w0(253, 0, 1, 0, true), alu_op2_w1(0x21, 3, 0, false) | 4u,
                                    std::bit_cast<uint32_t>(0.60f), 0u};
    cf4_pb.words[10] = cf4_pb.append_qwords(cf4_a5);
    cf4_pb.words[11] = (14u << 26) | (1u << 18);
    std::vector<uint32_t> cf4_a8 = {
        alu_w0(2, 1, 253, 0, true),
        alu_op2_w1(0x00, 2, 1),
        std::bit_cast<uint32_t>(0.25f),
        0u,
        alu_w0(253, 0, 254, 1, true),
        alu_op2_w1(0x21, 3, 0, false) | 4u, // 0.3 > R2.y -> active only on 1st pass (0.25 < 0.3)
        std::bit_cast<uint32_t>(0.30f),
        0u,
    };
    cf4_pb.words[16] = cf4_pb.append_qwords(cf4_a8);
    cf4_pb.words[17] = (9u << 26) | (3u << 18);
    std::vector<uint32_t> cf4_a13 = {alu_w0(1, 0, 248, 0, true), alu_op2_w1(0x19, 2, 0)};
    cf4_pb.words[26] = cf4_pb.append_qwords(cf4_a13);
    cf4_pb.words[27] = cf_alu(1);
    auto [ps4_s, ps4_d] = make_ps_base(cf4_pb, "cf_loops_break_continue");
    run_pair(vs_s, ps4_s, 0x2600u);
    run_pair(vs_d, ps4_d, 0x2700u);
    assert(std::abs(int(mapped[0x2700]) - 191) <= 1 && std::abs(int(mapped[0x2701]) - 128) <= 1 &&
           std::abs(int(mapped[0x2702]) - 128) <= 1 && mapped[0x2703] == 255u);
    assert(std::memcmp(mapped + 0x2600, mapped + 0x2700, 4u * 4u * 4u) == 0);

    // Case 5: nested DX10 loops, both left by ALU_BREAK. They share one step counter, so the three outer
    // and nine inner iterations (12 loop steps) must all complete. The inner loop restarts R1.x each time:
    //   outer: R2.y += 0.25 (iterations at 0.25, 0.50, 0.75), ALU_BREAK once 0.6 > R2.y is false
    //   inner: R1.x += 0.25, R2.z += 0.0625, ALU_BREAK once 0.6 > R1.x is false (three passes per entry)
    // Expected color: (0, 0.75, 0.5625, 1.0) -> (0, 191, 143, 255).
    ProgramBuilder cf5_pb;
    cf5_pb.add_cf(0u, 0u);                                                // CF0: R2.x = 0.0, R2.w = 1.0
    cf5_pb.add_cf(11u, (6u << 23));                                       // CF1: outer LOOP_DX10 (end=10)
    cf5_pb.add_cf(0u, 0u);                                                // CF2: R1.x = 0.0
    cf5_pb.add_cf(0u, 0u);                                                // CF3: R2.y += 0.25
    cf5_pb.add_cf(9u, (6u << 23));                                        // CF4: inner LOOP_DX10 (end=8)
    cf5_pb.add_cf(0u, 0u);                                                // CF5: R1.x += 0.25
    cf5_pb.add_cf(0u, 0u);                                                // CF6: R2.z += 0.0625
    cf5_pb.add_cf(0u, 0u);                                                // CF7: ALU_BREAK (0.6 > R1.x)
    cf5_pb.add_cf(5u, (5u << 23));                                        // CF8: inner END_LOOP (addr=5)
    cf5_pb.add_cf(0u, 0u);                                                // CF9: ALU_BREAK (0.6 > R2.y)
    cf5_pb.add_cf(2u, (5u << 23));                                        // CF10: outer END_LOOP (addr=2)
    cf5_pb.add_cf(cf_export_lo(0, 0, 2), cf_export_hi(true, 0, 1, 2, 3)); // CF11: EXPORT_DONE COLOR0 R2
    auto cf5_alu = [&](uint32_t cf, std::vector<uint32_t> qwords, uint32_t cf_hi_op) {
        cf5_pb.words[2 * cf] = cf5_pb.append_qwords(qwords);
        cf5_pb.words[2 * cf + 1] = cf_hi_op | (((uint32_t(qwords.size()) / 2u) - 1u) << 18);
    };
    cf5_alu(
        0,
        {alu_w0(248, 0, 248, 0, false), alu_op2_w1(0x19, 2, 0), alu_w0(249, 0, 248, 0, true), alu_op2_w1(0x19, 2, 3)},
        8u << 26);
    cf5_alu(2, {alu_w0(248, 0, 248, 0, true), alu_op2_w1(0x19, 1, 0)}, 8u << 26);
    cf5_alu(3, {alu_w0(2, 1, 253, 0, true), alu_op2_w1(0x00, 2, 1), std::bit_cast<uint32_t>(0.25f), 0u}, 8u << 26);
    cf5_alu(5, {alu_w0(1, 0, 253, 0, true), alu_op2_w1(0x00, 1, 0), std::bit_cast<uint32_t>(0.25f), 0u}, 8u << 26);
    cf5_alu(6, {alu_w0(2, 2, 253, 0, true), alu_op2_w1(0x00, 2, 2), std::bit_cast<uint32_t>(0.0625f), 0u}, 8u << 26);
    cf5_alu(7, {alu_w0(253, 0, 1, 0, true), alu_op2_w1(0x21, 3, 0, false) | 4u, std::bit_cast<uint32_t>(0.60f), 0u},
            14u << 26);
    cf5_alu(9, {alu_w0(253, 0, 2, 1, true), alu_op2_w1(0x21, 3, 0, false) | 4u, std::bit_cast<uint32_t>(0.60f), 0u},
            14u << 26);
    auto [ps5_s, ps5_d] = make_ps_base(cf5_pb, "cf_nested_dx10_loops");
    run_pair(vs_s, ps5_s, 0x2800u);
    run_pair(vs_d, ps5_d, 0x2900u);
    assert(mapped[0x2900] == 0u && std::abs(int(mapped[0x2901]) - 191) <= 1 &&
           std::abs(int(mapped[0x2902]) - 143) <= 1 && mapped[0x2903] == 255u);
    assert(std::memcmp(mapped + 0x2800, mapped + 0x2900, 4u * 4u * 4u) == 0);

    destroy_parity_rig(rig);
    std::puts("gx2_shader_abi_test: Direct vs Shaderc control-flow GPU parity passed");
}

// Translates a register-draw pixel program with the Shaderc and the Direct emitter.
struct PsPair {
    gx2::TranslatedPs shaderc, direct;
};

PsPair translate_ps_pair(const ProgramBuilder &pb, const gx2::abi::ViewClass *views = nullptr) {
    static uint32_t regs[41]{};
    static gx2::abi::NumericClass classes[8]{};
    auto code = pb.bytes();
    gx2::PsTranslateInput in{};
    in.code = code.data();
    in.size = static_cast<uint32_t>(code.size());
    in.regs = regs;
    in.reg_count = 41;
    in.texture_classes = views;
    in.color_output_classes = classes;
    in.register_draw = true;
    gx2::abi::StageCompileOptions shaderc_opts{}, direct_opts{};
    shaderc_opts.emitter = gx2::abi::SpirvEmitter::Shaderc;
    direct_opts.emitter = gx2::abi::SpirvEmitter::Direct;
    return {gx2::translate_ps(in, shaderc_opts), gx2::translate_ps(in, direct_opts)};
}

// Number of instructions with opcode `op` that take an integer constant equal to `value` as an operand.
size_t spv_constant_uses(const std::vector<uint32_t> &spv, uint16_t op, uint32_t value) {
    std::vector<uint32_t> ids;
    size_t uses = 0;
    for_each_inst(spv, [&](spv::Op code, const uint32_t *inst) {
        if (code == spv::Op::OpConstant && (inst[0] >> 16) == 4 && inst[3] == value) ids.push_back(inst[2]);
    });
    for_each_inst(spv, [&](spv::Op code, const uint32_t *inst) {
        if (code == static_cast<spv::Op>(op))
            for (uint32_t k = 3; k < (inst[0] >> 16); ++k)
                if (std::find(ids.begin(), ids.end(), inst[k]) != ids.end()) {
                    ++uses;
                    break;
                }
    });
    return uses;
}

// Number of OpStore instructions to the variable that OpName calls `name`; -1 when no such variable is named once.
int spv_stores_to_named(const std::vector<uint32_t> &spv, const char *name) {
    uint32_t id = 0;
    int named = 0;
    for_each_inst(spv, [&](spv::Op code, const uint32_t *inst) {
        if (code == spv::Op::OpName && std::strcmp(reinterpret_cast<const char *>(inst + 2), name) == 0) {
            id = inst[1];
            ++named;
        }
    });
    if (named != 1) return -1;
    int stores = 0;
    for_each_inst(spv, [&](spv::Op code, const uint32_t *inst) {
        if (code == spv::Op::OpStore && inst[1] == id) ++stores;
    });
    return stores;
}

size_t count_substr(const std::string &text, const std::string &needle) {
    size_t n = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + needle.size())) ++n;
    return n;
}

void test_dx10_loop_is_bounded() {
    // LOOP_START_DX10 whose only exit (LOOP_BREAK on condition FALSE) never fires must still end:
    // an unbounded for(;;) would hang the GPU. Both emitters keep it in straight-line form with a step cap.
    constexpr uint16_t kOpULessThan = 176;
    ProgramBuilder pb;
    pb.add_cf(3, 6u << 23);
    pb.add_cf(2, (9u << 23) | (1u << 8));
    pb.add_cf(1, (5u << 23) | (1u << 21));
    auto ps = translate_ps_pair(pb);
    assert(ps.shaderc.error.empty() && ps.direct.error.empty());
    assert(ps.shaderc.glsl.find("switch (pc)") == std::string::npos);
    assert(ps.shaderc.glsl.find("loop_steps < 1048576u") != std::string::npos);
    assert(spv_constant_uses(ps.direct.spirv, kOpULessThan, 1048576u) > 0);
    run_spirv_val(ps.shaderc.spirv, "dx10_loop_bound_shaderc");
    run_spirv_val(ps.direct.spirv, "dx10_loop_bound_direct");

    // Nested never-breaking loops: each loop must spend the same per-invocation step budget. A counter that
    // restarts at every loop entry would allow 2^20 * 2^20 iterations. Checked on the generated code only;
    // running such a shader would hang the GPU.
    ProgramBuilder nested;
    nested.add_cf(6, 6u << 23);                // pc0 outer LOOP_START_DX10 -> end pc5
    nested.add_cf(4, 6u << 23);                // pc1 inner LOOP_START_DX10 -> end pc3
    nested.add_cf(3, (9u << 23) | (1u << 8));  // pc2 LOOP_BREAK (condition FALSE, never taken)
    nested.add_cf(2, 5u << 23);                // pc3 inner END_LOOP
    nested.add_cf(5, (9u << 23) | (1u << 8));  // pc4 LOOP_BREAK (outer, never taken)
    nested.add_cf(1, (5u << 23) | (1u << 21)); // pc5 outer END_LOOP
    auto nest = translate_ps_pair(nested);
    assert(nest.shaderc.error.empty() && nest.direct.error.empty());
    assert(nest.shaderc.glsl.find("switch (pc)") == std::string::npos);
    assert(count_substr(nest.shaderc.glsl, "uint loop_steps") == 1);
    assert(count_substr(nest.shaderc.glsl, "loop_steps < 1048576u") == 2);
    assert(count_substr(nest.shaderc.glsl, "loop_steps++") == 2);
    // One initialisation per invocation plus one increment per loop.
    assert(spv_stores_to_named(nest.direct.spirv, "loop_steps") == 3);
    assert(spv_constant_uses(nest.direct.spirv, kOpULessThan, 1048576u) == 2);
    run_spirv_val(nest.shaderc.spirv, "dx10_nested_loop_bound_shaderc");
    run_spirv_val(nest.direct.spirv, "dx10_nested_loop_bound_direct");
    std::puts("gx2_shader_abi_test: DX10 loop step bound passed");
}

void test_export_pixel_and_quad_modes() {
    // EXPORT_DONE with VALID_PIXEL_MODE (bit 22) or WHOLE_QUAD_MODE (bit 30) needs the helper-invocation,
    // killed and derivative declarations that the Direct prescan only derived for non-export clauses.
    for (uint32_t bit : {22u, 30u, 0u}) {
        ProgramBuilder pb;
        pb.add_cf(cf_export_lo(0, 0, 0), cf_export_hi(true, 0, 1, 2, 3) | (bit ? 1u << bit : 0u));
        auto ps = translate_ps_pair(pb);
        assert(ps.shaderc.error.empty() && ps.direct.error.empty());
        std::string label = "export_mode_bit" + std::to_string(bit);
        run_spirv_val(ps.shaderc.spirv, (label + "_shaderc").c_str());
        run_spirv_val(ps.direct.spirv, (label + "_direct").c_str());
    }
    std::puts("gx2_shader_abi_test: export VALID_PIXEL/WHOLE_QUAD modes passed");
}

void test_forward_branch_stack_depth() {
    constexpr uint16_t kOpULessThan = 176;
    for (uint32_t pop : {0u, 1u}) {
        ProgramBuilder pb;
        for (unsigned i = 0; i < 16; ++i) pb.add_cf(20, 9u << 26);
        pb.add_cf(18, (0x0Au << 23) | (1u << 8) | pop);
        pb.add_cf(0, (0x0Eu << 23) | 1u);
        pb.add_cf(20, 9u << 26); // The taken path grows to 17 entries unless the JUMP also pops.
        pb.add_cf(cf_export_lo(0, 0, 2), cf_export_hi(true, 0, 1, 2, 3));
        pb.append_qwords({alu_w0(249, 0, 248, 0, true), alu_op2_w1(0x19, 2, 0)});
        auto ps = translate_ps_pair(pb);
        assert(ps.shaderc.error.empty() && ps.direct.error.empty());
        assert((ps.shaderc.glsl.find("switch (pc)") != std::string::npos) == !pop);
        assert((spv_constant_uses(ps.direct.spirv, kOpULessThan, 1048576u) > 0) == !pop);
        run_spirv_val(ps.shaderc.spirv, "branch_depth_shaderc");
        run_spirv_val(ps.direct.spirv, "branch_depth_direct");
        if (pop) {
            pb.words[35] |= 1u << 30; // WHOLE_QUAD_MODE reapplies a mask after popping.
            auto quad = translate_ps_pair(pb);
            assert(quad.shaderc.error.empty() && quad.direct.error.empty());
            assert(quad.shaderc.glsl.find("switch (pc)") != std::string::npos);
            assert(spv_constant_uses(quad.direct.spirv, kOpULessThan, 1048576u) > 0);
            run_spirv_val(quad.direct.spirv, "branch_depth_quad_pop");
        }
    }

    // The loop occupies one entry only while its body runs. Later disjoint branches
    // cannot overflow the stack, even if the shader has more than 16 pushes in all.
    for (unsigned nested : {15u, 16u}) {
        ProgramBuilder pb;
        const uint32_t clause = nested + 6;
        pb.add_cf(nested + 3, 6u << 23);
        for (unsigned n = 0; n < nested; ++n) pb.add_cf(clause, 9u << 26);
        pb.add_cf(nested + 2, 9u << 23);
        pb.add_cf(1, 5u << 23);
        pb.add_cf(clause, 9u << 26);
        pb.add_cf(clause, 10u << 26);
        pb.add_cf(cf_export_lo(0, 0, 2), cf_export_hi(true, 0, 1, 2, 3));
        pb.append_qwords({alu_w0(249, 0, 248, 0, true), alu_op2_w1(0x19, 2, 0)});
        auto ps = translate_ps_pair(pb);
        assert(ps.shaderc.error.empty() && ps.direct.error.empty());
        assert((ps.shaderc.glsl.find("switch (pc)") != std::string::npos) == (nested == 16));
        assert(spv_stores_to_named(ps.direct.spirv, "loop_steps") == (nested == 15 ? 2 : 1));
        run_spirv_val(ps.shaderc.spirv, "loop_stack_shaderc");
        run_spirv_val(ps.direct.spirv, "loop_stack_direct");
    }
}

void test_loop_crossing_jump_target_falls_back() {
    // A loop whose body contains the target of an enclosing JUMP cannot be structured. Both emitters must
    // fall back to the dispatch loop instead of emitting an undeclared variable (Shaderc) or a bad back-edge (Direct).
    constexpr uint16_t kOpULessThan = 176;
    ProgramBuilder pb;
    pb.add_cf(2, 0x0Au << 23);                                        // pc0 JUMP -> pc2
    pb.add_cf(4, 7u << 23);                                           // pc1 LOOP_START_NO_AL -> end at pc3
    pb.add_cf(0, 0);                                                  // pc2 NOP (the JUMP target, inside the loop)
    pb.add_cf(2, 5u << 23);                                           // pc3 END_LOOP -> pc2
    pb.add_cf(cf_export_lo(0, 0, 0), cf_export_hi(true, 0, 1, 2, 3)); // pc4 EXPORT_DONE
    auto ps = translate_ps_pair(pb);
    assert(ps.shaderc.error.empty() && ps.direct.error.empty());
    assert(ps.shaderc.glsl.find("switch (pc)") != std::string::npos);
    assert(spv_constant_uses(ps.direct.spirv, kOpULessThan, 1048576u) > 0);
    run_spirv_val(ps.shaderc.spirv, "loop_crossing_jump_shaderc");
    run_spirv_val(ps.direct.spirv, "loop_crossing_jump_direct");
    std::puts("gx2_shader_abi_test: loop crossing a JUMP target falls back to dispatch");
}

void test_unsupported_pixel_double_ops() {
    for (unsigned op : {0x07, 0x17, 0x1B, 0x1C, 0x1D, 0x7A, 0x7B, 0x08, 0x09, 0x0A, 0x0B}) {
        ProgramBuilder pb;
        pb.add_cf(2, cf_alu(1));
        pb.add_cf(cf_export_lo(0, 0, 0), cf_export_hi(true, 0, 1, 2, 3));
        const auto inst = op >= 8 && op <= 11 ? (op << 13) | 256u : alu_op2_w1(op, 0, 0);
        pb.append_qwords({alu_w0(256, 0, 256, 0, true), inst});
        auto ps = translate_ps_pair(pb);
        for (const auto *stage : {&ps.shaderc, &ps.direct})
            assert(stage->error.find("opcode") != std::string::npos && stage->spirv.empty());
    }
}

void test_filtered_msaa_depth_sample_is_rejected() {
    // A filtered SAMPLE of a 2D multisample depth view has no valid GLSL or SPIR-V form (sampler2D of an MS
    // image); the Direct module used to contain an invalid multisample sampling instruction.
    ProgramBuilder pb;
    pb.add_cf(0, 0);
    pb.add_cf(cf_export_lo(0, 0, 1), cf_export_hi(true, 0, 1, 2, 3));
    std::vector<uint32_t> tex;
    push_tex_sample(tex, 0x10, 0, 0, 0, 1);
    pb.words[0] = pb.append_qwords(tex);
    pb.words[1] = cf_tex(1);
    gx2::abi::ViewClass views[16]{};
    views[0] = {gx2::abi::ViewDim::D2, gx2::abi::NumericClass::Float, gx2::abi::ViewAspect::Depth, true};
    auto ps = translate_ps_pair(pb, views);
    for (const auto *stage : {&ps.shaderc, &ps.direct})
        assert(stage->error.find("filtered multisample depth/stencil") != std::string::npos);

    views[0].msaa = false; // the same sample on a single-sample view is fine
    auto single = translate_ps_pair(pb, views);
    assert(single.shaderc.error.empty() && single.direct.error.empty());
    run_spirv_val(single.direct.spirv, "depth_sample_single_direct");
    std::puts("gx2_shader_abi_test: filtered multisample depth/stencil sample rejected");
}

void test_direct_step_rate_division_is_guarded() {
    // R0.yz of a register-draw VS hold instance_id / step_rate. SPIR-V leaves OpUDiv by zero undefined, so the
    // divisor must be forced non-zero before the division instead of selecting the result afterwards.
    ProgramBuilder pb;
    pb.add_cf(cf_export_lo(60, 1, 0), cf_export_hi(true, 0, 1, 2, 3));
    uint32_t regs[52]{};
    auto code = pb.bytes();
    gx2::VsTranslateInput in{};
    in.code = code.data();
    in.size = static_cast<uint32_t>(code.size());
    in.regs = regs;
    in.reg_count = 52;
    in.register_draw = true;
    in.vertex_id = true;
    gx2::abi::StageCompileOptions options{};
    options.emitter = gx2::abi::SpirvEmitter::Direct;
    auto vs = gx2::translate_vs(in, options);
    assert(vs.error.empty());
    run_spirv_val(vs.spirv, "step_rate_direct");

    auto defining_op = [&](uint32_t id) {
        spv::Op found = spv::Op::OpNop;
        for_each_inst(vs.spirv, [&](spv::Op op, const uint32_t *inst) {
            const bool traced = op == spv::Op::OpConstant || op == spv::Op::OpLoad || op == spv::Op::OpSelect;
            if (!traced || (inst[0] >> 16) < 4 || inst[2] != id) return true;
            found = op;
            return false;
        });
        return found;
    };
    unsigned divisions = 0;
    for_each_inst(vs.spirv, [&](spv::Op op, const uint32_t *inst) {
        if (op != spv::Op::OpUDiv) return;
        ++divisions;
        assert(defining_op(inst[4]) != spv::Op::OpLoad);
    });
    assert(divisions == 2);
    std::puts("gx2_shader_abi_test: Direct step-rate division guard passed");
}

void test_export_burst_past_last_register_is_rejected() {
    // R127 with a burst of 2 reads R128, past the register file (glslang: array index out of range;
    // the Direct module indexed R[128]).
    auto export_from = [](uint32_t gpr, uint32_t burst) {
        ProgramBuilder pb;
        pb.add_cf(cf_export_lo(0, 0, gpr), cf_export_hi(true, 0, 1, 2, 3) | ((burst - 1) << 17));
        return translate_ps_pair(pb);
    };
    auto bad = export_from(127, 2);
    for (const auto *stage : {&bad.shaderc, &bad.direct})
        assert(stage->error.find("export register out of range") != std::string::npos);
    auto ok = export_from(126, 2);
    assert(ok.shaderc.error.empty() && ok.direct.error.empty());
    run_spirv_val(ok.shaderc.spirv, "export_burst_r126_shaderc");
    run_spirv_val(ok.direct.spirv, "export_burst_r126_direct");
    std::puts("gx2_shader_abi_test: export burst past R127 rejected");
}

void write_fixtures(const fs::path &dir) {
    fs::create_directories(dir);
    auto vs = build_sample_vs();
    auto ps = build_sample_ps(vs.reflection);
    assert(vs.error.empty() && ps.error.empty());

    auto write_bin = [&](const fs::path &p, const void *data, size_t bytes) {
        std::ofstream out(p, std::ios::binary);
        assert(out.good());
        out.write(reinterpret_cast<const char *>(data), static_cast<std::streamsize>(bytes));
        assert(out.good());
    };
    write_bin(dir / "sample_vs.spv", vs.spirv.data(), vs.spirv.size() * 4);
    write_bin(dir / "sample_ps.spv", ps.spirv.data(), ps.spirv.size() * 4);

    std::puts("gx2_shader_abi_test: wrote sample fixtures");
}

void test_direct_spv_lean_and_no_glsl_fast_path() {
    // 1. emit_glsl=false must skip GLSL generation while keeping identical reflection and direct SPIR-V.
    ProgramBuilder vs_pb;
    vs_pb.add_cf(0, cf_call_fs());
    vs_pb.add_cf(0, 0);
    vs_pb.add_cf(cf_export_lo(60, 1, 3), cf_export_hi(false, 0, 1, 2, 3));
    vs_pb.add_cf(cf_export_lo(0, 2, 4), cf_export_hi(true, 0, 1, 2, 3));
    std::vector<uint32_t> vs_alu = {
        alu_w0(1, 0, 128, 0, false), alu_op2_w1(0x00, 3, 0), alu_w0(1, 1, 128, 1, false), alu_op2_w1(0x00, 3, 1),
        alu_w0(1, 2, 128, 2, false), alu_op2_w1(0x00, 3, 2), alu_w0(1, 3, 128, 3, true),  alu_op2_w1(0x00, 3, 3),
        alu_w0(3, 0, 128, 0, false), alu_op2_w1(0x01, 4, 0), alu_w0(3, 1, 128, 1, false), alu_op2_w1(0x01, 4, 1),
        alu_w0(3, 2, 128, 2, false), alu_op2_w1(0x01, 4, 2), alu_w0(3, 3, 128, 3, true),  alu_op2_w1(0x01, 4, 3),
    };
    uint32_t vs_qaddr = vs_pb.append_qwords(vs_alu);
    vs_pb.words[2] = vs_qaddr | (2u << 30);
    vs_pb.words[3] = cf_alu(8);
    uint32_t vs_regs[52]{};
    vs_regs[4] = 0u;
    vs_regs[16] = 1;
    vs_regs[17] = 0;
    auto vs_code = vs_pb.bytes();
    gx2::VsTranslateInput vs_in{};
    vs_in.code = vs_code.data();
    vs_in.size = static_cast<uint32_t>(vs_code.size());
    vs_in.regs = vs_regs;
    vs_in.reg_count = 52;
    vs_in.register_draw = true;
    vs_in.vertex_id = true;

    auto vs_with_glsl = gx2::translate_vs_glsl(vs_in, true);
    auto vs_no_glsl = gx2::translate_vs_glsl(vs_in, false);
    assert(vs_with_glsl.error.empty() && vs_no_glsl.error.empty());
    assert(!vs_with_glsl.glsl.empty() && vs_no_glsl.glsl.empty());
    assert(vs_with_glsl.reflection == vs_no_glsl.reflection);

    gx2::abi::StageCompileOptions direct_opts{};
    direct_opts.emitter = gx2::abi::SpirvEmitter::Direct;
    gx2::compile_stage(vs_with_glsl, direct_opts);
    gx2::compile_stage(vs_no_glsl, direct_opts);
    assert(vs_with_glsl.error.empty() && vs_no_glsl.error.empty());
    assert(vs_with_glsl.spirv == vs_no_glsl.spirv);
    assert(vs_no_glsl.has_spirv_hash && vs_no_glsl.spirv_hash == vs_with_glsl.spirv_hash);
    run_spirv_val(vs_no_glsl.spirv, "lean_direct_vs");

    ProgramBuilder ps_pb;
    ps_pb.add_cf(0, 0);
    ps_pb.add_cf(cf_export_lo(0, 0, 2), cf_export_hi(false, 0, 1, 2, 3));
    ps_pb.add_cf(cf_export_lo(61, 0, 0), cf_export_hi(true, 0, 4, 4, 4));
    std::vector<uint32_t> ps_alu = {
        alu_w0(0, 0, 128, 0, false), alu_op2_w1(0x00, 2, 0), alu_w0(0, 1, 128, 1, false), alu_op2_w1(0x00, 2, 1),
        alu_w0(0, 2, 128, 2, false), alu_op2_w1(0x00, 2, 2), alu_w0(0, 3, 128, 3, true),  alu_op2_w1(0x00, 2, 3),
    };
    uint32_t ps_qaddr = ps_pb.append_qwords(ps_alu);
    ps_pb.words[0] = ps_qaddr | (2u << 30);
    ps_pb.words[1] = cf_alu(4);
    uint32_t ps_regs[41]{};
    ps_regs[4] = 1;
    ps_regs[5] = 0u;
    auto ps_code = ps_pb.bytes();
    gx2::PsTranslateInput ps_in{};
    ps_in.code = ps_code.data();
    ps_in.size = static_cast<uint32_t>(ps_code.size());
    ps_in.regs = ps_regs;
    ps_in.reg_count = 41;
    ps_in.vs_varyings = vs_no_glsl.reflection.varyings;
    ps_in.register_draw = true;

    auto ps_with_glsl = gx2::translate_ps_glsl(ps_in, true);
    auto ps_no_glsl = gx2::translate_ps_glsl(ps_in, false);
    assert(ps_with_glsl.error.empty() && ps_no_glsl.error.empty());
    assert(!ps_with_glsl.glsl.empty() && ps_no_glsl.glsl.empty());
    assert(ps_with_glsl.reflection == ps_no_glsl.reflection);
    assert(ps_no_glsl.reflection.caps.uses_frag_depth);

    gx2::compile_stage(ps_with_glsl, direct_opts);
    gx2::compile_stage(ps_no_glsl, direct_opts);
    assert(ps_with_glsl.error.empty() && ps_no_glsl.error.empty());
    assert(ps_with_glsl.spirv == ps_no_glsl.spirv);
    assert(ps_no_glsl.has_spirv_hash && ps_no_glsl.spirv_hash == ps_with_glsl.spirv_hash);
    run_spirv_val(ps_no_glsl.spirv, "lean_direct_ps");

    // 2. Straight-line direct SPIR-V must not spam OpTypeStruct or per-group OpSelectionMerge inside main,
    //    and should coalesce the 8 scalar kcache0[0] reads in VS into a single vec4 block read call.
    auto scan_direct = [](const std::vector<uint32_t> &spv) {
        uint32_t main_id = 0, cur_fn = 0;
        uint32_t structs = 0, main_merges = 0, main_calls = 0;
        for_each_inst(spv, [&](spv::Op op, const uint32_t *inst) {
            const uint32_t wc = inst[0] >> 16;
            if (op == spv::Op::OpEntryPoint && wc >= 4) main_id = inst[2];
            else if (op == spv::Op::OpTypeStruct) ++structs;
            else if (op == spv::Op::OpFunction && wc >= 3) cur_fn = inst[2];
            else if (op == spv::Op::OpFunctionEnd) cur_fn = 0;
            else if (cur_fn && cur_fn == main_id) {
                if (op == spv::Op::OpSelectionMerge) ++main_merges;
                else if (op == spv::Op::OpFunctionCall) ++main_calls;
            }
        });
        return std::tuple{structs, main_merges, main_calls};
    };
    auto [vs_structs, vs_merges, vs_calls] = scan_direct(vs_no_glsl.spirv);
    auto [ps_structs, ps_merges, ps_calls] = scan_direct(ps_no_glsl.spirv);
    assert(vs_structs <= 14 && ps_structs <= 14);
    assert(vs_merges <= 2 && ps_merges <= 3);
    // VS has 1 vertex attribute fetch call + 1 cached block ref call + 1 cached vec4 load call (shared across all ALU
    // groups).
    assert(vs_calls <= 3);
    // PS has 1 cached block ref call + 1 cached vec4 load call (for all 4 channels) + 1 alpha_passes call.
    assert(ps_calls <= 3);
    // Adding more ALU groups must not emit additional OpTypeStruct types or selection merges.
    ProgramBuilder vs_big_pb;
    vs_big_pb.add_cf(0, cf_call_fs());
    vs_big_pb.add_cf(0, 0);
    vs_big_pb.add_cf(cf_export_lo(60, 1, 3), cf_export_hi(true, 0, 1, 2, 3));
    std::vector<uint32_t> big_alu;
    for (int g = 0; g < 8; ++g) {
        big_alu.push_back(alu_w0(1, 0, 128, 0, false));
        big_alu.push_back(alu_op2_w1(0x00, 3, 0));
        big_alu.push_back(alu_w0(1, 1, 128, 1, false));
        big_alu.push_back(alu_op2_w1(0x00, 3, 1));
        big_alu.push_back(alu_w0(1, 2, 128, 2, false));
        big_alu.push_back(alu_op2_w1(0x00, 3, 2));
        big_alu.push_back(alu_w0(1, 3, 128, 3, true));
        big_alu.push_back(alu_op2_w1(0x00, 3, 3));
    }
    uint32_t big_qaddr = vs_big_pb.append_qwords(big_alu);
    vs_big_pb.words[2] = big_qaddr | (2u << 30);
    vs_big_pb.words[3] = cf_alu(32);
    auto vs_big_code = vs_big_pb.bytes();
    vs_in.code = vs_big_code.data();
    vs_in.size = static_cast<uint32_t>(vs_big_code.size());
    auto vs_big = gx2::translate_vs_glsl(vs_in, false);
    gx2::compile_stage(vs_big, direct_opts);
    assert(vs_big.error.empty());
    run_spirv_val(vs_big.spirv, "lean_direct_vs_8groups");
    auto [big_structs, big_merges, big_calls] = scan_direct(vs_big.spirv);
    assert(big_structs == vs_structs && big_merges == vs_merges && big_calls == vs_calls);
    std::puts("gx2_shader_abi_test: lean direct SPIR-V and emit_glsl=false fast path passed");
}

void test_direct_cube_address_folding() {
    auto has_op_name = [](const std::vector<uint32_t> &spv, const char *want) {
        bool found = false;
        for_each_inst(spv, [&](spv::Op op, const uint32_t *inst) {
            found = op == spv::Op::OpName && (inst[0] >> 16) >= 3 &&
                    std::strcmp(reinterpret_cast<const char *>(inst + 2), want) == 0;
            return !found;
        });
        return found;
    };

    struct CubeCase {
        uint32_t bias_bits = 0x3FC00000u;
        uint32_t muladd_op = 0x10u;
        uint32_t rcp_op = 0x65u;
        bool rcp_abs = true;
        bool muladd_neg = false;
        bool swap_muladd = false;
        bool use_mov = false;
        bool mov_neg = false;
        bool use_pv_ps = false;
        bool branch_before = false;
        bool branch_between = false;
        bool overwrite_u = false;
        bool swap_tex_swizzle = false;
        bool cube_array = false;
        bool distinct_axis = false;
        bool fast_math = false;
    };

    auto build_cube_ps = [](const CubeCase &cfg) {
        ProgramBuilder pb;
        uint32_t cf_alu_idx = 0;
        if (cfg.branch_before) {
            pb.add_cf(1u, (0x0Au << 23));
            pb.add_cf(0u, cf_nop());
            cf_alu_idx = pb.add_cf(0u, 0u);
        } else {
            cf_alu_idx = pb.add_cf(0u, 0u);
        }
        uint32_t cf_tex_idx = 0;
        if (cfg.branch_between) {
            uint32_t jmp_pc = pb.add_cf(0u, 0u);
            pb.add_cf(0u, cf_nop());
            pb.words[jmp_pc * 2] = jmp_pc + 1u;
            pb.words[jmp_pc * 2 + 1] = (0x0Au << 23);
        }
        cf_tex_idx = pb.add_cf(0u, 0u);
        pb.add_cf(cf_export_lo(0, 0, 2), cf_export_hi(true, 0, 1, 2, 3));

        std::vector<uint32_t> alu = {
            alu_w0(0, 2, 0, 1, false),
            alu_op2_w1(0x52, 1, 0),
            alu_w0(0, 2, 0, 0, false),
            alu_op2_w1(0x52, 1, 1),
            alu_w0(0, 0, 0, 0, false),
            alu_op2_w1(0x52, 1, 2),
            alu_w0(0, 1, 0, cfg.distinct_axis ? 0 : 2, true),
            alu_op2_w1(0x52, 1, 3),

            alu_w0(cfg.use_pv_ps ? 254u : 1u, 2, 0, 0, true),
            alu_op2_w1(cfg.rcp_op, 2, 0) | (cfg.rcp_abs ? 1u : 0u),
        };
        uint32_t rcp_sel = cfg.use_pv_ps ? 255u : 2u;
        uint32_t neg_bit = cfg.muladd_neg ? (1u << 12) : 0u;
        uint32_t m0_w0 = cfg.swap_muladd ? alu_w0(rcp_sel, 0, 1, 1, false) : alu_w0(1, 1, rcp_sel, 0, false);
        uint32_t m1_w0 = cfg.swap_muladd ? alu_w0(rcp_sel, 0, 1, 0, false) : alu_w0(1, 0, rcp_sel, 0, false);
        alu.push_back(m0_w0 | neg_bit);
        alu.push_back(alu_op3_w1(cfg.muladd_op, 253, 3, 0));
        alu.push_back(m1_w0);
        alu.push_back(alu_op3_w1(cfg.muladd_op, 253, 3, 1));
        alu.push_back(alu_w0(1, 3, 0, 0, true));
        alu.push_back(alu_op2_w1(0x19, 3, 2));
        alu.push_back(cfg.bias_bits);
        alu.push_back(0u);
        uint32_t tex_src = 3;
        if (cfg.use_mov) {
            alu.push_back(alu_w0(3, 0, 0, 0, false) | (cfg.mov_neg ? (1u << 12) : 0u));
            alu.push_back(alu_op2_w1(0x19, 4, 0));
            alu.push_back(alu_w0(3, 1, 0, 0, false));
            alu.push_back(alu_op2_w1(0x19, 4, 1));
            alu.push_back(alu_w0(3, 2, 0, 0, true));
            alu.push_back(alu_op2_w1(0x19, 4, 2));
            tex_src = 4;
        }
        if (cfg.overwrite_u) {
            alu.push_back(alu_w0(249, 0, 0, 0, true));
            alu.push_back(alu_op2_w1(0x19, tex_src, 0));
        }
        uint32_t alu_q = pb.append_qwords(alu);
        pb.words[cf_alu_idx * 2] = alu_q;
        pb.words[cf_alu_idx * 2 + 1] = cf_alu(static_cast<uint32_t>(alu.size() / 2));

        std::vector<uint32_t> tex;
        push_tex_sample(tex, 0x11, 0, 0, tex_src, 2);
        if (cfg.swap_tex_swizzle) {
            tex[2] = (tex[2] & ~(0x3Fu << 20)) | (1u << 20) | (0u << 23);
        }
        uint32_t tex_q = pb.append_qwords(tex);
        pb.words[cf_tex_idx * 2] = tex_q;
        pb.words[cf_tex_idx * 2 + 1] = cf_tex(1);

        uint32_t regs[52]{};
        regs[4] = 1u;
        regs[5] = 0u;
        gx2::abi::ViewClass vc[16]{};
        vc[0].dim = cfg.cube_array ? gx2::abi::ViewDim::CubeArray : gx2::abi::ViewDim::Cube;
        auto code = pb.bytes();
        gx2::PsTranslateInput in{};
        in.code = code.data();
        in.size = static_cast<uint32_t>(code.size());
        in.regs = regs;
        in.reg_count = 41;
        in.texture_classes = vc;
        in.register_draw = true;
        gx2::abi::StageCompileOptions opts{};
        opts.emitter = gx2::abi::SpirvEmitter::Direct;
        opts.fast_math = cfg.fast_math;
        auto ps = gx2::translate_ps(in, opts);
        assert(ps.error.empty() && ps.unsupported.empty());
        run_spirv_val(ps.spirv, "direct_cube_fold");
        return ps.spirv;
    };

    // Positive folds: standard, MOV, PV/PS, swapped MULADD, CubeArray.
    assert(!has_op_name(build_cube_ps({}), "cube_direction"));
    assert(has_op_name(build_cube_ps({.distinct_axis = true}), "cube_direction"));
    assert(!has_op_name(build_cube_ps({.use_mov = true}), "cube_direction"));
    assert(!has_op_name(build_cube_ps({.use_pv_ps = true}), "cube_direction"));
    assert(!has_op_name(build_cube_ps({.swap_muladd = true}), "cube_direction"));
    assert(!has_op_name(build_cube_ps({.cube_array = true}), "cube_direction"));

    // Negative non-folds: modified bias, MULADD_IEEE, fast_math, RCP without abs, RECIP_CLAMPED,
    // negated MULADD/MOV, control flow before/between, overwritten coord, swapped TEX swizzle.
    assert(has_op_name(build_cube_ps({.bias_bits = 0x3F800000u}), "cube_direction"));
    assert(has_op_name(build_cube_ps({.muladd_op = 0x14u}), "cube_direction"));
    assert(has_op_name(build_cube_ps({.fast_math = true}), "cube_direction"));
    assert(has_op_name(build_cube_ps({.rcp_abs = false}), "cube_direction"));
    assert(has_op_name(build_cube_ps({.rcp_op = 0x64u}), "cube_direction"));
    assert(has_op_name(build_cube_ps({.muladd_neg = true}), "cube_direction"));
    assert(has_op_name(build_cube_ps({.use_mov = true, .mov_neg = true}), "cube_direction"));
    assert(has_op_name(build_cube_ps({.branch_before = true}), "cube_direction"));
    assert(has_op_name(build_cube_ps({.branch_between = true}), "cube_direction"));
    assert(has_op_name(build_cube_ps({.overwrite_u = true}), "cube_direction"));
    assert(has_op_name(build_cube_ps({.swap_tex_swizzle = true}), "cube_direction"));

    std::puts("gx2_shader_abi_test: direct cube address folding passed");
}

void test_ps_front_face_input() {
    // Verify SPI_PS_IN_CONTROL_1 (0x286D0) FRONT_FACE_* handling in reflection,
    // module cache keys, GLSL/shaderc output, and direct SPIR-V emission.
    const auto vs = build_sample_vs();
    assert(vs.error.empty());

    // PS: R[0].x = (R[8].w > 0.0) ? 1.0 : 0.0; export R[0] to color 0.
    // Using R[8] with input_count=1 verifies working_registers expands to >= 9.
    auto make_ps = [&](uint32_t spi_ps_in_control_1, uint32_t src_gpr, uint32_t src_chan, bool integer_check,
                       bool emit_glsl) {
        ProgramBuilder prog;
        std::vector<uint32_t> alu;
        if (integer_check) {
            // CNDE_INT R0.x, R[src_gpr].src_chan, 0.0 (248), 1.0 (249)
            alu = {
                alu_w0(src_gpr, src_chan, 248, 0, true),
                alu_op3_w1(0x1C, 249, 0, 0),
            };
        } else {
            // SETGT R0.x, R[src_gpr].src_chan, 0.0 (248)
            alu = {
                alu_w0(src_gpr, src_chan, 248, 0, true),
                alu_op2_w1(0x09, 0, 0),
            };
        }
        const uint32_t qaddr = 2;
        prog.add_cf(qaddr, cf_alu(1));
        prog.add_cf(cf_export_lo(0, 0, 0), cf_export_hi(true, 0, 4, 4, 5));
        assert(prog.append_qwords(alu) == qaddr);
        auto code = prog.bytes();

        uint32_t regs[41] = {};
        regs[2] = 1u; // 1 input, no gl_FragCoord
        regs[3] = spi_ps_in_control_1;
        regs[4] = 1u;
        regs[5] = 0u | (1u << 8); // semantic 0

        gx2::PsTranslateInput in{};
        in.code = code.data();
        in.size = static_cast<uint32_t>(code.size());
        in.regs = regs;
        in.reg_count = 41;
        in.vs_varyings = vs.reflection.varyings;
        in.register_draw = true;
        return gx2::translate_ps_glsl(in, emit_glsl);
    };

    const uint32_t ff_float_r8_w = (1u << 8) | (3u << 9) | (0u << 11) | (8u << 12);
    const uint32_t ff_int_r2_y = (1u << 8) | (1u << 9) | (1u << 11) | (2u << 12);
    const uint32_t ff_float_r8_z = (1u << 8) | (2u << 9) | (0u << 11) | (8u << 12);

    auto ps_off = make_ps(0u, 8u, 3u, false, true);
    auto ps_float_glsl = make_ps(ff_float_r8_w, 8u, 3u, false, true);
    auto ps_float_direct = make_ps(ff_float_r8_w, 8u, 3u, false, false);
    auto ps_int_glsl = make_ps(ff_int_r2_y, 2u, 1u, true, true);
    auto ps_int_direct = make_ps(ff_int_r2_y, 2u, 1u, true, false);
    auto ps_chan_direct = make_ps(ff_float_r8_z, 8u, 2u, false, false);

    assert(!ps_off.reflection.caps.uses_front_face);
    assert(ps_off.reflection.caps.built_in_components == 0u);

    assert(ps_float_glsl.reflection.caps.uses_front_face);
    assert(ps_float_glsl.reflection.caps.built_in_components == 1u);
    assert(ps_float_glsl.reflection.caps.working_registers >= 9u);
    assert(ps_float_glsl.glsl.find("R[8].w = (gl_FrontFacing ? 1.0 : -1.0);") != std::string::npos);

    assert(ps_int_glsl.reflection.caps.uses_front_face);
    assert(ps_int_glsl.reflection.caps.built_in_components == 1u);
    assert(ps_int_glsl.glsl.find("R[2].y = uintBitsToFloat(gl_FrontFacing ? 1u : 0u);") != std::string::npos);

    gx2::abi::StageCompileOptions shaderc_opts{};
    shaderc_opts.emitter = gx2::abi::SpirvEmitter::Shaderc;
    gx2::abi::StageCompileOptions direct_opts{};
    direct_opts.emitter = gx2::abi::SpirvEmitter::Direct;

    const auto d_off = gx2::make_stage_module_digest(ps_off, direct_opts);
    const auto d_float = gx2::make_stage_module_digest(ps_float_direct, direct_opts);
    const auto d_int = gx2::make_stage_module_digest(ps_int_direct, direct_opts);
    const auto d_chan = gx2::make_stage_module_digest(ps_chan_direct, direct_opts);
    assert(d_off != d_float && d_float != d_int && d_float != d_chan);

    for (auto *st : {&ps_float_glsl, &ps_int_glsl}) {
        gx2::compile_stage(*st, shaderc_opts);
        assert(st->error.empty() && !st->spirv.empty());
        run_spirv_val(st->spirv, "ps_front_face_shaderc");
        std::string diag;
        assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(st->spirv), diag, nullptr, &st->reflection));
    }
    for (auto *st : {&ps_float_direct, &ps_int_direct}) {
        gx2::compile_stage(*st, direct_opts);
        assert(st->error.empty() && !st->spirv.empty());
        run_spirv_val(st->spirv, "ps_front_face_direct");
        std::string diag;
        assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(st->spirv), diag, nullptr, &st->reflection));
    }
    std::puts("gx2_shader_abi_test: SPI_PS_IN_CONTROL_1 front-face input checks passed");
}

} // namespace

int main(int argc, char **argv) {
    fs::path fixtures_dir = "fixtures/gx2_shader_abi";
    if (!fs::exists(fixtures_dir)) fixtures_dir = "tests/fixtures/gx2_shader_abi";
    if (argc >= 2 && std::string(argv[1]) == "--write-fixtures") {
        write_fixtures(fixtures_dir);
        return 0;
    }

    test_physical_pointer_parameter_alignment();
    test_float_expectation_edges();
    test_sample_vs_and_ps();
    test_interpolation_and_conflicts();
    test_duplicate_vs_semantics_and_bindless_views();
    test_dual_source_flag();
    test_shader_cache_digests();
    test_compute_kernels_and_gpl_keys();
    test_bc_decode_execution();
    test_conversion_kernels_execution();
    test_fullscreen_copy_recipe();
    test_fetch_and_constant_blocks();
    test_sparse_mrt_and_typed_sampling();
    test_array_shadow_and_cube_index();
    test_mova_without_register_draw();
    test_vertex_depth_invariance();
    test_static_alu_registers();
    test_alu_contraction();
    test_exact_muladd_option();
    test_constant_multiplies();
    test_sin_cos_reduction();
    test_shadow_lod_and_query_ops();
    test_half_texel_offsets();
    test_border_position_contraction();
    test_integer_soft_border();
    test_gather4_modes();
    test_view_class_keys();
    test_cube_array_sampling();
    test_msaa_depth_fetch_sample_zero();
    test_msaa_color_filtered_use();
    test_stream_capture_plan_and_reflection();
    test_stream_capture_and_geometry_execution();
    test_direct_vs_shaderc_vulkan_parity();
    test_direct_vs_shaderc_control_flow_parity();
    test_dx10_loop_is_bounded();
    test_export_pixel_and_quad_modes();
    test_forward_branch_stack_depth();
    test_loop_crossing_jump_target_falls_back();
    test_unsupported_pixel_double_ops();
    test_filtered_msaa_depth_sample_is_rejected();
    test_direct_step_rate_division_is_guarded();
    test_export_burst_past_last_register_is_rejected();
    test_direct_spv_lean_and_no_glsl_fast_path();
    test_direct_cube_address_folding();
    test_ps_front_face_input();
    test_negative_mismatched_offset();

    auto vs = build_sample_vs();
    auto ps = build_sample_ps(vs.reflection);
    if (vs.compile_options.emitter == gx2::abi::SpirvEmitter::Shaderc) {
        const auto vs_fixture = read_spv_file(fixtures_dir / "sample_vs.spv"),
                   ps_fixture = read_spv_file(fixtures_dir / "sample_ps.spv");
        // Another shaderc version can order the same code differently. CI has the distribution's, so it compares
        // the interface only.
        if (std::getenv("RECOMP_TEST_ANY_SHADERC")) {
            std::string why;
            assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(vs_fixture), why, &vs.reflection));
            assert(
                gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(ps_fixture), why, nullptr, &ps.reflection));
            std::puts("gx2_shader_abi_test: fixture bytes: SKIP (RECOMP_TEST_ANY_SHADERC)");
        } else {
            assert(vs_fixture == vs.spirv);
            assert(ps_fixture == ps.spirv);
        }
    }
    gx2::abi::StageCompileOptions direct_opts{};
    direct_opts.emitter = gx2::abi::SpirvEmitter::Direct;
    auto vs_d = build_sample_vs(false);
    auto ps_d = build_sample_ps(vs_d.reflection, false);
    gx2::compile_stage(vs_d, direct_opts);
    gx2::compile_stage(ps_d, direct_opts);
    assert(vs_d.error.empty() && ps_d.error.empty());
    run_spirv_val(vs_d.spirv, "sample_vs_direct");
    run_spirv_val(ps_d.spirv, "sample_ps_direct");
    std::string diag;
    assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(vs_d.spirv), diag, &vs_d.reflection));
    assert(gx2::abi::verify_spirv_abi(gx2::abi::reflect_spirv_module(ps_d.spirv), diag, nullptr, &ps_d.reflection));
    std::puts("gx2_shader_abi_test: committed handoff fixtures checked");
    std::puts("gx2_shader_abi_test: all checks passed");
    return 0;
}
