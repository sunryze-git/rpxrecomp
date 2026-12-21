// SPIR-V 1.5 ABI reflection and layout verification against gx2_shader_abi.h.
#pragma once

#include "gx2_shader_abi.h"
#include <span>
#include <string>
#include <vector>

namespace gx2::abi {

struct ReflectedMember {
    uint32_t index = 0;
    std::string name;
    uint32_t offset = UINT32_MAX;
    bool non_writable = false;
};

struct ReflectedStruct {
    uint32_t type_id = 0;
    std::string name;
    bool is_block = false;
    uint32_t runtime_array_stride = 0;
    std::vector<ReflectedMember> members;
};

struct ReflectedBinding {
    uint32_t var_id = 0;
    std::string name;
    uint32_t set = UINT32_MAX;
    uint32_t binding = UINT32_MAX;
    bool runtime_array = false;
};

struct ReflectedIoVar {
    uint32_t var_id = 0;
    std::string name;
    bool is_output = false;
    bool has_location = false;
    uint32_t location = 0;
    uint32_t index = 0;
    NumericClass numeric = NumericClass::Float;
    InterpolationMode interpolation = InterpolationMode::Perspective;
};

struct ReflectedSpirvModule {
    uint32_t version = 0;
    uint32_t execution_model = UINT32_MAX;
    std::string entry_point;
    uint32_t addressing_model = UINT32_MAX;
    uint32_t memory_model = UINT32_MAX;
    std::vector<uint32_t> capabilities;
    std::vector<uint32_t> spec_ids;
    std::vector<ReflectedBinding> bindings;
    std::vector<ReflectedStruct> structs;
    std::vector<ReflectedIoVar> io_vars;
    uint32_t physical_mem_ops = 0;
    uint32_t unaligned_physical_mem_ops = 0;
    uint32_t invalid_alignment_physical_mem_ops = 0;
    std::string error;
};

ReflectedSpirvModule reflect_spirv_module(std::span<const uint32_t> words);

// Verifies reflected SPIR-V layout, bindings, alignments, spec IDs, and stage IO against gx2_shader_abi.h.
bool verify_spirv_abi(const ReflectedSpirvModule &mod, std::string &diagnostic,
                      const VsReflection *vs_ref = nullptr,
                      const PsReflection *ps_ref = nullptr,
                      const KernelRecipe *kernel_ref = nullptr);

} // namespace gx2::abi
