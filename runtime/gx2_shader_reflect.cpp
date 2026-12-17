// SPIR-V 1.5 ABI reflection and layout verification against gx2_shader_abi.h.
#include "gx2_shader_reflect.h"
#include <algorithm>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>

namespace gx2::abi {
namespace {

// SPIR-V 1.5 binary constants (subset needed for ABI reflection).
constexpr uint32_t kSpvMagic = 0x07230203u;
constexpr uint32_t kSpvVersion15 = 0x00010500u;

constexpr uint16_t kOpName = 5;
constexpr uint16_t kOpMemberName = 6;
constexpr uint16_t kOpMemoryModel = 14;
constexpr uint16_t kOpEntryPoint = 15;
constexpr uint16_t kOpCapability = 17;
constexpr uint16_t kOpTypeInt = 21;
constexpr uint16_t kOpTypeFloat = 22;
constexpr uint16_t kOpTypeVector = 23;
constexpr uint16_t kOpTypeArray = 28;
constexpr uint16_t kOpTypeRuntimeArray = 29;
constexpr uint16_t kOpTypeStruct = 30;
constexpr uint16_t kOpTypePointer = 32;
constexpr uint16_t kOpVariable = 59;
constexpr uint16_t kOpLoad = 61;
constexpr uint16_t kOpStore = 62;
constexpr uint16_t kOpDecorate = 71;
constexpr uint16_t kOpMemberDecorate = 72;

constexpr uint32_t kCapPhysicalStorageBufferAddresses = 5347;
constexpr uint32_t kAddrModelPhysicalStorageBuffer64 = 5348;
constexpr uint32_t kMemModelGlsl450 = 1;

constexpr uint32_t kStorageUniformConstant = 0;
constexpr uint32_t kStorageInput = 1;
constexpr uint32_t kStorageOutput = 3;
constexpr uint32_t kStoragePushConstant = 9;
constexpr uint32_t kStoragePhysicalStorageBuffer = 5349;

constexpr uint32_t kExecModelVertex = 0;
constexpr uint32_t kExecModelFragment = 4;
constexpr uint32_t kExecModelGLCompute = 5;

constexpr uint32_t kDecSpecId = 1;
constexpr uint32_t kDecBlock = 2;
constexpr uint32_t kDecArrayStride = 6;
constexpr uint32_t kDecBuiltIn = 11;
constexpr uint32_t kDecNoPerspective = 13;
constexpr uint32_t kDecFlat = 14;
constexpr uint32_t kDecCentroid = 16;
constexpr uint32_t kDecSample = 17;
constexpr uint32_t kDecNonWritable = 24;
constexpr uint32_t kDecLocation = 30;
constexpr uint32_t kDecIndex = 32;
constexpr uint32_t kDecBinding = 33;
constexpr uint32_t kDecDescriptorSet = 34;
constexpr uint32_t kDecOffset = 35;

constexpr uint32_t kMemAccessAlignedMask = 0x2u;

std::string read_spv_string(std::span<const uint32_t> words) {
    std::string out;
    for (uint32_t w : words) {
        for (unsigned b = 0; b < 4; ++b) {
            char c = static_cast<char>((w >> (8 * b)) & 0xFFu);
            if (!c) return out;
            out.push_back(c);
        }
    }
    return out;
}

struct TypeInfo {
    uint16_t op = 0;
    uint32_t elem_type = 0;
    uint32_t storage_class = UINT32_MAX;
    uint32_t width = 0;
    uint32_t is_signed = 0;
    std::vector<uint32_t> members;
};

struct DecInfo {
    bool is_block = false;
    bool is_builtin = false;
    bool has_location = false;
    uint32_t location = 0;
    uint32_t index = 0;
    bool flat = false;
    bool noperspective = false;
    bool centroid = false;
    bool sample = false;
    bool has_set = false;
    uint32_t set = 0;
    bool has_binding = false;
    uint32_t binding = 0;
    bool has_spec_id = false;
    uint32_t spec_id = 0;
    uint32_t array_stride = 0;
};

struct MemberDecInfo {
    uint32_t offset = UINT32_MAX;
    bool non_writable = false;
    bool is_builtin = false;
};

} // namespace

ReflectedSpirvModule reflect_spirv_module(std::span<const uint32_t> words) {
    ReflectedSpirvModule mod;
    if (words.size() < 5 || words[0] != kSpvMagic) {
        mod.error = "invalid SPIR-V header";
        return mod;
    }
    mod.version = words[1];

    std::unordered_map<uint32_t, std::string> names;
    std::unordered_map<uint64_t, std::string> member_names;
    std::unordered_map<uint32_t, TypeInfo> types;
    std::unordered_map<uint32_t, DecInfo> decs;
    std::unordered_map<uint64_t, MemberDecInfo> member_decs;
    std::unordered_map<uint32_t, uint32_t> var_types;
    std::unordered_map<uint32_t, uint32_t> var_storage;
    std::unordered_map<uint32_t, uint32_t> ptr_value_types;

    auto member_key = [](uint32_t id, uint32_t idx) -> uint64_t {
        return (uint64_t(id) << 32) | idx;
    };

    size_t pos = 5;
    while (pos < words.size()) {
        uint32_t header = words[pos];
        uint16_t op = static_cast<uint16_t>(header & 0xFFFFu);
        uint16_t wc = static_cast<uint16_t>(header >> 16);
        if (wc == 0 || pos + wc > words.size()) {
            mod.error = "truncated SPIR-V instruction";
            return mod;
        }
        auto insn = words.subspan(pos, wc);
        pos += wc;

        switch (op) {
        case kOpCapability:
            if (wc >= 2) mod.capabilities.push_back(insn[1]);
            break;
        case kOpMemoryModel:
            if (wc >= 3) {
                mod.addressing_model = insn[1];
                mod.memory_model = insn[2];
            }
            break;
        case kOpEntryPoint:
            if (wc >= 4) {
                mod.execution_model = insn[1];
                mod.entry_point = read_spv_string(insn.subspan(3));
            }
            break;
        case kOpName:
            if (wc >= 3) names[insn[1]] = read_spv_string(insn.subspan(2));
            break;
        case kOpMemberName:
            if (wc >= 4) member_names[member_key(insn[1], insn[2])] = read_spv_string(insn.subspan(3));
            break;
        case kOpDecorate:
            if (wc >= 3) {
                auto &d = decs[insn[1]];
                uint32_t dec = insn[2];
                if (dec == kDecBlock) d.is_block = true;
                else if (dec == kDecBuiltIn) d.is_builtin = true;
                else if (dec == kDecFlat) d.flat = true;
                else if (dec == kDecNoPerspective) d.noperspective = true;
                else if (dec == kDecCentroid) d.centroid = true;
                else if (dec == kDecSample) d.sample = true;
                else if (dec == kDecLocation && wc >= 4) { d.has_location = true; d.location = insn[3]; }
                else if (dec == kDecIndex && wc >= 4) d.index = insn[3];
                else if (dec == kDecBinding && wc >= 4) { d.has_binding = true; d.binding = insn[3]; }
                else if (dec == kDecDescriptorSet && wc >= 4) { d.has_set = true; d.set = insn[3]; }
                else if (dec == kDecSpecId && wc >= 4) { d.has_spec_id = true; d.spec_id = insn[3]; }
                else if (dec == kDecArrayStride && wc >= 4) d.array_stride = insn[3];
            }
            break;
        case kOpMemberDecorate:
            if (wc >= 4) {
                auto &md = member_decs[member_key(insn[1], insn[2])];
                uint32_t dec = insn[3];
                if (dec == kDecOffset && wc >= 5) md.offset = insn[4];
                else if (dec == kDecNonWritable) md.non_writable = true;
                else if (dec == kDecBuiltIn) md.is_builtin = true;
            }
            break;
        case kOpTypeInt:
            if (wc >= 4) types[insn[1]] = {kOpTypeInt, 0, UINT32_MAX, insn[2], insn[3], {}};
            break;
        case kOpTypeFloat:
            if (wc >= 3) types[insn[1]] = {kOpTypeFloat, 0, UINT32_MAX, insn[2], 0, {}};
            break;
        case kOpTypeVector:
            if (wc >= 4) types[insn[1]] = {kOpTypeVector, insn[2], UINT32_MAX, insn[3], 0, {}};
            break;
        case kOpTypeArray:
            if (wc >= 4) types[insn[1]] = {kOpTypeArray, insn[2], UINT32_MAX, 0, 0, {}};
            break;
        case kOpTypeRuntimeArray:
            if (wc >= 3) types[insn[1]] = {kOpTypeRuntimeArray, insn[2], UINT32_MAX, 0, 0, {}};
            break;
        case kOpTypeStruct:
            if (wc >= 2) {
                TypeInfo ti{kOpTypeStruct, 0, UINT32_MAX, 0, 0, {}};
                for (uint16_t i = 2; i < wc; ++i) ti.members.push_back(insn[i]);
                types[insn[1]] = std::move(ti);
            }
            break;
        case kOpTypePointer:
            if (wc >= 4) {
                types[insn[1]] = {kOpTypePointer, insn[3], insn[2], 0, 0, {}};
                ptr_value_types[insn[1]] = insn[3];
            }
            break;
        case kOpVariable:
            if (wc >= 4) {
                var_types[insn[2]] = insn[1];
                var_storage[insn[2]] = insn[3];
            }
            break;
        case kOpLoad:
            if (wc >= 4) {
                auto ptr_it = ptr_value_types.find(insn[3]);
                // Check storage class of pointer type if recorded via result id? Wait: insn[3] is pointer value id,
                // not its type id. Check explicit Aligned operand whenever present on PhysicalStorageBuffer ops.
                (void)ptr_it;
            }
            break;
        default:
            break;
        }
    }

    // Second pass over instructions for PhysicalStorageBuffer OpLoad/OpStore alignment checks
    // (tracking SSA result types).
    std::unordered_map<uint32_t, uint32_t> value_types;
    pos = 5;
    while (pos < words.size()) {
        uint32_t header = words[pos];
        uint16_t op = static_cast<uint16_t>(header & 0xFFFFu);
        uint16_t wc = static_cast<uint16_t>(header >> 16);
        auto insn = words.subspan(pos, wc);
        pos += wc;
        if (op == kOpVariable && wc >= 4) {
            value_types[insn[2]] = insn[1];
        } else if ((op == 65 /* OpAccessChain */ || op == 124 /* OpBitcast */ || op == kOpLoad ||
                    op == 54 /* OpFunctionParameter */) && wc >= 3) {
            value_types[insn[2]] = insn[1];
        }
        if (op == kOpLoad && wc >= 4) {
            auto vt = value_types.find(insn[3]);
            if (vt != value_types.end()) {
                auto ti = types.find(vt->second);
                if (ti != types.end() && ti->second.storage_class == kStoragePhysicalStorageBuffer) {
                    ++mod.physical_mem_ops;
                    if (wc < 6 || !(insn[4] & kMemAccessAlignedMask)) {
                        ++mod.unaligned_physical_mem_ops;
                    } else {
                        uint32_t align = insn[5];
                        if (align == 0 || (align & (align - 1)) != 0 || align < 4)
                            ++mod.invalid_alignment_physical_mem_ops;
                    }
                }
            }
        } else if (op == kOpStore && wc >= 3) {
            auto vt = value_types.find(insn[1]);
            if (vt != value_types.end()) {
                auto ti = types.find(vt->second);
                if (ti != types.end() && ti->second.storage_class == kStoragePhysicalStorageBuffer) {
                    ++mod.physical_mem_ops;
                    if (wc < 5 || !(insn[3] & kMemAccessAlignedMask)) {
                        ++mod.unaligned_physical_mem_ops;
                    } else {
                        uint32_t align = insn[4];
                        if (align == 0 || (align & (align - 1)) != 0 || align < 4)
                            ++mod.invalid_alignment_physical_mem_ops;
                    }
                }
            }
        }
    }

    for (const auto &[id, d] : decs) {
        if (d.has_spec_id) mod.spec_ids.push_back(d.spec_id);
    }
    std::sort(mod.spec_ids.begin(), mod.spec_ids.end());

    // Map struct element -> runtime array stride if wrapped in an OpTypeRuntimeArray.
    std::unordered_map<uint32_t, uint32_t> struct_strides;
    for (const auto &[tid, ti] : types) {
        if (ti.op == kOpTypeRuntimeArray) {
            auto di = decs.find(tid);
            if (di != decs.end() && di->second.array_stride)
                struct_strides[ti.elem_type] = di->second.array_stride;
        }
    }

    for (const auto &[tid, ti] : types) {
        if (ti.op != kOpTypeStruct) continue;
        ReflectedStruct rs;
        rs.type_id = tid;
        if (auto ni = names.find(tid); ni != names.end()) rs.name = ni->second;
        if (auto di = decs.find(tid); di != decs.end()) rs.is_block = di->second.is_block;
        if (auto si = struct_strides.find(tid); si != struct_strides.end()) rs.runtime_array_stride = si->second;
        for (uint32_t m = 0; m < ti.members.size(); ++m) {
            ReflectedMember rm;
            rm.index = m;
            if (auto mni = member_names.find(member_key(tid, m)); mni != member_names.end())
                rm.name = mni->second;
            if (auto mdi = member_decs.find(member_key(tid, m)); mdi != member_decs.end()) {
                rm.offset = mdi->second.offset;
                rm.non_writable = mdi->second.non_writable;
            }
            rs.members.push_back(std::move(rm));
        }
        mod.structs.push_back(std::move(rs));
    }

    auto resolve_numeric = [&](uint32_t type_id) -> NumericClass {
        auto it = types.find(type_id);
        if (it != types.end() && it->second.op == kOpTypePointer)
            it = types.find(it->second.elem_type);
        if (it != types.end() && it->second.op == kOpTypeVector)
            it = types.find(it->second.elem_type);
        if (it != types.end() && it->second.op == kOpTypeInt)
            return it->second.is_signed ? NumericClass::SInt : NumericClass::UInt;
        return NumericClass::Float;
    };

    for (const auto &[vid, sc] : var_storage) {
        if (sc == kStorageUniformConstant) {
            auto di = decs.find(vid);
            if (di == decs.end() || !di->second.has_set || !di->second.has_binding) continue;
            ReflectedBinding rb;
            rb.var_id = vid;
            if (auto ni = names.find(vid); ni != names.end()) rb.name = ni->second;
            rb.set = di->second.set;
            rb.binding = di->second.binding;
            auto pt = types.find(var_types[vid]);
            if (pt != types.end() && pt->second.op == kOpTypePointer) {
                auto vt = types.find(pt->second.elem_type);
                if (vt != types.end() && vt->second.op == kOpTypeRuntimeArray) rb.runtime_array = true;
            }
            mod.bindings.push_back(std::move(rb));
        } else if (sc == kStorageInput || sc == kStorageOutput) {
            auto di = decs.find(vid);
            if (di == decs.end() || di->second.is_builtin || !di->second.has_location) continue;
            ReflectedIoVar io;
            io.var_id = vid;
            if (auto ni = names.find(vid); ni != names.end()) io.name = ni->second;
            io.is_output = (sc == kStorageOutput);
            io.has_location = true;
            io.location = di->second.location;
            io.index = di->second.index;
            io.numeric = resolve_numeric(var_types[vid]);
            if (di->second.flat) io.interpolation = InterpolationMode::Flat;
            else if (di->second.sample)
                io.interpolation = di->second.noperspective ? InterpolationMode::LinearSample : InterpolationMode::PerspectiveSample;
            else if (di->second.centroid)
                io.interpolation = di->second.noperspective ? InterpolationMode::LinearCentroid : InterpolationMode::PerspectiveCentroid;
            else if (di->second.noperspective)
                io.interpolation = InterpolationMode::Linear;
            mod.io_vars.push_back(std::move(io));
        }
    }

    (void)kStoragePushConstant;
    return mod;
}

namespace {

const ReflectedStruct *find_struct(const ReflectedSpirvModule &mod, const char *name) {
    const ReflectedStruct *fallback = nullptr;
    for (const auto &s : mod.structs) {
        if (s.name != name) continue;
        if (s.is_block || s.runtime_array_stride > 0) return &s;
        if (!s.members.empty() && s.members[0].offset != UINT32_MAX) return &s;
        if (!fallback) fallback = &s;
    }
    return fallback;
}

bool check_member(const ReflectedStruct *s, uint32_t idx, uint32_t expected_offset, bool require_nonwritable,
                  std::string &diag) {
    if (!s) return true;
    if (idx >= s->members.size()) {
        diag = "struct " + s->name + " missing member " + std::to_string(idx);
        return false;
    }
    const auto &m = s->members[idx];
    if (m.offset != expected_offset) {
        char buf[256];
        std::snprintf(buf, sizeof(buf), "ABI offset mismatch in %s member %u (%s): SPIR-V offset %u != offsetof %u",
                      s->name.c_str(), idx, m.name.c_str(), m.offset, expected_offset);
        diag = buf;
        return false;
    }
    if (require_nonwritable && !m.non_writable) {
        diag = "struct " + s->name + " member " + std::to_string(idx) + " missing NonWritable decoration";
        return false;
    }
    return true;
}

bool check_stride(const ReflectedStruct *s, uint32_t expected_stride, std::string &diag) {
    if (!s || s->runtime_array_stride == 0) return true;
    if (s->runtime_array_stride != expected_stride) {
        char buf[256];
        std::snprintf(buf, sizeof(buf), "ABI stride mismatch in %s: SPIR-V ArrayStride %u != sizeof %u",
                      s->name.c_str(), s->runtime_array_stride, expected_stride);
        diag = buf;
        return false;
    }
    return true;
}

} // namespace

bool verify_spirv_abi(const ReflectedSpirvModule &mod, std::string &diag,
                      const VsReflection *vs_ref,
                      const PsReflection *ps_ref,
                      const KernelRecipe *kernel_ref) {
    if (!mod.error.empty()) {
        diag = mod.error;
        return false;
    }
    if (mod.version < kSpvVersion15) {
        diag = "SPIR-V version below 1.5";
        return false;
    }
    if (mod.entry_point != "main") {
        diag = "entry point is not main";
        return false;
    }
    if (mod.addressing_model != kAddrModelPhysicalStorageBuffer64 || mod.memory_model != kMemModelGlsl450) {
        diag = "memory model is not PhysicalStorageBuffer64 GLSL450";
        return false;
    }
    if (std::find(mod.capabilities.begin(), mod.capabilities.end(), kCapPhysicalStorageBufferAddresses) ==
        mod.capabilities.end()) {
        diag = "missing PhysicalStorageBufferAddresses capability";
        return false;
    }
    if (mod.unaligned_physical_mem_ops > 0 || mod.invalid_alignment_physical_mem_ops > 0) {
        diag = "unaligned or invalid-alignment PhysicalStorageBuffer memory operation";
        return false;
    }

    if (const auto *push = find_struct(mod, "Push")) {
        if (!check_member(push, 0, offsetof(PushConstants, vertex_stage), false, diag) ||
            !check_member(push, 1, offsetof(PushConstants, fragment_stage), false, diag) ||
            !check_member(push, 2, offsetof(PushConstants, compute_stage), false, diag) ||
            !check_member(push, 3, offsetof(PushConstants, fetch_records), false, diag) ||
            !check_member(push, 4, offsetof(PushConstants, job_records), false, diag) ||
            !check_member(push, 5, offsetof(PushConstants, fetch_record_count), false, diag) ||
            !check_member(push, 6, offsetof(PushConstants, base_vertex), false, diag) ||
            !check_member(push, 7, offsetof(PushConstants, start_instance), false, diag) ||
            !check_member(push, 8, offsetof(PushConstants, copy_image_slot), false, diag) ||
            !check_member(push, 9, offsetof(PushConstants, reserved), false, diag))
            return false;
        if (push->members.size() == 12) {
            if (!check_member(push, 10, offsetof(GraphicsPushConstants, vs_alu_constants), false, diag) ||
                !check_member(push, 11, offsetof(GraphicsPushConstants, ps_alu_constants), false, diag))
                return false;
        } else if (!check_member(push, 10, offsetof(PushConstants, reserved) + 4, false, diag))
            return false;
    } else {
        diag = "missing Push constant block";
        return false;
    }

    if (const auto *st = find_struct(mod, "StageDataBuf")) {
        if (!check_member(st, 0, offsetof(StageData, alu_constants), true, diag) ||
            !check_member(st, 1, offsetof(StageData, blocks), true, diag) ||
            !check_member(st, 2, offsetof(StageData, textures), true, diag) ||
            !check_member(st, 3, offsetof(StageData, loops), true, diag) ||
            !check_member(st, 4, offsetof(StageData, alu_vector_count), true, diag) ||
            !check_member(st, 5, offsetof(StageData, bool_mask), true, diag) ||
            !check_member(st, 6, offsetof(StageData, step_rates), true, diag) ||
            !check_member(st, 7, offsetof(StageData, step_rates) + 4, true, diag) ||
            !check_member(st, 8, offsetof(StageData, alpha), true, diag) ||
            !check_member(st, 9, offsetof(StageData, viewport), true, diag) ||
            !check_member(st, 10, offsetof(StageData, clip_planes), true, diag))
            return false;
    }

    if (const auto *br = find_struct(mod, "BlockRef")) {
        if (!check_member(br, 0, offsetof(BlockRef, address), false, diag) ||
            !check_member(br, 1, offsetof(BlockRef, vector_count), false, diag) ||
            !check_member(br, 2, offsetof(BlockRef, reserved), false, diag) ||
            !check_stride(br, sizeof(BlockRef), diag))
            return false;
    }
    if (const auto *bs = find_struct(mod, "BlockRefSpan")) {
        if (!check_member(bs, 0, 0, true, diag)) return false;
    }

    if (const auto *tr = find_struct(mod, "TextureRecord")) {
        if (!check_member(tr, 0, offsetof(TextureRecord, image_slot), false, diag) ||
            !check_member(tr, 1, offsetof(TextureRecord, sampler_slot), false, diag) ||
            !check_member(tr, 2, offsetof(TextureRecord, reserved), false, diag) ||
            !check_member(tr, 3, offsetof(TextureRecord, reserved) + 4, false, diag) ||
            !check_member(tr, 4, offsetof(TextureRecord, map), false, diag) ||
            !check_member(tr, 5, offsetof(TextureRecord, border), false, diag) ||
            !check_stride(tr, sizeof(TextureRecord), diag))
            return false;
    }
    if (const auto *ts = find_struct(mod, "TextureRecordSpan")) {
        if (!check_member(ts, 0, 0, true, diag)) return false;
    }

    if (const auto *fr = find_struct(mod, "FetchRecord")) {
        if (!check_member(fr, 0, offsetof(FetchRecord, address), false, diag) ||
            !check_member(fr, 1, offsetof(FetchRecord, byte_length), false, diag) ||
            !check_member(fr, 2, offsetof(FetchRecord, stride), false, diag) ||
            !check_member(fr, 3, offsetof(FetchRecord, attribute_offset), false, diag) ||
            !check_member(fr, 4, offsetof(FetchRecord, divisor), false, diag) ||
            !check_member(fr, 5, offsetof(FetchRecord, format), false, diag) ||
            !check_member(fr, 6, offsetof(FetchRecord, selectors), false, diag) ||
            !check_stride(fr, sizeof(FetchRecord), diag))
            return false;
    }
    if (const auto *fs = find_struct(mod, "FetchRecordSpan")) {
        if (!check_member(fs, 0, 0, true, diag)) return false;
    }

    if (const auto *scj = find_struct(mod, "StreamCaptureJobBuf")) {
        if (!check_member(scj, 0, offsetof(StreamCaptureJobRecord, kernel_id), true, diag) ||
            !check_member(scj, 1, offsetof(StreamCaptureJobRecord, version), true, diag) ||
            !check_member(scj, 2, offsetof(StreamCaptureJobRecord, vertex_count), true, diag) ||
            !check_member(scj, 3, offsetof(StreamCaptureJobRecord, input_words_per_vertex), true, diag) ||
            !check_member(scj, 4, offsetof(StreamCaptureJobRecord, inputs), true, diag) ||
            !check_member(scj, 5, offsetof(StreamCaptureJobRecord, capture), true, diag) ||
            !check_member(scj, 6, offsetof(StreamCaptureJobRecord, start), true, diag) ||
            !check_member(scj, 7, offsetof(StreamCaptureJobRecord, stride), true, diag) ||
            !check_member(scj, 8, offsetof(StreamCaptureJobRecord, active_mask), true, diag) ||
            !check_member(scj, 9, offsetof(StreamCaptureJobRecord, reserved), true, diag) ||
            !check_member(scj, 10, offsetof(StreamCaptureJobRecord, reserved) + 4, true, diag) ||
            !check_member(scj, 11, offsetof(StreamCaptureJobRecord, reserved) + 8, true, diag))
            return false;
    }

    if (const auto *cj = find_struct(mod, "ConversionJobBuf")) {
        if (!check_member(cj, 0, offsetof(ConversionJobRecord, kernel_id), true, diag) ||
            !check_member(cj, 1, offsetof(ConversionJobRecord, version), true, diag) ||
            !check_member(cj, 2, offsetof(ConversionJobRecord, width), true, diag) ||
            !check_member(cj, 3, offsetof(ConversionJobRecord, height), true, diag) ||
            !check_member(cj, 4, offsetof(ConversionJobRecord, depth_or_slice), true, diag) ||
            !check_member(cj, 5, offsetof(ConversionJobRecord, src_format), true, diag) ||
            !check_member(cj, 6, offsetof(ConversionJobRecord, dst_format), true, diag) ||
            !check_member(cj, 7, offsetof(ConversionJobRecord, flags), true, diag) ||
            !check_member(cj, 8, offsetof(ConversionJobRecord, src_pitch), true, diag) ||
            !check_member(cj, 9, offsetof(ConversionJobRecord, dst_pitch), true, diag) ||
            !check_member(cj, 10, offsetof(ConversionJobRecord, tile_mode), true, diag) ||
            !check_member(cj, 11, offsetof(ConversionJobRecord, swizzle), true, diag) ||
            !check_member(cj, 12, offsetof(ConversionJobRecord, padded_height), true, diag) ||
            !check_member(cj, 13, offsetof(ConversionJobRecord, tiled_slice_stride), true, diag) ||
            !check_member(cj, 14, offsetof(ConversionJobRecord, src_byte_size), true, diag) ||
            !check_member(cj, 15, offsetof(ConversionJobRecord, dst_byte_size), true, diag) ||
            !check_member(cj, 16, offsetof(ConversionJobRecord, src_bda), true, diag) ||
            !check_member(cj, 17, offsetof(ConversionJobRecord, dst_bda), true, diag))
            return false;
    }

    // Check descriptor set / binding numbers against ABI constants.
    for (const auto &b : mod.bindings) {
        bool ok_bindless = (b.set == kBindlessSet &&
                            (b.binding == kBindlessImageBinding || b.binding == kBindlessSamplerBinding) &&
                            b.runtime_array);
        bool ok_conv = (b.set == kConversionSet &&
                        (b.binding == kConversionSourceBinding || b.binding == kConversionDestBinding));
        if (!ok_bindless && !ok_conv) {
            char buf[256];
            std::snprintf(buf, sizeof(buf), "unexpected descriptor binding %s at set %u binding %u (runtime_array=%d)",
                          b.name.c_str(), b.set, b.binding, b.runtime_array ? 1 : 0);
            diag = buf;
            return false;
        }
    }

    if (vs_ref) {
        if (mod.execution_model != kExecModelVertex) {
            diag = "expected Vertex execution model";
            return false;
        }
        if (std::find(mod.spec_ids.begin(), mod.spec_ids.end(), kSpecIdZRemap) == mod.spec_ids.end() ||
            std::find(mod.spec_ids.begin(), mod.spec_ids.end(), kSpecIdZClamp) == mod.spec_ids.end()) {
            diag = "VS missing specialization IDs 0 and 1";
            return false;
        }
        for (const auto &io : mod.io_vars) {
            if (!io.is_output) {
                diag = "VS must have empty vertex input interface (vertex pulling)";
                return false;
            }
        }
        for (const auto &v : vs_ref->varyings) {
            bool found = false;
            for (const auto &io : mod.io_vars) {
                if (io.is_output && io.location == v.location && io.index == 0 && io.numeric == NumericClass::Float) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                diag = "VS missing reflected varying location " + std::to_string(v.location);
                return false;
            }
        }
    }

    if (ps_ref) {
        if (mod.execution_model != kExecModelFragment) {
            diag = "expected Fragment execution model";
            return false;
        }
        for (const auto &in : ps_ref->inputs) {
            bool found = false;
            for (const auto &io : mod.io_vars) {
                if (!io.is_output && io.location == in.location && io.interpolation == in.interpolation &&
                    io.numeric == in.numeric) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                diag = "PS missing reflected input location " + std::to_string(in.location);
                return false;
            }
        }
        for (const auto &out : ps_ref->outputs) {
            bool found = false;
            for (const auto &io : mod.io_vars) {
                if (io.is_output && io.location == out.location && io.index == out.index &&
                    io.numeric == out.numeric) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                diag = "PS missing reflected output location " + std::to_string(out.location);
                return false;
            }
        }
    }

    if (kernel_ref) {
        if (mod.execution_model != kExecModelGLCompute) {
            diag = "expected GLCompute execution model";
            return false;
        }
        for (const auto &b1 : kernel_ref->set1_bindings) {
            if (!b1.used) continue;
            bool found = false;
            for (const auto &rb : mod.bindings) {
                if (rb.set == kConversionSet && rb.binding == b1.binding) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                diag = "compute kernel missing declared set 1 binding " + std::to_string(b1.binding);
                return false;
            }
        }
    }

    return true;
}

} // namespace gx2::abi
