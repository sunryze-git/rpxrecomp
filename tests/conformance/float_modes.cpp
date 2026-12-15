// Linux test runner only. Disable VK_KHR_maintenance5 so pipeline stages use shader modules.
#include <spirv/unified1/spirv.hpp11>
#include <vulkan/vulkan.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

extern "C" decltype(vkCreateShaderModule) __real_vkCreateShaderModule;

extern "C" VkResult __wrap_vkCreateShaderModule(VkDevice device, const VkShaderModuleCreateInfo *info,
                                               const VkAllocationCallbacks *alloc, VkShaderModule *out) {
    const char *mode = std::getenv("GX2_FLOAT_MODE");
    if (!mode || !*mode) return __real_vkCreateShaderModule(device, info, alloc, out);
    using Op = spv::Op;
    using Cap = spv::Capability;
    using Mode = spv::ExecutionMode;
    struct Control {
        const char *name;
        Cap capability;
        Mode execution;
    };
    constexpr Control controls[] = {
        {"preserve", Cap::DenormPreserve, Mode::DenormPreserve},
        {"flush", Cap::DenormFlushToZero, Mode::DenormFlushToZero},
        {"special", Cap::SignedZeroInfNanPreserve, Mode::SignedZeroInfNanPreserve},
        {"rte", Cap::RoundingModeRTE, Mode::RoundingModeRTE},
        {"rtz", Cap::RoundingModeRTZ, Mode::RoundingModeRTZ},
    };
    auto code = info->pCode;
    const size_t count = info->codeSize / 4;
    for (size_t i = 5; i < count;) {
        const size_t size = code[i] >> 16;
        if (!size || size > count - i) return VK_ERROR_UNKNOWN;
        if (Op(code[i] & 0xffff) == Op::OpEntryPoint && size >= 4 &&
            code[i + 1] == uint32_t(spv::ExecutionModel::Fragment)) {
            // Generated fragment modules have one entry point and no existing float modes.
            std::vector<uint32_t> words(code, code + 5);
            for (auto &control : controls) {
                if (std::strcmp(mode, control.name)) continue;
                words.insert(words.end(), {2u << 16 | uint32_t(Op::OpCapability), uint32_t(control.capability)});
                words.insert(words.end(), code + 5, code + i + size);
                words.insert(words.end(), {4u << 16 | uint32_t(Op::OpExecutionMode), code[i + 2],
                                           uint32_t(control.execution), 32u});
                words.insert(words.end(), code + i + size, code + count);
                auto ci = *info;
                ci.pCode = words.data();
                ci.codeSize = words.size() * 4;
                static const bool logged = std::fprintf(stderr, "GX2 fragment float32 mode %s\n", mode) > 0;
                (void)logged;
                return __real_vkCreateShaderModule(device, &ci, alloc, out);
            }
            return VK_ERROR_FEATURE_NOT_PRESENT;
        }
        i += size;
    }
    return __real_vkCreateShaderModule(device, info, alloc, out);
}
