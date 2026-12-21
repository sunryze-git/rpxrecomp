#pragma once
#include "gx2_shader.h"
#include <stdexcept>

namespace gx2::vk {
enum TexelShaderIndex : size_t { kDetile, kTile, kUnpackPacked, kUnpackDepth, kPackDepth, kTexelShaderCount };

// The native build tool and the runtime fallback must use the same kernels in the same slots.
inline abi::KernelRecipe build_texel_shader(size_t index) {
    switch (index) {
    case kDetile: return build_conversion_kernel(abi::KernelId::DetileToLinear);
    case kTile: return build_conversion_kernel(abi::KernelId::TileFromLinear);
    case kUnpackPacked: return build_texel_kernel(TexelKernel::UnpackPacked);
    case kUnpackDepth: return build_texel_kernel(TexelKernel::UnpackDepth);
    case kPackDepth: return build_texel_kernel(TexelKernel::PackDepth);
    default: throw std::invalid_argument("invalid texel shader index");
    }
}
}
