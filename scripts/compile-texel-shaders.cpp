// Generate SPIR-V for the fixed texture upload and readback kernels, without a Vulkan device.
#include "gx2_vk_texel_shaders.h"
#include <cstdio>

int main() {
    using namespace gx2::vk;
    for (size_t i = 0; i < kTexelShaderCount; ++i) {
        const auto shader = build_texel_shader(i);
        if (!shader.error.empty() || shader.spirv.empty()) {
            std::fprintf(stderr, "texel shader %zu failed: %s\n", i, shader.error.c_str());
            return 1;
        }
        std::printf("constexpr uint32_t texel_words_%zu[] = {", i);
        size_t column = 0;
        for (uint32_t word : shader.spirv) {
            if (column++ % 8 == 0) std::printf("\n    ");
            std::printf("0x%08x,", word);
        }
        std::puts("\n};");
    }
    std::puts("constexpr std::span<const uint32_t> texel_shaders[] = {");
    for (size_t i = 0; i < kTexelShaderCount; ++i) std::printf("    texel_words_%zu,\n", i);
    std::puts("};");
    return std::fflush(stdout) || std::ferror(stdout);
}
