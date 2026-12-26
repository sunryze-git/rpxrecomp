// Direct R700-to-SPIR-V 1.5 binary emitter for GX2 Vulkan 1.3 shader stages.
#pragma once

#include "gx2_shader.h"
#include <spirv/unified1/GLSL.std.450.h>
#include <spirv/unified1/spirv.hpp11>

#include <algorithm>
#include <array>
#include <bit>
#include <cfloat>
#include <cstdint>
#include <cstring>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace gx2::detail {

struct SpvBuilder {
    uint32_t next_id = 1;
    std::set<uint32_t> caps;
    std::set<std::string> exts;
    uint32_t glsl_ext_id = 0;

    spv::ExecutionModel exec_model = spv::ExecutionModel::Vertex;
    uint32_t main_fn_id = 0;
    std::vector<uint32_t> entry_interfaces;
    std::vector<uint32_t> exec_modes;
    std::vector<uint32_t> debug_names;
    std::vector<uint32_t> annotations;
    std::vector<uint32_t> globals;
    std::vector<uint32_t> functions;

    uint32_t fresh() { return next_id++; }

    static void push_str(std::vector<uint32_t> &dst, const char *s) {
        size_t len = std::strlen(s) + 1;
        size_t words = (len + 3) / 4;
        size_t base = dst.size();
        dst.resize(base + words, 0u);
        std::memcpy(dst.data() + base, s, len);
    }

    template <typename... Args>
    static void emit(std::vector<uint32_t> &dst, spv::Op op, Args... args) {
        std::array<uint32_t, sizeof...(args)> operands{static_cast<uint32_t>(args)...};
        uint32_t wc = static_cast<uint32_t>(1 + operands.size());
        dst.push_back((wc << 16) | static_cast<uint32_t>(op));
        dst.insert(dst.end(), operands.begin(), operands.end());
    }

    static void emit_vec(std::vector<uint32_t> &dst, spv::Op op, const std::vector<uint32_t> &ops) {
        uint32_t wc = static_cast<uint32_t>(1 + ops.size());
        dst.push_back((wc << 16) | static_cast<uint32_t>(op));
        dst.insert(dst.end(), ops.begin(), ops.end());
    }

    void cap(spv::Capability c) { caps.insert(static_cast<uint32_t>(c)); }

    void name(uint32_t id, const char *s) {
        size_t base = debug_names.size();
        debug_names.push_back(0);
        debug_names.push_back(id);
        push_str(debug_names, s);
        uint32_t wc = static_cast<uint32_t>(debug_names.size() - base);
        debug_names[base] = (wc << 16) | static_cast<uint32_t>(spv::Op::OpName);
    }

    void member_name(uint32_t struct_id, uint32_t member, const char *s) {
        size_t base = debug_names.size();
        debug_names.push_back(0);
        debug_names.push_back(struct_id);
        debug_names.push_back(member);
        push_str(debug_names, s);
        uint32_t wc = static_cast<uint32_t>(debug_names.size() - base);
        debug_names[base] = (wc << 16) | static_cast<uint32_t>(spv::Op::OpMemberName);
    }

    template <typename... Args>
    void decorate(uint32_t id, spv::Decoration d, Args... args) {
        emit(annotations, spv::Op::OpDecorate, id, static_cast<uint32_t>(d), static_cast<uint32_t>(args)...);
    }

    template <typename... Args>
    void member_decorate(uint32_t id, uint32_t m, spv::Decoration d, Args... args) {
        emit(annotations, spv::Op::OpMemberDecorate, id, m, static_cast<uint32_t>(d), static_cast<uint32_t>(args)...);
    }

    void exec_mode(spv::ExecutionMode mode, uint32_t a = 0, uint32_t b = 0, uint32_t c = 0, unsigned count = 0) {
        if (count == 0) emit(exec_modes, spv::Op::OpExecutionMode, main_fn_id, static_cast<uint32_t>(mode));
        else if (count == 3) emit(exec_modes, spv::Op::OpExecutionMode, main_fn_id, static_cast<uint32_t>(mode), a, b, c);
    }

    // Deduplicated basic types and constants.
    uint32_t t_void_id = 0, t_bool_id = 0, t_i32_id = 0, t_u32_id = 0, t_f32_id = 0;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> vec_types;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> arr_types;
    std::map<uint32_t, uint32_t> rarr_types;
    std::map<std::pair<uint32_t, uint32_t>, uint32_t> ptr_types;
    std::map<std::vector<uint32_t>, uint32_t> fn_types;
    std::map<uint64_t, uint32_t> u32_consts, i32_consts, f32_consts;
    std::unordered_map<uint32_t, uint32_t> f32_const_bits; // by result id
    std::map<bool, uint32_t> bool_consts;
    std::map<std::vector<uint32_t>, uint32_t> comp_consts;
    std::map<uint32_t, uint32_t> sampled_img_types;

    uint32_t t_void() {
        if (!t_void_id) { t_void_id = fresh(); emit(globals, spv::Op::OpTypeVoid, t_void_id); }
        return t_void_id;
    }
    uint32_t t_bool() {
        if (!t_bool_id) { t_bool_id = fresh(); emit(globals, spv::Op::OpTypeBool, t_bool_id); }
        return t_bool_id;
    }
    uint32_t t_i32() {
        if (!t_i32_id) { t_i32_id = fresh(); emit(globals, spv::Op::OpTypeInt, t_i32_id, 32, 1); }
        return t_i32_id;
    }
    uint32_t t_u32() {
        if (!t_u32_id) { t_u32_id = fresh(); emit(globals, spv::Op::OpTypeInt, t_u32_id, 32, 0); }
        return t_u32_id;
    }
    uint32_t t_f32() {
        if (!t_f32_id) { t_f32_id = fresh(); emit(globals, spv::Op::OpTypeFloat, t_f32_id, 32); }
        return t_f32_id;
    }
    uint32_t t_vec(uint32_t elem, uint32_t count) {
        auto &id = vec_types[{elem, count}];
        if (!id) { id = fresh(); emit(globals, spv::Op::OpTypeVector, id, elem, count); }
        return id;
    }
    uint32_t t_v2f() { return t_vec(t_f32(), 2); }
    uint32_t t_v3f() { return t_vec(t_f32(), 3); }
    uint32_t t_v4f() { return t_vec(t_f32(), 4); }
    uint32_t t_v2i() { return t_vec(t_i32(), 2); }
    uint32_t t_v3i() { return t_vec(t_i32(), 3); }
    uint32_t t_v4i() { return t_vec(t_i32(), 4); }
    uint32_t t_v2u() { return t_vec(t_u32(), 2); }
    uint32_t t_v3u() { return t_vec(t_u32(), 3); }
    uint32_t t_v4u() { return t_vec(t_u32(), 4); }

    uint32_t t_arr(uint32_t elem, uint32_t len_u32) {
        auto &id = arr_types[{elem, len_u32}];
        if (!id) {
            uint32_t len_c = c_u32(len_u32);
            id = fresh();
            emit(globals, spv::Op::OpTypeArray, id, elem, len_c);
        }
        return id;
    }
    uint32_t t_rarr(uint32_t elem, uint32_t stride = 0) {
        auto &id = rarr_types[elem];
        if (!id) {
            id = fresh();
            emit(globals, spv::Op::OpTypeRuntimeArray, id, elem);
            if (stride) decorate(id, spv::Decoration::ArrayStride, stride);
        }
        return id;
    }
    uint32_t t_struct(const std::vector<uint32_t> &members) {
        uint32_t id = fresh();
        std::vector<uint32_t> ops;
        ops.reserve(1 + members.size());
        ops.push_back(id);
        ops.insert(ops.end(), members.begin(), members.end());
        emit_vec(globals, spv::Op::OpTypeStruct, ops);
        return id;
    }
    uint32_t t_ptr(spv::StorageClass sc, uint32_t pointee) {
        auto &id = ptr_types[{static_cast<uint32_t>(sc), pointee}];
        if (!id) { id = fresh(); emit(globals, spv::Op::OpTypePointer, id, static_cast<uint32_t>(sc), pointee); }
        return id;
    }
    uint32_t t_fn(uint32_t ret, const std::vector<uint32_t> &params = {}) {
        std::vector<uint32_t> key;
        key.push_back(ret);
        key.insert(key.end(), params.begin(), params.end());
        auto &id = fn_types[key];
        if (!id) {
            id = fresh();
            std::vector<uint32_t> ops;
            ops.push_back(id);
            ops.push_back(ret);
            ops.insert(ops.end(), params.begin(), params.end());
            emit_vec(globals, spv::Op::OpTypeFunction, ops);
        }
        return id;
    }
    uint32_t t_sampled_img(uint32_t img_type) {
        auto &id = sampled_img_types[img_type];
        if (!id) { id = fresh(); emit(globals, spv::Op::OpTypeSampledImage, id, img_type); }
        return id;
    }

    uint32_t c_bool(bool v) {
        auto &id = bool_consts[v];
        if (!id) {
            uint32_t bt = t_bool();
            id = fresh();
            emit(globals, v ? spv::Op::OpConstantTrue : spv::Op::OpConstantFalse, bt, id);
        }
        return id;
    }
    uint32_t c_u32(uint32_t v) {
        auto &id = u32_consts[v];
        if (!id) { uint32_t ut = t_u32(); id = fresh(); emit(globals, spv::Op::OpConstant, ut, id, v); }
        return id;
    }
    uint32_t c_i32(int32_t v) {
        auto &id = i32_consts[static_cast<uint32_t>(v)];
        if (!id) { uint32_t it = t_i32(); id = fresh(); emit(globals, spv::Op::OpConstant, it, id, static_cast<uint32_t>(v)); }
        return id;
    }
    uint32_t c_f32(float v) {
        uint32_t bits = std::bit_cast<uint32_t>(v);
        auto &id = f32_consts[bits];
        if (!id) { uint32_t ft = t_f32(); id = fresh(); emit(globals, spv::Op::OpConstant, ft, id, bits); f32_const_bits[id] = bits; }
        return id;
    }
    std::optional<uint32_t> known_f32(uint32_t id) const {
        const auto it = f32_const_bits.find(id);
        return it == f32_const_bits.end() ? std::nullopt : std::optional(it->second);
    }
    uint32_t c_comp(uint32_t type, const std::vector<uint32_t> &elems) {
        std::vector<uint32_t> key;
        key.push_back(type);
        key.insert(key.end(), elems.begin(), elems.end());
        auto &id = comp_consts[key];
        if (!id) {
            id = fresh();
            std::vector<uint32_t> ops{type, id};
            ops.insert(ops.end(), elems.begin(), elems.end());
            emit_vec(globals, spv::Op::OpConstantComposite, ops);
        }
        return id;
    }
    uint32_t c_v4f_zero() { uint32_t z = c_f32(0.0f); return c_comp(t_v4f(), {z, z, z, z}); }
    uint32_t c_v4i_zero() { uint32_t z = c_i32(0); return c_comp(t_v4i(), {z, z, z, z}); }
    uint32_t c_v4u_zero() { uint32_t z = c_u32(0u); return c_comp(t_v4u(), {z, z, z, z}); }

    uint32_t global_var(spv::StorageClass sc, uint32_t pointee_type, const char *var_name = nullptr, uint32_t init = 0) {
        uint32_t pt = t_ptr(sc, pointee_type);
        uint32_t id = fresh();
        if (init) emit(globals, spv::Op::OpVariable, pt, id, static_cast<uint32_t>(sc), init);
        else emit(globals, spv::Op::OpVariable, pt, id, static_cast<uint32_t>(sc));
        if (var_name) name(id, var_name);
        entry_interfaces.push_back(id);
        return id;
    }

    std::vector<uint32_t> finalize() {
        std::vector<uint32_t> out;
        out.reserve(256 + caps.size() * 2 + annotations.size() + globals.size() + functions.size());
        out.push_back(spv::MagicNumber);
        out.push_back(0x00010500u); // SPIR-V 1.5
        out.push_back(0u);
        out.push_back(next_id);
        out.push_back(0u);

        for (uint32_t c : caps) emit(out, spv::Op::OpCapability, c);
        for (const auto &e : exts) {
            size_t base = out.size();
            out.push_back(0);
            push_str(out, e.c_str());
            out[base] = (static_cast<uint32_t>(out.size() - base) << 16) | static_cast<uint32_t>(spv::Op::OpExtension);
        }
        if (glsl_ext_id) {
            size_t base = out.size();
            out.push_back(0);
            out.push_back(glsl_ext_id);
            push_str(out, "GLSL.std.450");
            out[base] = (static_cast<uint32_t>(out.size() - base) << 16) | static_cast<uint32_t>(spv::Op::OpExtInstImport);
        }
        emit(out, spv::Op::OpMemoryModel, static_cast<uint32_t>(spv::AddressingModel::PhysicalStorageBuffer64),
             static_cast<uint32_t>(spv::MemoryModel::GLSL450));
        {
            size_t base = out.size();
            out.push_back(0);
            out.push_back(static_cast<uint32_t>(exec_model));
            out.push_back(main_fn_id);
            push_str(out, "main");
            out.insert(out.end(), entry_interfaces.begin(), entry_interfaces.end());
            out[base] = (static_cast<uint32_t>(out.size() - base) << 16) | static_cast<uint32_t>(spv::Op::OpEntryPoint);
        }
        out.insert(out.end(), exec_modes.begin(), exec_modes.end());
        out.insert(out.end(), debug_names.begin(), debug_names.end());
        out.insert(out.end(), annotations.begin(), annotations.end());
        out.insert(out.end(), globals.begin(), globals.end());
        out.insert(out.end(), functions.begin(), functions.end());
        return out;
    }
};

struct FnBuilder {
    SpvBuilder &m;
    uint32_t fn_id = 0;
    uint32_t ret_type = 0;
    uint32_t fn_type = 0;
    uint32_t entry_lbl = 0;
    std::vector<uint32_t> params;
    std::vector<uint32_t> locals;
    std::vector<uint32_t> body;
    bool terminated = false;
    // Per-basic-block SSA caches for read-only uniform/constant loads (cleared on every label).
    std::unordered_map<uint64_t, uint32_t> bb_const_vec_cache;
    std::unordered_map<uint32_t, uint32_t> bb_block_ref_cache;
    std::unordered_map<uint32_t, uint32_t> bb_tex_slots_cache;
    uint32_t bb_alu_ref = 0;
    // Function-entry hoisted read-only stage pointers/values (dominate entire function).
    uint32_t hoisted_alu_ref = 0;
    uint32_t hoisted_blks_addr = 0;
    uint32_t hoisted_tex_addr = 0;
    uint32_t hoisted_loops_addr = 0;
    uint32_t hoisted_bools = 0;
    uint32_t hoisted_sr0 = 0;
    uint32_t hoisted_sr1 = 0;
    uint32_t hoisted_vp = 0;
    uint32_t hoisted_al = 0;
    std::array<uint32_t, 32> hoisted_block_ref{};
    std::vector<uint32_t> hoisted_tex_slots;

    FnBuilder(SpvBuilder &mod, uint32_t ret, const std::vector<uint32_t> &param_types, const char *fn_name = nullptr)
        : m(mod), ret_type(ret), fn_type(mod.t_fn(ret, param_types)) {
        fn_id = m.fresh();
        if (fn_name) m.name(fn_id, fn_name);
        for (uint32_t pt : param_types) {
            uint32_t pid = m.fresh();
            params.push_back(pid);
            (void)pt;
        }
        entry_lbl = m.fresh();
    }

    uint32_t local_var(uint32_t pointee_type, uint32_t init_val = 0) {
        uint32_t pt = m.t_ptr(spv::StorageClass::Function, pointee_type);
        uint32_t id = m.fresh();
        SpvBuilder::emit(locals, spv::Op::OpVariable, pt, id, static_cast<uint32_t>(spv::StorageClass::Function));
        if (init_val) SpvBuilder::emit(body, spv::Op::OpStore, id, init_val);
        return id;
    }

    template <typename... Args>
    void op(spv::Op opcode, Args... args) {
        if (terminated) return;
        SpvBuilder::emit(body, opcode, args...);
    }

    template <typename... Args>
    uint32_t res(uint32_t type, spv::Op opcode, Args... args) {
        uint32_t id = m.fresh();
        if (!terminated) SpvBuilder::emit(body, opcode, type, id, args...);
        return id;
    }

    uint32_t res_vec(uint32_t type, spv::Op opcode, const std::vector<uint32_t> &args) {
        uint32_t id = m.fresh();
        if (!terminated) {
            std::vector<uint32_t> ops{type, id};
            ops.insert(ops.end(), args.begin(), args.end());
            SpvBuilder::emit_vec(body, opcode, ops);
        }
        return id;
    }

    template <typename... Args>
    uint32_t glsl(uint32_t type, GLSLstd450 inst, Args... args) {
        uint32_t id = m.fresh();
        if (!terminated) SpvBuilder::emit(body, spv::Op::OpExtInst, type, id, m.glsl_ext_id, static_cast<uint32_t>(inst), args...);
        return id;
    }

    uint32_t load(uint32_t type, uint32_t ptr) { return res(type, spv::Op::OpLoad, ptr); }
    uint32_t load_psb(uint32_t type, uint32_t ptr, uint32_t align) {
        return res(type, spv::Op::OpLoad, ptr, static_cast<uint32_t>(spv::MemoryAccessMask::Aligned), align);
    }
    void store(uint32_t ptr, uint32_t val) { op(spv::Op::OpStore, ptr, val); }
    void store_psb(uint32_t ptr, uint32_t val, uint32_t align) {
        op(spv::Op::OpStore, ptr, val, static_cast<uint32_t>(spv::MemoryAccessMask::Aligned), align);
    }

    template <typename... Args>
    uint32_t ac(uint32_t ptr_type, uint32_t base, Args... indices) {
        return res(ptr_type, spv::Op::OpAccessChain, base, indices...);
    }

    void label(uint32_t lbl) {
        SpvBuilder::emit(body, spv::Op::OpLabel, lbl);
        terminated = false;
        bb_const_vec_cache.clear();
        bb_block_ref_cache.clear();
        bb_tex_slots_cache.clear();
        bb_alu_ref = 0;
    }

    void branch(uint32_t target) {
        if (!terminated) {
            SpvBuilder::emit(body, spv::Op::OpBranch, target);
            terminated = true;
        }
    }

    void branch_cond(uint32_t cond, uint32_t t_lbl, uint32_t f_lbl) {
        if (!terminated) {
            SpvBuilder::emit(body, spv::Op::OpBranchConditional, cond, t_lbl, f_lbl);
            terminated = true;
        }
    }

    void sel_merge(uint32_t merge_lbl) { op(spv::Op::OpSelectionMerge, merge_lbl, static_cast<uint32_t>(spv::SelectionControlMask::MaskNone)); }
    void loop_merge(uint32_t merge_lbl, uint32_t cont_lbl) { op(spv::Op::OpLoopMerge, merge_lbl, cont_lbl, static_cast<uint32_t>(spv::LoopControlMask::MaskNone)); }
    void if_cond(uint32_t cond, uint32_t merge_lbl, uint32_t t_lbl, uint32_t f_lbl) {
        if (!terminated) {
            sel_merge(merge_lbl);
            branch_cond(cond, t_lbl, f_lbl);
        }
    }

    void ret() {
        if (!terminated) {
            SpvBuilder::emit(body, spv::Op::OpReturn);
            terminated = true;
        }
    }
    void ret_val(uint32_t v) {
        if (!terminated) {
            SpvBuilder::emit(body, spv::Op::OpReturnValue, v);
            terminated = true;
        }
    }
    void kill() {
        if (!terminated) {
            SpvBuilder::emit(body, spv::Op::OpKill);
            terminated = true;
        }
    }
    void demote() {
        if (!terminated) {
            SpvBuilder::emit(body, spv::Op::OpDemoteToHelperInvocation);
        }
    }

    void finish(const std::vector<uint32_t> &param_types) {
        SpvBuilder::emit(m.functions, spv::Op::OpFunction, ret_type, fn_id,
                         static_cast<uint32_t>(spv::FunctionControlMask::MaskNone), fn_type);
        for (size_t i = 0; i < params.size(); ++i) {
            SpvBuilder::emit(m.functions, spv::Op::OpFunctionParameter, param_types[i], params[i]);
        }
        SpvBuilder::emit(m.functions, spv::Op::OpLabel, entry_lbl);
        m.functions.insert(m.functions.end(), locals.begin(), locals.end());
        m.functions.insert(m.functions.end(), body.begin(), body.end());
        if (!terminated) SpvBuilder::emit(m.functions, ret_type == m.t_void() ? spv::Op::OpReturn : spv::Op::OpUnreachable);
        SpvBuilder::emit(m.functions, spv::Op::OpFunctionEnd);
    }
};

struct DirectSpvTranslator {
    const StageSourceSnapshot &snap;
    const abi::VsReflection *vs_ref = nullptr;
    const abi::PsReflection *ps_ref = nullptr;
    const StreamCaptureKernel *cs_ref = nullptr;
    bool is_vs = false;
    bool is_ps = false;
    bool is_cs = false;

    SpvBuilder m;

    // ABI structs and pointers.
    uint32_t t_push = 0, v_push = 0;
    uint32_t t_stage_data = 0, ptr_psb_stage_data = 0;
    uint32_t t_vec4_span = 0, ptr_psb_vec4_span = 0;
    uint32_t t_word_span = 0, ptr_psb_word_span = 0;
    uint32_t t_word_out_span = 0, ptr_psb_word_out_span = 0;
    uint32_t t_block_ref = 0, t_block_ref_span = 0, ptr_psb_block_ref_span = 0;
    uint32_t t_tex_rec = 0, t_tex_rec_span = 0, ptr_psb_tex_rec_span = 0;
    uint32_t t_fetch_rec = 0, t_fetch_rec_span = 0, ptr_psb_fetch_rec_span = 0;
    uint32_t t_sc_job = 0, ptr_psb_sc_job = 0;

    // Global state variables (Private / BuiltIn / IO / SpecConst).
    uint32_t v_R = 0, v_PV = 0, v_PS = 0, v_gradH = 0, v_gradV = 0;
    std::array<uint32_t, 16> v_cube_indices{};
    std::array<uint32_t, 128> v_R_elem{};
    uint32_t v_AR = 0, v_aL = 0, v_act = 0, v_pred = 0, v_stk = 0, v_sp = 0, v_loop_steps = 0;
    uint32_t v_point_extent = 0;
    std::array<uint32_t, 2> v_clip_export{};
    uint32_t v_exported_pos = 0, v_cur_vert_idx = 0, v_killed = 0, v_emitted = 0;
    uint32_t v_gl_VertexIndex = 0, v_gl_InstanceIndex = 0, v_gl_PerVertex = 0;
    std::array<uint32_t, 2> v_clip_varying{};
    uint32_t v_gl_FragCoord = 0, v_gl_FrontFacing = 0, v_gl_FragDepth = 0, v_gl_HelperInvocation = 0, v_gl_GlobalInvocationID = 0;
    uint32_t c_spec_z_remap = 0, c_spec_z_clamp = 0, c_spec_alpha_test = 0, c_spec_soft_border = 0;
    std::array<uint32_t, 32> v_param{};
    std::array<uint32_t, 32> v_varying{};
    std::map<uint32_t, uint32_t> v_in_loc;
    std::array<uint32_t, 8> v_color{};
    std::array<uint32_t, 8> v_out_color{};

    // Bindless arrays.
    std::array<uint32_t, 21> t_img_arr{};
    std::array<uint32_t, 21> v_img_arr{};
    uint32_t t_sampler = 0, v_samplers = 0, v_shadow_samplers = 0;

    // Helper function IDs (created on demand).
    uint32_t fn_read_alu = 0, fn_read_alu_from = 0, fn_read_block = 0, fn_read_loop = 0, fn_read_loop_from = 0, fn_read_bools = 0;
    uint32_t fn_read_alu_ref = 0, fn_read_block_ref = 0, fn_read_block_ref_from = 0, fn_read_vec4_ref = 0;
    uint32_t fn_read_tex_rec = 0, fn_read_tex_slots = 0, fn_read_tex_border = 0, fn_map_comp = 0, fn_cube_addr = 0, fn_cube_dir = 0;
    uint32_t fn_border_idx = 0, fn_border_gather = 0, fn_compare_lvl = 0;
    // Per image array: 0 float, 1 signed and 2 unsigned 2D views.
    std::array<uint32_t, 3> fn_border_tap{}, fn_border_lvl{};
    uint32_t fn_convert_fetch_lane = 0, fn_pull_attr = 0, fn_decode_small_float = 0, fn_fetch_lane = 0;
    uint32_t v_fetch_descs = 0;
    uint32_t fn_quad_active = 0, fn_alpha_passes = 0, fn_stream_word = 0;
    uint32_t fn_fetch_attrs = 0, fn_run_vertex = 0;
    uint32_t fn_latte_product = 0, fn_latte_add = 0, fn_latte_round = 0, fn_latte_muladd = 0, fn_latte_dot = 0;
    uint32_t t_mul_s_id = 0, t_mul_u_id = 0;

    uint32_t get_t_mul_s() {
        if (!t_mul_s_id) t_mul_s_id = m.t_struct({m.t_i32(), m.t_i32()});
        return t_mul_s_id;
    }
    uint32_t get_t_mul_u() {
        if (!t_mul_u_id) t_mul_u_id = m.t_struct({m.t_u32(), m.t_u32()});
        return t_mul_u_id;
    }

    // R700 decode state.
    uint32_t push_stage_member = 0;
    uint32_t working_regs = 1;
    uint32_t stack_depth = 16;
    uint32_t attribute_count = 0;
    uint32_t kcache_bank[2]{}, kcache_addr[2]{}, kcache_mode[2]{};
    uint32_t index_mode = 0;
    uint32_t vk_image_array_mask = 0;
    uint32_t cube_index_mask = 0;
    bool vk_uses_plain_sampler = false;
    bool vk_uses_shadow_sampler = false;
    bool uses_alu_constants = false;
    bool uses_blocks = false;
    bool uses_ring_read = false;
    bool uses_flow_constants = false;
    bool uses_cube_addr = false;
    bool uses_cube_dir = false;
    struct CubeTag {
        uint32_t id = 0;
        // 0=none, 1=sc(ch0), 2=tc(ch1), 3=ma2(ch2), 4=face(ch3), 5=inv_abs_ma2, 6=norm_tc, 7=norm_sc
        uint8_t kind = 0;
    };
    std::array<std::array<CubeTag, 4>, 128> cube_reg_tags{};
    std::array<CubeTag, 4> cube_pv_tags{};
    CubeTag cube_ps_tag{};
    std::vector<uint32_t> cube_dirs;

    void clear_cube_tags() {
        cube_reg_tags = {};
        cube_pv_tags = {};
        cube_ps_tag = {};
    }

    CubeTag read_cube_tag(uint32_t sel, bool rel, uint32_t ch) const {
        if (rel) return {};
        if (sel < 128u && ch < 4u) return cube_reg_tags[sel][ch];
        if (sel == 254u && ch < 4u) return cube_pv_tags[ch];
        if (sel == 255u) return cube_ps_tag;
        return {};
    }

    static bool is_lit_1_5(uint32_t sel, bool rel, uint32_t ch, bool neg, bool absv, const uint32_t *literals) {
        return !rel && !neg && !absv && sel == 253u && literals[ch] == 0x3FC00000u;
    }
    bool uses_border = false;
    bool omit_soft_border = false;
    bool minor_axis = false;
    abi::TextureBinding texture_binding = abi::TextureBinding::Records;
    abi::RegisterBinding register_binding = abi::RegisterBinding::Checked;
    uint32_t inline_block_mask = 0;
    bool fast_math = false;
    bool exact_muladd = false;
    bool float_controls2 = false;
    bool quad_derivatives = false;
    std::span<const abi::FetchLayout> fetch_formats;
    bool uses_quad_active = false;
    bool uses_killed = false;
    bool uses_frag_depth = false;
    bool uses_ar = false;
    bool uses_deriv = false;
    bool uses_coarse_gradient = false;
    bool uses_image_query = false;
    bool uses_grad = false;
    bool uses_pred_or_exec = false;
    bool uses_bool_const = false;
    bool uses_loop_const = false;
    bool uses_relative_R = false;
    bool dispatched = false;
    bool defers_kill = false;
    bool use_demote = false;
    uint32_t clip_distances = 0;
    bool fragment_clip = false;
    uint32_t static_block_mask = 0;
    uint32_t r0_read_ch_mask = 0;
    uint64_t r_used_mask[2] = {0, 0};
    uint32_t params_written_mask = 0;
    uint32_t colors_written_mask = 0;
    uint32_t streams_written_mask = 0;
    std::string error;

    struct TextureCallSite {
        uint32_t rec_idx = 0;
        abi::ViewClass vc{};
        bool compare = false;
    };
    std::vector<TextureCallSite> tex_sites;

    explicit DirectSpvTranslator(const StageSourceSnapshot &s, const abi::VsReflection *v,
                                 const abi::PsReflection *p, const StreamCaptureKernel *c,
                                 bool allow_demote = false)
        : snap(s), vs_ref(v), ps_ref(p), cs_ref(c), is_vs(v != nullptr), is_ps(p != nullptr), is_cs(c != nullptr),
          use_demote(allow_demote && p != nullptr) {
        push_stage_member = is_vs ? 0u : is_ps ? 1u : 2u;
    }

    void enable_demote() {
        m.cap(spv::Capability::DemoteToHelperInvocation);
        m.exts.insert("SPV_EXT_demote_to_helper_invocation");
    }

    uint32_t word(uint32_t index) const {
        if (index * 4 + 4 > snap.code.size()) return 0;
        uint32_t value = 0;
        std::memcpy(&value, snap.code.data() + index * 4, 4);
        return value;
    }

    abi::ViewClass resolve_view_class(uint32_t unit, bool compare) const {
        if (unit >= abi::kMaxTextureUnits) return {};
        if (snap.has_texture_classes) {
            abi::ViewClass vc = snap.texture_classes[unit];
            if (compare) {
                vc.aspect = abi::ViewAspect::Depth;
                vc.numeric = abi::NumericClass::Float;
            }
            return vc;
        }
        uint32_t dim = snap.has_sampler_dims ? snap.sampler_dims[unit] : kSampler2D;
        abi::ViewClass vc{};
        switch (dim) {
        case kSampler2DArray: vc.dim = abi::ViewDim::D2Array; break;
        case kSamplerCube: vc.dim = abi::ViewDim::Cube; break;
        case kSamplerCubeArray: vc.dim = abi::ViewDim::CubeArray; break;
        case kSampler3D: vc.dim = abi::ViewDim::D3; break;
        case kSampler2DMSAA:
        case kSampler2DMSAARead:
            vc.dim = abi::ViewDim::D2;
            vc.msaa = true;
            break;
        case kSampler2DArrayMSAA:
            vc.dim = abi::ViewDim::D2Array;
            vc.msaa = true;
            break;
        default: vc.dim = abi::ViewDim::D2; break;
        }
        vc.numeric = abi::NumericClass::Float;
        vc.aspect = compare ? abi::ViewAspect::Depth : abi::ViewAspect::Color;
        return vc;
    }

    static unsigned vk_image_array_bit(const abi::ViewClass &vc) {
        unsigned base = 0;
        switch (vc.dim) {
        case abi::ViewDim::D2: base = vc.msaa ? 12 : 0; break;
        case abi::ViewDim::D2Array: base = vc.msaa ? 15 : 3; break;
        case abi::ViewDim::Cube: base = 6; break;
        case abi::ViewDim::CubeArray: base = 18; break;
        case abi::ViewDim::D3: base = 9; break;
        }
        return base + static_cast<unsigned>(vc.numeric);
    }

    uint32_t find_tex_rec_idx(uint32_t unit, uint32_t sampler_unit, const abi::ViewClass &vc, bool compare, uint32_t op, uint32_t w1) const {
        const auto &vec = is_vs ? vs_ref->textures : is_ps ? ps_ref->textures : cs_ref->recipe.textures;
        for (const auto &t : vec) {
            if (t.texture_unit == unit && t.sampler_unit == sampler_unit &&
                t.view_class == vc && t.comparison == compare && t.gather == (op == 0x0F) &&
                t.texel_axes == detail::texel_axes(vc, op, w1) && t.explicit_volume_lod == detail::explicit_volume_lod(vc, op))
                return t.record_index;
        }
        return 0;
    }

    static bool is_scalar_only(uint32_t op) { return op >= 0x61 && op <= 0x79 && (op < 0x70 || op > 0x72); }
    // Unary float ops read a zero or subnormal input as a signed zero and give at_zero for it, with its sign
    // when keep_sign. They pass NaN inputs unchanged, give 0xFFC00000 for invalid inputs (negative ones or
    // infinities) and flush subnormal results to a signed zero, with the input's sign when keep_sign (except
    // SIN). Vulkan leaves most of these cases undefined.
    enum class Invalid : uint8_t { None, Negative, Infinite };
    struct UnarySpecial { uint32_t at_zero = 0; bool keep_sign = false; Invalid invalid = Invalid::None; };
    static bool unary_special(uint32_t op, UnarySpecial &s) {
        switch (op) {
        case 0x10: s = {0, false, Invalid::Infinite}; return true;            // FRACT
        case 0x11: case 0x12: case 0x13: case 0x14: s = {0, true}; return true; // TRUNC, CEIL, RNDNE, FLOOR
        case 0x61: s = {0x3F800000u}; return true;                              // EXP_IEEE
        case 0x62: s = {0xFF7FFFFFu, false, Invalid::Negative}; return true;  // LOG_CLAMPED
        case 0x63: s = {0xFF800000u, false, Invalid::Negative}; return true;  // LOG_IEEE
        case 0x64: s = {0x7F7FFFFFu, true}; return true;                        // RECIP_CLAMPED
        case 0x65: s = {0, true}; return true;                                  // RECIP_FF
        case 0x66: s = {0x7F800000u, true}; return true;                        // RECIP_IEEE
        case 0x67: s = {0x7F7FFFFFu, true, Invalid::Negative}; return true;   // RECIPSQRT_CLAMPED
        case 0x68: s = {0, true, Invalid::Negative}; return true;             // RECIPSQRT_FF
        case 0x69: s = {0x7F800000u, true, Invalid::Negative}; return true;   // RECIPSQRT_IEEE
        case 0x6A: s = {0, true, Invalid::Negative}; return true;             // SQRT_IEEE
        case 0x6E: s = {0, true, Invalid::Infinite}; return true;             // SIN
        case 0x6F: s = {0x3F800000u, false, Invalid::Infinite}; return true;  // COS
        default: return false;
        }
    }
    uint32_t apply_unary_special(FnBuilder &fn, uint32_t op, uint32_t x, uint32_t result, const UnarySpecial &s) {
        uint32_t f32 = m.t_f32(), u32 = m.t_u32(), b_t = m.t_bool();
        auto bits_and = [&](uint32_t v, uint32_t mask) { return fn.res(u32, spv::Op::OpBitwiseAnd, v, m.c_u32(mask)); };
        auto zero_exponent = [&](uint32_t v) { return fn.res(b_t, spv::Op::OpIEqual, bits_and(v, 0x7F800000u), m.c_u32(0u)); };
        uint32_t in = fn.res(u32, spv::Op::OpBitcast, x), out = fn.res(u32, spv::Op::OpBitcast, result);
        uint32_t sign = bits_and(in, 0x80000000u), magnitude = bits_and(in, 0x7FFFFFFFu);
        uint32_t zero_sign = s.keep_sign && op != 0x6E ? sign : bits_and(out, 0x80000000u);
        out = fn.res(u32, spv::Op::OpSelect, zero_exponent(out), zero_sign, out);
        uint32_t at_zero = s.keep_sign ? fn.res(u32, spv::Op::OpBitwiseOr, sign, m.c_u32(s.at_zero)) : m.c_u32(s.at_zero);
        out = fn.res(u32, spv::Op::OpSelect, fn.res(b_t, spv::Op::OpULessThan, magnitude, m.c_u32(0x00800000u)), at_zero, out);
        if (s.invalid != Invalid::None) {
            uint32_t invalid = s.invalid == Invalid::Negative
                ? fn.res(b_t, spv::Op::OpUGreaterThan, in, m.c_u32(0x807FFFFFu))
                : fn.res(b_t, spv::Op::OpIEqual, magnitude, m.c_u32(0x7F800000u));
            out = fn.res(u32, spv::Op::OpSelect, invalid, m.c_u32(0xFFC00000u), out);
        }
        uint32_t nan = fn.res(b_t, spv::Op::OpUGreaterThan, magnitude, m.c_u32(0x7F800000u));
        return fn.res(f32, spv::Op::OpBitcast, fn.res(u32, spv::Op::OpSelect, nan, in, out));
    }
    // OP2 operations with integer results, which the console leaves unchanged by OMOD and CLAMP.
    static bool int_result_op(uint32_t op) {
        return (op >= 0x0C && op <= 0x0F) || op == 0x15 || op == 0x16 || op == 0x18 || (op >= 0x30 && op <= 0x3F) ||
               op == 0x60 || op == 0x6B || (op >= 0x70 && op <= 0x79);
    }
    bool whole_quad(uint32_t w) const { return snap.register_draw && !snap.is_vertex && (w & (1u << 30)); }
    bool use_ring_fetch() const { return snap.ring_stage == RingStage::Geometry || snap.ring_stage == RingStage::Copy; }

    // Pre-scan capabilities/helper usage so we declare all needed types, globals, and helper functions cleanly.
    void prescan() {
        const auto &caps = is_vs ? vs_ref->caps : is_ps ? ps_ref->caps : cs_ref->caps;
        working_regs = std::max(1u, caps.working_registers);
        uses_alu_constants = caps.uses_alu_constants;
        uses_blocks = (caps.block_mask & ~inline_block_mask) != 0;
        uses_ring_read = caps.uses_ring_read;
        uses_flow_constants = caps.uses_flow_constants;
        uses_frag_depth = caps.uses_frag_depth;
        defers_kill = caps.uses_discard && !snap.is_vertex && snap.register_draw && !use_demote;
        auto mark_r = [&](uint32_t r) {
            if (r < 128u) r_used_mask[r >> 6] |= (1ull << (r & 63u));
        };
        if (is_vs) {
            attribute_count = static_cast<uint32_t>(vs_ref->attribute_semantics.size());
            for (const auto &v : vs_ref->varyings) params_written_mask |= (1u << v.param);
            for (uint32_t n = 0; n < attribute_count; ++n) mark_r(n + 1u);
            if (snap.ring_stage == RingStage::Copy) mark_r(0u);
        } else if (is_cs) {
            attribute_count = static_cast<uint32_t>(cs_ref->attribute_semantics.size());
            uses_relative_R = true;
            uses_pred_or_exec = true;
        } else if (is_ps) {
            for (const auto &o : ps_ref->outputs) colors_written_mask |= (1u << o.guest_cb_slot);
            uint32_t input_count = std::min<uint32_t>(snap.regs[4], abi::kMaxAttributes);
            for (uint32_t n = 0; n < input_count; ++n) mark_r(n);
            if (ps_ref->caps.uses_frag_coord) mark_r((snap.regs[2] >> 10) & 31u);
            if (ps_ref->caps.uses_front_face) mark_r((snap.regs[3] >> 12) & 31u);
        }
        if (snap.rectangle) uses_pred_or_exec = true;
        if (uses_ring_read) static_block_mask |= (1u << 15u);
        const auto &texs = is_vs ? vs_ref->textures : is_ps ? ps_ref->textures : cs_ref->recipe.textures;
        for (const auto &t : texs) {
            vk_image_array_mask |= 1u << vk_image_array_bit(t.view_class);
            if (t.view_class.dim == abi::ViewDim::CubeArray) cube_index_mask |= 1u << t.texture_unit;
            if (!t.samplerless()) {
                if (t.comparison) vk_uses_shadow_sampler = true;
                else vk_uses_plain_sampler = true;
            }
        }
        if (!omit_soft_border && (vk_image_array_mask & 7u)) uses_border = true;
        dispatched = snap.dispatched || (snap.register_draw && shader_needs_dispatch(snap.code));
        // Scan reachable CF to determine dispatched fallback & helper flags (cube, deriv, quad_active, killed, image_query).
        if (!dispatched && snap.register_draw) {
            // Mirror straight_line fallback condition using dry check.
            struct Jump { uint32_t target; };
            struct Loop { uint32_t first, end; bool explicit_break; };
            std::vector<Jump> jumps;
            std::vector<Loop> loops;
            for (uint32_t pc = 0; pc * 8 < snap.code.size(); ++pc) {
                while (!jumps.empty() && jumps.back().target == pc) jumps.pop_back();
                uint32_t w0 = word(pc * 2), w1 = word(pc * 2 + 1);
                if ((w1 >> 29) & 1) {
                    uint32_t aop = (w1 >> 26) & 15u;
                    if (!loops.empty() && aop == 14u) loops.back().explicit_break = true;
                    continue;
                }
                uint32_t op = (w1 >> 23) & 0x7F;
                bool end = (w1 >> 21) & 1;
                if (!((w1 >> 28) & 1)) {
                    if ((op == 0x0A || op == 0x0D) && !jumps.empty() && w0 > jumps.back().target) {
                        uint32_t pop = w1 & 7;
                        share_branch_pops(snap.code, jumps.back().target, w0, pop);
                    }
                    if (op == 4 || op == 6 || op == 7) {
                        if (w0 <= pc + 1 || w0 > snap.code.size() / 8 ||
                            ((word(2 * (w0 - 1) + 1) >> 23) & 127) != 5 || word(2 * (w0 - 1)) != pc + 1 ||
                            (!loops.empty() && w0 > loops.back().end) || (!jumps.empty() && w0 > jumps.back().target)) {
                            dispatched = true;
                            break;
                        }
                        loops.push_back({pc + 1, w0 - 1, op != 6});
                    } else if (op == 5) {
                        if (loops.empty() || loops.back().end != pc || loops.back().first != w0 ||
                            (!((w1 >> 8) & 3u) && !loops.back().explicit_break)) {
                            dispatched = true;
                            break;
                        }
                        loops.pop_back();
                    } else if (op == 8 || op == 9) {
                        if (loops.empty() || w0 != loops.back().end) { dispatched = true; break; }
                        if (op == 9) loops.back().explicit_break = true;
                    } else if (op == 0x0A) {
                        if (!(w0 > pc && w0 < snap.code.size() / 8 && (jumps.empty() || w0 <= jumps.back().target) &&
                              (loops.empty() || w0 <= loops.back().end))) {
                            dispatched = true;
                            break;
                        }
                        jumps.push_back({w0});
                    } else if (op == 0x0D) {
                        if (w0 <= pc || w0 >= snap.code.size() / 8 || (!jumps.empty() && w0 > jumps.back().target) ||
                            (!loops.empty() && w0 > loops.back().end)) {
                            dispatched = true;
                            break;
                        }
                        jumps.push_back({w0});
                    }
                }
                if (end) {
                    if (!jumps.empty() || !loops.empty()) dispatched = true;
                    break;
                }
            }
        }
        stack_depth = dispatched ? 256u : 16u;
        if (dispatched) uses_pred_or_exec = true;

        // Scan reachable clauses for fine-grained capabilities/helpers.
        std::set<unsigned> todo{0}, visited;
        while (!todo.empty()) {
            unsigned pc = *todo.begin();
            todo.erase(todo.begin());
            if (!visited.insert(pc).second || pc >= snap.code.size() / 8) continue;
            uint32_t lo = word(pc * 2), hi = word(pc * 2 + 1);
            bool alu = (hi & (1u << 29)) != 0;
            bool end = !alu && ((hi & (1u << 21)) != 0);
            unsigned op = (hi >> 23) & 127u;
            if (!end && (alu || op != 0x14)) todo.insert(pc + 1);
            if (whole_quad(hi)) { uses_quad_active = true; uses_deriv = true; uses_pred_or_exec = true; }
            if (!alu && snap.register_draw && !snap.is_vertex && (hi & (1u << 22))) {
                if (!use_demote) uses_killed = true;
                uses_pred_or_exec = true;
            }
            if (alu) {
                uint32_t cf_aop = (hi >> 26) & 15u;
                if (cf_aop == 9u || cf_aop == 10u || cf_aop == 11u || cf_aop == 13u || cf_aop == 14u || cf_aop == 15u)
                    uses_pred_or_exec = true;
                uint32_t kb[2] = {(lo >> 22) & 15u, (lo >> 26) & 15u};
                uint32_t km[2] = {lo >> 30, hi & 3u};
                uint32_t addr = lo & 0x3FFFFFu, count = ((hi >> 18) & 0x7Fu) + 1u;
                if ((uint64_t(addr) + count) * 8 <= snap.code.size()) {
                    for (uint32_t slot = 0; slot < count;) {
                        uint32_t len = 0, lit = 0;
                        for (;; ++len) {
                            if (slot + len >= count) break;
                            uint32_t v0 = word((addr + slot + len) * 2), v1 = word((addr + slot + len) * 2 + 1);
                            bool three = ((v1 >> 15) & 7u) != 0;
                            auto note = [&](uint32_t sel, uint32_t ch) { if (sel == 253) lit = std::max(lit, ch + 1); };
                            note(v0 & 0x1FFu, (v0 >> 10) & 3u);
                            note((v0 >> 13) & 0x1FFu, (v0 >> 23) & 3u);
                            if (three) note(v1 & 0x1FFu, (v1 >> 10) & 3u);
                            if (v0 >> 31) break;
                        }
                        if (slot + len >= count) break;
                        ++len;
                        auto note_src = [&](uint32_t sel, bool rel, uint32_t ch) {
                            if (rel) uses_ar = true;
                            if (sel < 128u) {
                                if (rel) uses_relative_R = true;
                                else {
                                    mark_r(sel);
                                    if (sel == 0u) r0_read_ch_mask |= (1u << ch);
                                }
                            } else if (sel < 192u) {
                                uint32_t set = (sel - 128u) / 32u;
                                static_block_mask |= (1u << kb[set]);
                                if (snap.register_draw && (rel || km[set] == 3u)) uses_pred_or_exec = true;
                            }
                        };
                        for (uint32_t n = 0; n < len; ++n) {
                            uint32_t v0 = word((addr + slot + n) * 2), v1 = word((addr + slot + n) * 2 + 1);
                            bool three = ((v1 >> 15) & 7u) != 0;
                            if (snap.register_draw && ((v0 >> 29) & 3u)) uses_pred_or_exec = true;
                            note_src(v0 & 0x1FFu, (v0 & (1u << 9)) != 0, (v0 >> 10) & 3u);
                            note_src((v0 >> 13) & 0x1FFu, (v0 & (1u << 22)) != 0, (v0 >> 23) & 3u);
                            if (three) note_src(v1 & 0x1FFu, (v1 & (1u << 9)) != 0, (v1 >> 10) & 3u);
                            bool wr = three || ((v1 >> 4) & 1u);
                            bool rel_dst = (v1 & (1u << 28)) != 0;
                            if (rel_dst) { uses_ar = true; if (wr) uses_relative_R = true; }
                            else if (wr) mark_r((v1 >> 21) & 0x7Fu);
                            if (!three) {
                                uint32_t aop = (v1 >> 7) & 0x7FFu;
                                if (aop == 0x52) uses_cube_addr = true;
                                else if (aop == 0x15 || aop == 0x16 || aop == 0x18 || aop == 0x60) uses_ar = true;
                                else if ((aop >= 0x1E && aop <= 0x23) || (aop >= 0x42 && aop <= 0x45) ||
                                         detail::predicate_stack(aop)) uses_pred_or_exec = true;
                                else if (detail::alu_kill(aop)) {
                                    if (snap.register_draw && !snap.is_vertex && !use_demote) uses_killed = true;
                                }
                            }
                        }
                        slot += len + (lit + 1) / 2;
                    }
                }
            } else if ((hi >> 28) & 1) {
                if (op == 0x27 || op == 0x28) {
                    uint32_t reg = (lo >> 15) & 0x7Fu;
                    uint32_t burst = ((hi >> 17) & 15u) + 1u;
                    for (uint32_t n = 0; n < burst; ++n) {
                        mark_r(reg + n);
                        if (reg + n == 0u) {
                            for (uint32_t k = 0; k < 4; ++k) {
                                uint32_t sel = (hi >> (3u * k)) & 7u;
                                if (sel < 4u) r0_read_ch_mask |= (1u << sel);
                            }
                        }
                    }
                } else if (op == 0x20 || op == 0x21 || op == 0x22 || op == 0x23 || op == 0x26) {
                    unsigned slot = (op == 0x26) ? 0u : (op - 0x20u);
                    streams_written_mask |= (1u << slot);
                }
            } else {
                if (((hi >> 8) & 3u) >= 2u) uses_bool_const = true;
                if (op == 4 || op == 7) uses_loop_const = true;
                if (op >= 4 && op <= 0x12) uses_pred_or_exec = true;
                if (op >= 4 && op <= 0x12 && op != 5 && op != 0x0E) {
                    if (dispatched || op == 0x0A || op == 0x0B || op == 0x0C || op == 0x0D ||
                        op == 0x0F || op == 0x10 || op == 0x11 || op == 0x12 || op == 8 || op == 9)
                        todo.insert(lo);
                }
                if (op == 0x15 || op == 0x16 || op == 0x17) streams_written_mask |= 2u;
                if (op == 0x18 && !snap.is_vertex && !use_demote) uses_killed = true;
                if (op == 1 || op == 2 || op == 3) {
                    uint32_t cnt = (((hi >> 10) & 7u) | (snap.register_draw ? ((hi >> 16) & 8u) : 0u)) + 1u;
                    if (uint64_t(lo) * 8 + uint64_t(cnt) * 16 <= snap.code.size()) {
                        for (uint32_t n = 0; n < cnt; ++n) {
                            uint32_t w0 = word((lo + n * 2) * 2), w1 = word((lo + n * 2) * 2 + 1), w2 = word((lo + n * 2) * 2 + 2);
                            uint32_t top = w0 & 31u, unit = (w0 >> 8) & 0xFFu;
                            uint32_t src = (w0 >> 16) & 0x7Fu, dst = w1 & 0x7Fu;
                            if ((op == 2 || op == 3) && !use_ring_fetch()) {
                                mark_r(src);
                                mark_r(dst);
                                if (src == 0) r0_read_ch_mask |= 1u << ((w0 >> 24) & 3);
                                continue;
                            }
                            if (snap.register_draw && !snap.is_vertex && detail::tex_zero_result(top, w0, w1)) {
                                mark_r(dst);
                                if (top != 0x0E) continue;
                            }
                            if (top == 0x0E) {
                                if (snap.is_vertex && unit >= 160 && unit < 176) unit -= 160;
                                if (unit < abi::kMaxTextureUnits) cube_index_mask |= 1u << unit;
                                uint32_t select = (w2 >> 20) & 7u;
                                if (select < 4) {
                                    mark_r(src);
                                    if (src == 0u) r0_read_ch_mask |= 1u << select;
                                }
                                continue;
                            }
                            mark_r(src);
                            mark_r(dst);
                            if (top == 0 && unit == 159 && (snap.ring_stage == RingStage::Copy || snap.ring_stage == RingStage::Geometry)) {
                                uses_ring_read = true;
                                static_block_mask |= (1u << 15u);
                                if (src == 0u) r0_read_ch_mask |= (1u << ((w0 >> 24) & 3u));
                                continue;
                            }
                            if (top == 0 && ((w0 >> 5) & 3u) == 2 && unit >= 128 && unit < 144) {
                                uses_blocks = true;
                                uint32_t block = unit - 128u + (snap.register_draw ? 16u : 0u);
                                static_block_mask |= (1u << block);
                                if (src == 0u) r0_read_ch_mask |= (1u << ((w0 >> 24) & 3u));
                                continue;
                            }
                            if (src == 0u) {
                                for (uint32_t k = 0; k < 4; ++k) {
                                    uint32_t sel = (w2 >> (20u + 3u * k)) & 7u;
                                    if (sel < 4u) r0_read_ch_mask |= (1u << sel);
                                }
                            }
                            if (snap.is_vertex && unit >= 160 && unit < 176) unit -= 160;
                            bool get_g = top == 7 || top == 8, set_g = top == 11 || top == 12;
                            if (get_g) uses_coarse_gradient = true;
                            if (snap.register_draw && (get_g || set_g)) {
                                uses_grad = true;
                                if (get_g) uses_deriv = true;
                                continue;
                            }
                            if (detail::tex_gradients(top)) uses_grad = true;
                            if (unit >= abi::kMaxTextureUnits) continue;
                            bool load = top == 0x03, query = detail::tex_size_query(top);
                            bool cmp = top >= 0x18 && top <= 0x1F;
                            abi::ViewClass vc = resolve_view_class(unit, cmp).instruction_view(top);
                            if (top == 0x06 && !snap.is_vertex && vc.gradient_lod()) {
                                uses_deriv = true;
                                if (vc.is_cube()) uses_coarse_gradient = true;
                            }
                            if (vc.dim == abi::ViewDim::D2 && vc.msaa && vc.aspect == abi::ViewAspect::Color && !load && !query)
                                vc.msaa = false;
                            if (vc.is_cube() && !query && !load) uses_cube_dir = true;
                            if (!omit_soft_border && snap.register_draw && vc.dim == abi::ViewDim::D2 && !vc.msaa && !load && !query && !cmp &&
                                top != 0x06) {
                                uses_border = true;
                            }
                            const bool half_texel_offset = snap.register_draw && !query && !load && !vc.is_cube() &&
                                                           (w2 & (vc.dim == abi::ViewDim::D3 ? 0x421u : 0x21u));
                            if (query || top == 0x06 || (!load && !((w1 >> 28) & 1) && !vc.is_cube()) || uses_border ||
                                half_texel_offset) {
                                uses_image_query = true;
                            }
                        }
                    }
                }
            }
        }
        if (uses_relative_R) r0_read_ch_mask = 0xFu;
        if (uses_border) uses_image_query = true;
        if (is_ps && !ps_ref->outputs.empty() && ps_ref->outputs[0].guest_cb_slot == 0) {
            // alpha_passes used whenever color0 is exported
        }
    }

    void setup_abi_and_globals() {
        m.cap(spv::Capability::Shader);
        m.cap(spv::Capability::PhysicalStorageBufferAddresses);
        if (uses_image_query) m.cap(spv::Capability::ImageQuery);
        if (vk_image_array_mask & (7u << 18)) m.cap(spv::Capability::SampledCubeArray);
        if (uses_deriv) m.cap(spv::Capability::DerivativeControl);
        if (vk_image_array_mask || vk_uses_plain_sampler || vk_uses_shadow_sampler)
            m.cap(spv::Capability::RuntimeDescriptorArray);
        if (is_ps && ps_ref->caps.uses_sample_shading) m.cap(spv::Capability::SampleRateShading);
        m.glsl_ext_id = m.fresh();

        m.exec_model = is_vs ? spv::ExecutionModel::Vertex
                     : is_ps ? spv::ExecutionModel::Fragment : spv::ExecutionModel::GLCompute;
        m.main_fn_id = m.fresh();
        m.name(m.main_fn_id, "main");
        if (is_ps) {
            m.exec_mode(spv::ExecutionMode::OriginUpperLeft);
            if (uses_frag_depth) m.exec_mode(spv::ExecutionMode::DepthReplacing);
        } else if (is_cs) {
            m.exec_mode(spv::ExecutionMode::LocalSize, 64u, 1u, 1u, 3);
        }

        if (is_vs) {
            c_spec_z_remap = m.fresh();
            SpvBuilder::emit(m.globals, spv::Op::OpSpecConstant, m.t_u32(), c_spec_z_remap, 0u);
            m.name(c_spec_z_remap, "kSpecZRemap");
            m.decorate(c_spec_z_remap, spv::Decoration::SpecId, abi::kSpecIdZRemap);

            c_spec_z_clamp = m.fresh();
            SpvBuilder::emit(m.globals, spv::Op::OpSpecConstant, m.t_u32(), c_spec_z_clamp, 0u);
            m.name(c_spec_z_clamp, "kSpecZClamp");
            m.decorate(c_spec_z_clamp, spv::Decoration::SpecId, abi::kSpecIdZClamp);
        }
        if (is_ps && (colors_written_mask & 1u)) {
            c_spec_alpha_test = m.fresh();
            SpvBuilder::emit(m.globals, spv::Op::OpSpecConstant, m.t_u32(), c_spec_alpha_test, 0u);
            m.name(c_spec_alpha_test, "kSpecAlphaTest");
            m.decorate(c_spec_alpha_test, spv::Decoration::SpecId, abi::kSpecIdAlphaTest);
        }
        if (uses_border) {
            c_spec_soft_border = m.fresh();
            SpvBuilder::emit(m.globals, spv::Op::OpSpecConstant, m.t_u32(), c_spec_soft_border, is_cs ? 1u : 0u);
            m.name(c_spec_soft_border, "kSpecSoftBorder");
            m.decorate(c_spec_soft_border, spv::Decoration::SpecId, abi::kSpecIdSoftBorder);
        }

        uint32_t u32 = m.t_u32(), i32 = m.t_i32(), uvec2 = m.t_v2u(), vec4 = m.t_v4f(), uvec4 = m.t_v4u();

        // PushConstants block (checked by verify_spirv_abi via OpName "Push").
        const bool expanded = register_binding == abi::RegisterBinding::Push;
        t_push = expanded ? m.t_struct({uvec2, uvec2, uvec2, uvec2, uvec2, u32, i32, u32, u32, uvec2, uvec2, uvec2})
                          : m.t_struct({uvec2, uvec2, uvec2, uvec2, uvec2, u32, i32, u32, u32, u32, u32});
        m.name(t_push, "Push");
        m.decorate(t_push, spv::Decoration::Block);
        const char *kPushNames[] = {
            "vertex_stage", "fragment_stage", "compute_stage", "fetch_records", "job_records",
            "fetch_record_count", "base_vertex", "start_instance", "reserved0", expanded ? "reserved" : "reserved1",
            expanded ? "vs_alu_constants" : "reserved2", "ps_alu_constants"
        };
        const uint32_t kPushOff[] = {0, 8, 16, 24, 32, 40, 44, 48, 52, 56, expanded ? 64u : 60u, 72};
        for (uint32_t i = 0; i < (expanded ? 12u : 11u); ++i) {
            m.member_name(t_push, i, kPushNames[i]);
            m.member_decorate(t_push, i, spv::Decoration::Offset, kPushOff[i]);
        }
        v_push = m.global_var(spv::StorageClass::PushConstant, t_push, "push");

        // StageDataBuf
        t_stage_data = m.t_struct({uvec2, uvec2, uvec2, uvec2, u32, u32, u32, u32, vec4, vec4, uvec2, u32, u32});
        m.name(t_stage_data, "StageDataBuf");
        m.decorate(t_stage_data, spv::Decoration::Block);
        static constexpr const char *kStNames[13] = {
            "alu_constants", "blocks", "textures", "loops", "alu_vector_count",
            "bool_mask", "step_rate0", "step_rate1", "alpha", "viewport", "clip_planes", "reserved0", "reserved1"
        };
        static constexpr uint32_t kStOff[13] = {0, 8, 16, 24, 32, 36, 40, 44, 48, 64, 80, 88, 92};
        for (uint32_t i = 0; i < 13; ++i) {
            m.member_name(t_stage_data, i, kStNames[i]);
            m.member_decorate(t_stage_data, i, spv::Decoration::Offset, kStOff[i]);
            m.member_decorate(t_stage_data, i, spv::Decoration::NonWritable);
        }
        ptr_psb_stage_data = m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, t_stage_data);

        // Vec4Span
        {
            uint32_t ra = m.t_rarr(uvec4, 16);
            t_vec4_span = m.t_struct({ra});
            m.name(t_vec4_span, "Vec4Span");
            m.decorate(t_vec4_span, spv::Decoration::Block);
            m.member_name(t_vec4_span, 0, "vecs");
            m.member_decorate(t_vec4_span, 0, spv::Decoration::Offset, 0);
            m.member_decorate(t_vec4_span, 0, spv::Decoration::NonWritable);
            ptr_psb_vec4_span = m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, t_vec4_span);
        }

        // WordSpan (used by pull_attribute)
        if (attribute_count || (is_vs && !vs_ref->vertex_fetches.empty()) || (is_cs && !cs_ref->vertex_fetches.empty())) {
            uint32_t ra = m.t_rarr(u32, 4);
            t_word_span = m.t_struct({ra});
            m.name(t_word_span, "WordSpan");
            m.decorate(t_word_span, spv::Decoration::Block);
            m.member_name(t_word_span, 0, "words");
            m.member_decorate(t_word_span, 0, spv::Decoration::Offset, 0);
            m.member_decorate(t_word_span, 0, spv::Decoration::NonWritable);
            ptr_psb_word_span = m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, t_word_span);

            t_fetch_rec = m.t_struct({uvec2, u32, u32, u32, u32, u32, u32});
            m.name(t_fetch_rec, "FetchRecord");
            static constexpr const char *kFrNames[7] = {
                "address", "byte_length", "stride", "attribute_offset", "divisor", "format", "selectors"
            };
            static constexpr uint32_t kFrOff[7] = {0, 8, 12, 16, 20, 24, 28};
            for (uint32_t i = 0; i < 7; ++i) {
                m.member_name(t_fetch_rec, i, kFrNames[i]);
                m.member_decorate(t_fetch_rec, i, spv::Decoration::Offset, kFrOff[i]);
            }
            uint32_t rfr = m.t_rarr(t_fetch_rec, 32);
            t_fetch_rec_span = m.t_struct({rfr});
            m.name(t_fetch_rec_span, "FetchRecordSpan");
            m.decorate(t_fetch_rec_span, spv::Decoration::Block);
            m.member_name(t_fetch_rec_span, 0, "recs");
            m.member_decorate(t_fetch_rec_span, 0, spv::Decoration::Offset, 0);
            m.member_decorate(t_fetch_rec_span, 0, spv::Decoration::NonWritable);
            ptr_psb_fetch_rec_span = m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, t_fetch_rec_span);
        }

        // BlockRef & BlockRefSpan
        if (uses_blocks || uses_ring_read) {
            t_block_ref = m.t_struct({uvec2, u32, u32});
            m.name(t_block_ref, "BlockRef");
            m.member_name(t_block_ref, 0, "address");
            m.member_decorate(t_block_ref, 0, spv::Decoration::Offset, 0);
            m.member_name(t_block_ref, 1, "vector_count");
            m.member_decorate(t_block_ref, 1, spv::Decoration::Offset, 8);
            m.member_name(t_block_ref, 2, "reserved");
            m.member_decorate(t_block_ref, 2, spv::Decoration::Offset, 12);
            uint32_t rbr = m.t_rarr(t_block_ref, 16);
            t_block_ref_span = m.t_struct({rbr});
            m.name(t_block_ref_span, "BlockRefSpan");
            m.decorate(t_block_ref_span, spv::Decoration::Block);
            m.member_name(t_block_ref_span, 0, "refs");
            m.member_decorate(t_block_ref_span, 0, spv::Decoration::Offset, 0);
            m.member_decorate(t_block_ref_span, 0, spv::Decoration::NonWritable);
            ptr_psb_block_ref_span = m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, t_block_ref_span);
        }

        // TextureRecord & TextureRecordSpan
        if (vk_image_array_mask != 0) {
            t_tex_rec = m.t_struct({u32, u32, u32, u32, uvec4, vec4});
            m.name(t_tex_rec, "TextureRecord");
            static constexpr const char *kTrNames[6] = {"image_slot", "sampler_slot", "reserved0", "reserved1", "map", "border"};
            static constexpr uint32_t kTrOff[6] = {0, 4, 8, 12, 16, 32};
            for (uint32_t i = 0; i < 6; ++i) {
                m.member_name(t_tex_rec, i, kTrNames[i]);
                m.member_decorate(t_tex_rec, i, spv::Decoration::Offset, kTrOff[i]);
            }
            uint32_t rtr = m.t_rarr(t_tex_rec, 48);
            t_tex_rec_span = m.t_struct({rtr});
            m.name(t_tex_rec_span, "TextureRecordSpan");
            m.decorate(t_tex_rec_span, spv::Decoration::Block);
            m.member_name(t_tex_rec_span, 0, "recs");
            m.member_decorate(t_tex_rec_span, 0, spv::Decoration::Offset, 0);
            m.member_decorate(t_tex_rec_span, 0, spv::Decoration::NonWritable);
            ptr_psb_tex_rec_span = m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, t_tex_rec_span);
        }

        // Compute StreamCaptureJobBuf & WordOutSpan
        if (is_cs) {
            uint32_t ra = m.t_rarr(u32, 4);
            t_word_out_span = m.t_struct({ra});
            m.name(t_word_out_span, "WordOutSpan");
            m.decorate(t_word_out_span, spv::Decoration::Block);
            m.member_name(t_word_out_span, 0, "words");
            m.member_decorate(t_word_out_span, 0, spv::Decoration::Offset, 0);
            ptr_psb_word_out_span = m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, t_word_out_span);

            t_sc_job = m.t_struct({u32, u32, u32, u32, uvec2, uvec2, uvec4, uvec4, u32, u32, u32, u32});
            m.name(t_sc_job, "StreamCaptureJobBuf");
            m.decorate(t_sc_job, spv::Decoration::Block);
            static constexpr const char *kScNames[12] = {
                "kernel_id", "version", "vertex_count", "input_words_per_vertex",
                "inputs", "capture", "start", "stride", "active_mask", "reserved0", "reserved1", "reserved2"
            };
            static constexpr uint32_t kScOff[12] = {0, 4, 8, 12, 16, 24, 32, 48, 64, 68, 72, 76};
            for (uint32_t i = 0; i < 12; ++i) {
                m.member_name(t_sc_job, i, kScNames[i]);
                m.member_decorate(t_sc_job, i, spv::Decoration::Offset, kScOff[i]);
                m.member_decorate(t_sc_job, i, spv::Decoration::NonWritable);
            }
            ptr_psb_sc_job = m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, t_sc_job);
        }

        const bool fixed = texture_binding == abi::TextureBinding::PushDescriptors;
        const uint32_t texture_set = fixed ? abi::kFragmentTextureSet : abi::kBindlessSet;
        auto texture_array = [&](uint32_t type) {
            return fixed ? m.t_arr(type, uint32_t(ps_ref->textures.size())) : m.t_rarr(type);
        };
        for (unsigned i = 0; i < t_img_arr.size(); ++i) {
            if (!(vk_image_array_mask & (1u << i))) continue;
            unsigned dim_idx = i / 3u;
            abi::NumericClass nc = static_cast<abi::NumericClass>(i % 3u);
            uint32_t sampled_t = (nc == abi::NumericClass::SInt) ? i32 : (nc == abi::NumericClass::UInt) ? u32 : m.t_f32();
            spv::Dim dim = (dim_idx == 2 || dim_idx == 6) ? spv::Dim::Cube : (dim_idx == 3) ? spv::Dim::Dim3D : spv::Dim::Dim2D;
            uint32_t arrayed = (dim_idx == 1 || dim_idx == 5 || dim_idx == 6) ? 1u : 0u;
            uint32_t ms = (dim_idx == 4 || dim_idx == 5) ? 1u : 0u;
            uint32_t img_t = m.fresh();
            SpvBuilder::emit(m.globals, spv::Op::OpTypeImage, img_t, sampled_t, static_cast<uint32_t>(dim),
                             0u, arrayed, ms, 1u, static_cast<uint32_t>(spv::ImageFormat::Unknown));
            t_img_arr[i] = img_t;
            uint32_t ra = texture_array(img_t);
            v_img_arr[i] = m.global_var(spv::StorageClass::UniformConstant, ra);
            m.decorate(v_img_arr[i], spv::Decoration::DescriptorSet, texture_set);
            m.decorate(v_img_arr[i], spv::Decoration::Binding, abi::kBindlessImageBinding);
        }
        if (vk_uses_plain_sampler || vk_uses_shadow_sampler) {
            t_sampler = m.fresh();
            SpvBuilder::emit(m.globals, spv::Op::OpTypeSampler, t_sampler);
            uint32_t ra = texture_array(t_sampler);
            if (vk_uses_plain_sampler) {
                v_samplers = m.global_var(spv::StorageClass::UniformConstant, ra, "uSamplers");
                m.decorate(v_samplers, spv::Decoration::DescriptorSet, texture_set);
                m.decorate(v_samplers, spv::Decoration::Binding, abi::kBindlessSamplerBinding);
            }
            if (vk_uses_shadow_sampler) {
                v_shadow_samplers = m.global_var(spv::StorageClass::UniformConstant, ra, "uShadowSamplers");
                m.decorate(v_shadow_samplers, spv::Decoration::DescriptorSet, texture_set);
                m.decorate(v_shadow_samplers, spv::Decoration::Binding, abi::kBindlessSamplerBinding);
            }
        }

        // Private working variables (scalarized per-register vec4s when no relative GPR indexing).
        if (uses_relative_R) {
            v_R = m.global_var(spv::StorageClass::Private, m.t_arr(vec4, working_regs), "R");
        } else {
            for (uint32_t r = 0; r < 128u; ++r) {
                if (r_used_mask[r >> 6] & (1ull << (r & 63u)))
                    v_R_elem[r] = m.global_var(spv::StorageClass::Private, vec4);
            }
        }
        v_PV = m.global_var(spv::StorageClass::Private, vec4, "PV");
        v_PS = m.global_var(spv::StorageClass::Private, m.t_f32(), "PS");
        for (uint32_t unit = 0; unit < v_cube_indices.size(); ++unit)
            if (cube_index_mask & (1u << unit)) v_cube_indices[unit] = m.global_var(spv::StorageClass::Private, m.t_f32());
        if (uses_grad) {
            v_gradH = m.global_var(spv::StorageClass::Private, vec4, "gradH");
            v_gradV = m.global_var(spv::StorageClass::Private, vec4, "gradV");
        }
        if (uses_ar) v_AR = m.global_var(spv::StorageClass::Private, m.t_v4i(), "AR");
        if (uses_ar || uses_pred_or_exec || uses_loop_const)
            v_aL = m.global_var(spv::StorageClass::Private, i32, "aL");
        if (uses_pred_or_exec) {
            v_act = m.global_var(spv::StorageClass::Private, m.t_bool(), "act");
            v_pred = m.global_var(spv::StorageClass::Private, m.t_bool(), "pred");
            v_stk = m.global_var(spv::StorageClass::Private, m.t_arr(m.t_bool(), stack_depth), "stk");
            v_sp = m.global_var(spv::StorageClass::Private, i32, "sp");
            v_loop_steps = m.global_var(spv::StorageClass::Private, m.t_u32(), "loop_steps");
        }

        if (is_vs || is_cs) {
            for (unsigned bank = 0; bank < 2; ++bank)
                if (snap.clip_exports.used(bank))
                    v_clip_export[bank] = m.global_var(spv::StorageClass::Private, vec4);
            if (snap.vertex_point_size) v_point_extent = m.global_var(spv::StorageClass::Private, m.t_f32());
            v_exported_pos = m.global_var(spv::StorageClass::Private, vec4, "exported_position");
            for (uint32_t p = 0; p < 32; ++p) {
                if (params_written_mask & (1u << p)) v_param[p] = m.global_var(spv::StorageClass::Private, vec4);
            }
        }
        if (is_vs) {
            v_cur_vert_idx = m.global_var(spv::StorageClass::Private, i32, "current_vertex_index");
            v_gl_VertexIndex = m.global_var(spv::StorageClass::Input, i32, "gl_VertexIndex");
            m.decorate(v_gl_VertexIndex, spv::Decoration::BuiltIn, static_cast<uint32_t>(spv::BuiltIn::VertexIndex));
            v_gl_InstanceIndex = m.global_var(spv::StorageClass::Input, i32, "gl_InstanceIndex");
            m.decorate(v_gl_InstanceIndex, spv::Decoration::BuiltIn, static_cast<uint32_t>(spv::BuiltIn::InstanceIndex));

            const bool clip_builtin = clip_distances && !fragment_clip;
            if (clip_builtin) m.cap(spv::Capability::ClipDistance);
            if (snap.clip_exports.cull) m.cap(spv::Capability::CullDistance);
            uint32_t t_per_vertex = m.t_struct({vec4, m.t_f32(), m.t_arr(m.t_f32(), clip_builtin ? clip_distances : 1),
                                                m.t_arr(m.t_f32(), std::max(1u, snap.clip_exports.culls()))});
            m.decorate(t_per_vertex, spv::Decoration::Block);
            m.member_decorate(t_per_vertex, 0, spv::Decoration::BuiltIn, static_cast<uint32_t>(spv::BuiltIn::Position));
            // Pipelines sharing a vertex shader must agree on depth, as in a Z prepass with EQUAL tests.
            m.member_decorate(t_per_vertex, 0, spv::Decoration::Invariant);
            m.member_decorate(t_per_vertex, 1, spv::Decoration::BuiltIn, static_cast<uint32_t>(spv::BuiltIn::PointSize));
            m.member_decorate(t_per_vertex, 2, spv::Decoration::BuiltIn, static_cast<uint32_t>(spv::BuiltIn::ClipDistance));
            m.member_decorate(t_per_vertex, 3, spv::Decoration::BuiltIn, static_cast<uint32_t>(spv::BuiltIn::CullDistance));
            v_gl_PerVertex = m.global_var(spv::StorageClass::Output, t_per_vertex);

            for (const auto &v : vs_ref->varyings) {
                v_varying[v.param] = m.global_var(spv::StorageClass::Output, vec4);
                m.decorate(v_varying[v.param], spv::Decoration::Location, v.location);
            }
            for (uint32_t i = 0; fragment_clip && i < (clip_distances + 3) / 4; ++i) {
                v_clip_varying[i] = m.global_var(spv::StorageClass::Output, vec4, i ? "clip_varying1" : "clip_varying0");
                m.decorate(v_clip_varying[i], spv::Decoration::Location, uint32_t(vs_ref->varyings.size()) + i);
            }
        } else if (is_ps) {
            // Alpha to mask reads the pixel position.
            if (ps_ref->caps.uses_frag_coord || uses_frag_depth || (colors_written_mask & 1u) ||
                (uses_coarse_gradient && !quad_derivatives)) {
                v_gl_FragCoord = m.global_var(spv::StorageClass::Input, vec4, "gl_FragCoord");
                m.decorate(v_gl_FragCoord, spv::Decoration::BuiltIn, static_cast<uint32_t>(spv::BuiltIn::FragCoord));
            }
            if (ps_ref->caps.uses_front_face) {
                v_gl_FrontFacing = m.global_var(spv::StorageClass::Input, m.t_bool(), "gl_FrontFacing");
                m.decorate(v_gl_FrontFacing, spv::Decoration::BuiltIn, static_cast<uint32_t>(spv::BuiltIn::FrontFacing));
            }
            if (uses_frag_depth) {
                v_gl_FragDepth = m.global_var(spv::StorageClass::Output, m.t_f32(), "gl_FragDepth");
                m.decorate(v_gl_FragDepth, spv::Decoration::BuiltIn, static_cast<uint32_t>(spv::BuiltIn::FragDepth));
            }
            if (uses_killed) {
                v_killed = m.global_var(spv::StorageClass::Private, m.t_bool(), "killed");
                v_gl_HelperInvocation = m.global_var(spv::StorageClass::Input, m.t_bool(), "gl_HelperInvocation");
                m.decorate(v_gl_HelperInvocation, spv::Decoration::BuiltIn, static_cast<uint32_t>(spv::BuiltIn::HelperInvocation));
            }
            for (uint32_t i = 0; fragment_clip && i < (clip_distances + 3) / 4; ++i) {
                v_clip_varying[i] = m.global_var(spv::StorageClass::Input, vec4, i ? "clip_varying1" : "clip_varying0");
                m.decorate(v_clip_varying[i], spv::Decoration::Location, uint32_t(snap.vs_varyings.size()) + i);
            }
            for (const auto &in : ps_ref->inputs) {
                uint32_t iv = m.global_var(spv::StorageClass::Input, vec4);
                m.decorate(iv, spv::Decoration::Location, in.location);
                switch (in.interpolation) {
                case abi::InterpolationMode::Flat: m.decorate(iv, spv::Decoration::Flat); break;
                case abi::InterpolationMode::Linear: m.decorate(iv, spv::Decoration::NoPerspective); break;
                case abi::InterpolationMode::PerspectiveCentroid: m.decorate(iv, spv::Decoration::Centroid); break;
                case abi::InterpolationMode::LinearCentroid:
                    m.decorate(iv, spv::Decoration::NoPerspective);
                    m.decorate(iv, spv::Decoration::Centroid);
                    break;
                case abi::InterpolationMode::PerspectiveSample: m.decorate(iv, spv::Decoration::Sample); break;
                case abi::InterpolationMode::LinearSample:
                    m.decorate(iv, spv::Decoration::NoPerspective);
                    m.decorate(iv, spv::Decoration::Sample);
                    break;
                default: break;
                }
                v_in_loc[in.location] = iv;
            }
            for (const auto &o : ps_ref->outputs) {
                v_color[o.guest_cb_slot] = m.global_var(spv::StorageClass::Private, vec4);
                uint32_t out_t = o.numeric == abi::NumericClass::SInt ? m.t_v4i()
                               : o.numeric == abi::NumericClass::UInt ? m.t_v4u() : vec4;
                uint32_t ov = m.global_var(spv::StorageClass::Output, out_t);
                m.decorate(ov, spv::Decoration::Location, o.location);
                m.decorate(ov, spv::Decoration::Index, o.index);
                v_out_color[o.guest_cb_slot] = ov;
            }
        } else if (is_cs) {
            v_emitted = m.global_var(spv::StorageClass::Private, u32, "emitted");
            v_gl_GlobalInvocationID = m.global_var(spv::StorageClass::Input, m.t_v3u(), "gl_GlobalInvocationID");
            m.decorate(v_gl_GlobalInvocationID, spv::Decoration::BuiltIn, static_cast<uint32_t>(spv::BuiltIn::GlobalInvocationId));
        }
    }

    // Inline helper: (addr.x | addr.y) != 0u
    uint32_t emit_has_bda(FnBuilder &fn, uint32_t addr_v2u) {
        uint32_t x = fn.res(m.t_u32(), spv::Op::OpCompositeExtract, addr_v2u, 0u);
        uint32_t y = fn.res(m.t_u32(), spv::Op::OpCompositeExtract, addr_v2u, 1u);
        uint32_t o = fn.res(m.t_u32(), spv::Op::OpBitwiseOr, x, y);
        return fn.res(m.t_bool(), spv::Op::OpINotEqual, o, m.c_u32(0u));
    }

    uint32_t load_push_uvec2(FnBuilder &fn, uint32_t member_idx) {
        uint32_t p = fn.ac(m.t_ptr(spv::StorageClass::PushConstant, m.t_v2u()), v_push, m.c_i32(int32_t(member_idx)));
        return fn.load(m.t_v2u(), p);
    }

    uint32_t reg_vec_ptr(FnBuilder &fn, uint32_t reg_const) {
        if (!uses_relative_R && reg_const < 128u && v_R_elem[reg_const]) return v_R_elem[reg_const];
        return fn.ac(m.t_ptr(spv::StorageClass::Private, m.t_v4f()), v_R, m.c_i32(int32_t(reg_const)));
    }

    uint32_t reg_ch_ptr(FnBuilder &fn, uint32_t reg_const, uint32_t ch) {
        if (!uses_relative_R && reg_const < 128u && v_R_elem[reg_const])
            return fn.ac(m.t_ptr(spv::StorageClass::Private, m.t_f32()), v_R_elem[reg_const], m.c_u32(ch));
        return fn.ac(m.t_ptr(spv::StorageClass::Private, m.t_f32()), v_R, m.c_i32(int32_t(reg_const)), m.c_u32(ch));
    }

    uint32_t get_fn_read_block_ref_from() {
        if (fn_read_block_ref_from) return fn_read_block_ref_from;
        std::vector<uint32_t> ptypes{m.t_v2u(), m.t_u32()};
        FnBuilder fn(m, m.t_v4u(), ptypes, "read_block_ref_from");
        fn_read_block_ref_from = fn.fn_id;
        uint32_t blks_addr = fn.params[0], blk = fn.params[1];
        uint32_t ok = fn.res(m.t_bool(), spv::Op::OpLogicalAnd,
                             fn.res(m.t_bool(), spv::Op::OpULessThan, blk, m.c_u32(32u)),
                             emit_has_bda(fn, blks_addr));
        uint32_t l_bref = m.fresh(), l_zero = m.fresh();
        fn.if_cond(ok, l_zero, l_bref, l_zero);
        fn.label(l_bref);
        uint32_t bspan = fn.res(ptr_psb_block_ref_span, spv::Op::OpBitcast, blks_addr);
        uint32_t b_addr = fn.load_psb(m.t_v2u(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v2u()), bspan, m.c_i32(0), blk, m.c_i32(0)), 8);
        uint32_t b_cnt = fn.load_psb(m.t_u32(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_u32()), bspan, m.c_i32(0), blk, m.c_i32(1)), 4);
        uint32_t bx = fn.res(m.t_u32(), spv::Op::OpCompositeExtract, b_addr, 0u);
        uint32_t by = fn.res(m.t_u32(), spv::Op::OpCompositeExtract, b_addr, 1u);
        uint32_t valid = fn.res(m.t_u32(), spv::Op::OpSelect, emit_has_bda(fn, b_addr), m.c_u32(1u), m.c_u32(0u));
        fn.ret_val(fn.res(m.t_v4u(), spv::Op::OpCompositeConstruct, bx, by, b_cnt, valid));
        fn.label(l_zero);
        fn.ret_val(m.c_v4u_zero());
        fn.finish(ptypes);
        return fn_read_block_ref_from;
    }

    uint32_t get_fn_read_alu_from() {
        if (fn_read_alu_from) return fn_read_alu_from;
        std::vector<uint32_t> ptypes{m.t_v4u(), m.t_i32()};
        FnBuilder fn(m, m.t_v4f(), ptypes, "read_alu_from");
        fn_read_alu_from = fn.fn_id;
        uint32_t ref = fn.params[0], idx = fn.params[1];
        uint32_t uidx = fn.res(m.t_u32(), spv::Op::OpBitcast, idx);
        uint32_t oob = fn.res(m.t_bool(), spv::Op::OpUGreaterThanEqual, uidx, m.c_u32(256u));
        uint32_t l_ok = m.fresh(), l_oob = m.fresh();
        fn.if_cond(oob, l_oob, l_oob, l_ok);
        fn.label(l_oob);
        uint32_t nan_bits = m.c_u32(0x7FFFFFFFu);
        uint32_t nan_v4u = m.c_comp(m.t_v4u(), {nan_bits, nan_bits, nan_bits, nan_bits});
        fn.ret_val(fn.res(m.t_v4f(), spv::Op::OpBitcast, nan_v4u));
        fn.label(l_ok);
        uint32_t valid = fn.res(m.t_bool(), spv::Op::OpINotEqual,
                                fn.res(m.t_u32(), spv::Op::OpCompositeExtract, ref, 3u), m.c_u32(0u));
        uint32_t cnt = fn.res(m.t_u32(), spv::Op::OpCompositeExtract, ref, 2u);
        uint32_t ok = fn.res(m.t_bool(), spv::Op::OpLogicalAnd, valid,
                             fn.res(m.t_bool(), spv::Op::OpULessThan, uidx, cnt));
        uint32_t l_load = m.fresh(), l_zero = m.fresh();
        fn.if_cond(ok, l_zero, l_load, l_zero);
        fn.label(l_load);
        uint32_t addr = fn.res(m.t_v2u(), spv::Op::OpVectorShuffle, ref, ref, 0u, 1u);
        uint32_t vspan = fn.res(ptr_psb_vec4_span, spv::Op::OpBitcast, addr);
        uint32_t uval = fn.load_psb(m.t_v4u(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v4u()), vspan, m.c_i32(0), uidx), 16);
        fn.ret_val(fn.res(m.t_v4f(), spv::Op::OpBitcast, uval));
        fn.label(l_zero);
        fn.ret_val(m.c_v4f_zero());
        fn.finish(ptypes);
        return fn_read_alu_from;
    }

    uint32_t get_fn_read_loop_from() {
        if (fn_read_loop_from) return fn_read_loop_from;
        std::vector<uint32_t> ptypes{m.t_v2u(), m.t_u32()};
        FnBuilder fn(m, m.t_v4u(), ptypes, "read_loop_from");
        fn_read_loop_from = fn.fn_id;
        uint32_t l_addr = fn.params[0], idx = fn.params[1];
        uint32_t ok = fn.res(m.t_bool(), spv::Op::OpLogicalAnd,
                             fn.res(m.t_bool(), spv::Op::OpULessThan, idx, m.c_u32(8u)),
                             emit_has_bda(fn, l_addr));
        uint32_t l_load = m.fresh(), l_zero = m.fresh();
        fn.if_cond(ok, l_zero, l_load, l_zero);
        fn.label(l_load);
        uint32_t vspan = fn.res(ptr_psb_vec4_span, spv::Op::OpBitcast, l_addr);
        fn.ret_val(fn.load_psb(m.t_v4u(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v4u()), vspan, m.c_i32(0), idx), 16));
        fn.label(l_zero);
        fn.ret_val(m.c_v4u_zero());
        fn.finish(ptypes);
        return fn_read_loop_from;
    }

    uint32_t get_fn_read_tex_slots() {
        if (fn_read_tex_slots) return fn_read_tex_slots;
        std::vector<uint32_t> ptypes{m.t_v2u(), m.t_u32()};
        FnBuilder fn(m, m.t_v2u(), ptypes, "read_tex_slots");
        fn_read_tex_slots = fn.fn_id;
        uint32_t t_addr = fn.params[0], idx = fn.params[1];
        uint32_t def_slots = m.c_comp(m.t_v2u(), {m.c_u32(0u), m.c_u32(abi::kSamplerlessSlot)});
        uint32_t l_load = m.fresh(), l_def = m.fresh();
        fn.if_cond(emit_has_bda(fn, t_addr), l_def, l_load, l_def);
        fn.label(l_load);
        uint32_t tspan = fn.res(ptr_psb_tex_rec_span, spv::Op::OpBitcast, t_addr);
        uint32_t img_slot = fn.load_psb(m.t_u32(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_u32()), tspan, m.c_i32(0), idx, m.c_i32(0)), 4);
        uint32_t samp_slot = fn.load_psb(m.t_u32(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_u32()), tspan, m.c_i32(0), idx, m.c_i32(1)), 4);
        fn.ret_val(fn.res(m.t_v2u(), spv::Op::OpCompositeConstruct, img_slot, samp_slot));
        fn.label(l_def);
        fn.ret_val(def_slots);
        fn.finish(ptypes);
        return fn_read_tex_slots;
    }

    uint32_t get_fn_read_tex_border() {
        if (fn_read_tex_border) return fn_read_tex_border;
        std::vector<uint32_t> ptypes{m.t_v2u(), m.t_u32()};
        FnBuilder fn(m, t_tex_rec, ptypes, "read_tex_border");
        fn_read_tex_border = fn.fn_id;
        uint32_t t_addr = fn.params[0], idx = fn.params[1];
        uint32_t def_rec = m.c_comp(t_tex_rec, {
            m.c_u32(0u), m.c_u32(abi::kSamplerlessSlot), m.c_u32(0u), m.c_u32(0u),
            m.c_comp(m.t_v4u(), {m.c_u32(0u), m.c_u32(1u), m.c_u32(2u), m.c_u32(3u)}),
            m.c_v4f_zero()
        });
        uint32_t l_load = m.fresh(), l_def = m.fresh();
        fn.if_cond(emit_has_bda(fn, t_addr), l_def, l_load, l_def);
        fn.label(l_load);
        uint32_t tspan = fn.res(ptr_psb_tex_rec_span, spv::Op::OpBitcast, t_addr);
        uint32_t rec_ptr = fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, t_tex_rec), tspan, m.c_i32(0), idx);
        fn.ret_val(fn.load_psb(t_tex_rec, rec_ptr, 16));
        fn.label(l_def);
        fn.ret_val(def_rec);
        fn.finish(ptypes);
        return fn_read_tex_border;
    }

    void emit_push_texture_slots(FnBuilder &fn) {
        const uint32_t u32 = m.t_u32();
        const uint32_t ptr = m.t_ptr(spv::StorageClass::PushConstant, u32);
        const auto &textures = ps_ref->textures;
        for (uint32_t i = 0; i < textures.size(); ++i) {
            if (texture_binding == abi::TextureBinding::PushDescriptors) {
                const uint32_t sampler = textures[i].samplerless() ? abi::kSamplerlessSlot : i;
                fn.hoisted_tex_slots.push_back(m.c_comp(m.t_v2u(), {m.c_u32(i), m.c_u32(sampler)}));
                continue;
            }
            const uint32_t pair = load_push_uvec2(fn, i < 4 ? 2u : 4u);
            const uint32_t word = fn.res(u32, spv::Op::OpCompositeExtract, pair, (i/2)%2);
            const uint32_t image = fn.res(u32, spv::Op::OpBitFieldUExtract, word, m.c_u32(16*(i%2)), m.c_u32(16));
            uint32_t sampler = m.c_u32(abi::kSamplerlessSlot);
            if (!textures[i].samplerless()) {
                const uint32_t slots = register_binding == abi::RegisterBinding::Push && i >= 3
                    ? fn.res(u32, spv::Op::OpCompositeExtract, load_push_uvec2(fn, 9), i/3-1)
                    : fn.load(u32, fn.ac(ptr, v_push, m.c_i32(8+i/3)));
                sampler = fn.res(u32, spv::Op::OpBitFieldUExtract, slots,
                                 m.c_u32(abi::kPushSamplerBits*(i%3)), m.c_u32(abi::kPushSamplerBits));
            }
            fn.hoisted_tex_slots.push_back(fn.res(m.t_v2u(), spv::Op::OpCompositeConstruct, image, sampler));
        }
    }

    // Clip distances from the guest clip-space position and StageData::clip_planes, 1 when absent.
    void emit_clip_distances(FnBuilder &fn, uint32_t position) {
        const uint32_t f32 = m.t_f32(), one = m.c_f32(1.0f);
        std::array<uint32_t, abi::kMaxClipDistances> vars{};
        const unsigned planes_count = clip_distances - snap.clip_exports.count();
        for (uint32_t i = 0; i < planes_count; ++i) vars[i] = fn.local_var(f32, one);
        const auto psb = [&](uint32_t type) { return m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, type); };
        uint32_t st_addr = load_push_uvec2(fn, push_stage_member);
        uint32_t l_st = m.fresh(), l_sd = m.fresh();
        fn.if_cond(emit_has_bda(fn, st_addr), l_sd, l_st, l_sd);
        fn.label(l_st);
        uint32_t st_ptr = fn.res(ptr_psb_stage_data, spv::Op::OpBitcast, st_addr);
        uint32_t planes_addr = fn.load_psb(m.t_v2u(), fn.ac(psb(m.t_v2u()), st_ptr, m.c_i32(10)), 8);
        uint32_t l_pl = m.fresh(), l_pd = m.fresh();
        fn.if_cond(emit_has_bda(fn, planes_addr), l_pd, l_pl, l_pd);
        fn.label(l_pl);
        uint32_t planes = fn.res(ptr_psb_vec4_span, spv::Op::OpBitcast, planes_addr);
        for (uint32_t i = 0; i < planes_count; ++i) {
            uint32_t bits = fn.load_psb(m.t_v4u(), fn.ac(psb(m.t_v4u()), planes, m.c_i32(0), m.c_i32(int32_t(i))), 16);
            uint32_t plane = fn.res(m.t_v4f(), spv::Op::OpBitcast, bits);
            fn.store(vars[i], fn.res(f32, spv::Op::OpDot, position, plane));
        }
        fn.branch(l_pd);
        fn.label(l_pd);
        fn.branch(l_sd);
        fn.label(l_sd);
        std::array<uint32_t, 8> d{};
        for (uint32_t i = 0; i < 8; ++i) d[i] = i < planes_count ? fn.load(f32, vars[i]) : one;
        unsigned dst = planes_count;
        for (unsigned lane = 0; lane < 8; ++lane)
            if (snap.clip_exports.mask & (1u << lane))
                d[dst++] = fn.res(f32, spv::Op::OpCompositeExtract, fn.load(m.t_v4f(), v_clip_export[lane / 4]), lane % 4);
        if (fragment_clip) {
            for (uint32_t i = 0; i < (clip_distances + 3) / 4; ++i)
                fn.store(v_clip_varying[i], fn.res(m.t_v4f(), spv::Op::OpCompositeConstruct, d[4*i], d[4*i+1], d[4*i+2], d[4*i+3]));
            return;
        }
        for (uint32_t i = 0; i < clip_distances; ++i)
            fn.store(fn.ac(m.t_ptr(spv::StorageClass::Output, f32), v_gl_PerVertex, m.c_i32(2), m.c_i32(int32_t(i))), d[i]);
    }

    void emit_hoist_stage_data(FnBuilder &fn, bool in_run_vertex) {
        const bool push_textures = texture_binding != abi::TextureBinding::Records;
        if (push_textures) emit_push_texture_slots(fn);
        const bool need_alu = uses_alu_constants;
        const bool need_blks = uses_blocks || uses_ring_read;
        const bool need_tex = vk_image_array_mask && !push_textures;
        const bool need_loops = uses_loop_const;
        const bool need_bools = uses_bool_const;
        const bool need_sr0 = is_vs && snap.vertex_id && ((r0_read_ch_mask & 2u) != 0u);
        const bool need_sr1 = is_vs && snap.vertex_id && ((r0_read_ch_mask & 4u) != 0u);
        const bool need_vp = (is_vs && !in_run_vertex) || (is_ps && (ps_ref->caps.uses_frag_coord || (colors_written_mask & 1u)));
        const bool need_alpha = (is_vs && (snap.points || snap.native_points) && !in_run_vertex) ||
                                (is_ps && (colors_written_mask & 1u));
        if (!(need_alu || need_blks || need_tex || need_loops || need_bools || need_sr0 || need_sr1 || need_vp || need_alpha))
            return;

        uint32_t v_alu_addr = 0, v_alu_cnt = 0, v_blks_addr = 0, v_tex_addr = 0;
        uint32_t v_loops_addr = 0, v_bools = 0, v_sr0 = 0, v_sr1 = 0, v_vp = 0, v_al = 0;
        uint32_t z_v2u = m.c_comp(m.t_v2u(), {m.c_u32(0u), m.c_u32(0u)});
        if (need_alu) {
            v_alu_addr = fn.local_var(m.t_v2u(), z_v2u);
            v_alu_cnt = fn.local_var(m.t_u32(), m.c_u32(0u));
        }
        if (need_blks) v_blks_addr = fn.local_var(m.t_v2u(), z_v2u);
        if (need_tex) v_tex_addr = fn.local_var(m.t_v2u(), z_v2u);
        if (need_loops) v_loops_addr = fn.local_var(m.t_v2u(), z_v2u);
        if (need_bools) v_bools = fn.local_var(m.t_u32(), m.c_u32(0u));
        if (need_sr0) v_sr0 = fn.local_var(m.t_u32(), m.c_u32(0u));
        if (need_sr1) v_sr1 = fn.local_var(m.t_u32(), m.c_u32(0u));
        if (need_vp) v_vp = fn.local_var(m.t_v4f(), m.c_comp(m.t_v4f(), {m.c_f32(1.0f), m.c_f32(1.0f), m.c_f32(0.0f), m.c_f32(0.0f)}));
        if (need_alpha) v_al = fn.local_var(m.t_v4f(), m.c_comp(m.t_v4f(), {m.c_f32(7.0f), m.c_f32(0.0f), m.c_f32(0.0f), m.c_f32(0.0f)}));

        uint32_t st_addr = load_push_uvec2(fn, push_stage_member);
        uint32_t l_st = m.fresh(), l_sd = m.fresh();
        fn.if_cond(emit_has_bda(fn, st_addr), l_sd, l_st, l_sd);
        fn.label(l_st);
        uint32_t st_ptr = fn.res(ptr_psb_stage_data, spv::Op::OpBitcast, st_addr);
        if (need_alu) {
            fn.store(v_alu_addr, fn.load_psb(m.t_v2u(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v2u()), st_ptr, m.c_i32(0)), 8));
            fn.store(v_alu_cnt, fn.load_psb(m.t_u32(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_u32()), st_ptr, m.c_i32(4)), 4));
        }
        if (need_blks)
            fn.store(v_blks_addr, fn.load_psb(m.t_v2u(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v2u()), st_ptr, m.c_i32(1)), 8));
        if (need_tex)
            fn.store(v_tex_addr, fn.load_psb(m.t_v2u(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v2u()), st_ptr, m.c_i32(2)), 8));
        if (need_loops)
            fn.store(v_loops_addr, fn.load_psb(m.t_v2u(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v2u()), st_ptr, m.c_i32(3)), 8));
        if (need_bools)
            fn.store(v_bools, fn.load_psb(m.t_u32(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_u32()), st_ptr, m.c_i32(5)), 4));
        if (need_sr0)
            fn.store(v_sr0, fn.load_psb(m.t_u32(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_u32()), st_ptr, m.c_i32(6)), 4));
        if (need_sr1)
            fn.store(v_sr1, fn.load_psb(m.t_u32(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_u32()), st_ptr, m.c_i32(7)), 4));
        if (need_alpha)
            fn.store(v_al, fn.load_psb(m.t_v4f(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v4f()), st_ptr, m.c_i32(8)), 16));
        if (need_vp)
            fn.store(v_vp, fn.load_psb(m.t_v4f(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v4f()), st_ptr, m.c_i32(9)), 16));
        fn.branch(l_sd);
        fn.label(l_sd);

        if (need_alu) {
            uint32_t alu_addr = fn.load(m.t_v2u(), v_alu_addr);
            uint32_t alu_cnt = fn.load(m.t_u32(), v_alu_cnt);
            uint32_t ax = fn.res(m.t_u32(), spv::Op::OpCompositeExtract, alu_addr, 0u);
            uint32_t ay = fn.res(m.t_u32(), spv::Op::OpCompositeExtract, alu_addr, 1u);
            uint32_t valid = fn.res(m.t_u32(), spv::Op::OpSelect, emit_has_bda(fn, alu_addr), m.c_u32(1u), m.c_u32(0u));
            fn.hoisted_alu_ref = fn.res(m.t_v4u(), spv::Op::OpCompositeConstruct, ax, ay, alu_cnt, valid);
        }
        if (need_blks) {
            fn.hoisted_blks_addr = fn.load(m.t_v2u(), v_blks_addr);
            uint32_t rbf = get_fn_read_block_ref_from();
            for (uint32_t blk = 0; blk < 32u; ++blk) {
                if ((static_block_mask & ~inline_block_mask) & (1u << blk))
                    fn.hoisted_block_ref[blk] = fn.res(m.t_v4u(), spv::Op::OpFunctionCall, rbf, fn.hoisted_blks_addr, m.c_u32(blk));
            }
        }
        if (need_tex) {
            fn.hoisted_tex_addr = fn.load(m.t_v2u(), v_tex_addr);
            const auto &texs = is_vs ? vs_ref->textures : is_ps ? ps_ref->textures : cs_ref->recipe.textures;
            if (!texs.empty()) {
                uint32_t def_slots = m.c_comp(m.t_v2u(), {m.c_u32(0u), m.c_u32(abi::kSamplerlessSlot)});
                std::vector<uint32_t> v_slots(texs.size());
                for (size_t i = 0; i < texs.size(); ++i) v_slots[i] = fn.local_var(m.t_v2u(), def_slots);
                uint32_t l_tx = m.fresh(), l_td = m.fresh();
                fn.if_cond(emit_has_bda(fn, fn.hoisted_tex_addr), l_td, l_tx, l_td);
                fn.label(l_tx);
                uint32_t tspan = fn.res(ptr_psb_tex_rec_span, spv::Op::OpBitcast, fn.hoisted_tex_addr);
                for (size_t i = 0; i < texs.size(); ++i) {
                    uint32_t img_s = fn.load_psb(m.t_u32(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_u32()), tspan, m.c_i32(0), m.c_u32(uint32_t(i)), m.c_i32(0)), 4);
                    uint32_t samp_s = fn.load_psb(m.t_u32(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_u32()), tspan, m.c_i32(0), m.c_u32(uint32_t(i)), m.c_i32(1)), 4);
                    fn.store(v_slots[i], fn.res(m.t_v2u(), spv::Op::OpCompositeConstruct, img_s, samp_s));
                }
                fn.branch(l_td);
                fn.label(l_td);
                fn.hoisted_tex_slots.resize(texs.size());
                for (size_t i = 0; i < texs.size(); ++i) fn.hoisted_tex_slots[i] = fn.load(m.t_v2u(), v_slots[i]);
            }
        }
        if (need_loops) fn.hoisted_loops_addr = fn.load(m.t_v2u(), v_loops_addr);
        if (need_bools) fn.hoisted_bools = fn.load(m.t_u32(), v_bools);
        if (need_sr0) fn.hoisted_sr0 = fn.load(m.t_u32(), v_sr0);
        if (need_sr1) fn.hoisted_sr1 = fn.load(m.t_u32(), v_sr1);
        if (need_vp) fn.hoisted_vp = fn.load(m.t_v4f(), v_vp);
        if (need_alpha) fn.hoisted_al = fn.load(m.t_v4f(), v_al);
    }

    // Emit only helper functions actually used by this stage.
    uint32_t get_fn_read_alu() {
        if (fn_read_alu) return fn_read_alu;
        std::vector<uint32_t> ptypes{m.t_i32()};
        FnBuilder fn(m, m.t_v4f(), ptypes, "read_alu_reg");
        fn_read_alu = fn.fn_id;
        uint32_t idx = fn.params[0];
        uint32_t uidx = fn.res(m.t_u32(), spv::Op::OpBitcast, idx);
        uint32_t oob = fn.res(m.t_bool(), spv::Op::OpUGreaterThanEqual, uidx, m.c_u32(256u));
        uint32_t l_ok = m.fresh(), l_oob = m.fresh();
        fn.if_cond(oob, l_oob, l_oob, l_ok);
        fn.label(l_oob);
        uint32_t nan_bits = m.c_u32(0x7FFFFFFFu);
        uint32_t nan_v4u = m.c_comp(m.t_v4u(), {nan_bits, nan_bits, nan_bits, nan_bits});
        fn.ret_val(fn.res(m.t_v4f(), spv::Op::OpBitcast, nan_v4u));

        fn.label(l_ok);
        uint32_t st_addr = load_push_uvec2(fn, push_stage_member);
        uint32_t has_st = emit_has_bda(fn, st_addr);
        uint32_t l_st = m.fresh(), l_zero = m.fresh();
        fn.if_cond(has_st, l_zero, l_st, l_zero);
        fn.label(l_st);
        uint32_t st_ptr = fn.res(ptr_psb_stage_data, spv::Op::OpBitcast, st_addr);
        uint32_t alu_addr = fn.load_psb(m.t_v2u(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v2u()), st_ptr, m.c_i32(0)), 8);
        uint32_t alu_cnt = fn.load_psb(m.t_u32(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_u32()), st_ptr, m.c_i32(4)), 4);
        uint32_t has_alu = emit_has_bda(fn, alu_addr);
        uint32_t in_bounds = fn.res(m.t_bool(), spv::Op::OpULessThan, uidx, alu_cnt);
        uint32_t valid = fn.res(m.t_bool(), spv::Op::OpLogicalAnd, has_alu, in_bounds);
        uint32_t l_load = m.fresh(), l_z2 = m.fresh();
        fn.if_cond(valid, l_z2, l_load, l_z2);
        fn.label(l_load);
        uint32_t span = fn.res(ptr_psb_vec4_span, spv::Op::OpBitcast, alu_addr);
        uint32_t elem_ptr = fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v4u()), span, m.c_i32(0), uidx);
        uint32_t uval = fn.load_psb(m.t_v4u(), elem_ptr, 16);
        fn.ret_val(fn.res(m.t_v4f(), spv::Op::OpBitcast, uval));
        fn.label(l_z2);
        fn.branch(l_zero);
        fn.label(l_zero);
        fn.ret_val(m.c_v4f_zero());
        fn.finish(ptypes);
        return fn_read_alu;
    }

    uint32_t get_fn_read_block() {
        if (fn_read_block) return fn_read_block;
        std::vector<uint32_t> ptypes{m.t_u32(), m.t_i32()};
        FnBuilder fn(m, m.t_v4f(), ptypes, "read_block");
        fn_read_block = fn.fn_id;
        uint32_t blk = fn.params[0], idx = fn.params[1];
        uint32_t neg = fn.res(m.t_bool(), spv::Op::OpSLessThan, idx, m.c_i32(0));
        uint32_t b_oob = fn.res(m.t_bool(), spv::Op::OpUGreaterThanEqual, blk, m.c_u32(32u));
        uint32_t st_addr = load_push_uvec2(fn, push_stage_member);
        uint32_t no_st = fn.res(m.t_bool(), spv::Op::OpLogicalNot, emit_has_bda(fn, st_addr));
        uint32_t bad = fn.res(m.t_bool(), spv::Op::OpLogicalOr, fn.res(m.t_bool(), spv::Op::OpLogicalOr, neg, b_oob), no_st);
        uint32_t l_st = m.fresh(), l_zero = m.fresh();
        fn.if_cond(bad, l_zero, l_zero, l_st);
        fn.label(l_st);
        uint32_t st_ptr = fn.res(ptr_psb_stage_data, spv::Op::OpBitcast, st_addr);
        uint32_t blks_addr = fn.load_psb(m.t_v2u(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v2u()), st_ptr, m.c_i32(1)), 8);
        uint32_t l_bref = m.fresh(), l_z2 = m.fresh();
        fn.if_cond(emit_has_bda(fn, blks_addr), l_z2, l_bref, l_z2);
        fn.label(l_bref);
        uint32_t bspan = fn.res(ptr_psb_block_ref_span, spv::Op::OpBitcast, blks_addr);
        uint32_t b_addr = fn.load_psb(m.t_v2u(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v2u()), bspan, m.c_i32(0), blk, m.c_i32(0)), 8);
        uint32_t b_cnt = fn.load_psb(m.t_u32(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_u32()), bspan, m.c_i32(0), blk, m.c_i32(1)), 4);
        uint32_t uidx = fn.res(m.t_u32(), spv::Op::OpBitcast, idx);
        uint32_t ok = fn.res(m.t_bool(), spv::Op::OpLogicalAnd, emit_has_bda(fn, b_addr),
                             fn.res(m.t_bool(), spv::Op::OpULessThan, uidx, b_cnt));
        uint32_t l_load = m.fresh(), l_z3 = m.fresh();
        fn.if_cond(ok, l_z3, l_load, l_z3);
        fn.label(l_load);
        uint32_t vspan = fn.res(ptr_psb_vec4_span, spv::Op::OpBitcast, b_addr);
        uint32_t uval = fn.load_psb(m.t_v4u(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v4u()), vspan, m.c_i32(0), uidx), 16);
        fn.ret_val(fn.res(m.t_v4f(), spv::Op::OpBitcast, uval));
        fn.label(l_z3);
        fn.branch(l_z2);
        fn.label(l_z2);
        fn.branch(l_zero);
        fn.label(l_zero);
        fn.ret_val(m.c_v4f_zero());
        fn.finish(ptypes);
        return fn_read_block;
    }

    uint32_t get_fn_read_block_ref() {
        if (fn_read_block_ref) return fn_read_block_ref;
        std::vector<uint32_t> ptypes{m.t_u32()};
        FnBuilder fn(m, m.t_v4u(), ptypes, "read_block_ref");
        fn_read_block_ref = fn.fn_id;
        uint32_t blk = fn.params[0];
        uint32_t st_addr = load_push_uvec2(fn, push_stage_member);
        uint32_t ok = fn.res(m.t_bool(), spv::Op::OpLogicalAnd,
                             fn.res(m.t_bool(), spv::Op::OpULessThan, blk, m.c_u32(32u)),
                             emit_has_bda(fn, st_addr));
        uint32_t l_st = m.fresh(), l_zero = m.fresh();
        fn.if_cond(ok, l_zero, l_st, l_zero);
        fn.label(l_st);
        uint32_t st_ptr = fn.res(ptr_psb_stage_data, spv::Op::OpBitcast, st_addr);
        uint32_t blks_addr = fn.load_psb(m.t_v2u(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v2u()), st_ptr, m.c_i32(1)), 8);
        uint32_t l_bref = m.fresh(), l_z2 = m.fresh();
        fn.if_cond(emit_has_bda(fn, blks_addr), l_z2, l_bref, l_z2);
        fn.label(l_bref);
        uint32_t bspan = fn.res(ptr_psb_block_ref_span, spv::Op::OpBitcast, blks_addr);
        uint32_t b_addr = fn.load_psb(m.t_v2u(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v2u()), bspan, m.c_i32(0), blk, m.c_i32(0)), 8);
        uint32_t b_cnt = fn.load_psb(m.t_u32(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_u32()), bspan, m.c_i32(0), blk, m.c_i32(1)), 4);
        uint32_t bx = fn.res(m.t_u32(), spv::Op::OpCompositeExtract, b_addr, 0u);
        uint32_t by = fn.res(m.t_u32(), spv::Op::OpCompositeExtract, b_addr, 1u);
        uint32_t valid = fn.res(m.t_u32(), spv::Op::OpSelect, emit_has_bda(fn, b_addr), m.c_u32(1u), m.c_u32(0u));
        fn.ret_val(fn.res(m.t_v4u(), spv::Op::OpCompositeConstruct, bx, by, b_cnt, valid));
        fn.label(l_z2);
        fn.branch(l_zero);
        fn.label(l_zero);
        fn.ret_val(m.c_v4u_zero());
        fn.finish(ptypes);
        return fn_read_block_ref;
    }

    uint32_t get_fn_read_alu_ref() {
        if (fn_read_alu_ref) return fn_read_alu_ref;
        FnBuilder fn(m, m.t_v4u(), {}, "read_alu_ref");
        fn_read_alu_ref = fn.fn_id;
        uint32_t st_addr = load_push_uvec2(fn, push_stage_member);
        uint32_t l_st = m.fresh(), l_zero = m.fresh();
        fn.if_cond(emit_has_bda(fn, st_addr), l_zero, l_st, l_zero);
        fn.label(l_st);
        uint32_t st_ptr = fn.res(ptr_psb_stage_data, spv::Op::OpBitcast, st_addr);
        uint32_t alu_addr = fn.load_psb(m.t_v2u(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v2u()), st_ptr, m.c_i32(0)), 8);
        uint32_t alu_cnt = fn.load_psb(m.t_u32(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_u32()), st_ptr, m.c_i32(4)), 4);
        uint32_t ax = fn.res(m.t_u32(), spv::Op::OpCompositeExtract, alu_addr, 0u);
        uint32_t ay = fn.res(m.t_u32(), spv::Op::OpCompositeExtract, alu_addr, 1u);
        uint32_t valid = fn.res(m.t_u32(), spv::Op::OpSelect, emit_has_bda(fn, alu_addr), m.c_u32(1u), m.c_u32(0u));
        fn.ret_val(fn.res(m.t_v4u(), spv::Op::OpCompositeConstruct, ax, ay, alu_cnt, valid));
        fn.label(l_zero);
        fn.ret_val(m.c_v4u_zero());
        fn.finish({});
        return fn_read_alu_ref;
    }

    uint32_t get_fn_read_vec4_ref() {
        if (fn_read_vec4_ref) return fn_read_vec4_ref;
        std::vector<uint32_t> ptypes{m.t_v4u(), m.t_u32()};
        FnBuilder fn(m, m.t_v4f(), ptypes, "read_vec4_ref");
        fn_read_vec4_ref = fn.fn_id;
        uint32_t ref = fn.params[0], uidx = fn.params[1];
        uint32_t valid = fn.res(m.t_bool(), spv::Op::OpINotEqual,
                                fn.res(m.t_u32(), spv::Op::OpCompositeExtract, ref, 3u), m.c_u32(0u));
        uint32_t cnt = fn.res(m.t_u32(), spv::Op::OpCompositeExtract, ref, 2u);
        uint32_t ok = fn.res(m.t_bool(), spv::Op::OpLogicalAnd, valid,
                             fn.res(m.t_bool(), spv::Op::OpULessThan, uidx, cnt));
        uint32_t l_load = m.fresh(), l_zero = m.fresh();
        fn.if_cond(ok, l_zero, l_load, l_zero);
        fn.label(l_load);
        uint32_t addr = fn.res(m.t_v2u(), spv::Op::OpVectorShuffle, ref, ref, 0u, 1u);
        uint32_t vspan = fn.res(ptr_psb_vec4_span, spv::Op::OpBitcast, addr);
        uint32_t uval = fn.load_psb(m.t_v4u(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v4u()), vspan, m.c_i32(0), uidx), 16);
        fn.ret_val(fn.res(m.t_v4f(), spv::Op::OpBitcast, uval));
        fn.label(l_zero);
        fn.ret_val(m.c_v4f_zero());
        fn.finish(ptypes);
        return fn_read_vec4_ref;
    }

    uint32_t load_static_vec(FnBuilder &fn, uint32_t addr, uint32_t offset) {
        const uint32_t span = fn.res(ptr_psb_vec4_span, spv::Op::OpBitcast, addr);
        const uint32_t ptr = m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v4u());
        const uint32_t bits = fn.load_psb(m.t_v4u(), fn.ac(ptr, span, m.c_i32(0), m.c_u32(offset)), 16);
        return fn.res(m.t_v4f(), spv::Op::OpBitcast, bits);
    }

    uint32_t emit_const_block_vec(FnBuilder &fn, uint32_t block, uint32_t const_addr) {
        const uint64_t cache_key = (uint64_t(block) << 32) | const_addr;
        if (!fn.terminated) {
            if (auto it = fn.bb_const_vec_cache.find(cache_key); it != fn.bb_const_vec_cache.end())
                return it->second;
        }
        if (block < abi::kMaxBlocks && (inline_block_mask & (1u << block))) {
            const auto &caps = is_vs ? vs_ref->caps : ps_ref->caps;
            if (const_addr >= caps.block_entries[block]) return m.c_v4f_zero();
            uint32_t offset = abi::kStageDataStride/16 + const_addr;
            for (uint32_t i = 0; i < block; ++i)
                if (inline_block_mask & (1u << i)) offset += caps.block_entries[i];
            const uint32_t addr = load_push_uvec2(fn, push_stage_member);
            const uint32_t v = load_static_vec(fn, addr, offset);
            if (!fn.terminated) fn.bb_const_vec_cache.emplace(cache_key, v);
            return v;
        }
        uint32_t bref = (block < 32u) ? fn.hoisted_block_ref[block] : 0u;
        if (!bref && !fn.terminated) {
            auto bit = fn.bb_block_ref_cache.find(block);
            if (bit != fn.bb_block_ref_cache.end()) bref = bit->second;
        }
        if (!bref) {
            bref = fn.hoisted_blks_addr
                ? fn.res(m.t_v4u(), spv::Op::OpFunctionCall, get_fn_read_block_ref_from(), fn.hoisted_blks_addr, m.c_u32(block))
                : fn.res(m.t_v4u(), spv::Op::OpFunctionCall, get_fn_read_block_ref(), m.c_u32(block));
            if (!fn.terminated) fn.bb_block_ref_cache.emplace(block, bref);
        }
        uint32_t v = fn.res(m.t_v4f(), spv::Op::OpFunctionCall, get_fn_read_vec4_ref(), bref, m.c_u32(const_addr));
        if (!fn.terminated) fn.bb_const_vec_cache.emplace(cache_key, v);
        return v;
    }

    uint32_t emit_const_alu_vec(FnBuilder &fn, uint32_t const_addr) {
        const uint64_t cache_key = (1ull << 48) | const_addr;
        if (!fn.terminated) {
            if (auto it = fn.bb_const_vec_cache.find(cache_key); it != fn.bb_const_vec_cache.end())
                return it->second;
        }
        if (register_binding != abi::RegisterBinding::Checked) {
            // Raster uploads the entire reflected register range. Relative reads keep their bounds check.
            const auto &caps = is_vs ? vs_ref->caps : ps_ref->caps;
            if (const_addr >= std::min(caps.alu_vector_count, 256u)) return m.c_v4f_zero();
            uint32_t addr;
            if (register_binding == abi::RegisterBinding::Push) {
                addr = load_push_uvec2(fn, is_vs ? 10 : 11);
            } else {
                const uint32_t data = fn.res(ptr_psb_stage_data, spv::Op::OpBitcast, load_push_uvec2(fn, push_stage_member));
                const uint32_t ptr = m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v2u());
                addr = fn.load_psb(m.t_v2u(), fn.ac(ptr, data, m.c_i32(0)), 8);
            }
            const uint32_t v = load_static_vec(fn, addr, const_addr);
            if (!fn.terminated) fn.bb_const_vec_cache.emplace(cache_key, v);
            return v;
        }
        uint32_t aref = fn.hoisted_alu_ref;
        if (!aref && !fn.terminated) aref = fn.bb_alu_ref;
        if (!aref) {
            aref = fn.res(m.t_v4u(), spv::Op::OpFunctionCall, get_fn_read_alu_ref());
            if (!fn.terminated) fn.bb_alu_ref = aref;
        }
        uint32_t v = fn.res(m.t_v4f(), spv::Op::OpFunctionCall, get_fn_read_vec4_ref(), aref, m.c_u32(const_addr));
        if (!fn.terminated) fn.bb_const_vec_cache.emplace(cache_key, v);
        return v;
    }

    uint32_t get_fn_read_loop() {
        if (fn_read_loop) return fn_read_loop;
        std::vector<uint32_t> ptypes{m.t_u32()};
        FnBuilder fn(m, m.t_v4u(), ptypes, "read_loop");
        fn_read_loop = fn.fn_id;
        uint32_t idx = fn.params[0];
        uint32_t st_addr = load_push_uvec2(fn, push_stage_member);
        uint32_t ok = fn.res(m.t_bool(), spv::Op::OpLogicalAnd,
                             fn.res(m.t_bool(), spv::Op::OpULessThan, idx, m.c_u32(8u)),
                             emit_has_bda(fn, st_addr));
        uint32_t l_st = m.fresh(), l_zero = m.fresh();
        fn.if_cond(ok, l_zero, l_st, l_zero);
        fn.label(l_st);
        uint32_t st_ptr = fn.res(ptr_psb_stage_data, spv::Op::OpBitcast, st_addr);
        uint32_t l_addr = fn.load_psb(m.t_v2u(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v2u()), st_ptr, m.c_i32(3)), 8);
        uint32_t l_load = m.fresh(), l_z2 = m.fresh();
        fn.if_cond(emit_has_bda(fn, l_addr), l_z2, l_load, l_z2);
        fn.label(l_load);
        uint32_t vspan = fn.res(ptr_psb_vec4_span, spv::Op::OpBitcast, l_addr);
        fn.ret_val(fn.load_psb(m.t_v4u(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v4u()), vspan, m.c_i32(0), idx), 16));
        fn.label(l_z2);
        fn.branch(l_zero);
        fn.label(l_zero);
        fn.ret_val(m.c_v4u_zero());
        fn.finish(ptypes);
        return fn_read_loop;
    }

    uint32_t get_fn_read_bools() {
        if (fn_read_bools) return fn_read_bools;
        FnBuilder fn(m, m.t_u32(), {}, "read_bools");
        fn_read_bools = fn.fn_id;
        uint32_t st_addr = load_push_uvec2(fn, push_stage_member);
        uint32_t l_ok = m.fresh(), l_z = m.fresh();
        fn.if_cond(emit_has_bda(fn, st_addr), l_z, l_ok, l_z);
        fn.label(l_ok);
        uint32_t st_ptr = fn.res(ptr_psb_stage_data, spv::Op::OpBitcast, st_addr);
        fn.ret_val(fn.load_psb(m.t_u32(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_u32()), st_ptr, m.c_i32(5)), 4));
        fn.label(l_z);
        fn.ret_val(m.c_u32(0u));
        fn.finish({});
        return fn_read_bools;
    }

    uint32_t get_fn_read_tex_rec() {
        if (fn_read_tex_rec) return fn_read_tex_rec;
        std::vector<uint32_t> ptypes{m.t_u32()};
        FnBuilder fn(m, t_tex_rec, ptypes, "read_tex_record");
        fn_read_tex_rec = fn.fn_id;
        uint32_t idx = fn.params[0];
        uint32_t def_rec = m.c_comp(t_tex_rec, {
            m.c_u32(0u), m.c_u32(abi::kSamplerlessSlot), m.c_u32(0u), m.c_u32(0u),
            m.c_comp(m.t_v4u(), {m.c_u32(0u), m.c_u32(1u), m.c_u32(2u), m.c_u32(3u)}),
            m.c_v4f_zero()
        });
        uint32_t st_addr = load_push_uvec2(fn, push_stage_member);
        uint32_t l_ok = m.fresh(), l_def = m.fresh();
        fn.if_cond(emit_has_bda(fn, st_addr), l_def, l_ok, l_def);
        fn.label(l_ok);
        uint32_t st_ptr = fn.res(ptr_psb_stage_data, spv::Op::OpBitcast, st_addr);
        uint32_t t_addr = fn.load_psb(m.t_v2u(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v2u()), st_ptr, m.c_i32(2)), 8);
        uint32_t l_load = m.fresh(), l_d2 = m.fresh();
        fn.if_cond(emit_has_bda(fn, t_addr), l_d2, l_load, l_d2);
        fn.label(l_load);
        uint32_t tspan = fn.res(ptr_psb_tex_rec_span, spv::Op::OpBitcast, t_addr);
        uint32_t rec_ptr = fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, t_tex_rec), tspan, m.c_i32(0), idx);
        fn.ret_val(fn.load_psb(t_tex_rec, rec_ptr, 16));
        fn.label(l_d2);
        fn.branch(l_def);
        fn.label(l_def);
        fn.ret_val(def_rec);
        fn.finish(ptypes);
        return fn_read_tex_rec;
    }

    uint32_t get_fn_map_comp() {
        if (fn_map_comp) return fn_map_comp;
        std::vector<uint32_t> ptypes{m.t_v4u(), m.t_v4u(), m.t_bool()};
        FnBuilder fn(m, m.t_v4u(), ptypes, "map_components_bits");
        fn_map_comp = fn.fn_id;
        uint32_t color = fn.params[0], sel = fn.params[1], int_view = fn.params[2];
        uint32_t c_arr_t = m.t_arr(m.t_u32(), 6);
        uint32_t v_c = fn.local_var(c_arr_t);
        uint32_t s7 = m.c_comp(m.t_v4u(), {m.c_u32(7u), m.c_u32(7u), m.c_u32(7u), m.c_u32(7u)});
        uint32_t s5 = m.c_comp(m.t_v4u(), {m.c_u32(5u), m.c_u32(5u), m.c_u32(5u), m.c_u32(5u)});
        uint32_t smasked = fn.res(m.t_v4u(), spv::Op::OpBitwiseAnd, sel, s7);
        uint32_t smin = fn.glsl(m.t_v4u(), GLSLstd450UMin, smasked, s5);
        uint32_t one_bits = fn.res(m.t_u32(), spv::Op::OpSelect, int_view, m.c_u32(1u), m.c_u32(abi::kLaneOneFloatBits));
        uint32_t c_init = fn.res(c_arr_t, spv::Op::OpCompositeConstruct,
                                 fn.res(m.t_u32(), spv::Op::OpCompositeExtract, color, 0u),
                                 fn.res(m.t_u32(), spv::Op::OpCompositeExtract, color, 1u),
                                 fn.res(m.t_u32(), spv::Op::OpCompositeExtract, color, 2u),
                                 fn.res(m.t_u32(), spv::Op::OpCompositeExtract, color, 3u),
                                 m.c_u32(0u), one_bits);
        fn.store(v_c, c_init);
        std::array<uint32_t, 4> out_c{};
        for (uint32_t i = 0; i < 4; ++i) {
            uint32_t si = fn.res(m.t_u32(), spv::Op::OpCompositeExtract, smin, i);
            out_c[i] = fn.load(m.t_u32(), fn.ac(m.t_ptr(spv::StorageClass::Function, m.t_u32()), v_c, si));
        }
        fn.ret_val(fn.res(m.t_v4u(), spv::Op::OpCompositeConstruct, out_c[0], out_c[1], out_c[2], out_c[3]));
        fn.finish(ptypes);
        return fn_map_comp;
    }

    uint32_t get_fn_cube_addr() {
        if (fn_cube_addr) return fn_cube_addr;
        using enum spv::Op;
        std::vector<uint32_t> ptypes{m.t_v3f(), m.t_v4f()};
        FnBuilder fn(m, m.t_v4f(), ptypes, "cube_address");
        fn_cube_addr = fn.fn_id;
        const auto f = m.t_f32(), u = m.t_u32(), b = m.t_bool();
        auto axis = [&](unsigned k) {
            auto v = fn.res(f, OpCompositeExtract, fn.params[0], k);
            auto exp = fn.res(u, OpBitwiseAnd, fn.res(u, OpBitcast, v), m.c_u32(0x7f800000u));
            return fn.res(f, OpSelect, fn.res(b, OpIEqual, exp, m.c_u32(0)), m.c_f32(0), v);
        };
        auto coord = [&](unsigned k, bool negate = false) {
            auto v = fn.res(f, OpCompositeExtract, fn.params[1], k);
            if (!negate) return v;
            return fn.res(f, OpBitcast, fn.res(u, OpBitwiseXor, fn.res(u, OpBitcast, v), m.c_u32(0x80000000u)));
        };
        auto select = [&](uint32_t test, uint32_t yes, uint32_t no) { return fn.res(f, OpSelect, test, yes, no); };
        auto x = axis(0), y = axis(1), z = axis(2);
        auto ax = fn.glsl(f, GLSLstd450FAbs, x), ay = fn.glsl(f, GLSLstd450FAbs, y), az = fn.glsl(f, GLSLstd450FAbs, z);
        auto z_major = fn.res(b, OpLogicalAnd, fn.res(b, OpFOrdGreaterThanEqual, az, ax), fn.res(b, OpFOrdGreaterThanEqual, az, ay));
        auto y_major = fn.res(b, OpLogicalAnd, fn.res(b, OpLogicalNot, z_major), fn.res(b, OpFOrdGreaterThanEqual, ay, ax));
        auto major = select(z_major, z, select(y_major, y, x));
        // Unordered directions fall through to the positive X face, even for a negative NaN.
        auto neg = fn.res(b, OpFOrdLessThan, major, m.c_f32(0));
        auto tc = select(y_major, select(neg, coord(0, true), coord(0)), coord(1, true));
        auto sc = select(z_major, select(neg, coord(3, true), coord(3)),
                         select(y_major, coord(3), select(neg, coord(2), coord(2, true))));
        auto face = select(z_major, m.c_f32(4), select(y_major, m.c_f32(2), m.c_f32(0)));
        face = fn.res(f, OpFAdd, face, select(neg, m.c_f32(1), m.c_f32(0)));
        fn.ret_val(fn.res(m.t_v4f(), OpCompositeConstruct, tc, sc, fn.res(f, OpFMul, m.c_f32(2), major), face));
        fn.finish(ptypes);
        return fn_cube_addr;
    }

    uint32_t get_fn_cube_dir() {
        if (fn_cube_dir) return fn_cube_dir;
        std::vector<uint32_t> ptypes{m.t_v3f()};
        FnBuilder fn(m, m.t_v3f(), ptypes, "cube_direction");
        fn_cube_dir = fn.fn_id;
        uint32_t c = fn.params[0];
        uint32_t f32 = m.t_f32(), v3 = m.t_v3f();
        uint32_t cx = fn.res(f32, spv::Op::OpCompositeExtract, c, 0u);
        uint32_t cy = fn.res(f32, spv::Op::OpCompositeExtract, c, 1u);
        uint32_t cz = fn.res(f32, spv::Op::OpCompositeExtract, c, 2u);
        // Break face ties without moving interior points across nearest texel boundaries.
        auto axis = [&](uint32_t v) {
            auto offset = fn.res(f32, spv::Op::OpFSub, v, m.c_f32(1.5f));
            auto tie = fn.res(m.t_bool(), spv::Op::OpFOrdEqual, fn.glsl(f32, GLSLstd450FAbs, offset), m.c_f32(0.5f));
            auto scale = fn.res(f32, spv::Op::OpSelect, tie, m.c_f32(1.99999988f), m.c_f32(2.f));
            return fn.res(f32, spv::Op::OpFMul, offset, scale);
        };
        uint32_t s = axis(cx), t = axis(cy);
        // The face uses the integer part after rounding to six fractional bits.
        uint32_t rounded = fn.res(f32, spv::Op::OpFAdd, cz, m.c_f32(1.f / 128));
        uint32_t face = fn.res(m.t_i32(), spv::Op::OpConvertFToS,
                               fn.glsl(f32, GLSLstd450FClamp, rounded, m.c_f32(0.f), m.c_f32(5.f)));
        uint32_t ns = fn.res(f32, spv::Op::OpFNegate, s), nt = fn.res(f32, spv::Op::OpFNegate, t);
        uint32_t c1 = m.c_f32(1.0f), cm1 = m.c_f32(-1.0f);
        uint32_t f0 = fn.res(v3, spv::Op::OpCompositeConstruct, c1, nt, ns);
        uint32_t f1 = fn.res(v3, spv::Op::OpCompositeConstruct, cm1, nt, s);
        uint32_t f2 = fn.res(v3, spv::Op::OpCompositeConstruct, s, c1, t);
        uint32_t f3 = fn.res(v3, spv::Op::OpCompositeConstruct, s, cm1, nt);
        uint32_t f4 = fn.res(v3, spv::Op::OpCompositeConstruct, s, nt, c1);
        uint32_t f5 = fn.res(v3, spv::Op::OpCompositeConstruct, ns, nt, cm1);
        uint32_t r = f5;
        r = fn.res(v3, spv::Op::OpSelect, fn.res(m.t_bool(), spv::Op::OpIEqual, face, m.c_i32(4)), f4, r);
        r = fn.res(v3, spv::Op::OpSelect, fn.res(m.t_bool(), spv::Op::OpIEqual, face, m.c_i32(3)), f3, r);
        r = fn.res(v3, spv::Op::OpSelect, fn.res(m.t_bool(), spv::Op::OpIEqual, face, m.c_i32(2)), f2, r);
        r = fn.res(v3, spv::Op::OpSelect, fn.res(m.t_bool(), spv::Op::OpIEqual, face, m.c_i32(1)), f1, r);
        r = fn.res(v3, spv::Op::OpSelect, fn.res(m.t_bool(), spv::Op::OpIEqual, face, m.c_i32(0)), f0, r);
        fn.ret_val(r);
        fn.finish(ptypes);
        return fn_cube_dir;
    }

    // The console's MULADD and DOT4 datapath (docs/graphics.md, "Multiply-add rounding") on integers. A value
    // is ivec4(sign, magnitude in units of 2^(exponent - 28), unbiased exponent, bits lost).
    uint32_t get_fn_latte_product() {
        if (fn_latte_product) return fn_latte_product;
        using enum spv::Op;
        uint32_t u32 = m.t_u32(), i32 = m.t_i32(), b_t = m.t_bool();
        std::vector<uint32_t> ptypes{u32, u32};
        FnBuilder fn(m, m.t_v4i(), ptypes, "latte_product");
        fn_latte_product = fn.fn_id;
        uint32_t a = fn.params[0], b = fn.params[1];
        auto mantissa = [&](uint32_t x) {
            uint32_t bits = fn.res(u32, OpBitwiseOr, fn.res(u32, OpBitwiseAnd, x, m.c_u32(0x7FFFFFu)), m.c_u32(0x800000u));
            return fn.res(u32, OpShiftLeftLogical, bits, m.c_u32(8u));
        };
        auto exponent = [&](uint32_t x) {
            return fn.res(u32, OpBitwiseAnd, fn.res(u32, OpShiftRightLogical, x, m.c_u32(23u)), m.c_u32(255u));
        };
        // The product truncated toward zero to 26 bits.
        uint32_t wide = fn.res(get_t_mul_u(), OpUMulExtended, mantissa(a), mantissa(b));
        uint32_t lo = fn.res(u32, OpCompositeExtract, wide, 0u), hi = fn.res(u32, OpCompositeExtract, wide, 1u);
        uint32_t top = fn.res(u32, OpShiftRightLogical, hi, m.c_u32(31u));
        uint32_t shift = fn.res(u32, OpIAdd, top, m.c_u32(5u));
        uint32_t below = fn.res(u32, OpISub, fn.res(u32, OpShiftLeftLogical, m.c_u32(1u), shift), m.c_u32(1u));
        below = fn.res(u32, OpBitwiseOr, fn.res(u32, OpBitwiseAnd, hi, below), lo);
        uint32_t lost = fn.res(i32, OpSelect, fn.res(b_t, OpINotEqual, below, m.c_u32(0u)), m.c_i32(1), m.c_i32(0));
        uint32_t magnitude = fn.res(u32, OpShiftLeftLogical, fn.res(u32, OpShiftRightLogical, hi, shift), m.c_u32(3u));
        uint32_t e = fn.res(u32, OpIAdd, fn.res(u32, OpIAdd, exponent(a), exponent(b)), top);
        e = fn.res(i32, OpISub, fn.res(i32, OpBitcast, e), m.c_i32(254));
        uint32_t sign = fn.res(u32, OpShiftRightLogical, fn.res(u32, OpBitwiseXor, a, b), m.c_u32(31u));
        fn.ret_val(fn.res(m.t_v4i(), OpCompositeConstruct, fn.res(i32, OpBitcast, sign), fn.res(i32, OpBitcast, magnitude),
                          e, lost));
        fn.finish(ptypes);
        return fn_latte_product;
    }

    // The exact sum truncated toward zero to 26 bits below the larger operand's exponent, or the carry's.
    uint32_t get_fn_latte_add() {
        if (fn_latte_add) return fn_latte_add;
        using enum spv::Op;
        uint32_t u32 = m.t_u32(), i32 = m.t_i32(), b_t = m.t_bool(), v4i = m.t_v4i();
        std::vector<uint32_t> ptypes{v4i, v4i};
        FnBuilder fn(m, v4i, ptypes, "latte_add");
        fn_latte_add = fn.fn_id;
        uint32_t x = fn.params[0], y = fn.params[1];
        uint32_t swap = fn.res(b_t, OpSLessThan, fn.res(i32, OpCompositeExtract, x, 2u), fn.res(i32, OpCompositeExtract, y, 2u));
        uint32_t h = fn.res(v4i, OpSelect, swap, y, x), l = fn.res(v4i, OpSelect, swap, x, y);
        uint32_t h_sign = fn.res(i32, OpCompositeExtract, h, 0u), h_mag = fn.res(i32, OpCompositeExtract, h, 1u);
        uint32_t h_exp = fn.res(i32, OpCompositeExtract, h, 2u);
        uint32_t l_sign = fn.res(i32, OpCompositeExtract, l, 0u), l_mag = fn.res(u32, OpBitcast, fn.res(i32, OpCompositeExtract, l, 1u));
        uint32_t gap = fn.glsl(i32, GLSLstd450SMin, fn.res(i32, OpISub, h_exp, fn.res(i32, OpCompositeExtract, l, 2u)), m.c_i32(31));
        uint32_t aligned = fn.res(i32, OpBitcast, fn.res(u32, OpShiftRightLogical, l_mag, gap));
        uint32_t mask = fn.res(u32, OpISub, fn.res(u32, OpShiftLeftLogical, m.c_u32(1u), gap), m.c_u32(1u));
        uint32_t l_lost = fn.res(b_t, OpINotEqual, fn.res(u32, OpBitwiseAnd, l_mag, mask), m.c_u32(0u));
        auto apply_sign = [&](uint32_t sign, uint32_t v) {
            return fn.res(i32, OpSelect, fn.res(b_t, OpINotEqual, sign, m.c_i32(0)), fn.res(i32, OpSNegate, v), v);
        };
        uint32_t sum = fn.res(i32, OpIAdd, apply_sign(h_sign, h_mag), apply_sign(l_sign, aligned));
        // Bits lost from an operand of the other sign borrow one unit from the sum.
        uint32_t negative = fn.res(b_t, OpSLessThan, sum, m.c_i32(0));
        uint32_t borrow = fn.res(b_t, OpLogicalNotEqual, negative, fn.res(b_t, OpINotEqual, l_sign, m.c_i32(0)));
        borrow = fn.res(b_t, OpLogicalAnd, borrow, fn.res(b_t, OpINotEqual, sum, m.c_i32(0)));
        borrow = fn.res(b_t, OpLogicalAnd, borrow, l_lost);
        uint32_t step = fn.res(i32, OpSelect, negative, m.c_i32(1), m.c_i32(-1));
        sum = fn.res(i32, OpIAdd, sum, fn.res(i32, OpSelect, borrow, step, m.c_i32(0)));
        uint32_t magnitude = fn.glsl(i32, GLSLstd450SAbs, sum);
        uint32_t carry = fn.res(b_t, OpSGreaterThanEqual, magnitude, m.c_i32(1 << 29));
        uint32_t unit = fn.res(i32, OpSelect, carry, m.c_i32(15), m.c_i32(7));
        uint32_t lost = fn.res(b_t, OpLogicalOr, l_lost,
                               fn.res(b_t, OpINotEqual, fn.res(i32, OpBitwiseAnd, magnitude, unit), m.c_i32(0)));
        magnitude = fn.res(i32, OpBitwiseAnd, magnitude, fn.res(i32, OpNot, unit));
        magnitude = fn.res(i32, OpSelect, carry, fn.res(i32, OpShiftRightArithmetic, magnitude, m.c_i32(1)), magnitude);
        uint32_t e = fn.res(i32, OpIAdd, h_exp, fn.res(i32, OpSelect, carry, m.c_i32(1), m.c_i32(0)));
        uint32_t sign = fn.res(i32, OpSelect, fn.res(b_t, OpSLessThan, sum, m.c_i32(0)), m.c_i32(1), m.c_i32(0));
        fn.ret_val(fn.res(v4i, OpCompositeConstruct, sign, magnitude, e,
                          fn.res(i32, OpSelect, lost, m.c_i32(1), m.c_i32(0))));
        fn.finish(ptypes);
        return fn_latte_add;
    }

    // Round to nearest, ties to even or away from zero, and flush below FLT_MIN after rounding.
    uint32_t get_fn_latte_round() {
        if (fn_latte_round) return fn_latte_round;
        using enum spv::Op;
        uint32_t u32 = m.t_u32(), i32 = m.t_i32(), b_t = m.t_bool(), f32 = m.t_f32();
        std::vector<uint32_t> ptypes{m.t_v4i(), b_t};
        FnBuilder fn(m, f32, ptypes, "latte_round");
        fn_latte_round = fn.fn_id;
        uint32_t v = fn.params[0], away = fn.params[1];
        uint32_t magnitude = fn.res(u32, OpBitcast, fn.res(i32, OpCompositeExtract, v, 1u));
        uint32_t msb = fn.glsl(i32, GLSLstd450FindUMsb, magnitude);
        uint32_t e = fn.res(i32, OpIAdd, fn.res(i32, OpCompositeExtract, v, 2u), fn.res(i32, OpISub, msb, m.c_i32(28)));
        uint32_t excess = fn.res(i32, OpISub, msb, m.c_i32(23));
        uint32_t right = fn.glsl(i32, GLSLstd450SMax, excess, m.c_i32(0));
        uint32_t left = fn.glsl(i32, GLSLstd450SMax, fn.res(i32, OpSNegate, excess), m.c_i32(0));
        uint32_t q = fn.res(u32, OpShiftLeftLogical, fn.res(u32, OpShiftRightLogical, magnitude, right), left);
        uint32_t one_right = fn.res(u32, OpShiftLeftLogical, m.c_u32(1u), right);
        uint32_t rest = fn.res(u32, OpBitwiseAnd, magnitude, fn.res(u32, OpISub, one_right, m.c_u32(1u)));
        uint32_t half = fn.res(u32, OpShiftRightLogical, one_right, m.c_u32(1u));
        uint32_t odd = fn.res(b_t, OpINotEqual, fn.res(u32, OpBitwiseAnd, q, m.c_u32(1u)), m.c_u32(0u));
        uint32_t tie_up = fn.res(b_t, OpLogicalAnd, fn.res(b_t, OpIEqual, rest, half), fn.res(b_t, OpLogicalOr, away, odd));
        uint32_t up = fn.res(b_t, OpLogicalOr, fn.res(b_t, OpUGreaterThan, rest, half), tie_up);
        up = fn.res(b_t, OpLogicalAnd, up, fn.res(b_t, OpSGreaterThan, right, m.c_i32(0)));
        q = fn.res(u32, OpIAdd, q, fn.res(u32, OpSelect, up, m.c_u32(1u), m.c_u32(0u)));
        uint32_t overflow = fn.res(b_t, OpIEqual, q, m.c_u32(1u << 24));
        q = fn.res(u32, OpSelect, overflow, fn.res(u32, OpShiftRightLogical, q, m.c_u32(1u)), q);
        e = fn.res(i32, OpIAdd, e, fn.res(i32, OpSelect, overflow, m.c_i32(1), m.c_i32(0)));
        uint32_t sign = fn.res(u32, OpShiftLeftLogical, fn.res(u32, OpBitcast, fn.res(i32, OpCompositeExtract, v, 0u)), m.c_u32(31u));
        uint32_t biased = fn.res(u32, OpShiftLeftLogical, fn.res(u32, OpBitcast, fn.res(i32, OpIAdd, e, m.c_i32(127))), m.c_u32(23u));
        uint32_t bits = fn.res(u32, OpBitwiseOr, fn.res(u32, OpBitwiseOr, sign, biased), fn.res(u32, OpBitwiseAnd, q, m.c_u32(0x7FFFFFu)));
        bits = fn.res(u32, OpSelect, fn.res(b_t, OpSGreaterThan, e, m.c_i32(127)),
                      fn.res(u32, OpBitwiseOr, sign, m.c_u32(0x7F800000u)), bits);
        bits = fn.res(u32, OpSelect, fn.res(b_t, OpSLessThan, e, m.c_i32(-126)), sign, bits);
        bits = fn.res(u32, OpSelect, fn.res(b_t, OpIEqual, magnitude, m.c_u32(0u)), m.c_u32(0u), bits);
        fn.ret_val(fn.res(f32, OpBitcast, bits));
        fn.finish(ptypes);
        return fn_latte_round;
    }

    uint32_t latte_exponent_is(FnBuilder &fn, uint32_t bits, uint32_t value) {
        return fn.res(m.t_bool(), spv::Op::OpIEqual, fn.res(m.t_u32(), spv::Op::OpBitwiseAnd, bits, m.c_u32(0x7F800000u)),
                      m.c_u32(value));
    }

    // MULADD of a finite nonzero product; native otherwise. The product does not overflow, so an infinite
    // addend passes through.
    uint32_t get_fn_latte_muladd() {
        if (fn_latte_muladd) return fn_latte_muladd;
        using enum spv::Op;
        uint32_t u32 = m.t_u32(), i32 = m.t_i32(), b_t = m.t_bool(), f32 = m.t_f32(), v4i = m.t_v4i();
        uint32_t product_fn = get_fn_latte_product(), add_fn = get_fn_latte_add(), round_fn = get_fn_latte_round();
        std::vector<uint32_t> ptypes{f32, f32, f32, f32};
        FnBuilder fn(m, f32, ptypes, "latte_muladd");
        fn_latte_muladd = fn.fn_id;
        uint32_t a = fn.res(u32, OpBitcast, fn.params[0]), b = fn.res(u32, OpBitcast, fn.params[1]);
        uint32_t c = fn.res(u32, OpBitcast, fn.params[2]), native = fn.params[3];
        uint32_t use_native = latte_exponent_is(fn, a, 0x7F800000u);
        use_native = fn.res(b_t, OpLogicalOr, use_native, latte_exponent_is(fn, b, 0x7F800000u));
        for (uint32_t x : {a, b}) use_native = fn.res(b_t, OpLogicalOr, use_native, latte_exponent_is(fn, x, 0u));
        uint32_t c_magnitude = fn.res(u32, OpBitwiseAnd, c, m.c_u32(0x7FFFFFFFu));
        uint32_t c_nan = fn.res(b_t, OpUGreaterThan, c_magnitude, m.c_u32(0x7F800000u));
        use_native = fn.res(b_t, OpLogicalOr, use_native, c_nan);
        uint32_t p = fn.res(v4i, OpFunctionCall, product_fn, a, b);
        uint32_t c_mag = fn.res(u32, OpBitwiseOr, fn.res(u32, OpBitwiseAnd, c, m.c_u32(0x7FFFFFu)), m.c_u32(0x800000u));
        uint32_t c_exp = fn.res(u32, OpBitwiseAnd, fn.res(u32, OpShiftRightLogical, c, m.c_u32(23u)), m.c_u32(255u));
        uint32_t cv = fn.res(v4i, OpCompositeConstruct, fn.res(i32, OpBitcast, fn.res(u32, OpShiftRightLogical, c, m.c_u32(31u))),
                             fn.res(i32, OpBitcast, fn.res(u32, OpShiftLeftLogical, c_mag, m.c_u32(5u))),
                             fn.res(i32, OpISub, fn.res(i32, OpBitcast, c_exp), m.c_i32(127)), m.c_i32(0));
        uint32_t sum = fn.res(v4i, OpFunctionCall, add_fn, p, cv);
        uint32_t c_zero = latte_exponent_is(fn, c, 0u);
        uint32_t v = fn.res(v4i, OpSelect, c_zero, p, sum);
        uint32_t lost = fn.res(i32, OpBitwiseOr, fn.res(i32, OpCompositeExtract, v, 3u), fn.res(i32, OpCompositeExtract, p, 3u));
        uint32_t r = fn.res(f32, OpFunctionCall, round_fn, v, fn.res(b_t, OpINotEqual, lost, m.c_i32(0)));
        r = fn.res(f32, OpSelect, fn.res(b_t, OpIEqual, c_magnitude, m.c_u32(0x7F800000u)), fn.params[2], r);
        fn.ret_val(fn.res(f32, OpSelect, use_native, native, r));
        fn.finish(ptypes);
        return fn_latte_muladd;
    }

    // DOT4 of finite operands: products from w to x into an accumulator at the largest exponent so far.
    // Only bits lost by the last add round ties away from zero. Native when no product is nonzero.
    uint32_t get_fn_latte_dot() {
        if (fn_latte_dot) return fn_latte_dot;
        using enum spv::Op;
        uint32_t u32 = m.t_u32(), i32 = m.t_i32(), b_t = m.t_bool(), f32 = m.t_f32(), v4i = m.t_v4i(), v4u = m.t_v4u();
        uint32_t product_fn = get_fn_latte_product(), add_fn = get_fn_latte_add(), round_fn = get_fn_latte_round();
        std::vector<uint32_t> ptypes{m.t_v4f(), m.t_v4f(), f32};
        FnBuilder fn(m, f32, ptypes, "latte_dot");
        fn_latte_dot = fn.fn_id;
        uint32_t a = fn.res(v4u, OpBitcast, fn.params[0]), b = fn.res(v4u, OpBitcast, fn.params[1]), native = fn.params[2];
        uint32_t special = m.c_bool(false), any_product = m.c_bool(false), last = m.c_bool(false);
        uint32_t acc = m.c_v4i_zero();
        for (uint32_t k = 4; k-- > 0;) {
            uint32_t x = fn.res(u32, OpCompositeExtract, a, k), y = fn.res(u32, OpCompositeExtract, b, k);
            special = fn.res(b_t, OpLogicalOr, special, latte_exponent_is(fn, x, 0x7F800000u));
            special = fn.res(b_t, OpLogicalOr, special, latte_exponent_is(fn, y, 0x7F800000u));
            uint32_t zero = fn.res(b_t, OpLogicalOr, latte_exponent_is(fn, x, 0u), latte_exponent_is(fn, y, 0u));
            uint32_t p = fn.res(v4i, OpFunctionCall, product_fn, x, y);
            if (k == 3) {
                acc = fn.res(v4i, OpSelect, zero, acc, p);
            } else {
                uint32_t empty = fn.res(b_t, OpIEqual, fn.res(i32, OpCompositeExtract, acc, 1u), m.c_i32(0));
                uint32_t sum = fn.res(v4i, OpFunctionCall, add_fn, acc, p);
                uint32_t added = fn.res(b_t, OpLogicalNot, fn.res(b_t, OpLogicalOr, zero, empty));
                last = fn.res(b_t, OpLogicalAnd, added, fn.res(b_t, OpINotEqual, fn.res(i32, OpCompositeExtract, sum, 3u), m.c_i32(0)));
                acc = fn.res(v4i, OpSelect, zero, acc, fn.res(v4i, OpSelect, empty, p, sum));
            }
            any_product = fn.res(b_t, OpLogicalOr, any_product, fn.res(b_t, OpLogicalNot, zero));
        }
        uint32_t r = fn.res(f32, OpFunctionCall, round_fn, acc, last);
        uint32_t use_native = fn.res(b_t, OpLogicalOr, special, fn.res(b_t, OpLogicalNot, any_product));
        fn.ret_val(fn.res(f32, OpSelect, use_native, native, r));
        fn.finish(ptypes);
        return fn_latte_dot;
    }

    uint32_t get_fn_border_idx() {
        if (fn_border_idx) return fn_border_idx;
        std::vector<uint32_t> ptypes{m.t_i32(), m.t_i32(), m.t_u32()};
        FnBuilder fn(m, m.t_i32(), ptypes, "border_index");
        fn_border_idx = fn.fn_id;
        uint32_t i = fn.params[0], sz = fn.params[1], mode = fn.params[2];
        uint32_t i32 = m.t_i32();
        uint32_t v_res = fn.local_var(i32, i);
        uint32_t l_m0 = m.fresh(), l_n0 = m.fresh(), l_m1 = m.fresh(), l_n1 = m.fresh(), l_done = m.fresh(), l_done_n0 = m.fresh();
        fn.if_cond(fn.res(m.t_bool(), spv::Op::OpIEqual, mode, m.c_u32(0u)), l_done, l_m0, l_n0);
        fn.label(l_m0);
        {
            uint32_t r0 = fn.res(i32, spv::Op::OpSRem, i, sz);
            uint32_t r1 = fn.res(i32, spv::Op::OpIAdd, r0, sz);
            fn.store(v_res, fn.res(i32, spv::Op::OpSRem, r1, sz));
            fn.branch(l_done);
        }
        fn.label(l_n0);
        {
            fn.if_cond(fn.res(m.t_bool(), spv::Op::OpIEqual, mode, m.c_u32(1u)), l_done_n0, l_m1, l_n1);
            fn.label(l_m1);
            {
                uint32_t sz2 = fn.res(i32, spv::Op::OpIMul, m.c_i32(2), sz);
                uint32_t p = fn.res(i32, spv::Op::OpSRem, fn.res(i32, spv::Op::OpIAdd, fn.res(i32, spv::Op::OpSRem, i, sz2), sz2), sz2);
                uint32_t mir = fn.res(i32, spv::Op::OpISub, fn.res(i32, spv::Op::OpISub, sz2, m.c_i32(1)), p);
                fn.store(v_res, fn.glsl(i32, GLSLstd450SMin, p, mir));
                fn.branch(l_done_n0);
            }
            fn.label(l_n1);
            {
                // Modes 3, 5 and 7 mirror once before they clamp.
                uint32_t odd = fn.res(m.t_bool(), spv::Op::OpINotEqual, fn.res(m.t_u32(), spv::Op::OpBitwiseAnd, mode, m.c_u32(1u)), m.c_u32(0u));
                uint32_t neg = fn.res(m.t_bool(), spv::Op::OpSLessThan, i, m.c_i32(0));
                uint32_t mi = fn.res(i32, spv::Op::OpSelect, fn.res(m.t_bool(), spv::Op::OpLogicalAnd, odd, neg),
                                     fn.res(i32, spv::Op::OpISub, m.c_i32(-1), i), i);
                uint32_t cl = fn.glsl(i32, GLSLstd450SClamp, mi, m.c_i32(0), fn.res(i32, spv::Op::OpISub, sz, m.c_i32(1)));
                uint32_t edge = fn.res(m.t_bool(), spv::Op::OpIEqual, fn.res(m.t_u32(), spv::Op::OpBitwiseOr, mode, m.c_u32(1u)), m.c_u32(3u));
                fn.store(v_res, fn.res(i32, spv::Op::OpSelect, edge, cl, mi));
                fn.branch(l_done_n0);
            }
            fn.label(l_done_n0);
            fn.branch(l_done);
        }
        fn.label(l_done);
        fn.ret_val(fn.load(i32, v_res));
        fn.finish(ptypes);
        return fn_border_idx;
    }

    // The texel bits at pos, or the border past the edge, of a 2D view in image array arr.
    uint32_t get_fn_border_tap(unsigned arr = 0) {
        if (fn_border_tap[arr]) return fn_border_tap[arr];
        uint32_t bidx = get_fn_border_idx();
        std::vector<uint32_t> ptypes{m.t_u32(), m.t_v2i(), m.t_v2i(), m.t_u32(), m.t_v4f(), m.t_i32()};
        FnBuilder fn(m, m.t_v4f(), ptypes, arr == 0 ? "border_tap_vk" : arr == 1 ? "border_tap_vk_S" : "border_tap_vk_U");
        fn_border_tap[arr] = fn.fn_id;
        uint32_t img = fn.params[0], pos = fn.params[1], sz = fn.params[2], wrap = fn.params[3], border = fn.params[4], mip = fn.params[5];
        uint32_t px = fn.res(m.t_i32(), spv::Op::OpCompositeExtract, pos, 0u);
        uint32_t py = fn.res(m.t_i32(), spv::Op::OpCompositeExtract, pos, 1u);
        uint32_t sx = fn.res(m.t_i32(), spv::Op::OpCompositeExtract, sz, 0u);
        uint32_t sy = fn.res(m.t_i32(), spv::Op::OpCompositeExtract, sz, 1u);
        uint32_t mx = fn.res(m.t_u32(), spv::Op::OpBitwiseAnd, wrap, m.c_u32(7u));
        uint32_t my = fn.res(m.t_u32(), spv::Op::OpBitwiseAnd, fn.res(m.t_u32(), spv::Op::OpShiftRightLogical, wrap, m.c_u32(3u)), m.c_u32(7u));
        uint32_t bx = fn.res(m.t_i32(), spv::Op::OpFunctionCall, bidx, px, sx, mx);
        uint32_t by = fn.res(m.t_i32(), spv::Op::OpFunctionCall, bidx, py, sy, my);
        uint32_t npos = fn.res(m.t_v2i(), spv::Op::OpCompositeConstruct, bx, by);
        uint32_t v2b = m.t_vec(m.t_bool(), 2);
        uint32_t lt0 = fn.res(m.t_bool(), spv::Op::OpAny, fn.res(v2b, spv::Op::OpSLessThan, npos, m.c_comp(m.t_v2i(), {m.c_i32(0), m.c_i32(0)})));
        uint32_t gesz = fn.res(m.t_bool(), spv::Op::OpAny, fn.res(v2b, spv::Op::OpSGreaterThanEqual, npos, sz));
        uint32_t oob = fn.res(m.t_bool(), spv::Op::OpLogicalOr, lt0, gesz);
        uint32_t l_oob = m.fresh(), l_fetch = m.fresh(), l_done = m.fresh();
        fn.if_cond(oob, l_done, l_oob, l_fetch);
        fn.label(l_oob);
        fn.ret_val(border);
        fn.label(l_fetch);
        uint32_t img_t = t_img_arr[arr];
        uint32_t img_ptr = fn.ac(m.t_ptr(spv::StorageClass::UniformConstant, img_t), v_img_arr[arr], img);
        uint32_t img_val = fn.load(img_t, img_ptr);
        const uint32_t texel_t = arr == 0 ? m.t_v4f() : arr == 1 ? m.t_vec(m.t_i32(), 4) : m.t_v4u();
        uint32_t texel = fn.res(texel_t, spv::Op::OpImageFetch, img_val, npos,
                                static_cast<uint32_t>(spv::ImageOperandsMask::Lod), mip);
        fn.ret_val(arr == 0 ? texel : fn.res(m.t_v4f(), spv::Op::OpBitcast, texel));
        fn.label(l_done);
        fn.ret_val(border);
        fn.finish(ptypes);
        return fn_border_tap[arr];
    }

    // a * (1 - t) + b * t for vec4 a and b, unfused.
    uint32_t emit_exact_mix(FnBuilder &fn, uint32_t a, uint32_t b, uint32_t t) {
        uint32_t t4 = fn.res(m.t_v4f(), spv::Op::OpCompositeConstruct, t, t, t, t);
        uint32_t s4 = fn.res(m.t_v4f(), spv::Op::OpFSub, m.c_comp(m.t_v4f(), {m.c_f32(1.0f), m.c_f32(1.0f), m.c_f32(1.0f), m.c_f32(1.0f)}), t4);
        uint32_t x = fn.res(m.t_v4f(), spv::Op::OpFMul, a, s4), y = fn.res(m.t_v4f(), spv::Op::OpFMul, b, t4);
        uint32_t r = fn.res(m.t_v4f(), spv::Op::OpFAdd, x, y);
        for (uint32_t id : {x, y, r}) m.decorate(id, spv::Decoration::NoContraction);
        return r;
    }

    // uv * size + offset, rounding the product before the offset.
    uint32_t emit_texel_position(FnBuilder &fn, uint32_t uv, uint32_t fsz, uint32_t foff) {
        uint32_t prod = fn.res(m.t_v2f(), spv::Op::OpFMul, uv, fsz);
        m.decorate(prod, spv::Decoration::NoContraction);
        uint32_t sum = fn.res(m.t_v2f(), spv::Op::OpFAdd, prod, foff);
        m.decorate(sum, spv::Decoration::NoContraction);
        return sum;
    }

    // Texel position of uv on a level of size sz. Half borders (modes 4 and 5) clamp to the outer texel edge,
    // where linear taps take half the border, and mode 5 mirrors once first.
    uint32_t emit_border_coord(FnBuilder &fn, uint32_t uv, uint32_t sz, uint32_t offset, uint32_t wrap) {
        uint32_t fsz = fn.res(m.t_v2f(), spv::Op::OpConvertSToF, sz);
        uint32_t foff = fn.res(m.t_v2f(), spv::Op::OpConvertSToF, offset);
        uint32_t p = emit_texel_position(fn, uv, fsz, foff);
        uint32_t mx = fn.res(m.t_u32(), spv::Op::OpBitwiseAnd, wrap, m.c_u32(7u));
        uint32_t my = fn.res(m.t_u32(), spv::Op::OpBitwiseAnd, fn.res(m.t_u32(), spv::Op::OpShiftRightLogical, wrap, m.c_u32(3u)), m.c_u32(7u));
        auto half_border = [&](uint32_t coord, uint32_t mode, uint32_t size) {
            uint32_t mirror = fn.res(m.t_bool(), spv::Op::OpIEqual, mode, m.c_u32(5u));
            coord = fn.res(m.t_f32(), spv::Op::OpSelect, mirror, fn.glsl(m.t_f32(), GLSLstd450FAbs, coord), coord);
            uint32_t half = fn.res(m.t_bool(), spv::Op::OpIEqual, fn.res(m.t_u32(), spv::Op::OpBitwiseOr, mode, m.c_u32(1u)), m.c_u32(5u));
            return fn.res(m.t_f32(), spv::Op::OpSelect, half, fn.glsl(m.t_f32(), GLSLstd450FClamp, coord, m.c_f32(0.0f), size), coord);
        };
        uint32_t px = half_border(fn.res(m.t_f32(), spv::Op::OpCompositeExtract, p, 0u), mx, fn.res(m.t_f32(), spv::Op::OpCompositeExtract, fsz, 0u));
        uint32_t py = half_border(fn.res(m.t_f32(), spv::Op::OpCompositeExtract, p, 1u), my, fn.res(m.t_f32(), spv::Op::OpCompositeExtract, fsz, 1u));
        return fn.res(m.t_v2f(), spv::Op::OpCompositeConstruct, px, py);
    }

    // GATHER4 through the software border: the four level 0 taps of the linear footprint in the hardware order
    // (x+1,y), (x,y+1), (x+1,y+1), (x,y), each reading view component `comp`, or their average for kTexGatherAverage.
    uint32_t get_fn_border_gather() {
        if (fn_border_gather) return fn_border_gather;
        uint32_t btap = get_fn_border_tap();
        std::vector<uint32_t> ptypes{m.t_u32(), m.t_v2f(), m.t_v2i(), m.t_u32(), m.t_v4f(), m.t_u32()};
        FnBuilder fn(m, m.t_v4f(), ptypes, "border_gather_vk");
        fn_border_gather = fn.fn_id;
        uint32_t img = fn.params[0], uv = fn.params[1], offset = fn.params[2], wrap = fn.params[3], border = fn.params[4], comp = fn.params[5];
        uint32_t img_t = t_img_arr[0];
        uint32_t img_val = fn.load(img_t, fn.ac(m.t_ptr(spv::StorageClass::UniformConstant, img_t), v_img_arr[0], img));
        uint32_t mip = m.c_i32(0);
        uint32_t sz = fn.res(m.t_v2i(), spv::Op::OpImageQuerySizeLod, img_val, mip);
        uint32_t p = emit_border_coord(fn, uv, sz, offset, wrap);
        uint32_t pm = fn.res(m.t_v2f(), spv::Op::OpFSub, p, m.c_comp(m.t_v2f(), {m.c_f32(0.5f), m.c_f32(0.5f)}));
        // The filters round the position to 1/64 texel and take their taps from it.
        uint32_t nearest = fn.res(m.t_bool(), spv::Op::OpIEqual, comp, m.c_u32(abi::kTexGatherNearest));
        uint32_t filter = fn.res(m.t_bool(), spv::Op::OpLogicalOr, nearest,
                                 fn.res(m.t_bool(), spv::Op::OpIEqual, comp, m.c_u32(abi::kTexGatherLinear)));
        uint32_t q = fn.res(m.t_v2i(), spv::Op::OpConvertFToS,
                            fn.glsl(m.t_v2f(), GLSLstd450RoundEven,
                                    fn.res(m.t_v2f(), spv::Op::OpFMul, pm, m.c_comp(m.t_v2f(), {m.c_f32(64.0f), m.c_f32(64.0f)}))));
        uint32_t filter2 = fn.res(m.t_vec(m.t_bool(), 2), spv::Op::OpCompositeConstruct, filter, filter);
        uint32_t ip = fn.res(m.t_v2i(), spv::Op::OpSelect, filter2,
                             fn.res(m.t_v2i(), spv::Op::OpShiftRightArithmetic, q, m.c_comp(m.t_v2i(), {m.c_i32(6), m.c_i32(6)})),
                             fn.res(m.t_v2i(), spv::Op::OpConvertFToS, fn.glsl(m.t_v2f(), GLSLstd450Floor, pm)));
        std::array<uint32_t, 4> taps{};
        const std::array<std::array<int32_t, 2>, 4> steps{{{1, 0}, {0, 1}, {1, 1}, {0, 0}}};
        for (unsigned k = 0; k < 4; ++k) {
            uint32_t at = fn.res(m.t_v2i(), spv::Op::OpIAdd, ip, m.c_comp(m.t_v2i(), {m.c_i32(steps[k][0]), m.c_i32(steps[k][1])}));
            taps[k] = fn.res(m.t_v4f(), spv::Op::OpFunctionCall, btap, img, at, sz, wrap, border, mip);
        }
        uint32_t quarter = m.c_comp(m.t_v4f(), {m.c_f32(0.25f), m.c_f32(0.25f), m.c_f32(0.25f), m.c_f32(0.25f)});
        uint32_t index = fn.glsl(m.t_u32(), GLSLstd450UMin, comp, m.c_u32(3u));
        std::array<uint32_t, 4> picked{}, averaged{};
        for (unsigned k = 0; k < 4; ++k) {
            picked[k] = fn.res(m.t_f32(), spv::Op::OpVectorExtractDynamic, taps[k], index);
            averaged[k] = fn.res(m.t_f32(), spv::Op::OpDot, taps[k], quarter);
        }
        uint32_t average = fn.res(m.t_bool(), spv::Op::OpIEqual, comp, m.c_u32(abi::kTexGatherAverage));
        uint32_t result = fn.res(m.t_v4f(), spv::Op::OpSelect, average,
                                 fn.res(m.t_v4f(), spv::Op::OpCompositeConstruct, averaged[0], averaged[1], averaged[2], averaged[3]),
                                 fn.res(m.t_v4f(), spv::Op::OpCompositeConstruct, picked[0], picked[1], picked[2], picked[3]));
        // The bilinear filter of the taps, or the nearest of them.
        uint32_t qf = fn.res(m.t_v2i(), spv::Op::OpBitwiseAnd, q, m.c_comp(m.t_v2i(), {m.c_i32(63), m.c_i32(63)}));
        uint32_t f = fn.res(m.t_v2f(), spv::Op::OpFMul, fn.res(m.t_v2f(), spv::Op::OpConvertSToF, qf),
                            m.c_comp(m.t_v2f(), {m.c_f32(1.0f / 64), m.c_f32(1.0f / 64)}));
        uint32_t stepped = fn.res(m.t_v2f(), spv::Op::OpSelect,
                                  fn.res(m.t_vec(m.t_bool(), 2), spv::Op::OpSGreaterThanEqual, qf, m.c_comp(m.t_v2i(), {m.c_i32(32), m.c_i32(32)})),
                                  m.c_comp(m.t_v2f(), {m.c_f32(1.0f), m.c_f32(1.0f)}), m.c_comp(m.t_v2f(), {m.c_f32(0.0f), m.c_f32(0.0f)}));
        f = fn.res(m.t_v2f(), spv::Op::OpSelect, fn.res(m.t_vec(m.t_bool(), 2), spv::Op::OpCompositeConstruct, nearest, nearest), stepped, f);
        uint32_t fx = fn.res(m.t_f32(), spv::Op::OpCompositeExtract, f, 0u), fy = fn.res(m.t_f32(), spv::Op::OpCompositeExtract, f, 1u);
        uint32_t filtered = emit_exact_mix(fn, emit_exact_mix(fn, taps[3], taps[0], fx), emit_exact_mix(fn, taps[1], taps[2], fx), fy);
        fn.ret_val(fn.res(m.t_v4f(), spv::Op::OpSelect, filter, filtered, result));
        fn.finish(ptypes);
        return fn_border_gather;
    }

    // A sample of one level through the software border. Integer views (arr 1 and 2) read the nearest texel.
    uint32_t get_fn_border_lvl(unsigned arr = 0) {
        if (fn_border_lvl[arr]) return fn_border_lvl[arr];
        uint32_t btap = get_fn_border_tap(arr);
        std::vector<uint32_t> ptypes{m.t_u32(), m.t_v2f(), m.t_v2i(), m.t_u32(), m.t_v4f(), m.t_i32()};
        FnBuilder fn(m, m.t_v4f(), ptypes, arr == 0 ? "border_level_vk" : arr == 1 ? "border_level_vk_S" : "border_level_vk_U");
        fn_border_lvl[arr] = fn.fn_id;
        uint32_t img = fn.params[0], uv = fn.params[1], offset = fn.params[2], wrap = fn.params[3], border = fn.params[4], mip = fn.params[5];
        uint32_t img_t = t_img_arr[arr];
        uint32_t img_val = fn.load(img_t, fn.ac(m.t_ptr(spv::StorageClass::UniformConstant, img_t), v_img_arr[arr], img));
        uint32_t sz = fn.res(m.t_v2i(), spv::Op::OpImageQuerySizeLod, img_val, mip);
        uint32_t p = emit_border_coord(fn, uv, sz, offset, wrap);

        uint32_t linear = arr ? m.c_bool(false)
            : fn.res(m.t_bool(), spv::Op::OpINotEqual, fn.res(m.t_u32(), spv::Op::OpBitwiseAnd, wrap, m.c_u32(64u)), m.c_u32(0u));
        uint32_t l_nn = m.fresh(), l_lin = m.fresh(), l_done = m.fresh();
        fn.if_cond(linear, l_done, l_lin, l_nn);
        fn.label(l_nn);
        {
            // A point sample in a half border mode reads the edge texel past the edge, after mode 5 mirrors
            // the texel index once.
            uint32_t raw = emit_texel_position(fn, uv, fn.res(m.t_v2f(), spv::Op::OpConvertSToF, sz),
                                               fn.res(m.t_v2f(), spv::Op::OpConvertSToF, offset));
            uint32_t ip = fn.res(m.t_v2i(), spv::Op::OpConvertFToS, fn.glsl(m.t_v2f(), GLSLstd450Floor, raw));
            auto half_point = [&](unsigned axis, uint32_t mode) {
                uint32_t i = fn.res(m.t_i32(), spv::Op::OpCompositeExtract, ip, axis);
                uint32_t size = fn.res(m.t_i32(), spv::Op::OpCompositeExtract, sz, axis);
                uint32_t flip = fn.res(m.t_bool(), spv::Op::OpLogicalAnd, fn.res(m.t_bool(), spv::Op::OpIEqual, mode, m.c_u32(5u)),
                                       fn.res(m.t_bool(), spv::Op::OpSLessThan, i, m.c_i32(0)));
                uint32_t mi = fn.res(m.t_i32(), spv::Op::OpSelect, flip, fn.res(m.t_i32(), spv::Op::OpISub, m.c_i32(-1), i), i);
                uint32_t edge = fn.glsl(m.t_i32(), GLSLstd450SClamp, mi, m.c_i32(0), fn.res(m.t_i32(), spv::Op::OpISub, size, m.c_i32(1)));
                uint32_t half = fn.res(m.t_bool(), spv::Op::OpIEqual, fn.res(m.t_u32(), spv::Op::OpBitwiseOr, mode, m.c_u32(1u)), m.c_u32(5u));
                return fn.res(m.t_i32(), spv::Op::OpSelect, half, edge, i);
            };
            uint32_t mx = fn.res(m.t_u32(), spv::Op::OpBitwiseAnd, wrap, m.c_u32(7u));
            uint32_t my = fn.res(m.t_u32(), spv::Op::OpBitwiseAnd, fn.res(m.t_u32(), spv::Op::OpShiftRightLogical, wrap, m.c_u32(3u)), m.c_u32(7u));
            ip = fn.res(m.t_v2i(), spv::Op::OpCompositeConstruct, half_point(0, mx), half_point(1, my));
            fn.ret_val(fn.res(m.t_v4f(), spv::Op::OpFunctionCall, btap, img, ip, sz, wrap, border, mip));
        }
        fn.label(l_lin);
        {
            uint32_t half = m.c_comp(m.t_v2f(), {m.c_f32(0.5f), m.c_f32(0.5f)});
            uint32_t pm = fn.res(m.t_v2f(), spv::Op::OpFSub, p, half);
            uint32_t fl = fn.glsl(m.t_v2f(), GLSLstd450Floor, pm);
            uint32_t ip = fn.res(m.t_v2i(), spv::Op::OpConvertFToS, fl);
            uint32_t fr = fn.glsl(m.t_v2f(), GLSLstd450Fract, pm);
            uint32_t fx = fn.res(m.t_f32(), spv::Op::OpCompositeExtract, fr, 0u);
            uint32_t fy = fn.res(m.t_f32(), spv::Op::OpCompositeExtract, fr, 1u);
            uint32_t fx4 = fn.res(m.t_v4f(), spv::Op::OpCompositeConstruct, fx, fx, fx, fx);
            uint32_t fy4 = fn.res(m.t_v4f(), spv::Op::OpCompositeConstruct, fy, fy, fy, fy);
            uint32_t o10 = m.c_comp(m.t_v2i(), {m.c_i32(1), m.c_i32(0)});
            uint32_t o01 = m.c_comp(m.t_v2i(), {m.c_i32(0), m.c_i32(1)});
            uint32_t o11 = m.c_comp(m.t_v2i(), {m.c_i32(1), m.c_i32(1)});
            uint32_t t00 = fn.res(m.t_v4f(), spv::Op::OpFunctionCall, btap, img, ip, sz, wrap, border, mip);
            uint32_t t10 = fn.res(m.t_v4f(), spv::Op::OpFunctionCall, btap, img, fn.res(m.t_v2i(), spv::Op::OpIAdd, ip, o10), sz, wrap, border, mip);
            uint32_t t01 = fn.res(m.t_v4f(), spv::Op::OpFunctionCall, btap, img, fn.res(m.t_v2i(), spv::Op::OpIAdd, ip, o01), sz, wrap, border, mip);
            uint32_t t11 = fn.res(m.t_v4f(), spv::Op::OpFunctionCall, btap, img, fn.res(m.t_v2i(), spv::Op::OpIAdd, ip, o11), sz, wrap, border, mip);
            uint32_t a = fn.glsl(m.t_v4f(), GLSLstd450FMix, t00, t10, fx4);
            uint32_t b = fn.glsl(m.t_v4f(), GLSLstd450FMix, t01, t11, fx4);
            fn.ret_val(fn.glsl(m.t_v4f(), GLSLstd450FMix, a, b, fy4));
        }
        fn.label(l_done);
        fn.ret_val(border);
        fn.finish(ptypes);
        return fn_border_lvl[arr];
    }

    uint32_t emit_depth_compare(FnBuilder &fn, uint32_t ref, uint32_t texel, uint32_t func) {
        const uint32_t b = m.t_bool(), f32 = m.t_f32();
        uint32_t d = fn.res(f32, spv::Op::OpCompositeExtract, texel, 0u);
        auto is = [&](uint32_t op) { return fn.res(b, spv::Op::OpIEqual, func, m.c_u32(op)); };
        auto both = [&](uint32_t x, uint32_t y) { return fn.res(b, spv::Op::OpLogicalAnd, x, y); };
        auto either = [&](uint32_t x, uint32_t y) { return fn.res(b, spv::Op::OpLogicalOr, x, y); };
        uint32_t pass = is(7u);
        pass = either(pass, both(is(1u), fn.res(b, spv::Op::OpFOrdLessThan, ref, d)));
        pass = either(pass, both(is(2u), fn.res(b, spv::Op::OpFOrdEqual, ref, d)));
        pass = either(pass, both(is(3u), fn.res(b, spv::Op::OpFOrdLessThanEqual, ref, d)));
        pass = either(pass, both(is(4u), fn.res(b, spv::Op::OpFOrdGreaterThan, ref, d)));
        pass = either(pass, both(is(5u), fn.res(b, spv::Op::OpFUnordNotEqual, ref, d)));
        pass = either(pass, both(is(6u), fn.res(b, spv::Op::OpFOrdGreaterThanEqual, ref, d)));
        return fn.res(f32, spv::Op::OpSelect, pass, m.c_f32(1.0f), m.c_f32(0.0f));
    }

    // The software compare of one level: ref against the point texel or the four linear taps, which weigh their
    // results at the position rounded to 1/64 texel. func is a VkCompareOp.
    uint32_t get_fn_compare_lvl() {
        if (fn_compare_lvl) return fn_compare_lvl;
        uint32_t btap = get_fn_border_tap(), blvl = get_fn_border_lvl();
        std::vector<uint32_t> ptypes{m.t_u32(), m.t_v2f(), m.t_v2i(), m.t_u32(), m.t_v4f(), m.t_f32(), m.t_u32(), m.t_i32()};
        FnBuilder fn(m, m.t_f32(), ptypes, "compare_level_vk");
        fn_compare_lvl = fn.fn_id;
        uint32_t img = fn.params[0], uv = fn.params[1], offset = fn.params[2], wrap = fn.params[3], border = fn.params[4],
                 ref = fn.params[5], func = fn.params[6], mip = fn.params[7];
        const uint32_t b = m.t_bool(), f32 = m.t_f32();
        auto compare = [&](uint32_t texel) { return emit_depth_compare(fn, ref, texel, func); };
        uint32_t linear = fn.res(b, spv::Op::OpINotEqual, fn.res(m.t_u32(), spv::Op::OpBitwiseAnd, wrap, m.c_u32(64u)), m.c_u32(0u));
        uint32_t l_point = m.fresh(), l_lin = m.fresh(), l_done = m.fresh();
        fn.if_cond(linear, l_done, l_lin, l_point);
        fn.label(l_point);
        fn.ret_val(compare(fn.res(m.t_v4f(), spv::Op::OpFunctionCall, blvl, img, uv, offset, wrap, border, mip)));
        fn.label(l_lin);
        {
            uint32_t img_t = t_img_arr[0];
            uint32_t img_val = fn.load(img_t, fn.ac(m.t_ptr(spv::StorageClass::UniformConstant, img_t), v_img_arr[0], img));
            uint32_t sz = fn.res(m.t_v2i(), spv::Op::OpImageQuerySizeLod, img_val, mip);
            uint32_t pm = fn.res(m.t_v2f(), spv::Op::OpFSub, emit_border_coord(fn, uv, sz, offset, wrap),
                                 m.c_comp(m.t_v2f(), {m.c_f32(0.5f), m.c_f32(0.5f)}));
            uint32_t q = fn.res(m.t_v2i(), spv::Op::OpConvertFToS,
                                fn.glsl(m.t_v2f(), GLSLstd450RoundEven,
                                        fn.res(m.t_v2f(), spv::Op::OpFMul, pm, m.c_comp(m.t_v2f(), {m.c_f32(64.0f), m.c_f32(64.0f)}))));
            uint32_t ip = fn.res(m.t_v2i(), spv::Op::OpShiftRightArithmetic, q, m.c_comp(m.t_v2i(), {m.c_i32(6), m.c_i32(6)}));
            uint32_t f = fn.res(m.t_v2f(), spv::Op::OpFMul,
                                fn.res(m.t_v2f(), spv::Op::OpConvertSToF,
                                       fn.res(m.t_v2i(), spv::Op::OpBitwiseAnd, q, m.c_comp(m.t_v2i(), {m.c_i32(63), m.c_i32(63)}))),
                                m.c_comp(m.t_v2f(), {m.c_f32(1.0f / 64), m.c_f32(1.0f / 64)}));
            auto tap = [&](int32_t x, int32_t y) {
                uint32_t at = fn.res(m.t_v2i(), spv::Op::OpIAdd, ip, m.c_comp(m.t_v2i(), {m.c_i32(x), m.c_i32(y)}));
                return compare(fn.res(m.t_v4f(), spv::Op::OpFunctionCall, btap, img, at, sz, wrap, border, mip));
            };
            uint32_t t00 = tap(0, 0), t10 = tap(1, 0), t01 = tap(0, 1), t11 = tap(1, 1);
            auto mix = [&](uint32_t a, uint32_t c, uint32_t t) {
                uint32_t x = fn.res(f32, spv::Op::OpFMul, a, fn.res(f32, spv::Op::OpFSub, m.c_f32(1.0f), t));
                uint32_t y = fn.res(f32, spv::Op::OpFMul, c, t);
                uint32_t r = fn.res(f32, spv::Op::OpFAdd, x, y);
                for (uint32_t id : {x, y, r}) m.decorate(id, spv::Decoration::NoContraction);
                return r;
            };
            uint32_t fx = fn.res(f32, spv::Op::OpCompositeExtract, f, 0u), fy = fn.res(f32, spv::Op::OpCompositeExtract, f, 1u);
            fn.ret_val(mix(mix(t00, t10, fx), mix(t01, t11, fx), fy));
        }
        fn.label(l_done);
        fn.ret_val(m.c_f32(0.0f));
        fn.finish(ptypes);
        return fn_compare_lvl;
    }

    // x / (2^m - 1) correctly rounded, in integers: the console's normalized result for m of 1 to 10
    // and 13 to 16. The reciprocal repeats every m bits, so x times its first W bits holds the
    // quotient with enough bits to round once. Callers select the result away for other widths, but
    // the clamp keeps the division defined: lavapipe traps on an integer division by zero.
    uint32_t emit_unorm_bits(FnBuilder &fn, uint32_t x, uint32_t width) {
        using enum spv::Op;
        const auto u = m.t_u32();
        const auto m_bits = fn.glsl(u, GLSLstd450UClamp, width, m.c_u32(1), m.c_u32(31));
        const auto w = fn.res(u, OpISub, m.c_u32(32), fn.res(u, OpUMod, m.c_u32(32), m_bits));
        const auto ones = fn.res(u, OpShiftRightLogical, m.c_u32(0xFFFFFFFFu), fn.res(u, OpISub, m.c_u32(32), w));
        const auto max = fn.res(u, OpISub, fn.res(u, OpShiftLeftLogical, m.c_u32(1), m_bits), m.c_u32(1));
        const auto y = fn.res(u, OpIMul, x, fn.res(u, OpUDiv, ones, max));
        const auto msb = fn.res(u, OpBitcast, fn.glsl(m.t_i32(), GLSLstd450FindUMsb, y));
        const auto g = fn.res(u, OpBitwiseOr, fn.res(u, OpShiftLeftLogical, y, fn.res(u, OpISub, m.c_u32(31), msb)), m.c_u32(1));
        const auto exponent = fn.res(u, OpShiftLeftLogical, fn.res(u, OpIAdd, fn.res(u, OpISub, m.c_u32(126), w), msb), m.c_u32(23));
        const auto mantissa = fn.res(u, OpShiftRightLogical, fn.res(u, OpIAdd, fn.res(u, OpShiftRightLogical, g, m.c_u32(7)), m.c_u32(1)),
                                     m.c_u32(1));
        return fn.res(u, OpSelect, fn.res(m.t_bool(), OpIEqual, y, m.c_u32(0)), m.c_u32(0), fn.res(u, OpIAdd, exponent, mantissa));
    }

    // A signed or unsigned normalized lane of width bits. SNORM reads max(v / (2^(n-1) - 1), -1) and
    // NO_ZERO (2v + 1) / (2^n - 1).
    uint32_t emit_norm_lane(FnBuilder &fn, uint32_t raw, uint32_t width, uint32_t is_signed, uint32_t no_zero) {
        using enum spv::Op;
        const auto u = m.t_u32(), i = m.t_i32(), b = m.t_bool();
        const auto sh = fn.res(u, OpISub, m.c_u32(32), width);
        const auto sv = fn.res(i, OpShiftRightArithmetic, fn.res(i, OpShiftLeftLogical, fn.res(i, OpBitcast, raw), sh), sh);
        const auto t = fn.res(i, OpIAdd, fn.res(i, OpShiftLeftLogical, sv, m.c_i32(1)), m.c_i32(1));
        const auto value = fn.res(i, OpSelect, no_zero, t, sv);
        const auto clamp = fn.res(b, OpLogicalAnd, fn.res(b, OpLogicalNot, no_zero),
                                  fn.res(b, OpIEqual, fn.res(u, OpBitcast, sv),
                                         fn.res(u, OpShiftLeftLogical, m.c_u32(0xFFFFFFFFu), fn.res(u, OpISub, width, m.c_u32(1)))));
        const auto x = fn.res(u, OpSelect, is_signed, fn.res(u, OpBitcast, fn.glsl(i, GLSLstd450SAbs, value)), raw);
        const auto m_bits = fn.res(u, OpSelect, fn.res(b, OpLogicalAnd, is_signed, fn.res(b, OpLogicalNot, no_zero)),
                                   fn.res(u, OpISub, width, m.c_u32(1)), width);
        const auto sign = fn.res(u, OpSelect, fn.res(b, OpLogicalAnd, is_signed, fn.res(b, OpSLessThan, value, m.c_i32(0))),
                                 m.c_u32(0x80000000u), m.c_u32(0));
        const auto r = fn.res(u, OpBitwiseOr, sign, emit_unorm_bits(fn, x, m_bits));
        return fn.res(u, OpSelect, fn.res(b, OpLogicalAnd, is_signed, clamp), m.c_u32(0xBF800000u), r);
    }

    uint32_t get_fn_convert_fetch_lane() {
        if (fn_convert_fetch_lane) return fn_convert_fetch_lane;
        using enum spv::Op;
        std::vector<uint32_t> ptypes{m.t_u32(), m.t_u32(), m.t_u32(), m.t_bool(), m.t_bool()};
        FnBuilder fn(m, m.t_u32(), ptypes, "convert_fetch_lane");
        fn_convert_fetch_lane = fn.fn_id;
        uint32_t raw = fn.params[0], bits = fn.params[1], num_fmt = fn.params[2], is_signed = fn.params[3];
        uint32_t no_zero = fn.params[4];
        const auto u = m.t_u32(), i = m.t_i32(), f = m.t_f32(), b = m.t_bool();
        const auto sh = fn.res(u, OpISub, m.c_u32(32u), bits);
        const auto sv = fn.res(i, OpShiftRightArithmetic, fn.res(i, OpShiftLeftLogical, fn.res(i, OpBitcast, raw), sh), sh);
        const auto integer = fn.res(u, OpSelect, is_signed, fn.res(u, OpBitcast, sv), raw);
        const auto scaled = fn.res(u, OpBitcast, fn.res(f, OpSelect, is_signed, fn.res(f, OpConvertSToF, sv), fn.res(f, OpConvertUToF, raw)));
        // 32-bit lanes pass through. The normalized decode costs a division, so only its lanes run it.
        const auto narrow = fn.res(b, OpULessThan, bits, m.c_u32(32u));
        const auto cheap = fn.res(u, OpSelect, narrow,
                                  fn.res(u, OpSelect, fn.res(b, OpIEqual, num_fmt, m.c_u32(1u)), integer, scaled), raw);
        const auto normalized = fn.res(b, OpLogicalAnd, narrow,
                                       fn.res(b, OpLogicalAnd, fn.res(b, OpINotEqual, num_fmt, m.c_u32(1u)),
                                              fn.res(b, OpINotEqual, num_fmt, m.c_u32(2u))));
        const uint32_t l_norm = m.fresh(), l_other = m.fresh();
        fn.if_cond(normalized, l_other, l_norm, l_other);
        fn.label(l_norm);
        fn.ret_val(emit_norm_lane(fn, raw, bits, is_signed, no_zero));
        fn.label(l_other);
        fn.ret_val(cheap);
        fn.finish(ptypes);
        return fn_convert_fetch_lane;
    }

    // A float with a 5-bit exponent and mbits of mantissa. Bit mbits + 5 is the sign of a half.
    uint32_t get_fn_decode_small_float() {
        if (fn_decode_small_float) return fn_decode_small_float;
        using enum spv::Op;
        std::vector<uint32_t> ptypes{m.t_u32(), m.t_u32()};
        FnBuilder fn(m, m.t_u32(), ptypes, "decode_small_float");
        fn_decode_small_float = fn.fn_id;
        const auto u = m.t_u32(), b = m.t_bool();
        const uint32_t raw = fn.params[0], mbits = fn.params[1];
        const auto sign = fn.res(u, OpShiftLeftLogical,
                                 fn.res(u, OpBitFieldUExtract, raw, fn.res(u, OpIAdd, mbits, m.c_u32(5)), m.c_u32(1)), m.c_u32(31));
        const auto e = fn.res(u, OpBitFieldUExtract, raw, mbits, m.c_u32(5));
        const auto mant = fn.res(u, OpBitFieldUExtract, raw, m.c_u32(0), mbits);
        const auto normal = fn.res(u, OpBitwiseOr,
                                   fn.res(u, OpShiftLeftLogical, fn.res(u, OpIAdd, e, m.c_u32(112)), m.c_u32(23)),
                                   fn.res(u, OpShiftLeftLogical, mant, fn.res(u, OpISub, m.c_u32(23), mbits)));
        const auto msb = fn.res(u, OpBitcast, fn.glsl(m.t_i32(), GLSLstd450FindUMsb, mant));
        const auto denormal = fn.res(u, OpBitwiseOr,
                                     fn.res(u, OpShiftLeftLogical, fn.res(u, OpISub, fn.res(u, OpIAdd, msb, m.c_u32(113)), mbits), m.c_u32(23)),
                                     fn.res(u, OpBitwiseAnd, fn.res(u, OpShiftLeftLogical, mant, fn.res(u, OpISub, m.c_u32(23), msb)),
                                            m.c_u32(0x7FFFFF)));
        const auto has_mant = fn.res(b, OpINotEqual, mant, m.c_u32(0));
        auto r = fn.res(u, OpSelect, fn.res(b, OpIEqual, e, m.c_u32(0)), fn.res(u, OpSelect, has_mant, denormal, m.c_u32(0)), normal);
        r = fn.res(u, OpBitwiseOr, sign, r);
        const auto special = fn.res(u, OpSelect, has_mant, m.c_u32(0xFFC00000u), fn.res(u, OpBitwiseOr, sign, m.c_u32(0x7F800000u)));
        fn.ret_val(fn.res(u, OpSelect, fn.res(b, OpIEqual, e, m.c_u32(31)), special, r));
        fn.finish(ptypes);
        return fn_decode_small_float;
    }

    // One lane of a fetched element: raw holds width bits, kind is an abi::FetchLaneKind.
    uint32_t get_fn_fetch_lane() {
        if (fn_fetch_lane) return fn_fetch_lane;
        using enum spv::Op;
        const uint32_t conv_fn = get_fn_convert_fetch_lane(), float_fn = get_fn_decode_small_float();
        const auto u = m.t_u32(), b = m.t_bool();
        std::vector<uint32_t> ptypes{u, u, u, u, b, b, u};
        FnBuilder fn(m, u, ptypes, "fetch_lane");
        fn_fetch_lane = fn.fn_id;
        const uint32_t raw = fn.params[0], width = fn.params[1], kind = fn.params[2], num = fn.params[3];
        const uint32_t sign = fn.params[4], no_zero = fn.params[5];
        const auto l_int = m.fresh(), l_float = m.fresh(), l_done = m.fresh();
        const auto is_float = fn.res(b, OpLogicalAnd, fn.res(b, OpUGreaterThanEqual, kind, m.c_u32(1)),
                                     fn.res(b, OpULessThanEqual, kind, m.c_u32(2)));
        fn.if_cond(is_float, l_done, l_float, l_int);
        fn.label(l_float);
        {
            // RGB9E5 scales all three mantissas by 2^(exponent - 24).
            const auto shared = m.fresh(), separate = m.fresh();
            fn.if_cond(fn.res(b, OpIEqual, width, m.c_u32(9)), separate, shared, separate);
            fn.label(shared);
            const auto exponent = fn.res(u, OpShiftRightLogical, fn.params[6], m.c_u32(27));
            const auto bits = fn.res(u, OpShiftLeftLogical, fn.res(u, OpIAdd, exponent, m.c_u32(103)), m.c_u32(23));
            const auto f = m.t_f32();
            fn.ret_val(fn.res(u, OpBitcast, fn.res(f, OpFMul, fn.res(f, OpConvertUToF, raw), fn.res(f, OpBitcast, bits))));
            fn.label(separate);
            // A half has a sign bit above its 5-bit exponent; the unsigned floats do not.
            const auto mbits = fn.res(u, OpISub, width, fn.res(u, OpSelect, fn.res(b, OpIEqual, kind, m.c_u32(1)), m.c_u32(6), m.c_u32(5)));
            fn.ret_val(fn.res(u, OpFunctionCall, float_fn, raw, mbits));
        }
        fn.label(l_int);
        {
            // Packed lanes narrower than 6 bits always read unsigned.
            const auto wide = fn.res(b, OpUGreaterThanEqual, width, m.c_u32(6));
            fn.ret_val(fn.res(u, OpFunctionCall, conv_fn, raw, width, num,
                              fn.res(b, OpLogicalAnd, sign, wide), fn.res(b, OpLogicalAnd, no_zero, wide)));
        }
        fn.label(l_done);
        fn.ret_val(m.c_u32(0));
        fn.finish(ptypes);
        return fn_fetch_lane;
    }

    uint32_t fetch_word(FnBuilder &fn, uint32_t buf_ptr, uint32_t widx, uint32_t swap_b, uint32_t swap_h) {
        const uint32_t u32 = m.t_u32();
        uint32_t wptr = fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, u32), buf_ptr, m.c_i32(0), widx);
        uint32_t w = fn.load_psb(u32, wptr, 4);
        uint32_t lo_b = fn.res(u32, spv::Op::OpShiftLeftLogical, fn.res(u32, spv::Op::OpBitwiseAnd, w, m.c_u32(0x00FF00FFu)), m.c_u32(8u));
        uint32_t hi_b = fn.res(u32, spv::Op::OpBitwiseAnd, fn.res(u32, spv::Op::OpShiftRightLogical, w, m.c_u32(8u)), m.c_u32(0x00FF00FFu));
        uint32_t wb = fn.res(u32, spv::Op::OpSelect, swap_b, fn.res(u32, spv::Op::OpBitwiseOr, lo_b, hi_b), w);
        uint32_t wh = fn.res(u32, spv::Op::OpBitwiseOr,
                             fn.res(u32, spv::Op::OpShiftLeftLogical, wb, m.c_u32(16u)),
                             fn.res(u32, spv::Op::OpShiftRightLogical, wb, m.c_u32(16u)));
        return fn.res(u32, spv::Op::OpSelect, swap_h, wh, wb);
    }

    // Emit only the loads and conversions for this layout. The generic byte decoder
    // otherwise gets inlined once per attribute before the driver can fold its branches.
    uint32_t fixed_fetch(FnBuilder &fn, const abi::FetchLayout &layout, uint32_t rec, uint32_t vertex, uint32_t instance) {
        using enum spv::Op;
        const auto fmt = layout.format & abi::kFetchDataFormatMask;
        const auto mode = abi::IndexMode((layout.format & abi::kFetchIndexModeMask) >> abi::kFetchIndexModeShift);
        const auto num = abi::FetchNumFormat((layout.format & abi::kFetchNumFormatMask) >> abi::kFetchNumFormatShift);
        const bool sign = layout.format & abi::kFetchSignedBit;
        const bool no_zero = sign && (layout.format & abi::kFetchSrfNoZeroBit);
        if (!(layout.format & abi::kFetchEndianEnableBit) || mode == abi::IndexMode::Missing) return 0;
        unsigned words;
        switch (fmt) {
        case 0x0e: words = 1; break;
        case 0x1e: words = 2; break;
        case 0x30: words = 3; break;
        case 0x23: words = 4; break;
        case 0x22:
            if (num != abi::FetchNumFormat::Integer) return 0;
            words = 4;
            break;
        case 0x10: words = 1; break;
        case 0x20: words = 2; break;
        case 0x1a: case 0x19: case 0x1b: case 0x0f:
            if (num != abi::FetchNumFormat::Normalized) return 0;
            words = 1;
            break;
        default: return 0;
        }
        const auto u = m.t_u32(), i = m.t_i32(), b = m.t_bool();
        const auto zero = m.c_u32(0), one = m.c_u32(num == abi::FetchNumFormat::Integer ? abi::kLaneOneIntBits : abi::kLaneOneFloatBits);
        auto selected = [&](const std::array<uint32_t,6> &lanes, unsigned k) {
            return lanes[abi::normalize_fetch_selector(layout.selectors >> (3*k))];
        };
        // An element outside the buffer reads zero in every lane before the selects.
        const std::array<uint32_t,6> outside{zero,zero,zero,zero,zero,one};
        const auto result = fn.local_var(m.t_v4u(), m.c_comp(m.t_v4u(), {selected(outside,0), selected(outside,1), selected(outside,2),
                                                                         selected(outside,3)}));
        auto field = [&](unsigned n) { return fn.res(u, OpCompositeExtract, rec, n); };
        const auto addr = fn.res(m.t_v2u(), OpCompositeExtract, rec, 0u);
        // The index wraps at 32 bits. An instance divided by a zero step rate is 0.
        uint32_t elem = zero;
        if (mode == abi::IndexMode::Vertex) {
            elem = fn.res(u, OpBitcast, vertex);
        } else if (mode == abi::IndexMode::InstanceDivided) {
            const auto divisor = field(4);
            elem = fn.res(u, OpSelect, fn.res(b, OpINotEqual, divisor, zero),
                          fn.res(u, OpUDiv, instance, fn.glsl(u, GLSLstd450UMax, divisor, m.c_u32(1))), zero);
        }
        auto offset = abi::FetchIndexOffset((layout.format & abi::kFetchIndexOffsetMask) >> abi::kFetchIndexOffsetShift);
        if (offset == abi::FetchIndexOffset::Natural)
            offset = mode == abi::IndexMode::Vertex ? abi::FetchIndexOffset::BaseVertex : abi::FetchIndexOffset::StartInstance;
        if (offset == abi::FetchIndexOffset::BaseVertex)
            elem = fn.res(u, OpIAdd, elem, fn.res(u, OpBitcast, fn.load(i, fn.ac(m.t_ptr(spv::StorageClass::PushConstant, i), v_push, m.c_i32(6)))));
        else if (offset == abi::FetchIndexOffset::StartInstance)
            elem = fn.res(u, OpIAdd, elem, fn.load(u, fn.ac(m.t_ptr(spv::StorageClass::PushConstant, u), v_push, m.c_i32(7))));
        const auto length = field(1);
        const auto bytes = fn.res(u, OpIAdd, field(3), fn.res(u, OpIMul, elem, field(2)));
        const auto inside = fn.res(b, OpLogicalAnd, fn.res(b, OpULessThanEqual, bytes, length),
                                   fn.res(b, OpUGreaterThanEqual, fn.res(u, OpISub, length, bytes), m.c_u32(4 * words)));
        const auto load = m.fresh(), done = m.fresh();
        fn.if_cond(inside, done, load, done);
        fn.label(load);
        // The console reads elements of 4 bytes or more from the word their address rounds down to.
        const auto ptr = fn.res(ptr_psb_word_span, OpBitcast, addr);
        const auto base = fn.res(u, OpShiftRightLogical, bytes, m.c_u32(2));
        // 8IN64 swaps like 8IN16, as in the generic fetch.
        auto endian = (layout.format & abi::kFetchEndianMask) >> abi::kFetchEndianShift;
        if (endian == 3) endian = 1;
        std::array<uint32_t,6> lanes{zero,zero,zero,one,zero,one};
        for (unsigned n = 0; n < words; ++n) {
            const auto word = fetch_word(fn, ptr, fn.res(u, OpIAdd, base, m.c_u32(n)),
                                         m.c_bool(endian == 1 || endian == 2), m.c_bool(endian >= 2));
            if (fmt == 0x10 || fmt == 0x20) {
                for (unsigned k = 0; k < 2; ++k)
                    lanes[2*n+k] = fn.res(u, OpFunctionCall, get_fn_decode_small_float(),
                                          fn.res(u, OpBitFieldUExtract, word, m.c_u32(16 * k), m.c_u32(16)), m.c_u32(10));
            } else if (fmt == 0x1a || fmt == 0x19 || fmt == 0x1b || fmt == 0x0f) {
                const auto desc = abi::fetch_format_desc(fmt);
                for (unsigned k = 0; k < desc.lanes; ++k) {
                    // Packed lanes narrower than 6 bits always read unsigned.
                    const bool wide = desc.widths[k] >= 6;
                    const auto raw = fn.res(u, OpBitFieldUExtract, word, m.c_u32(desc.shifts[k]), m.c_u32(desc.widths[k]));
                    lanes[k] = emit_norm_lane(fn, raw, m.c_u32(desc.widths[k]), m.c_bool(sign && wide), m.c_bool(no_zero && wide));
                }
            } else {
                lanes[n] = word;
            }
        }
        const unsigned stored = fmt == 0x0e ? 1 : fmt == 0x1e || fmt == 0x10 || fmt == 0x0f ? 2 : fmt == 0x30 ? 3 : 4;
        for (unsigned k = stored; k < 4; ++k) lanes[k] = lanes[k % stored];
        fn.store(result, fn.res(m.t_v4u(), OpCompositeConstruct, selected(lanes,0), selected(lanes,1), selected(lanes,2), selected(lanes,3)));
        fn.branch(done);
        fn.label(done);
        return fn.res(m.t_v4f(), OpBitcast, fn.load(m.t_v4u(), result));
    }

    uint32_t get_fn_pull_attr() {
        if (fn_pull_attr) return fn_pull_attr;
        uint32_t lane_fn = get_fn_fetch_lane();
        std::vector<uint32_t> ptypes{t_fetch_rec, m.t_i32(), m.t_u32()};
        FnBuilder fn(m, m.t_v4f(), ptypes, "pull_attribute");
        fn_pull_attr = fn.fn_id;
        uint32_t rec = fn.params[0], local_v = fn.params[1], local_inst = fn.params[2];
        uint32_t u32 = m.t_u32(), b_t = m.t_bool();

        uint32_t rec_addr = fn.res(m.t_v2u(), spv::Op::OpCompositeExtract, rec, 0u);
        uint32_t rec_len = fn.res(u32, spv::Op::OpCompositeExtract, rec, 1u);
        uint32_t rec_stride = fn.res(u32, spv::Op::OpCompositeExtract, rec, 2u);
        uint32_t rec_off = fn.res(u32, spv::Op::OpCompositeExtract, rec, 3u);
        uint32_t rec_div = fn.res(u32, spv::Op::OpCompositeExtract, rec, 4u);
        uint32_t rec_fmt = fn.res(u32, spv::Op::OpCompositeExtract, rec, 5u);
        uint32_t rec_sel = fn.res(u32, spv::Op::OpCompositeExtract, rec, 6u);

        uint32_t data_fmt = fn.res(u32, spv::Op::OpBitwiseAnd, rec_fmt, m.c_u32(0x3Fu));
        uint32_t num_fmt = fn.res(u32, spv::Op::OpBitwiseAnd, fn.res(u32, spv::Op::OpShiftRightLogical, rec_fmt, m.c_u32(6u)), m.c_u32(3u));
        uint32_t is_signed = fn.res(b_t, spv::Op::OpINotEqual, fn.res(u32, spv::Op::OpBitwiseAnd, rec_fmt, m.c_u32(0x100u)), m.c_u32(0u));
        uint32_t no_zero = fn.res(b_t, spv::Op::OpINotEqual, fn.res(u32, spv::Op::OpBitwiseAnd, rec_fmt, m.c_u32(abi::kFetchSrfNoZeroBit)), m.c_u32(0u));
        uint32_t endian_mode = fn.res(u32, spv::Op::OpBitwiseAnd, fn.res(u32, spv::Op::OpShiftRightLogical, rec_fmt, m.c_u32(9u)), m.c_u32(3u));
        uint32_t fetch_endian = fn.res(b_t, spv::Op::OpINotEqual, fn.res(u32, spv::Op::OpBitwiseAnd, rec_fmt, m.c_u32(0x800u)), m.c_u32(0u));
        uint32_t index_mode = fn.res(u32, spv::Op::OpBitwiseAnd, fn.res(u32, spv::Op::OpShiftRightLogical, rec_fmt, m.c_u32(12u)), m.c_u32(3u));

        uint32_t one_bits = fn.res(u32, spv::Op::OpSelect, fn.res(b_t, spv::Op::OpIEqual, num_fmt, m.c_u32(1u)),
                                   m.c_u32(abi::kLaneOneIntBits), m.c_u32(abi::kLaneOneFloatBits));
        uint32_t missing_val = fn.res(m.t_v4f(), spv::Op::OpBitcast,
                                      fn.res(m.t_v4u(), spv::Op::OpCompositeConstruct, m.c_u32(0u), m.c_u32(0u), m.c_u32(0u), one_bits));

        uint32_t bad_hdr = fn.res(b_t, spv::Op::OpIEqual, index_mode, m.c_u32(3u));
        auto early_ret_if = [&](uint32_t cond, uint32_t val) {
            uint32_t l_then = m.fresh(), l_cont = m.fresh();
            fn.if_cond(cond, l_cont, l_then, l_cont);
            fn.label(l_then);
            fn.ret_val(val);
            fn.label(l_cont);
        };

        early_ret_if(bad_hdr, missing_val);

        // The index wraps at 32 bits. An instance divided by a zero step rate is 0.
        const auto has_divisor = fn.res(b_t, spv::Op::OpINotEqual, rec_div, m.c_u32(0u));
        const auto divided = fn.res(u32, spv::Op::OpSelect, has_divisor,
                                    fn.res(u32, spv::Op::OpUDiv, local_inst, fn.glsl(u32, GLSLstd450UMax, rec_div, m.c_u32(1u))), m.c_u32(0u));
        const auto vertex_mode = fn.res(b_t, spv::Op::OpIEqual, index_mode, m.c_u32(0u));
        const auto source = fn.res(u32, spv::Op::OpSelect, vertex_mode, fn.res(u32, spv::Op::OpBitcast, local_v),
                                   fn.res(u32, spv::Op::OpSelect, fn.res(b_t, spv::Op::OpIEqual, index_mode, m.c_u32(1u)), divided, m.c_u32(0u)));
        auto offset_kind = fn.res(u32, spv::Op::OpBitFieldUExtract, rec_fmt, m.c_u32(abi::kFetchIndexOffsetShift), m.c_u32(2u));
        offset_kind = fn.res(u32, spv::Op::OpSelect, fn.res(b_t, spv::Op::OpIEqual, offset_kind, m.c_u32(0u)),
                             fn.res(u32, spv::Op::OpSelect, vertex_mode, m.c_u32(1u), m.c_u32(2u)), offset_kind);
        const auto base_vertex = fn.res(u32, spv::Op::OpBitcast,
                                        fn.load(m.t_i32(), fn.ac(m.t_ptr(spv::StorageClass::PushConstant, m.t_i32()), v_push, m.c_i32(6))));
        const auto start_instance = fn.load(u32, fn.ac(m.t_ptr(spv::StorageClass::PushConstant, u32), v_push, m.c_i32(7)));
        const auto index_offset = fn.res(u32, spv::Op::OpSelect, fn.res(b_t, spv::Op::OpIEqual, offset_kind, m.c_u32(1u)), base_vertex,
                                         fn.res(u32, spv::Op::OpSelect, fn.res(b_t, spv::Op::OpIEqual, offset_kind, m.c_u32(2u)),
                                                start_instance, m.c_u32(0u)));
        const auto elem = fn.res(u32, spv::Op::OpIAdd, source, index_offset);
        uint32_t byte_off = fn.res(u32, spv::Op::OpIAdd, rec_off, fn.res(u32, spv::Op::OpIMul, elem, rec_stride));

        using enum spv::Op;
        // Bitmap offsets and strides count bits within endian-swapped words.
        const auto bitmap = fn.res(b_t, OpULessThan, fn.res(u32, OpISub, data_fmt, m.c_u32(0x25)), m.c_u32(2));
        const auto reverse = fn.res(b_t, OpIEqual, data_fmt, m.c_u32(0x26));
        const auto bit = fn.res(u32, OpBitwiseXor, fn.res(u32, OpBitwiseAnd, byte_off, m.c_u32(31)),
                                fn.res(u32, OpSelect, reverse, m.c_u32(7), m.c_u32(0)));
        byte_off = fn.res(u32, OpSelect, bitmap, fn.res(u32, OpShiftLeftLogical,
                          fn.res(u32, OpShiftRightLogical, byte_off, m.c_u32(5)), m.c_u32(2)), byte_off);
        if (!v_fetch_descs) {
            std::vector<uint32_t> descs;
            for (uint32_t d : abi::kFetchFormatDescs) descs.push_back(m.c_u32(d));
            const auto t_descs = m.t_arr(u32, uint32_t(descs.size()));
            v_fetch_descs = m.global_var(spv::StorageClass::Private, t_descs, "fetch_descs", m.c_comp(t_descs, descs));
        }
        const auto desc = fn.load(u32, fn.ac(m.t_ptr(spv::StorageClass::Private, u32), v_fetch_descs, data_fmt));
        const auto elem_bytes = fn.res(u32, OpBitFieldUExtract, desc, m.c_u32(abi::kFetchDescBytesShift), m.c_u32(5));
        early_ret_if(fn.res(b_t, OpIEqual, elem_bytes, m.c_u32(0)),
                     m.c_comp(m.t_v4f(), {m.c_f32(0.0f), m.c_f32(0.0f), m.c_f32(0.0f), m.c_f32(1.0f)}));
        const auto lanes = fn.res(u32, OpIAdd, fn.res(u32, OpBitFieldUExtract, desc, m.c_u32(abi::kFetchDescLanesShift), m.c_u32(2)), m.c_u32(1));
        const auto kind = fn.res(u32, OpBitFieldUExtract, desc, m.c_u32(abi::kFetchDescKindShift), m.c_u32(2));
        const auto natural_swap = fn.res(u32, OpBitFieldUExtract, desc, m.c_u32(abi::kFetchDescSwapShift), m.c_u32(2));
        const auto mode_swap = fn.res(b_t, OpLogicalOr, fetch_endian, fn.res(b_t, OpIEqual, natural_swap, m.c_u32(0)));
        const auto mode_mask = fn.res(u32, OpSelect, fn.res(b_t, OpIEqual, endian_mode, m.c_u32(2)), m.c_u32(3),
                                      fn.res(u32, OpSelect, fn.res(b_t, OpINotEqual, endian_mode, m.c_u32(0)), m.c_u32(1), m.c_u32(0)));
        const auto xor_mask = fn.res(u32, OpSelect, mode_swap, mode_mask, natural_swap);
        // An element that does not end inside the buffer reads zero in every lane.
        const auto inside = fn.res(b_t, OpLogicalAnd, fn.res(b_t, OpULessThanEqual, byte_off, rec_len),
                                   fn.res(b_t, OpUGreaterThanEqual, fn.res(u32, OpISub, rec_len, byte_off), elem_bytes));
        std::array<uint32_t, 4> v_lane{};
        for (uint32_t k = 0; k < 4; ++k) v_lane[k] = fn.local_var(u32, m.c_u32(0));
        const auto l_fetch = m.fresh(), l_fetched = m.fresh();
        const auto reads = fn.res(b_t, OpINotEqual, desc, m.c_u32(abi::kFetchZeroWords));
        fn.if_cond(fn.res(b_t, OpLogicalAnd, inside, reads), l_fetched, l_fetch, l_fetched);
        fn.label(l_fetch);

        const auto buf_ptr = fn.res(ptr_psb_word_span, OpBitcast, rec_addr);
        const auto swap_b = fn.res(b_t, OpINotEqual, fn.res(u32, OpBitwiseAnd, xor_mask, m.c_u32(1)), m.c_u32(0));
        const auto swap_h = fn.res(b_t, OpINotEqual, fn.res(u32, OpBitwiseAnd, xor_mask, m.c_u32(2)), m.c_u32(0));
        const auto t_words = m.t_arr(u32, 4);
        const auto p_word = m.t_ptr(spv::StorageClass::Function, u32);
        const auto v_words = fn.local_var(t_words, m.c_comp(t_words, {m.c_u32(0), m.c_u32(0), m.c_u32(0), m.c_u32(0)}));
        // The address rounds down to the element size, or to a word for elements of 4 bytes or more.
        const auto align = fn.res(u32, OpSelect, fn.res(b_t, OpUGreaterThanEqual, elem_bytes, m.c_u32(4)), m.c_u32(4),
                                  fn.res(u32, OpSelect, fn.res(b_t, OpIEqual, elem_bytes, m.c_u32(2)), m.c_u32(2), m.c_u32(1)));
        const auto read_off = fn.res(u32, OpBitwiseAnd, byte_off, fn.res(u32, OpNot, fn.res(u32, OpISub, align, m.c_u32(1))));
        const auto word_count = fn.res(u32, OpShiftRightLogical, elem_bytes, m.c_u32(2));
        const auto wbase = fn.res(u32, OpShiftRightLogical, read_off, m.c_u32(2));
        const auto whole_words = fn.res(b_t, OpIEqual, fn.res(u32, OpBitwiseAnd, fn.res(u32, OpBitwiseOr, read_off, elem_bytes), m.c_u32(3)),
                                        m.c_u32(0));
        auto counted_loop = [&](uint32_t count, auto &&body) {
            const auto v_i = fn.local_var(u32, m.c_u32(0));
            const auto head = m.fresh(), loop_body = m.fresh(), cont = m.fresh(), merge = m.fresh();
            fn.branch(head);
            fn.label(head);
            const auto i = fn.load(u32, v_i);
            const auto more = fn.res(b_t, OpULessThan, i, count);
            fn.loop_merge(merge, cont);
            fn.branch_cond(more, loop_body, merge);
            fn.label(loop_body);
            body(i);
            fn.branch(cont);
            fn.label(cont);
            fn.store(v_i, fn.res(u32, OpIAdd, i, m.c_u32(1)));
            fn.branch(head);
            fn.label(merge);
        };
        const auto l_words = m.fresh(), l_bytes = m.fresh(), l_loaded = m.fresh();
        fn.if_cond(whole_words, l_loaded, l_words, l_bytes);
        fn.label(l_words);
        counted_loop(word_count, [&](uint32_t j) {
            fn.store(fn.ac(p_word, v_words, j), fetch_word(fn, buf_ptr, fn.res(u32, OpIAdd, wbase, j), swap_b, swap_h));
        });
        fn.branch(l_loaded);
        fn.label(l_bytes);
        counted_loop(elem_bytes, [&](uint32_t i) {
            // Swap the byte address within its word, even for a sub-word element.
            const auto off = fn.res(u32, OpBitwiseXor, fn.res(u32, OpIAdd, read_off, i), xor_mask);
            const auto wptr = fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, u32), buf_ptr, m.c_i32(0),
                                    fn.res(u32, OpShiftRightLogical, off, m.c_u32(2)));
            const auto shift = fn.res(u32, OpShiftLeftLogical, fn.res(u32, OpBitwiseAnd, off, m.c_u32(3)), m.c_u32(3));
            const auto byte = fn.res(u32, OpBitFieldUExtract, fn.load_psb(u32, wptr, 4), shift, m.c_u32(8));
            const auto dst = fn.ac(p_word, v_words, fn.res(u32, OpShiftRightLogical, i, m.c_u32(2)));
            const auto shifted = fn.res(u32, OpShiftLeftLogical, byte, fn.res(u32, OpShiftLeftLogical, fn.res(u32, OpBitwiseAnd, i, m.c_u32(3)), m.c_u32(3)));
            fn.store(dst, fn.res(u32, OpBitwiseOr, fn.load(u32, dst), shifted));
        });
        fn.branch(l_loaded);
        fn.label(l_loaded);

        // 32-bit integer lanes pass through; skip the per-lane decode for them.
        const auto width0 = fn.res(u32, OpIAdd, fn.res(u32, OpBitFieldUExtract, desc, m.c_u32(0), m.c_u32(5)), m.c_u32(1));
        const auto raw_words = fn.res(b_t, OpLogicalAnd, fn.res(b_t, OpIEqual, kind, m.c_u32(0)), fn.res(b_t, OpIEqual, width0, m.c_u32(32)));
        for (uint32_t k = 0; k < 4; ++k) fn.store(v_lane[k], fn.load(u32, fn.ac(p_word, v_words, m.c_u32(k))));
        const auto l_decode = m.fresh(), l_decoded = m.fresh();
        fn.if_cond(raw_words, l_decoded, l_decoded, l_decode);
        fn.label(l_decode);
        {
            uint32_t shift = fn.res(u32, OpSelect, bitmap, bit, m.c_u32(0));
            const auto zero_kind = fn.res(b_t, OpIEqual, kind, m.c_u32(uint32_t(abi::FetchLaneKind::Zero)));
            // Only stored lanes decode: the width of a lane past them is a placeholder.
            for (uint32_t k = 0; k < 4; ++k) {
                const auto width = fn.res(u32, OpIAdd, fn.res(u32, OpBitFieldUExtract, desc, m.c_u32(5 * k), m.c_u32(5)), m.c_u32(1));
                const auto l_lane = m.fresh(), l_next = m.fresh();
                if (k) {
                    fn.if_cond(fn.res(b_t, OpULessThan, m.c_u32(k), lanes), l_next, l_lane, l_next);
                    fn.label(l_lane);
                }
                const auto word = fn.load(u32, fn.ac(p_word, v_words, fn.res(u32, OpShiftRightLogical, shift, m.c_u32(5))));
                auto raw = fn.res(u32, OpBitFieldUExtract, word, fn.res(u32, OpBitwiseAnd, shift, m.c_u32(31)), width);
                raw = fn.res(u32, OpSelect, zero_kind, m.c_u32(0), raw);
                fn.store(v_lane[k], fn.res(u32, OpFunctionCall, lane_fn, raw, width, kind, num_fmt, is_signed, no_zero, word));
                if (k) {
                    fn.branch(l_next);
                    fn.label(l_next);
                }
                shift = fn.res(u32, OpIAdd, shift, width);
            }
            fn.branch(l_decoded);
        }
        fn.label(l_decoded);
        {
            // A lane the format does not store repeats stored component k mod n.
            const auto l0 = fn.load(u32, v_lane[0]);
            const auto l1 = fn.res(u32, OpSelect, fn.res(b_t, OpIEqual, lanes, m.c_u32(1u)), l0, fn.load(u32, v_lane[1]));
            fn.store(v_lane[1], l1);
            fn.store(v_lane[2], fn.res(u32, OpSelect, fn.res(b_t, OpULessThanEqual, lanes, m.c_u32(2u)), l0, fn.load(u32, v_lane[2])));
            const auto l3 = fn.res(u32, OpSelect, fn.res(b_t, OpULessThan, lanes, m.c_u32(4u)),
                                   fn.res(u32, OpSelect, fn.res(b_t, OpIEqual, lanes, m.c_u32(2u)), l1, l0), fn.load(u32, v_lane[3]));
            fn.store(v_lane[3], fn.res(u32, OpSelect, fn.res(b_t, OpINotEqual, fn.res(u32, OpBitwiseAnd, desc, m.c_u32(abi::kFetchDescOneW)),
                                                                m.c_u32(0)), one_bits, l3));
        }
        fn.branch(l_fetched);
        fn.label(l_fetched);
        uint32_t r0 = fn.load(u32, v_lane[0]);
        uint32_t r1 = fn.load(u32, v_lane[1]);
        uint32_t r2 = fn.load(u32, v_lane[2]);
        uint32_t r3 = fn.load(u32, v_lane[3]);
        uint32_t rsel12 = fn.res(u32, spv::Op::OpBitwiseAnd, rec_sel, m.c_u32(0xFFFu));
        uint32_t l_id = m.fresh(), l_swz = m.fresh();
        fn.if_cond(fn.res(b_t, spv::Op::OpIEqual, rsel12, m.c_u32(0x688u)), l_swz, l_id, l_swz);
        fn.label(l_id);
        fn.ret_val(fn.res(m.t_v4f(), spv::Op::OpBitcast, fn.res(m.t_v4u(), spv::Op::OpCompositeConstruct, r0, r1, r2, r3)));
        fn.label(l_swz);
        std::array<uint32_t, 4> sel_vals{};
        for (uint32_t i = 0; i < 4; ++i) {
            uint32_t sh = i ? fn.res(u32, spv::Op::OpShiftRightLogical, rec_sel, m.c_u32(3u * i)) : rec_sel;
            uint32_t si = fn.res(u32, spv::Op::OpBitwiseAnd, sh, m.c_u32(7u));
            uint32_t r = one_bits;
            r = fn.res(u32, spv::Op::OpSelect, fn.res(b_t, spv::Op::OpIEqual, si, m.c_u32(4u)), m.c_u32(0u), r);
            r = fn.res(u32, spv::Op::OpSelect, fn.res(b_t, spv::Op::OpIEqual, si, m.c_u32(3u)), r3, r);
            r = fn.res(u32, spv::Op::OpSelect, fn.res(b_t, spv::Op::OpIEqual, si, m.c_u32(2u)), r2, r);
            r = fn.res(u32, spv::Op::OpSelect, fn.res(b_t, spv::Op::OpIEqual, si, m.c_u32(1u)), r1, r);
            r = fn.res(u32, spv::Op::OpSelect, fn.res(b_t, spv::Op::OpIEqual, si, m.c_u32(0u)), r0, r);
            sel_vals[i] = r;
        }
        uint32_t uv4 = fn.res(m.t_v4u(), spv::Op::OpCompositeConstruct, sel_vals[0], sel_vals[1], sel_vals[2], sel_vals[3]);
        fn.ret_val(fn.res(m.t_v4f(), spv::Op::OpBitcast, uv4));
        fn.finish(ptypes);
        return fn_pull_attr;
    }

    uint32_t get_fn_quad_active() {
        if (fn_quad_active) return fn_quad_active;
        std::vector<uint32_t> ptypes{m.t_bool()};
        FnBuilder fn(m, m.t_bool(), ptypes, "quad_active");
        fn_quad_active = fn.fn_id;
        uint32_t lane = fn.res(m.t_f32(), spv::Op::OpSelect, fn.params[0], m.c_f32(1.0f), m.c_f32(0.0f));
        uint32_t dx = fn.glsl(m.t_f32(), GLSLstd450FAbs, fn.res(m.t_f32(), spv::Op::OpDPdxFine, lane));
        uint32_t row = fn.glsl(m.t_f32(), GLSLstd450FMax, lane, dx);
        uint32_t dy = fn.glsl(m.t_f32(), GLSLstd450FAbs, fn.res(m.t_f32(), spv::Op::OpDPdyFine, row));
        uint32_t mxy = fn.glsl(m.t_f32(), GLSLstd450FMax, row, dy);
        fn.ret_val(fn.res(m.t_bool(), spv::Op::OpFUnordNotEqual, mxy, m.c_f32(0.0f)));
        fn.finish(ptypes);
        return fn_quad_active;
    }

    uint32_t get_fn_alpha_passes() {
        if (fn_alpha_passes) return fn_alpha_passes;
        std::vector<uint32_t> ptypes{m.t_f32(), m.t_v4f()};
        FnBuilder fn(m, m.t_bool(), ptypes, "alpha_passes");
        fn_alpha_passes = fn.fn_id;
        uint32_t a = fn.params[0], al = fn.params[1];
        uint32_t op = fn.res(m.t_i32(), spv::Op::OpConvertFToS, fn.res(m.t_f32(), spv::Op::OpCompositeExtract, al, 0u));
        uint32_t ref = fn.res(m.t_f32(), spv::Op::OpCompositeExtract, al, 1u);
        uint32_t r = m.c_bool(true);
        r = fn.res(m.t_bool(), spv::Op::OpSelect, fn.res(m.t_bool(), spv::Op::OpIEqual, op, m.c_i32(6)), fn.res(m.t_bool(), spv::Op::OpFOrdGreaterThanEqual, a, ref), r);
        r = fn.res(m.t_bool(), spv::Op::OpSelect, fn.res(m.t_bool(), spv::Op::OpIEqual, op, m.c_i32(5)), fn.res(m.t_bool(), spv::Op::OpFUnordNotEqual, a, ref), r);
        r = fn.res(m.t_bool(), spv::Op::OpSelect, fn.res(m.t_bool(), spv::Op::OpIEqual, op, m.c_i32(4)), fn.res(m.t_bool(), spv::Op::OpFOrdGreaterThan, a, ref), r);
        r = fn.res(m.t_bool(), spv::Op::OpSelect, fn.res(m.t_bool(), spv::Op::OpIEqual, op, m.c_i32(3)), fn.res(m.t_bool(), spv::Op::OpFOrdLessThanEqual, a, ref), r);
        r = fn.res(m.t_bool(), spv::Op::OpSelect, fn.res(m.t_bool(), spv::Op::OpIEqual, op, m.c_i32(2)), fn.res(m.t_bool(), spv::Op::OpFOrdEqual, a, ref), r);
        r = fn.res(m.t_bool(), spv::Op::OpSelect, fn.res(m.t_bool(), spv::Op::OpIEqual, op, m.c_i32(1)), fn.res(m.t_bool(), spv::Op::OpFOrdLessThan, a, ref), r);
        r = fn.res(m.t_bool(), spv::Op::OpSelect, fn.res(m.t_bool(), spv::Op::OpIEqual, op, m.c_i32(0)), m.c_bool(false), r);
        fn.ret_val(r);
        fn.finish(ptypes);
        return fn_alpha_passes;
    }

    uint32_t get_fn_stream_word() {
        if (fn_stream_word) return fn_stream_word;
        std::vector<uint32_t> ptypes{m.t_u32(), m.t_u32(), m.t_u32()};
        FnBuilder fn(m, m.t_void(), ptypes, "stream_word");
        fn_stream_word = fn.fn_id;
        uint32_t slot = fn.params[0], offset = fn.params[1], value = fn.params[2];
        uint32_t u32 = m.t_u32(), b_t = m.t_bool();
        uint32_t j_addr = load_push_uvec2(fn, 4u);
        uint32_t ok0 = fn.res(b_t, spv::Op::OpLogicalAnd, emit_has_bda(fn, j_addr),
                              fn.res(b_t, spv::Op::OpULessThan, slot, m.c_u32(4u)));
        uint32_t l_job = m.fresh(), l_ret = m.fresh();
        fn.if_cond(ok0, l_ret, l_job, l_ret);
        fn.label(l_job);
        {
            uint32_t jptr = fn.res(ptr_psb_sc_job, spv::Op::OpBitcast, j_addr);
            uint32_t mask = fn.load_psb(u32, fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, u32), jptr, m.c_i32(8)), 4);
            uint32_t bit = fn.res(u32, spv::Op::OpBitwiseAnd, mask, fn.res(u32, spv::Op::OpShiftLeftLogical, m.c_u32(1u), slot));
            uint32_t vcnt = fn.load_psb(u32, fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, u32), jptr, m.c_i32(2)), 4);
            uint32_t gid = fn.res(u32, spv::Op::OpCompositeExtract, fn.load(m.t_v3u(), v_gl_GlobalInvocationID), 0u);
            uint32_t cap_addr = fn.load_psb(m.t_v2u(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v2u()), jptr, m.c_i32(5)), 8);
            uint32_t stride = fn.load_psb(u32, fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, u32), jptr, m.c_i32(7), slot), 4);
            uint32_t ok1 = fn.res(b_t, spv::Op::OpLogicalAnd,
                                  fn.res(b_t, spv::Op::OpINotEqual, bit, m.c_u32(0u)),
                                  fn.res(b_t, spv::Op::OpLogicalAnd, emit_has_bda(fn, cap_addr),
                                         fn.res(b_t, spv::Op::OpLogicalAnd,
                                                fn.res(b_t, spv::Op::OpULessThan, gid, vcnt),
                                                fn.res(b_t, spv::Op::OpULessThan, offset, stride))));
            uint32_t l_wr = m.fresh(), l_d2 = m.fresh();
            fn.if_cond(ok1, l_d2, l_wr, l_d2);
            fn.label(l_wr);
            uint32_t start = fn.load_psb(u32, fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, u32), jptr, m.c_i32(6), slot), 4);
            uint32_t widx = fn.res(u32, spv::Op::OpIAdd, fn.res(u32, spv::Op::OpIAdd, start, fn.res(u32, spv::Op::OpIMul, gid, stride)), offset);
            uint32_t cspan = fn.res(ptr_psb_word_out_span, spv::Op::OpBitcast, cap_addr);
            fn.store_psb(fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, u32), cspan, m.c_i32(0), widx), value, 4);
            const auto ptr = m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, u32);
            const auto markers = fn.load_psb(u32, fn.ac(ptr, jptr, m.c_i32(9)), 4);
            const auto mark = m.fresh(), done = m.fresh();
            fn.if_cond(fn.res(b_t, spv::Op::OpINotEqual, markers, m.c_u32(0)), done, mark, done);
            fn.label(mark);
            const auto index = fn.res(u32, spv::Op::OpIAdd, markers, widx);
            fn.store_psb(fn.ac(ptr, cspan, m.c_i32(0), index), m.c_u32(1), 4);
            fn.branch(done);
            fn.label(done);
            fn.branch(l_d2);
            fn.label(l_d2);
            fn.branch(l_ret);
        }
        fn.label(l_ret);
        fn.ret();
        fn.finish(ptypes);
        return fn_stream_word;
    }

    uint32_t get_fn_fetch_attrs() {
        if (fn_fetch_attrs) return fn_fetch_attrs;
        FnBuilder fn(m, m.t_void(), {}, "fetch_attributes");
        fn_fetch_attrs = fn.fn_id;
        if (attribute_count > 0) {
            uint32_t u32 = m.t_u32(), i32 = m.t_i32(), b_t = m.t_bool();
            uint32_t def_v4 = m.c_comp(m.t_v4f(), {m.c_f32(0.0f), m.c_f32(0.0f), m.c_f32(0.0f), m.c_f32(1.0f)});
            uint32_t fr_addr = load_push_uvec2(fn, 3u);
            uint32_t has_fr = emit_has_bda(fn, fr_addr);
            if (is_vs) {
                uint32_t fr_cnt = fn.load(u32, fn.ac(m.t_ptr(spv::StorageClass::PushConstant, u32), v_push, m.c_i32(5)));
                uint32_t l_vert = fn.load(i32, v_cur_vert_idx);
                uint32_t l_inst = fn.res(u32, spv::Op::OpBitcast, fn.load(i32, v_gl_InstanceIndex));
                uint32_t fr_span = fn.res(ptr_psb_fetch_rec_span, spv::Op::OpBitcast, fr_addr);
                for (uint32_t n = 0; n < attribute_count; ++n) {
                    uint32_t ok = fn.res(b_t, spv::Op::OpLogicalAnd, has_fr,
                                         fn.res(b_t, spv::Op::OpULessThan, m.c_u32(n), fr_cnt));
                    uint32_t l_pull = m.fresh(), l_def = m.fresh(), l_next = m.fresh();
                    fn.if_cond(ok, l_next, l_pull, l_def);
                    fn.label(l_pull);
                    uint32_t rec = fn.load_psb(t_fetch_rec, fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, t_fetch_rec), fr_span, m.c_i32(0), m.c_u32(n)), 16);
                    uint32_t val = 0;
                    if (n < fetch_formats.size()) {
                        val = fixed_fetch(fn, fetch_formats[n], rec, l_vert, l_inst);
                        if (!val) rec = fn.res(t_fetch_rec, spv::Op::OpCompositeInsert, m.c_u32(fetch_formats[n].format), rec, 5u);
                    }
                    if (!val) val = fn.res(m.t_v4f(), spv::Op::OpFunctionCall, get_fn_pull_attr(), rec, l_vert, l_inst);
                    fn.store(reg_vec_ptr(fn, n + 1u), val);
                    fn.branch(l_next);
                    fn.label(l_def);
                    fn.store(reg_vec_ptr(fn, n + 1u), def_v4);
                    fn.branch(l_next);
                    fn.label(l_next);
                }
            } else {
                // CS fetch_attributes(): FetchRecord or pre-packed job.inputs
                uint32_t j_addr = load_push_uvec2(fn, 4u);
                uint32_t l_fr = m.fresh(), l_nfr = m.fresh(), l_done = m.fresh();
                fn.if_cond(has_fr, l_done, l_fr, l_nfr);
                fn.label(l_fr);
                {
                    uint32_t gid = fn.res(u32, spv::Op::OpCompositeExtract, fn.load(m.t_v3u(), v_gl_GlobalInvocationID), 0u);
                    uint32_t v_lv = fn.local_var(i32, fn.res(i32, spv::Op::OpBitcast, gid));
                    uint32_t v_li = fn.local_var(u32, m.c_u32(0u));
                    uint32_t l_ji = m.fresh(), l_jd = m.fresh(), l_r0d = m.fresh();
                    fn.if_cond(emit_has_bda(fn, j_addr), l_jd, l_ji, l_jd);
                    fn.label(l_ji);
                    {
                        uint32_t jptr = fn.res(ptr_psb_sc_job, spv::Op::OpBitcast, j_addr);
                        uint32_t in_addr = fn.load_psb(m.t_v2u(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v2u()), jptr, m.c_i32(4)), 8);
                        uint32_t iwpv = fn.load_psb(u32, fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, u32), jptr, m.c_i32(3)), 4);
                        uint32_t has_row0 = fn.res(b_t, spv::Op::OpLogicalAnd, emit_has_bda(fn, in_addr),
                                                   fn.res(b_t, spv::Op::OpUGreaterThanEqual, iwpv, m.c_u32(4u)));
                        uint32_t l_r0 = m.fresh();
                        fn.if_cond(has_row0, l_r0d, l_r0, l_r0d);
                        fn.label(l_r0);
                        uint32_t base_vec = fn.res(u32, spv::Op::OpIMul, gid, fn.res(u32, spv::Op::OpUDiv, iwpv, m.c_u32(4u)));
                        uint32_t vspan = fn.res(ptr_psb_vec4_span, spv::Op::OpBitcast, in_addr);
                        uint32_t row0 = fn.load_psb(m.t_v4u(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v4u()), vspan, m.c_i32(0), base_vec), 16);
                        fn.store(v_lv, fn.res(i32, spv::Op::OpBitcast, fn.res(u32, spv::Op::OpCompositeExtract, row0, 0u)));
                        fn.store(v_li, fn.res(u32, spv::Op::OpCompositeExtract, row0, 3u));
                        fn.branch(l_r0d);
                        fn.label(l_r0d);
                        fn.branch(l_jd);
                    }
                    fn.label(l_jd);
                    uint32_t fr_cnt = fn.load(u32, fn.ac(m.t_ptr(spv::StorageClass::PushConstant, u32), v_push, m.c_i32(5)));
                    uint32_t fr_span = fn.res(ptr_psb_fetch_rec_span, spv::Op::OpBitcast, fr_addr);
                    uint32_t lv = fn.load(i32, v_lv), li = fn.load(u32, v_li);
                    for (uint32_t n = 0; n < attribute_count; ++n) {
                        uint32_t l_p = m.fresh(), l_d = m.fresh(), l_nx = m.fresh();
                        fn.if_cond(fn.res(b_t, spv::Op::OpULessThan, m.c_u32(n), fr_cnt), l_nx, l_p, l_d);
                        fn.label(l_p);
                        uint32_t rec = fn.load_psb(t_fetch_rec, fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, t_fetch_rec), fr_span, m.c_i32(0), m.c_u32(n)), 16);
                        uint32_t val = fn.res(m.t_v4f(), spv::Op::OpFunctionCall, get_fn_pull_attr(), rec, lv, li);
                        fn.store(fn.ac(m.t_ptr(spv::StorageClass::Private, m.t_v4f()), v_R, m.c_i32(int32_t(n + 1))), val);
                        fn.branch(l_nx);
                        fn.label(l_d);
                        fn.store(fn.ac(m.t_ptr(spv::StorageClass::Private, m.t_v4f()), v_R, m.c_i32(int32_t(n + 1))), def_v4);
                        fn.branch(l_nx);
                        fn.label(l_nx);
                    }
                    fn.branch(l_done);
                }
                fn.label(l_nfr);
                {
                    uint32_t l_j = m.fresh(), l_def = m.fresh(), l_nfr_done = m.fresh();
                    fn.if_cond(emit_has_bda(fn, j_addr), l_nfr_done, l_j, l_def);
                    fn.label(l_j);
                    {
                        uint32_t gid = fn.res(u32, spv::Op::OpCompositeExtract, fn.load(m.t_v3u(), v_gl_GlobalInvocationID), 0u);
                        uint32_t jptr = fn.res(ptr_psb_sc_job, spv::Op::OpBitcast, j_addr);
                        uint32_t iwpv = fn.load_psb(u32, fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, u32), jptr, m.c_i32(3)), 4);
                        uint32_t in_addr = fn.load_psb(m.t_v2u(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v2u()), jptr, m.c_i32(4)), 8);
                        uint32_t has_in = emit_has_bda(fn, in_addr);
                        uint32_t base_vec = fn.res(u32, spv::Op::OpIMul, gid, fn.res(u32, spv::Op::OpUDiv, iwpv, m.c_u32(4u)));
                        uint32_t vspan = fn.res(ptr_psb_vec4_span, spv::Op::OpBitcast, in_addr);
                        for (uint32_t n = 0; n < attribute_count; ++n) {
                            uint32_t ok = fn.res(b_t, spv::Op::OpLogicalAnd, has_in,
                                                 fn.res(b_t, spv::Op::OpUGreaterThanEqual, iwpv, m.c_u32((n + 2u) * 4u)));
                            uint32_t l_p = m.fresh(), l_d = m.fresh(), l_nx = m.fresh();
                            fn.if_cond(ok, l_nx, l_p, l_d);
                            fn.label(l_p);
                            uint32_t uv = fn.load_psb(m.t_v4u(), fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v4u()), vspan, m.c_i32(0),
                                                      fn.res(u32, spv::Op::OpIAdd, base_vec, m.c_u32(1u + n))), 16);
                            fn.store(fn.ac(m.t_ptr(spv::StorageClass::Private, m.t_v4f()), v_R, m.c_i32(int32_t(n + 1))),
                                     fn.res(m.t_v4f(), spv::Op::OpBitcast, uv));
                            fn.branch(l_nx);
                            fn.label(l_d);
                            fn.store(fn.ac(m.t_ptr(spv::StorageClass::Private, m.t_v4f()), v_R, m.c_i32(int32_t(n + 1))), def_v4);
                            fn.branch(l_nx);
                            fn.label(l_nx);
                        }
                        fn.branch(l_nfr_done);
                    }
                    fn.label(l_def);
                    {
                        for (uint32_t n = 0; n < attribute_count; ++n) {
                            fn.store(fn.ac(m.t_ptr(spv::StorageClass::Private, m.t_v4f()), v_R, m.c_i32(int32_t(n + 1))), def_v4);
                        }
                        fn.branch(l_nfr_done);
                    }
                    fn.label(l_nfr_done);
                    fn.branch(l_done);
                }
                fn.label(l_done);
            }
        }
        fn.ret();
        fn.finish({});
        return fn_fetch_attrs;
    }

    // ---- R700 instruction emission helpers ----

    uint32_t emit_index_offset(FnBuilder &fn, bool constant) {
        if (!snap.register_draw) {
            return fn.load(m.t_i32(), fn.ac(m.t_ptr(spv::StorageClass::Private, m.t_i32()), v_AR, m.c_i32(0)));
        }
        if (index_mode < 4) {
            uint32_t ch = constant ? index_mode : 0u;
            return fn.load(m.t_i32(), fn.ac(m.t_ptr(spv::StorageClass::Private, m.t_i32()), v_AR, m.c_i32(int32_t(ch))));
        }
        if (index_mode == 4) return fn.load(m.t_i32(), v_aL);
        return m.c_i32(0);
    }

    uint32_t emit_source(FnBuilder &fn, uint32_t select, bool relative, uint32_t channel, const uint32_t *literals) {
        uint32_t f32 = m.t_f32(), i32 = m.t_i32(), u32 = m.t_u32();
        if (select < 128) {
            if (!relative) {
                return fn.load(f32, reg_ch_ptr(fn, select, channel));
            }
            uint32_t idx = fn.res(i32, spv::Op::OpIAdd, m.c_i32(int32_t(select)), emit_index_offset(fn, false));
            if (snap.register_draw) {
                uint32_t ok = fn.res(m.t_bool(), spv::Op::OpULessThan, fn.res(u32, spv::Op::OpBitcast, idx), m.c_u32(128u));
                idx = fn.res(i32, spv::Op::OpSelect, ok, idx, m.c_i32(0));
            }
            return fn.load(f32, fn.ac(m.t_ptr(spv::StorageClass::Private, f32), v_R, idx, m.c_u32(channel)));
        }
        if (select < 192) {
            uint32_t set = (select - 128) / 32, entry = (select - 128) % 32;
            uint32_t block = kcache_bank[set], mode = kcache_mode[set];
            bool loop_window = snap.register_draw && mode == 3;
            bool indexed = snap.register_draw && relative;
            uint32_t eidx = m.c_i32(int32_t(entry));
            if (indexed) {
                uint32_t aL_v = fn.load(i32, v_aL);
                uint32_t off = loop_window ? fn.res(i32, spv::Op::OpBitwiseAnd, aL_v, m.c_i32(15)) : aL_v;
                eidx = fn.res(i32, spv::Op::OpIAdd, eidx, off);
            }
            uint32_t addr = fn.res(i32, spv::Op::OpIAdd, m.c_i32(int32_t(kcache_addr[set] * 16)), eidx);
            if (loop_window) {
                uint32_t hi = fn.res(i32, spv::Op::OpBitwiseAnd, fn.load(i32, v_aL), m.c_i32(~15));
                addr = fn.res(i32, spv::Op::OpIAdd, addr, hi);
            }
            if (!(indexed || loop_window)) {
                uint32_t const_addr = kcache_addr[set] * 16u + entry;
                uint32_t v = emit_const_block_vec(fn, block, const_addr);
                return fn.res(f32, spv::Op::OpCompositeExtract, v, channel);
            }
            uint32_t bref = (block < 32u) ? fn.hoisted_block_ref[block] : 0u;
            uint32_t cond = fn.res(m.t_bool(), spv::Op::OpLogicalAnd,
                                   fn.res(m.t_bool(), spv::Op::OpULessThan, fn.res(u32, spv::Op::OpBitcast, eidx), m.c_u32(mode == 1 ? 16u : 32u)),
                                   fn.res(m.t_bool(), spv::Op::OpULessThan, fn.res(u32, spv::Op::OpBitcast, addr), m.c_u32(4096u)));
            uint32_t l_in = m.fresh(), l_out = m.fresh(), l_m = m.fresh();
            uint32_t v_res = fn.local_var(f32);
            fn.if_cond(cond, l_m, l_in, l_out);
            fn.label(l_in);
            uint32_t v = bref
                ? fn.res(m.t_v4f(), spv::Op::OpFunctionCall, get_fn_read_vec4_ref(), bref, fn.res(u32, spv::Op::OpBitcast, addr))
                : fn.res(m.t_v4f(), spv::Op::OpFunctionCall, get_fn_read_block(), m.c_u32(block), addr);
            fn.store(v_res, fn.res(f32, spv::Op::OpCompositeExtract, v, channel));
            fn.branch(l_m);
            fn.label(l_out);
            fn.store(v_res, m.c_f32(std::bit_cast<float>(0x7FFFFFFFu)));
            fn.branch(l_m);
            fn.label(l_m);
            return fn.load(f32, v_res);
        }
        if (select >= 256) {
            if (!relative) {
                uint32_t v = emit_const_alu_vec(fn, select - 256u);
                return fn.res(f32, spv::Op::OpCompositeExtract, v, channel);
            }
            uint32_t addr = fn.res(i32, spv::Op::OpIAdd, m.c_i32(int32_t(select - 256)), emit_index_offset(fn, true));
            uint32_t v = fn.hoisted_alu_ref
                ? fn.res(m.t_v4f(), spv::Op::OpFunctionCall, get_fn_read_alu_from(), fn.hoisted_alu_ref, addr)
                : fn.res(m.t_v4f(), spv::Op::OpFunctionCall, get_fn_read_alu(), addr);
            return fn.res(f32, spv::Op::OpCompositeExtract, v, channel);
        }
        switch (select) {
        case 248: return m.c_f32(0.0f);
        case 249: return m.c_f32(1.0f);
        case 250: return m.c_f32(std::bit_cast<float>(1u));
        case 251: return m.c_f32(std::bit_cast<float>(0xFFFFFFFFu));
        case 252: return m.c_f32(0.5f);
        case 253: return m.c_f32(std::bit_cast<float>(literals[channel]));
        case 254: return fn.load(f32, fn.ac(m.t_ptr(spv::StorageClass::Private, f32), v_PV, m.c_u32(channel)));
        case 255: return fn.load(f32, v_PS);
        default: return m.c_f32(0.0f);
        }
    }

    uint32_t emit_operand(FnBuilder &fn, uint32_t select, bool relative, uint32_t channel,
                          bool negate, bool absolute, const uint32_t *literals) {
        uint32_t v = emit_source(fn, select, relative, channel, literals);
        if (!absolute && !negate) return v;
        // NEG and ABS only change the sign bit, which FNegate and FAbs may not do for NaN and subnormals.
        if (auto known = m.known_f32(v)) {
            if (absolute) *known &= 0x7FFFFFFFu;
            if (negate) *known ^= 0x80000000u;
            return m.c_f32(std::bit_cast<float>(*known));
        }
        uint32_t u32 = m.t_u32(), bits = fn.res(u32, spv::Op::OpBitcast, v);
        if (absolute) bits = fn.res(u32, spv::Op::OpBitwiseAnd, bits, m.c_u32(0x7FFFFFFFu));
        if (negate) bits = fn.res(u32, spv::Op::OpBitwiseXor, bits, m.c_u32(0x80000000u));
        return fn.res(m.t_f32(), spv::Op::OpBitcast, bits);
    }

    // OMOD gives +0.0 for a zero or subnormal result and keeps NaN bits. Halving flushes anything below
    // 2 * FLT_MIN to a signed zero, so tininess is detected before rounding. Other results scale exactly.
    uint32_t scale_output(FnBuilder &fn, uint32_t val, uint32_t word) {
        const uint32_t mode = (word >> 5) & 3u;
        if (!mode) return val;
        uint32_t f32 = m.t_f32(), u32 = m.t_u32(), b_t = m.t_bool();
        uint32_t bits = fn.res(u32, spv::Op::OpBitcast, val);
        uint32_t magnitude = fn.res(u32, spv::Op::OpBitwiseAnd, bits, m.c_u32(0x7FFFFFFFu));
        uint32_t exponent = fn.res(u32, spv::Op::OpBitwiseAnd, bits, m.c_u32(0x7F800000u));
        uint32_t scaled = fn.res(u32, spv::Op::OpBitcast,
                                 fn.res(f32, spv::Op::OpFMul, val, m.c_f32(mode == 1 ? 2.0f : mode == 2 ? 4.0f : 0.5f)));
        uint32_t zero = fn.res(b_t, spv::Op::OpIEqual, exponent, m.c_u32(0u));
        uint32_t out = fn.res(u32, spv::Op::OpSelect, zero, m.c_u32(0u), scaled);
        if (mode == 3) {
            uint32_t tiny = fn.res(b_t, spv::Op::OpLogicalAnd, fn.res(b_t, spv::Op::OpLogicalNot, zero),
                                   fn.res(b_t, spv::Op::OpULessThan, magnitude, m.c_u32(0x01000000u)));
            uint32_t sign = fn.res(u32, spv::Op::OpBitwiseAnd, bits, m.c_u32(0x80000000u));
            out = fn.res(u32, spv::Op::OpSelect, tiny, sign, out);
        }
        uint32_t nan = fn.res(b_t, spv::Op::OpUGreaterThan, magnitude, m.c_u32(0x7F800000u));
        return fn.res(f32, spv::Op::OpBitcast, fn.res(u32, spv::Op::OpSelect, nan, bits, out));
    }

    uint32_t emit_cf_mask(FnBuilder &fn, uint32_t w1, uint32_t active_val = 0) {
        uint32_t cur = active_val ? active_val : fn.load(m.t_bool(), v_act);
        if (whole_quad(w1)) cur = fn.res(m.t_bool(), spv::Op::OpFunctionCall, get_fn_quad_active(), cur);
        if (snap.register_draw && !snap.is_vertex && (w1 & (1u << 22))) {
            if (use_demote) {
                enable_demote();
                uint32_t nh = fn.res(m.t_bool(), spv::Op::OpLogicalNot,
                                     fn.res(m.t_bool(), spv::Op::OpIsHelperInvocationEXT));
                cur = fn.res(m.t_bool(), spv::Op::OpLogicalAnd, cur, nh);
            } else {
                uint32_t nh = fn.res(m.t_bool(), spv::Op::OpLogicalNot, fn.load(m.t_bool(), v_gl_HelperInvocation));
                cur = fn.res(m.t_bool(), spv::Op::OpLogicalAnd, cur, nh);
                if (uses_killed) {
                    uint32_t nk = fn.res(m.t_bool(), spv::Op::OpLogicalNot, fn.load(m.t_bool(), v_killed));
                    cur = fn.res(m.t_bool(), spv::Op::OpLogicalAnd, cur, nk);
                }
            }
        }
        return cur;
    }

    uint32_t emit_cf_condition(FnBuilder &fn, uint32_t w1, uint32_t active_val = 0) {
        uint32_t cur = emit_cf_mask(fn, w1, active_val);
        unsigned cond = (w1 >> 8) & 3u;
        if (cond == 0u) return cur;
        if (cond == 1u) return m.c_bool(false);
        uint32_t bools = fn.hoisted_bools ? fn.hoisted_bools
                       : fn.res(m.t_u32(), spv::Op::OpFunctionCall, get_fn_read_bools());
        uint32_t bit = fn.res(m.t_u32(), spv::Op::OpBitwiseAnd,
                              fn.res(m.t_u32(), spv::Op::OpShiftRightLogical, bools, m.c_u32((w1 >> 3) & 31u)),
                              m.c_u32(1u));
        uint32_t cmp = fn.res(m.t_bool(), spv::Op::OpIEqual, bit, m.c_u32(cond == 2 ? 1u : 0u));
        return fn.res(m.t_bool(), spv::Op::OpLogicalAnd, cur, cmp);
    }

    void emit_alu_group(FnBuilder &fn, uint32_t first, uint32_t count, const uint32_t *literals,
                        uint32_t group_guard, bool &act_known_true) {
        struct SpvSlot {
            uint32_t value = 0;
            uint32_t ar = 0; // the AR value MOVA* load, when not 0
            uint32_t dst = 0, channel = 0, index_mode = 0, pred_sel = 0;
            bool write = false, to_scalar = false, relative = false;
            bool update_pred = false, update_exec = false;
            int after_kind = 0; // 0=none, 1=pred_set(!reg), 2=kill
            uint32_t after_arg = 0;
            bool after_update_exec = false;
            CubeTag cube_tag{};
        };

        uint32_t l_skip = 0;
        if (group_guard) {
            clear_cube_tags();
            uint32_t l_act = m.fresh();
            l_skip = m.fresh();
            fn.if_cond(group_guard, l_skip, l_act, l_skip);
            fn.label(l_act);
        }

        std::vector<SpvSlot> slots;
        bool unit_used[4]{};
        bool any_pred_sel = false;
        uint32_t f32 = m.t_f32(), i32 = m.t_i32(), u32 = m.t_u32(), b_t = m.t_bool();

        for (uint32_t n = 0; n < count; ++n) {
            uint32_t w0 = word(first + 2 * n), w1 = word(first + 2 * n + 1);
            index_mode = (w0 >> 26) & 7u;
            bool three = ((w1 >> 15) & 7u) != 0;
            uint32_t a = emit_operand(fn, w0 & 0x1FFu, (w0 >> 9) & 1, (w0 >> 10) & 3u, (w0 >> 12) & 1, !three && (w1 & 1), literals);
            uint32_t b = emit_operand(fn, (w0 >> 13) & 0x1FFu, (w0 >> 22) & 1, (w0 >> 23) & 3u, (w0 >> 25) & 1, !three && (w1 & 2), literals);
            auto to_i = [&](uint32_t v) { return fn.res(i32, spv::Op::OpBitcast, v); };
            auto to_u = [&](uint32_t v) { return fn.res(u32, spv::Op::OpBitcast, v); };
            auto from_i = [&](uint32_t v) { return fn.res(f32, spv::Op::OpBitcast, v); };
            auto from_u = [&](uint32_t v) { return fn.res(f32, spv::Op::OpBitcast, v); };
            // The shifts use the low 5 bits of the count.
            auto shift_count_i = [&](uint32_t v) { return fn.res(i32, spv::Op::OpBitwiseAnd, to_i(v), m.c_i32(31)); };
            auto shift_count_u = [&](uint32_t v) { return fn.res(u32, spv::Op::OpBitwiseAnd, to_u(v), m.c_u32(31u)); };
            auto b2f = [&](uint32_t bv) { return fn.res(f32, spv::Op::OpSelect, bv, m.c_f32(1.0f), m.c_f32(0.0f)); };
            auto b2mask = [&](uint32_t bv) { return from_i(fn.res(i32, spv::Op::OpSelect, bv, m.c_i32(-1), m.c_i32(0))); };
            // The console rounds a MUL or ADD before a later instruction reads it, so a driver must not fuse them.
            auto unfused = [&](uint32_t id) {
                m.decorate(id, spv::Decoration::NoContraction);
                return id;
            };
            auto fmul = [&](uint32_t x, uint32_t y) { return unfused(fn.res(f32, spv::Op::OpFMul, x, y)); };
            auto fadd = [&](uint32_t x, uint32_t y) { return unfused(fn.res(f32, spv::Op::OpFAdd, x, y)); };
            // MULADD and DOT4 round like the console when the exact multiply-add is asked for.
            auto muladd = [&](uint32_t x, uint32_t y, uint32_t z, uint32_t native) {
                if (!exact_muladd) return native;
                return fn.res(f32, spv::Op::OpFunctionCall, get_fn_latte_muladd(), x, y, z, native);
            };
            // For one instruction, NaN, infinity and the sign of zero count. Needs float_controls2.
            auto strict = [&](uint32_t id) {
                m.cap(spv::Capability::FloatControls2);
                m.exts.insert("SPV_KHR_float_controls2");
                m.decorate(id, spv::Decoration::FPFastMathMode, uint32_t(spv::FPFastMathModeMask::MaskNone));
                return id;
            };
            // R700 MUL, MULADD and DOT4 give +0.0 when either operand is zero or subnormal, even for inf and NaN
            // (the *_IEEE opcodes do not).
            auto mul_dx9 = [&](uint32_t x, uint32_t y, bool rounded = true) {
                const auto known_x = m.known_f32(x), known_y = m.known_f32(y);
                const auto known_zero = [](std::optional<uint32_t> bits) { return bits && !(*bits & 0x7F800000u); };
                if (!fast_math && (known_zero(known_x) || known_zero(known_y))) return m.c_f32(0.0f);
                // Two constants need no zero test. Without its select a driver could fuse the product into an add.
                const bool untested = !fast_math && known_x && known_y;
                uint32_t product = rounded || untested ? fmul(x, y) : fn.res(f32, spv::Op::OpFMul, x, y);
                if (fast_math || untested) return product;
                // The smaller magnitude tells whether either operand is zero or subnormal. NMin skips a NaN operand,
                // but without these decorations a driver may assume there is none. The bits then give the same answer.
                // A constant left here is not zero, infinity and NaN included, so only the other operand is tested.
                uint32_t either_zero;
                const auto smaller = [&](auto magnitude, auto min) {
                    if (known_x) return magnitude(y);
                    if (known_y) return magnitude(x);
                    const uint32_t mx = magnitude(x), my = magnitude(y);
                    return min(mx, my);
                };
                if (float_controls2) {
                    auto magnitude = [&](uint32_t v) { return strict(fn.glsl(f32, GLSLstd450FAbs, v)); };
                    const uint32_t least = smaller(magnitude, [&](uint32_t mx, uint32_t my) {
                        return strict(fn.glsl(f32, GLSLstd450NMin, mx, my));
                    });
                    either_zero = strict(fn.res(b_t, spv::Op::OpFOrdLessThan, least, m.c_f32(FLT_MIN)));
                } else {
                    auto magnitude = [&](uint32_t v) { return fn.res(u32, spv::Op::OpBitwiseAnd, to_u(v), m.c_u32(0x7FFFFFFFu)); };
                    const uint32_t least = smaller(magnitude, [&](uint32_t mx, uint32_t my) {
                        return fn.glsl(u32, GLSLstd450UMin, mx, my);
                    });
                    either_zero = fn.res(b_t, spv::Op::OpULessThan, least, m.c_u32(0x00800000u));
                }
                return fn.res(f32, spv::Op::OpSelect, either_zero, m.c_f32(0.0f), product);
            };
            // The addition of MULADD and DOT4. A driver may take +0.0 + x for x, which is wrong for -0.0, so a
            // product known to be zero needs an addition that keeps the sign.
            auto add_product = [&](uint32_t x, uint32_t y, bool both_products = false) {
                const uint32_t zero = m.c_f32(0.0f);
                if (fast_math || (x != zero && !(both_products && y == zero))) return fn.res(f32, spv::Op::OpFAdd, x, y);
                if (x == y) return zero;
                const uint32_t sum = fn.res(f32, spv::Op::OpFAdd, x, y);
                if (float_controls2) return strict(sum);
                const uint32_t other = x == zero ? y : x;
                const uint32_t negative_zero = fn.res(b_t, spv::Op::OpIEqual, to_u(other), m.c_u32(0x80000000u));
                return fn.res(f32, spv::Op::OpSelect, negative_zero, zero, sum);
            };
            // The output CLAMP bit saturates to [0, 1] on the bits: NaN and negative values, -0.0 included, give
            // +0.0 and positive subnormals stay.
            auto saturate = [&](uint32_t x) {
                uint32_t bits = to_i(x);
                uint32_t clamped = fn.glsl(i32, GLSLstd450SClamp, bits, m.c_i32(0), m.c_i32(0x3F800000));
                uint32_t nan = fn.res(b_t, spv::Op::OpSGreaterThan, bits, m.c_i32(0x7F800000));
                return from_i(fn.res(i32, spv::Op::OpSelect, nan, m.c_i32(0), clamped));
            };
            // MAX and MIN compare with subnormals read as zero and return the raw bits of an operand. DX9 orders
            // -0.0 equal to +0.0 and returns src1 for any NaN. DX10 orders -0.0 below +0.0 and returns the operand
            // that is not NaN, or src0 when both are.
            auto minmax = [&](bool is_max, bool dx10, uint32_t x, uint32_t y, bool first_unordered = false) {
                auto nan = [&](uint32_t bits) {
                    uint32_t magnitude = fn.res(u32, spv::Op::OpBitwiseAnd, bits, m.c_u32(0x7FFFFFFFu));
                    return fn.res(b_t, spv::Op::OpUGreaterThan, magnitude, m.c_u32(0x7F800000u));
                };
                auto key = [&](uint32_t bits) {
                    uint32_t magnitude = fn.res(i32, spv::Op::OpBitwiseAnd, bits, m.c_i32(0x7FFFFFFF));
                    uint32_t tiny = fn.res(b_t, spv::Op::OpSLessThan, magnitude, m.c_i32(0x00800000));
                    uint32_t mag = fn.res(i32, spv::Op::OpSelect, tiny, m.c_i32(0), magnitude);
                    uint32_t below = dx10 ? fn.res(i32, spv::Op::OpISub, m.c_i32(-1), mag) : fn.res(i32, spv::Op::OpSNegate, mag);
                    return fn.res(i32, spv::Op::OpSelect, fn.res(b_t, spv::Op::OpSLessThan, bits, m.c_i32(0)), below, mag);
                };
                uint32_t ux = to_u(x), uy = to_u(y), ix = to_i(x), iy = to_i(y);
                uint32_t pick_x = fn.res(b_t, is_max && !first_unordered ? spv::Op::OpSGreaterThanEqual : spv::Op::OpSLessThan, key(ix), key(iy));
                uint32_t x_nan = nan(ux), y_nan = nan(uy);
                uint32_t result;
                if (dx10) {
                    pick_x = fn.res(b_t, spv::Op::OpSelect, x_nan, m.c_bool(false), pick_x);
                    result = fn.res(u32, spv::Op::OpSelect, fn.res(b_t, spv::Op::OpLogicalOr, y_nan, pick_x), ux, uy);
                } else {
                    uint32_t ordered = fn.res(b_t, spv::Op::OpLogicalNot, fn.res(b_t, spv::Op::OpLogicalOr, x_nan, y_nan));
                    result = fn.res(u32, spv::Op::OpSelect, fn.res(b_t, spv::Op::OpLogicalAnd, ordered, pick_x),
                                    first_unordered ? uy : ux, first_unordered ? ux : uy);
                }
                return from_u(result);
            };
            // SIN and COS take turns. x - roundEven(x) reduces them exactly to [-0.5, 0.5], and so to [-pi, pi]
            // where Vulkan bounds the error. On quarter turns the console gives exact 0.0 and +-1.0, SIN +0.0
            // at half turns. From 256 turns on it gives SIN +0.0 and COS 1.0.
            auto sin_cos = [&](GLSLstd450 inst, uint32_t x) {
                uint32_t turn = fn.res(f32, spv::Op::OpFSub, x, fn.glsl(f32, GLSLstd450RoundEven, x));
                uint32_t r = fn.glsl(f32, inst, fn.res(f32, spv::Op::OpFMul, turn, m.c_f32(6.2831853f)));
                uint32_t quarters = fn.res(f32, spv::Op::OpFMul, turn, m.c_f32(4.0f));
                if (inst == GLSLstd450Sin) {
                    // The reduced range contains only two nonzero quarter-turn magnitudes.
                    auto mag = fn.glsl(f32, GLSLstd450FAbs, turn);
                    r = fn.res(f32, spv::Op::OpSelect, fn.res(b_t, spv::Op::OpFOrdEqual, mag, m.c_f32(0.25f)), quarters, r);
                    r = fn.res(f32, spv::Op::OpSelect, fn.res(b_t, spv::Op::OpFOrdEqual, mag, m.c_f32(0.5f)), m.c_f32(0), r);
                } else {
                    auto on_quarter = fn.res(b_t, spv::Op::OpFOrdEqual, quarters, fn.glsl(f32, GLSLstd450RoundEven, quarters));
                    auto exact = fn.res(f32, spv::Op::OpFSub, m.c_f32(1.0f), fn.glsl(f32, GLSLstd450FAbs, quarters));
                    r = fn.res(f32, spv::Op::OpSelect, on_quarter, exact, r);
                }
                // Only [2^-24, 256) turns can have nonzero sine.
                const auto lower = inst == GLSLstd450Sin ? 0x33800000u : 0u;
                auto bits = fn.res(u32, spv::Op::OpBitwiseAnd, to_u(x), m.c_u32(0x7FFFFFFFu));
                if (lower) bits = fn.res(u32, spv::Op::OpISub, bits, m.c_u32(lower));
                auto outside = fn.res(b_t, spv::Op::OpUGreaterThanEqual, bits, m.c_u32(0x43800000u - lower));
                return fn.res(f32, spv::Op::OpSelect, outside, m.c_f32(inst == GLSLstd450Sin ? 0.0f : 1.0f), r);
            };

            // CND* read a subnormal condition as zero and pass the raw bits of the chosen operand.
            auto cnd = [&](uint32_t test, uint32_t x, uint32_t y) {
                return from_u(fn.res(u32, spv::Op::OpSelect, test, to_u(x), to_u(y)));
            };
            auto cnd_zero = [&](uint32_t x) {
                return fn.res(b_t, spv::Op::OpIEqual, fn.res(u32, spv::Op::OpBitwiseAnd, to_u(x), m.c_u32(0x7F800000u)), m.c_u32(0u));
            };
            // Positive normals and +infinity: bits 0x00800000 to 0x7F800000.
            auto cnd_positive = [&](uint32_t x) {
                return fn.res(b_t, spv::Op::OpULessThanEqual, fn.res(u32, spv::Op::OpISub, to_u(x), m.c_u32(0x00800000u)),
                              m.c_u32(0x7F000000u));
            };

            // INT_TO_FLT and UINT_TO_FLT round to nearest even, which Vulkan does not require of the conversions.
            // Both halves convert exactly (at most 24 significant bits), so the rounded add gives the result.
            auto int_to_float = [&](uint32_t i, bool is_signed) {
                const auto convert = is_signed ? spv::Op::OpConvertSToF : spv::Op::OpConvertUToF;
                uint32_t high = fn.res(f32, convert, fn.res(u32, spv::Op::OpBitwiseAnd, i, m.c_u32(0xFFFFFF00u)));
                uint32_t low = fn.res(f32, convert, fn.res(u32, spv::Op::OpBitwiseAnd, i, m.c_u32(0xFFu)));
                return fn.res(f32, spv::Op::OpFAdd, high, low);
            };

            SpvSlot slot;
            slot.index_mode = index_mode;
            slot.pred_sel = snap.register_draw ? ((w0 >> 29) & 3u) : 0u;
            if (slot.pred_sel) any_pred_sel = true;
            slot.dst = (w1 >> 21) & 0x7Fu;
            slot.relative = (w1 >> 28) & 1;
            slot.channel = (w1 >> 29) & 3u;
            bool clamp = (w1 >> 31) != 0;

            if (three) {
                uint32_t c = emit_operand(fn, w1 & 0x1FFu, (w1 >> 9) & 1, (w1 >> 10) & 3u, (w1 >> 12) & 1, false, literals);
                uint32_t op = (w1 >> 13) & 31u;
                slot.write = true;
                uint32_t val = m.c_f32(0.0f);
                switch (op) {
                case 0x0C: case 0x0D: case 0x0E: case 0x0F: {
                    const auto valid = fn.res(b_t, spv::Op::OpFOrdGreaterThan, b, from_u(m.c_u32(0xff800000u)));
                    const auto enabled = fn.res(b_t, spv::Op::OpLogicalAnd, cnd_positive(c), valid);
                    const auto product = mul_dx9(a, b);
                    const auto mag = fn.res(u32, spv::Op::OpBitwiseAnd, to_u(a), m.c_u32(0x7fffffffu));
                    const auto nan = fn.res(b_t, spv::Op::OpUGreaterThan, mag, m.c_u32(0x7f800000u));
                    const auto lit = cnd(cnd_zero(product), m.c_f32(0.f), cnd(nan, a, product));
                    val = scale_output(fn, cnd(enabled, lit, from_u(m.c_u32(0xff7fffffu))), (op & 3) << 5);
                    break;
                }
                case 0x10: {
                    val = muladd(a, b, c, add_product(mul_dx9(a, b, false), c));
                    if (!fast_math && act_known_true && !group_guard && !slot.pred_sel && !clamp &&
                        !((w0 >> 12) & 1) && !((w0 >> 25) & 1) &&
                        is_lit_1_5(w1 & 0x1FFu, (w1 >> 9) & 1, (w1 >> 10) & 3u, (w1 >> 12) & 1, false, literals)) {
                        CubeTag ta = read_cube_tag(w0 & 0x1FFu, (w0 >> 9) & 1, (w0 >> 10) & 3u);
                        CubeTag tb = read_cube_tag((w0 >> 13) & 0x1FFu, (w0 >> 22) & 1, (w0 >> 23) & 3u);
                        if (ta.id && ta.id == tb.id) {
                            if ((ta.kind == 2 && tb.kind == 5) || (tb.kind == 2 && ta.kind == 5))
                                slot.cube_tag = {ta.id, 6};
                            else if ((ta.kind == 1 && tb.kind == 5) || (tb.kind == 1 && ta.kind == 5))
                                slot.cube_tag = {ta.id, 7};
                        }
                    }
                    break;
                }
                case 0x14: case 0x15: case 0x16: case 0x17:
                    val = scale_output(fn, muladd(a, b, c, fadd(fmul(a, b), c)), (op & 3) << 5);
                    break;
                case 0x11: case 0x12: case 0x13:
                    val = muladd(a, b, c, add_product(mul_dx9(a, b, false), c));
                    val = scale_output(fn, val, (op - 0x10) << 5);
                    break;
                case 0x18: val = cnd(cnd_zero(a), b, c); break;
                case 0x19: val = cnd(cnd_positive(a), b, c); break;
                case 0x1A: val = cnd(fn.res(b_t, spv::Op::OpLogicalOr, cnd_zero(a), cnd_positive(a)), b, c); break;
                case 0x1C: val = cnd(fn.res(b_t, spv::Op::OpIEqual, to_i(a), m.c_i32(0)), b, c); break;
                case 0x1D: val = cnd(fn.res(b_t, spv::Op::OpSGreaterThan, to_i(a), m.c_i32(0)), b, c); break;
                case 0x1E: val = cnd(fn.res(b_t, spv::Op::OpSGreaterThanEqual, to_i(a), m.c_i32(0)), b, c); break;
                default: break;
                }
                slot.to_scalar = unit_used[slot.channel];
                slot.value = val;
            } else {
                uint32_t op = (w1 >> 7) & 0x7FFu;
                bool update_state = (w1 >> 2) & 1;
                slot.write = (w1 >> 4) & 1;
                // The PRED_SET* ops write 0.0 to the destination when the predicate holds and 1.0 when it fails.
                auto pred_op = [&](uint32_t test) {
                    if (snap.register_draw) {
                        slot.update_pred = (w1 & 8u) != 0;
                        slot.update_exec = update_state;
                    } else {
                        slot.after_kind = 1;
                        slot.after_arg = test;
                        slot.after_update_exec = update_state;
                    }
                    return fn.res(f32, spv::Op::OpSelect, test, m.c_f32(0.0f), m.c_f32(1.0f));
                };
                auto kill_op = [&](uint32_t test) {
                    slot.after_kind = 2;
                    slot.after_arg = test;
                    return m.c_f32(0.0f);
                };

                auto isnan_bits = [&](uint32_t x) {
                    const auto mag = fn.res(u32, spv::Op::OpBitwiseAnd, to_u(x), m.c_u32(0x7fffffffu));
                    return fn.res(b_t, spv::Op::OpUGreaterThan, mag, m.c_u32(0x7f800000u));
                };
                if (detail::predicate_stack(op)) {
                    const auto zero = m.c_f32(0.f), one = m.c_f32(1.f);
                    auto flush = [&](uint32_t x) { return cnd(cnd_zero(x), zero, x); };
                    uint32_t value;
                    if (op == 0x24) {
                        value = cnd(cnd_zero(a), one, cnd(fn.res(b_t, spv::Op::OpFOrdEqual, a, one), zero, a));
                    } else if (op == 0x25) {
                        const auto d = fn.res(f32, spv::Op::OpFSub, flush(a), flush(b));
                        value = cnd(isnan_bits(d), from_u(m.c_u32(0xffc00000u)), cnd(cnd_positive(d), d, zero));
                        auto neg_b = from_u(fn.res(u32, spv::Op::OpBitwiseXor, to_u(b), m.c_u32(0x80000000u)));
                        value = cnd(isnan_bits(a), a, cnd(isnan_bits(b), neg_b, value));
                    } else if (op == 0x26) {
                        value = from_u(m.c_u32(0x7f7fffffu));
                    } else if (op == 0x27) {
                        value = flush(a);
                    } else {
                        static constexpr spv::Op fp[] = {spv::Op::OpFOrdEqual, spv::Op::OpFOrdGreaterThan,
                            spv::Op::OpFOrdGreaterThanEqual, spv::Op::OpFUnordNotEqual};
                        static constexpr spv::Op si[] = {spv::Op::OpIEqual, spv::Op::OpSGreaterThan, spv::Op::OpSGreaterThanEqual,
                            spv::Op::OpINotEqual, spv::Op::OpSLessThan, spv::Op::OpSLessThanEqual};
                        const auto test = op < 0x4A ? fn.res(b_t, fp[op-0x28], flush(b), zero)
                                                    : fn.res(b_t, si[op-0x4A], to_i(b), m.c_i32(0));
                        value = cnd(cnd_zero(a), cnd(test, zero, one), cnd(isnan_bits(a), a, fadd(a, one)));
                    }
                    slot.update_pred = !snap.register_draw || (w1 & 8u);
                    slot.update_exec = update_state;
                    slot.to_scalar = unit_used[slot.channel];
                    slot.value = scale_output(fn, value, w1);
                } else if (op == 0x50 || op == 0x51 || op == 0x53) {
                    const unsigned width = op == 0x53 ? detail::max4_width(count-n, [&](unsigned k) {
                        return word(first + 2 * (n + k) + 1);
                    }) : 4;
                    if (n + width > count) { slot.value = m.c_f32(0.0f); }
                    else {
                        std::array<uint32_t, 4> lv{}, rv{};
                        for (uint32_t k = 0; k < width; ++k) {
                            uint32_t v0 = word(first + 2 * (n + k)), v1 = word(first + 2 * (n + k) + 1);
                            index_mode = (v0 >> 26) & 7u;
                            lv[k] = emit_operand(fn, v0 & 0x1FFu, (v0 >> 9) & 1, (v0 >> 10) & 3u, (v0 >> 12) & 1, (v1 & 1) != 0, literals);
                            if (op == 0x53) continue;
                            rv[k] = emit_operand(fn, (v0 >> 13) & 0x1FFu, (v0 >> 22) & 1, (v0 >> 23) & 3u, (v0 >> 25) & 1, (v1 & 2) != 0, literals);
                        }
                        uint32_t dv, left = 0, right = 0;
                        if (op == 0x51 || (op == 0x50 && exact_muladd)) {
                            left = fn.res(m.t_v4f(), spv::Op::OpCompositeConstruct, lv[0], lv[1], lv[2], lv[3]);
                            right = fn.res(m.t_v4f(), spv::Op::OpCompositeConstruct, rv[0], rv[1], rv[2], rv[3]);
                        }
                        if (op == 0x53) {
                            dv = detail::max4(lv, width, [&](uint32_t x, uint32_t y, bool first) {
                                return minmax(true, false, x, y, first);
                            });
                        } else if (op == 0x50) {
                            // Latte accumulates from W to X, including when early terms cancel.
                            dv = mul_dx9(lv[3], rv[3], false);
                            for (int k = 2; k >= 0; --k) dv = add_product(dv, mul_dx9(lv[k], rv[k], false), true);
                        } else {
                            dv = fn.res(f32, spv::Op::OpDot, left, right);
                        }
                        if (op != 0x53 && exact_muladd) dv = fn.res(f32, spv::Op::OpFunctionCall, get_fn_latte_dot(), left, right, dv);
                        // Only a two-slot MAX4 applies the second slot's own modifiers.
                        const uint32_t first_w1 = word(first + 2 * n + 1);
                        dv = scale_output(fn, dv, first_w1);
                        if (first_w1 >> 31) dv = saturate(dv);
                        for (uint32_t k = 0; k < width; ++k) {
                            uint32_t v0 = word(first + 2 * (n + k)), v1 = word(first + 2 * (n + k) + 1);
                            SpvSlot part;
                            part.index_mode = (v0 >> 26) & 7u;
                            part.pred_sel = snap.register_draw ? ((v0 >> 29) & 3u) : 0u;
                            if (part.pred_sel) any_pred_sel = true;
                            part.dst = (v1 >> 21) & 0x7Fu;
                            part.relative = (v1 >> 28) & 1;
                            part.channel = (v1 >> 29) & 3u;
                            part.write = (v1 >> 4) & 1;
                            if (width == 2 && k == 1) {
                                part.value = scale_output(fn, minmax(true, false, lv[1], lv[0]), v1);
                                if (v1 >> 31) part.value = saturate(part.value);
                            } else part.value = dv;
                            unit_used[part.channel] = true;
                            slots.push_back(part);
                        }
                        n += width - 1;
                        continue;
                    }
                } else if (op == 0x52) {
                    if (n + 4 > count) { slot.value = m.c_f32(0.0f); }
                    else {
                        std::array<uint32_t, 8> p{}, source{};
                        for (uint32_t k = 0; k < 4; ++k) {
                            uint32_t v0 = word(first + 2 * (n + k)), v1 = word(first + 2 * (n + k) + 1);
                            index_mode = (v0 >> 26) & 7u;
                            for (unsigned side = 0; side < 2; ++side) {
                                if (k == 2 && side) continue;
                                const uint32_t bits = (v0 >> (13 * side)) & 0x1fffu;
                                const bool absolute = (v1 >> side) & 1;
                                source[2*k + side] = bits | (uint32_t(absolute) << 13) | (index_mode << 14);
                                p[2*k + side] = emit_operand(fn, bits & 511, (bits >> 9) & 1, (bits >> 10) & 3,
                                                            (bits >> 12) & 1, absolute, literals);
                            }
                        }
                        auto cdir = fn.res(m.t_v3f(), spv::Op::OpCompositeConstruct, p[4], p[6], p[7]);
                        auto coords = fn.res(m.t_v4f(), spv::Op::OpCompositeConstruct, p[0], p[1], p[2], p[3]);
                        auto cvec = fn.res(m.t_v4f(), spv::Op::OpFunctionCall, get_fn_cube_addr(), cdir, coords);
                        uint32_t cid = 0;
                        // Only canonical operand pairs can be folded back to the original direction.
                        if (act_known_true && !group_guard && source[0] == source[7] && source[2] == source[7] &&
                            source[1] == source[6] && source[3] == source[4]) {
                            cid = uint32_t(cube_dirs.size()) + 1u;
                            cube_dirs.push_back(cdir);
                        }
                        for (uint32_t k = 0; k < 4; ++k) {
                            uint32_t v0 = word(first + 2 * (n + k)), v1 = word(first + 2 * (n + k) + 1);
                            SpvSlot part;
                            part.index_mode = (v0 >> 26) & 7u;
                            part.pred_sel = snap.register_draw ? ((v0 >> 29) & 3u) : 0u;
                            if (part.pred_sel) any_pred_sel = true;
                            part.relative = (v1 >> 28) & 1;
                            part.channel = (v1 >> 29) & 3u;
                            part.value = fn.res(f32, spv::Op::OpCompositeExtract, cvec, part.channel);
                            if (part.channel != 3) {
                                part.value = scale_output(fn, part.value, v1);
                                if (v1 >> 31) part.value = saturate(part.value);
                            }
                            part.dst = (v1 >> 21) & 0x7Fu;
                            part.write = (v1 >> 4) & 1;
                            if (cid && !part.pred_sel && !part.relative && ((v1 >> 5) & 3u) == 0u && !(v1 >> 31))
                                part.cube_tag = {cid, uint8_t(part.channel + 1u)};
                            unit_used[part.channel] = true;
                            slots.push_back(part);
                        }
                        n += 3;
                        continue;
                    }
                } else {
                    uint32_t val = m.c_f32(0.0f);
                    switch (op) {
                    case 0x00: val = fadd(a, b); break;
                    case 0x01: val = mul_dx9(a, b); break;
                    case 0x02: val = fmul(a, b); break;
                    case 0x03: case 0x05: val = minmax(true, op == 0x05, a, b); break;
                    case 0x04: case 0x06: val = minmax(false, op == 0x06, a, b); break;
                    case 0x08: val = b2f(fn.res(b_t, spv::Op::OpFOrdEqual, a, b)); break;
                    case 0x09: val = b2f(fn.res(b_t, spv::Op::OpFOrdGreaterThan, a, b)); break;
                    case 0x0A: val = b2f(fn.res(b_t, spv::Op::OpFOrdGreaterThanEqual, a, b)); break;
                    case 0x0B: val = b2f(fn.res(b_t, spv::Op::OpFUnordNotEqual, a, b)); break;
                    case 0x0C: val = b2mask(fn.res(b_t, spv::Op::OpFOrdEqual, a, b)); break;
                    case 0x0D: val = b2mask(fn.res(b_t, spv::Op::OpFOrdGreaterThan, a, b)); break;
                    case 0x0E: val = b2mask(fn.res(b_t, spv::Op::OpFOrdGreaterThanEqual, a, b)); break;
                    case 0x0F: val = b2mask(fn.res(b_t, spv::Op::OpFUnordNotEqual, a, b)); break;
                    // Some drivers truncate Fract in (-0.5, 0), even for x that round up to 1.0.
                    case 0x10: {
                        uint32_t offset = fn.res(u32, spv::Op::OpISub, to_u(a), m.c_u32(0x80000001u));
                        uint32_t negative = fn.res(b_t, spv::Op::OpULessThan, offset, m.c_u32(0x3effffffu));
                        val = fn.res(f32, spv::Op::OpSelect, negative, fadd(m.c_f32(1.f), a), fn.glsl(f32, GLSLstd450Fract, a));
                        break;
                    }
                    case 0x11: val = fn.glsl(f32, GLSLstd450Trunc, a); break;
                    case 0x12: val = fn.glsl(f32, GLSLstd450Ceil, a); break;
                    case 0x13: val = fn.glsl(f32, GLSLstd450RoundEven, a); break;
                    case 0x14: val = fn.glsl(f32, GLSLstd450Floor, a); break;
                    case 0x15: case 0x16: {
                        // MOVA rounds as floor(x + 0.5) and MOVA_FLOOR reads subnormals as zero. Results outside
                        // [-256, 255], infinities and NaN give -256, in the destination and in AR.
                        // |x| >= 512, infinities and NaN are tested on the bits, so only finite values reach the
                        // float compares.
                        uint32_t large = fn.res(b_t, spv::Op::OpUGreaterThanEqual,
                                                fn.res(u32, spv::Op::OpBitwiseAnd, to_u(a), m.c_u32(0x7FFFFFFFu)),
                                                m.c_u32(0x44000000u));
                        uint32_t x = fn.res(f32, spv::Op::OpSelect, large, m.c_f32(0.0f), a);
                        if (op == 0x16) {
                            uint32_t exponent = fn.res(u32, spv::Op::OpBitwiseAnd, to_u(a), m.c_u32(0x7F800000u));
                            x = fn.res(f32, spv::Op::OpSelect, fn.res(b_t, spv::Op::OpIEqual, exponent, m.c_u32(0u)),
                                       m.c_f32(0.0f), x);
                        }
                        uint32_t rnd = fn.glsl(f32, GLSLstd450Floor, x);
                        if (op == 0x15) {
                            uint32_t up = fn.res(b_t, spv::Op::OpFOrdGreaterThanEqual, fn.res(f32, spv::Op::OpFSub, x, rnd),
                                                 m.c_f32(0.5f));
                            rnd = fn.res(f32, spv::Op::OpFAdd, rnd, fn.res(f32, spv::Op::OpSelect, up, m.c_f32(1.0f), m.c_f32(0.0f)));
                        }
                        uint32_t in_range = fn.res(b_t, spv::Op::OpLogicalAnd,
                                                   fn.res(b_t, spv::Op::OpFOrdGreaterThanEqual, rnd, m.c_f32(-256.0f)),
                                                   fn.res(b_t, spv::Op::OpFOrdLessThanEqual, rnd, m.c_f32(255.0f)));
                        in_range = fn.res(b_t, spv::Op::OpLogicalAnd, in_range, fn.res(b_t, spv::Op::OpLogicalNot, large));
                        uint32_t ar = fn.res(i32, spv::Op::OpConvertFToS,
                                             fn.res(f32, spv::Op::OpSelect, in_range, rnd, m.c_f32(-256.0f)));
                        val = from_i(ar);
                        slot.ar = ar;
                        break;
                    }
                    case 0x18: case 0x60: {
                        // The destination keeps the source bits.
                        val = a;
                        slot.ar = fn.glsl(i32, GLSLstd450SClamp, to_i(a), m.c_i32(-256), m.c_i32(255));
                        break;
                    }
                    case 0x19: {
                        val = a;
                        if (act_known_true && !group_guard && !slot.pred_sel && !clamp && ((w1 >> 5) & 3u) == 0u &&
                            !((w0 >> 12) & 1) && !(w1 & 1)) {
                            slot.cube_tag = read_cube_tag(w0 & 0x1FFu, (w0 >> 9) & 1, (w0 >> 10) & 3u);
                        }
                        break;
                    }
                    case 0x1A: val = m.c_f32(0.0f); slot.write = false; break;
                    case 0x1E: val = pred_op(fn.res(b_t, spv::Op::OpUGreaterThan, to_u(a), to_u(b))); break;
                    case 0x1F: val = pred_op(fn.res(b_t, spv::Op::OpUGreaterThanEqual, to_u(a), to_u(b))); break;
                    case 0x20: val = pred_op(fn.res(b_t, spv::Op::OpFOrdEqual, a, b)); break;
                    case 0x21: val = pred_op(fn.res(b_t, spv::Op::OpFOrdGreaterThan, a, b)); break;
                    case 0x22: val = pred_op(fn.res(b_t, spv::Op::OpFOrdGreaterThanEqual, a, b)); break;
                    case 0x23: val = pred_op(fn.res(b_t, spv::Op::OpFUnordNotEqual, a, b)); break;
                    case 0x2C: val = kill_op(fn.res(b_t, spv::Op::OpFOrdEqual, a, b)); break;
                    case 0x2D: val = kill_op(fn.res(b_t, spv::Op::OpFOrdGreaterThan, a, b)); break;
                    case 0x2E: val = kill_op(fn.res(b_t, spv::Op::OpFOrdGreaterThanEqual, a, b)); break;
                    case 0x2F: val = kill_op(fn.res(b_t, spv::Op::OpFUnordNotEqual, a, b)); break;
                    case 0x30: val = from_i(fn.res(i32, spv::Op::OpBitwiseAnd, to_i(a), to_i(b))); break;
                    case 0x31: val = from_i(fn.res(i32, spv::Op::OpBitwiseOr, to_i(a), to_i(b))); break;
                    case 0x32: val = from_i(fn.res(i32, spv::Op::OpBitwiseXor, to_i(a), to_i(b))); break;
                    case 0x33: val = from_i(fn.res(i32, spv::Op::OpNot, to_i(a))); break;
                    case 0x34: val = from_i(fn.res(i32, spv::Op::OpIAdd, to_i(a), to_i(b))); break;
                    case 0x35: val = from_i(fn.res(i32, spv::Op::OpISub, to_i(a), to_i(b))); break;
                    case 0x36: val = from_i(fn.glsl(i32, GLSLstd450SMax, to_i(a), to_i(b))); break;
                    case 0x37: val = from_i(fn.glsl(i32, GLSLstd450SMin, to_i(a), to_i(b))); break;
                    case 0x38: val = from_u(fn.glsl(u32, GLSLstd450UMax, to_u(a), to_u(b))); break;
                    case 0x39: val = from_u(fn.glsl(u32, GLSLstd450UMin, to_u(a), to_u(b))); break;
                    case 0x3A: val = b2mask(fn.res(b_t, spv::Op::OpIEqual, to_i(a), to_i(b))); break;
                    case 0x3B: val = b2mask(fn.res(b_t, spv::Op::OpSGreaterThan, to_i(a), to_i(b))); break;
                    case 0x3C: val = b2mask(fn.res(b_t, spv::Op::OpSGreaterThanEqual, to_i(a), to_i(b))); break;
                    case 0x3D: val = b2mask(fn.res(b_t, spv::Op::OpINotEqual, to_i(a), to_i(b))); break;
                    case 0x3E: val = b2mask(fn.res(b_t, spv::Op::OpUGreaterThan, to_u(a), to_u(b))); break;
                    case 0x3F: val = b2mask(fn.res(b_t, spv::Op::OpUGreaterThanEqual, to_u(a), to_u(b))); break;
                    case 0x40: val = kill_op(fn.res(b_t, spv::Op::OpUGreaterThan, to_u(a), to_u(b))); break;
                    case 0x41: val = kill_op(fn.res(b_t, spv::Op::OpUGreaterThanEqual, to_u(a), to_u(b))); break;
                    case 0x42: val = pred_op(fn.res(b_t, spv::Op::OpIEqual, to_i(a), to_i(b))); break;
                    case 0x43: val = pred_op(fn.res(b_t, spv::Op::OpSGreaterThan, to_i(a), to_i(b))); break;
                    case 0x44: val = pred_op(fn.res(b_t, spv::Op::OpSGreaterThanEqual, to_i(a), to_i(b))); break;
                    case 0x45: val = pred_op(fn.res(b_t, spv::Op::OpINotEqual, to_i(a), to_i(b))); break;
                    case 0x46: val = kill_op(fn.res(b_t, spv::Op::OpIEqual, to_i(a), to_i(b))); break;
                    case 0x47: val = kill_op(fn.res(b_t, spv::Op::OpSGreaterThan, to_i(a), to_i(b))); break;
                    case 0x48: val = kill_op(fn.res(b_t, spv::Op::OpSGreaterThanEqual, to_i(a), to_i(b))); break;
                    case 0x49: val = kill_op(fn.res(b_t, spv::Op::OpINotEqual, to_i(a), to_i(b))); break;
                    case 0x61: val = fn.glsl(f32, GLSLstd450Exp2, a); break;
                    case 0x62: case 0x63: val = fn.glsl(f32, GLSLstd450Log2, a); break;
                    case 0x64: case 0x65: case 0x66: {
                        val = fn.res(f32, spv::Op::OpFDiv, m.c_f32(1.0f), a);
                        if (op != 0x64 && act_known_true && !group_guard && !slot.pred_sel && !clamp &&
                            ((w1 >> 5) & 3u) == 0u && !((w0 >> 12) & 1) && (w1 & 1)) {
                            CubeTag ta = read_cube_tag(w0 & 0x1FFu, (w0 >> 9) & 1, (w0 >> 10) & 3u);
                            if (ta.id && ta.kind == 3) slot.cube_tag = {ta.id, 5};
                        }
                        break;
                    }
                    case 0x67: case 0x68: case 0x69: val = fn.glsl(f32, GLSLstd450InverseSqrt, a); break;
                    case 0x6A: val = fn.glsl(f32, GLSLstd450Sqrt, a); break;
                    case 0x6B: val = from_i(fn.res(i32, spv::Op::OpConvertFToS, a)); break;
                    case 0x6C: val = int_to_float(to_u(a), true); break;
                    case 0x6D: val = int_to_float(to_u(a), false); break;
                    // SIN and COS take revolutions.
                    case 0x6E: val = sin_cos(GLSLstd450Sin, a); break;
                    case 0x6F: val = sin_cos(GLSLstd450Cos, a); break;
                    case 0x70: val = from_i(fn.res(i32, spv::Op::OpShiftRightArithmetic, to_i(a), shift_count_i(b))); break;
                    case 0x71: val = from_u(fn.res(u32, spv::Op::OpShiftRightLogical, to_u(a), shift_count_u(b))); break;
                    case 0x72: val = from_i(fn.res(i32, spv::Op::OpShiftLeftLogical, to_i(a), shift_count_i(b))); break;
                    case 0x73: val = from_i(fn.res(i32, spv::Op::OpIMul, to_i(a), to_i(b))); break;
                    case 0x74: val = from_i(fn.res(i32, spv::Op::OpCompositeExtract, fn.res(get_t_mul_s(), spv::Op::OpSMulExtended, to_i(a), to_i(b)), 1u)); break;
                    case 0x75: val = from_u(fn.res(u32, spv::Op::OpIMul, to_u(a), to_u(b))); break;
                    case 0x76: val = from_u(fn.res(u32, spv::Op::OpCompositeExtract, fn.res(get_t_mul_u(), spv::Op::OpUMulExtended, to_u(a), to_u(b)), 1u)); break;
                    case 0x77: case 0x78: {
                        // A signed or unsigned fixed-point reciprocal. Saturate 0 and +1 before conversion.
                        const bool sign = op == 0x77;
                        const auto small = fn.res(b_t, spv::Op::OpULessThanEqual, to_u(a), m.c_u32(1));
                        const auto bits = fn.res(u32, spv::Op::OpSelect, small, m.c_u32(2), to_u(a));
                        const auto divisor = sign ? fn.res(f32, spv::Op::OpConvertSToF, fn.res(i32, spv::Op::OpBitcast, bits))
                                                  : fn.res(f32, spv::Op::OpConvertUToF, bits);
                        const auto recip = fn.res(f32, spv::Op::OpFDiv, m.c_f32(sign ? 0x1p31f : 0x1p32f), divisor);
                        const auto result = sign ? fn.res(u32, spv::Op::OpBitcast, fn.res(i32, spv::Op::OpConvertFToS, recip))
                                                 : fn.res(u32, spv::Op::OpConvertFToU, recip);
                        val = from_u(fn.res(u32, spv::Op::OpSelect, small, m.c_u32(sign ? 0x7fffffffu : 0xffffffffu), result));
                        break;
                    }
                    case 0x79: val = from_u(fn.res(u32, spv::Op::OpConvertFToU, a)); break;
                    default: break;
                    }
                    UnarySpecial special;
                    if (unary_special(op, special)) val = apply_unary_special(fn, op, a, val, special);
                    if (int_result_op(op)) clamp = false;
                    else val = scale_output(fn, val, w1);
                    slot.to_scalar = is_scalar_only(op) || unit_used[slot.channel];
                    slot.value = val;
                }
            }
            if (clamp) slot.value = saturate(slot.value);
            if (!slot.to_scalar) unit_used[slot.channel] = true;
            slots.push_back(slot);
        }

        uint32_t old_pred = any_pred_sel ? fn.load(b_t, v_pred) : 0u;
        std::array<CubeTag, 4> next_pv{};
        CubeTag next_ps{};
        for (const auto &slot : slots) {
            const CubeTag tag = (act_known_true && !group_guard && !slot.pred_sel) ? slot.cube_tag : CubeTag{};
            if (slot.write) {
                if (!slot.relative && slot.dst < 128u && slot.channel < 4u)
                    cube_reg_tags[slot.dst][slot.channel] = tag;
                else if (slot.relative)
                    cube_reg_tags = {};
            }
            if (slot.to_scalar) next_ps = tag;
            else if (slot.channel < 4u) next_pv[slot.channel] = tag;
            uint32_t l_ps = 0, l_pe = 0;
            if (slot.pred_sel) {
                uint32_t pcond = slot.pred_sel == 2 ? fn.res(b_t, spv::Op::OpLogicalNot, old_pred) : old_pred;
                l_ps = m.fresh();
                l_pe = m.fresh();
                fn.if_cond(pcond, l_pe, l_ps, l_pe);
                fn.label(l_ps);
            }
            if (slot.write) {
                if (!slot.relative) {
                    fn.store(reg_ch_ptr(fn, slot.dst, slot.channel), slot.value);
                } else {
                    index_mode = slot.index_mode;
                    uint32_t dest = fn.res(i32, spv::Op::OpIAdd, m.c_i32(int32_t(slot.dst)), emit_index_offset(fn, false));
                    if (snap.register_draw) {
                        uint32_t l_in = m.fresh(), l_ok = m.fresh();
                        fn.if_cond(fn.res(b_t, spv::Op::OpULessThan, fn.res(u32, spv::Op::OpBitcast, dest), m.c_u32(128u)), l_ok, l_in, l_ok);
                        fn.label(l_in);
                        fn.store(fn.ac(m.t_ptr(spv::StorageClass::Private, f32), v_R, dest, m.c_u32(slot.channel)), slot.value);
                        fn.branch(l_ok);
                        fn.label(l_ok);
                    } else {
                        fn.store(fn.ac(m.t_ptr(spv::StorageClass::Private, f32), v_R, dest, m.c_u32(slot.channel)), slot.value);
                    }
                }
            }
            if (slot.to_scalar) fn.store(v_PS, slot.value);
            else fn.store(fn.ac(m.t_ptr(spv::StorageClass::Private, f32), v_PV, m.c_u32(slot.channel)), slot.value);

            if (slot.after_kind == 1) {
                fn.store(v_pred, slot.after_arg);
                if (slot.after_update_exec) {
                    fn.store(v_act, slot.after_arg);
                    act_known_true = false;
                clear_cube_tags();
                }
            } else if (slot.after_kind == 2) {
                uint32_t l_k = m.fresh(), l_kd = m.fresh();
                fn.if_cond(slot.after_arg, l_kd, l_k, l_kd);
                fn.label(l_k);
                if (use_demote) { enable_demote(); fn.demote(); }
                else if (defers_kill) fn.store(v_killed, m.c_bool(true));
                else fn.kill();
                fn.branch(l_kd);
                fn.label(l_kd);
            }
            // Without register draws every relative access reads AR.x.
            if (slot.ar) {
                const int32_t ar_channel = snap.register_draw ? int32_t(slot.channel) : 0;
                fn.store(fn.ac(m.t_ptr(spv::StorageClass::Private, i32), v_AR, m.c_i32(ar_channel)), slot.ar);
            }
            if (slot.update_pred) fn.store(v_pred, fn.res(b_t, spv::Op::OpFOrdEqual, slot.value, m.c_f32(0.0f)));
            if (slot.update_exec) {
                fn.store(v_act, fn.res(b_t, spv::Op::OpFOrdEqual, slot.value, m.c_f32(0.0f)));
                act_known_true = false;
                clear_cube_tags();
            }

            if (slot.pred_sel) {
                fn.branch(l_pe);
                fn.label(l_pe);
            }
        }
        if (!act_known_true || group_guard) {
            clear_cube_tags();
        } else {
            cube_pv_tags = next_pv;
            cube_ps_tag = next_ps;
        }
        if (l_skip) {
            fn.branch(l_skip);
            fn.label(l_skip);
        }
    }

    void emit_alu_clause(FnBuilder &fn, uint32_t w0, uint32_t w1, bool &act_known_true) {
        uint32_t addr = w0 & 0x3FFFFFu, count = ((w1 >> 18) & 0x7Fu) + 1u;
        if ((uint64_t(addr) + count) * 8 > snap.code.size()) return;
        kcache_bank[0] = (w0 >> 22) & 15u;
        kcache_bank[1] = (w0 >> 26) & 15u;
        kcache_mode[0] = w0 >> 30;
        kcache_mode[1] = w1 & 3u;
        kcache_addr[0] = (w1 >> 2) & 0xFFu;
        kcache_addr[1] = (w1 >> 10) & 0xFFu;
        uint32_t l_clause_skip = 0;
        if (!act_known_true) clear_cube_tags();
        if (snap.register_draw && !act_known_true) {
            uint32_t clause_act = fn.load(m.t_bool(), v_act);
            if (whole_quad(w1)) {
                clause_act = fn.res(m.t_bool(), spv::Op::OpFunctionCall, get_fn_quad_active(), clause_act);
            }
            uint32_t l_clause_act = m.fresh();
            l_clause_skip = m.fresh();
            fn.if_cond(clause_act, l_clause_skip, l_clause_act, l_clause_skip);
            fn.label(l_clause_act);
        }
        for (uint32_t slot = 0; slot < count;) {
            uint32_t length = 0, literal_words = 0;
            for (;; ++length) {
                if (slot + length >= count) {
                    if (l_clause_skip) { fn.branch(l_clause_skip); fn.label(l_clause_skip); }
                    return;
                }
                uint32_t v0 = word((addr + slot + length) * 2), v1 = word((addr + slot + length) * 2 + 1);
                bool three = ((v1 >> 15) & 7u) != 0;
                auto note = [&](uint32_t sel, uint32_t ch) { if (sel == 253) literal_words = std::max(literal_words, ch + 1); };
                note(v0 & 0x1FFu, (v0 >> 10) & 3u);
                note((v0 >> 13) & 0x1FFu, (v0 >> 23) & 3u);
                if (three) note(v1 & 0x1FFu, (v1 >> 10) & 3u);
                if (v0 >> 31) break;
            }
            ++length;
            uint32_t literals[4]{};
            for (uint32_t n = 0; n < literal_words; ++n) literals[n] = word((addr + slot + length) * 2 + n);
            uint32_t group_guard = (!snap.register_draw && !act_known_true) ? fn.load(m.t_bool(), v_act) : 0u;
            emit_alu_group(fn, (addr + slot) * 2, length, literals, group_guard, act_known_true);
            slot += length + (literal_words + 1) / 2;
        }
        if (l_clause_skip) {
            clear_cube_tags();
            fn.branch(l_clause_skip);
            fn.label(l_clause_skip);
        }
    }

    // GX2 takes both gradients from the top-left pixel of the quad.
    uint32_t coarse_gradient(FnBuilder &fn, uint32_t coords, bool horiz, unsigned lanes) {
        using enum spv::Op;
        const auto v = m.t_vec(m.t_f32(), lanes);
        const auto fine = fn.res(v, horiz ? OpDPdxFine : OpDPdyFine, coords);
        if (quad_derivatives) {
            m.cap(spv::Capability::GroupNonUniformQuad);
            return fn.res(v, OpGroupNonUniformQuadBroadcast, m.c_u32(uint32_t(spv::Scope::Subgroup)), fine, m.c_u32(0));
        }
        // A perpendicular derivative broadcasts the first row or column without quad operations.
        const auto at = fn.load(m.t_f32(), fn.ac(m.t_ptr(spv::StorageClass::Input, m.t_f32()), v_gl_FragCoord,
                                                 m.c_u32(horiz ? 1u : 0u)));
        const auto parity = fn.res(m.t_u32(), OpBitwiseAnd, fn.res(m.t_u32(), OpConvertFToU, at), m.c_u32(1u));
        const auto first = fn.res(m.t_bool(), OpIEqual, parity, m.c_u32(0u));
        const auto z = m.c_f32(0);
        const auto zero = lanes == 2 ? m.c_comp(v, {z,z}) : m.c_v4f_zero();
        const auto masked = fn.res(v, OpSelect, first, fn.res(v, OpFNegate, fine), zero);
        return fn.res(v, horiz ? OpDPdyFine : OpDPdxFine, masked);
    }

    uint32_t gradient_lod(FnBuilder &fn, uint32_t image, uint32_t uv, abi::ViewDim dim, uint32_t rec, float bias) {
        using enum spv::Op;
        const bool volume = dim == abi::ViewDim::D3;
        const bool layered = dim == abi::ViewDim::D2Array || dim == abi::ViewDim::CubeArray;
        const auto f = m.t_f32(), u = m.t_u32(), i = m.t_i32(), v = volume ? m.t_v3f() : m.t_v2f();
        auto size = fn.res(volume || layered ? m.t_v3i() : m.t_v2i(), OpImageQuerySizeLod, image, m.c_i32(0));
        if (layered) size = fn.res(m.t_v2i(), OpVectorShuffle, size, size, 0u, 1u);
        const auto scale = fn.res(v, OpConvertSToF, size);
        auto axis = [&](spv::Op derivative) {
            const auto grad = dim == abi::ViewDim::Cube || dim == abi::ViewDim::CubeArray ? coarse_gradient(fn, uv, derivative == OpDPdxFine, 2)
                                                        : fn.res(v, derivative, uv);
            auto delta = fn.res(v, OpFMul, fn.glsl(v, GLSLstd450FAbs, grad), scale);
            auto component = [&](unsigned k) {
                auto bits = fn.res(u, OpBitcast, fn.res(f, OpCompositeExtract, delta, k));
                // Round to seven mantissa bits, then drop the last bit before taking the log.
                bits = fn.res(u, OpBitwiseAnd, fn.res(u, OpIAdd, bits, m.c_u32(32768)), m.c_u32(0xfffe0000));
                bits = fn.glsl(u, GLSLstd450UMin, bits, m.c_u32(0x7f7e0000));
                auto r = fn.glsl(f, GLSLstd450FMax, fn.res(f, OpBitcast, bits), m.c_f32(0x1p-126f));
                auto l = fn.glsl(f, GLSLstd450Floor, fn.glsl(f, GLSLstd450Fma,
                                 fn.glsl(f, GLSLstd450Log2, r), m.c_f32(64), m.c_f32(0.25f)));
                return fn.res(f, OpSelect, fn.res(m.t_bool(), OpIEqual, bits, m.c_u32(0)), m.c_f32(-32768), l);
            };
            const auto x = component(0), y = component(1);
            auto major = fn.glsl(f, GLSLstd450FMax, x, y);
            auto middle = fn.glsl(f, GLSLstd450FMin, x, y);
            auto extra = [&](uint32_t other, uint32_t base) {
                auto gap = fn.glsl(f, GLSLstd450FMin, fn.res(f, OpFSub, major, other), m.c_f32(384));
                auto shift = fn.res(u, OpConvertFToU, fn.res(f, OpFMul, gap, m.c_f32(131072)));
                return fn.glsl(f, GLSLstd450Floor, fn.res(f, OpBitcast, fn.res(u, OpISub, m.c_u32(base), shift)));
            };
            if (!volume) return fn.res(f, OpFAdd, major, extra(middle, 0x42000000));
            // The smallest gradient contributes half the weight of the middle one.
            auto z = component(2);
            auto minor = fn.glsl(f, GLSLstd450FMin, middle, z);
            middle = fn.glsl(f, GLSLstd450FMax, middle, fn.glsl(f, GLSLstd450FMin, major, z));
            major = fn.glsl(f, GLSLstd450FMax, major, z);
            auto correction = fn.res(f, OpFAdd, extra(middle, 0x42000000), extra(minor, 0x41800000));
            return fn.res(f, OpFAdd, major, correction);
        };
        const auto dx = axis(OpDPdxFine), dy = axis(OpDPdyFine);
        auto raw = fn.glsl(f, GLSLstd450FMax, dx, dy);
        auto limits = fn.res(u, OpCompositeExtract, rec, 4u, 1u);
        auto mode = fn.res(u, OpCompositeExtract, rec, 4u, 3u);
        auto sb = fn.res(i, OpShiftRightArithmetic, fn.res(i, OpBitcast, mode), m.c_u32(20));
        auto biased = fn.res(f, OpFAdd, raw, fn.res(f, OpFAdd, fn.res(f, OpConvertSToF, sb), m.c_f32(bias)));
        // All-zero gradients keep the sentinel below any finite log.
        auto level = fn.res(f, OpSelect, fn.res(m.t_bool(), OpFOrdLessThan, raw, m.c_f32(-16384)),
                            m.c_f32(-512), fn.res(f, OpFMul, biased, m.c_f32(1.f / 64)));
        auto limit = [&](unsigned pos) {
            auto bits = fn.res(u, OpBitFieldUExtract, limits, m.c_u32(pos), m.c_u32(10));
            return fn.res(f, OpFMul, fn.res(f, OpConvertUToF, bits), m.c_f32(1.f / 64));
        };
        auto lo = limit(8), hi = limit(18);
        auto clamped = fn.glsl(f, GLSLstd450FClamp, level, lo, fn.glsl(f, GLSLstd450FMax, lo, hi));
        auto last = fn.res(i, OpISub, fn.res(i, OpImageQueryLevels, image), m.c_i32(1));
        clamped = fn.glsl(f, GLSLstd450FMin, clamped, fn.res(f, OpConvertSToF, last));
        auto mip = fn.res(u, OpBitFieldUExtract, mode, m.c_u32(abi::kTexMapMipShift), m.c_u32(2));
        auto nearest = fn.glsl(f, GLSLstd450Floor, fn.res(f, OpFAdd, clamped, m.c_f32(0.5f)));
        auto selected = fn.res(f, OpSelect, fn.res(m.t_bool(), OpIEqual, mip, m.c_u32(1)), nearest, clamped);
        return fn.res(m.t_v4f(), OpCompositeConstruct, level, selected, level, selected);
    }

    void emit_tex_clause(FnBuilder &fn, uint32_t addr, uint32_t count, bool act_known_true, bool vertex_clause = false) {
        if (uint64_t(addr) * 8 + uint64_t(count) * 16 > snap.code.size()) return;
        uint32_t f32 = m.t_f32(), i32 = m.t_i32(), u32 = m.t_u32(), v4f = m.t_v4f(), v4i = m.t_v4i(), v4u = m.t_v4u();

        // TEX leaves a lane with DST_SEL 6 unchanged, like 7.
        auto store_dst_channels = [&](uint32_t dst, uint32_t w1, uint32_t t_v4f, bool query, bool tex) {
            uint32_t one = query ? fn.res(f32, spv::Op::OpBitcast, m.c_i32(1)) : m.c_f32(1.0f);
            for (uint32_t k = 0; k < 4; ++k) {
                uint32_t sel = (w1 >> (9 + 3 * k)) & 7u;
                if (sel == 7 || (tex && sel == 6)) continue;
                uint32_t v = (sel < 4) ? fn.res(f32, spv::Op::OpCompositeExtract, t_v4f, sel) : (sel == 5) ? one : m.c_f32(0.0f);
                fn.store(reg_ch_ptr(fn, dst, k), v);
                if (dst < 128u) cube_reg_tags[dst][k] = {};
            }
        };

        for (uint32_t n = 0; n < count; ++n) {
            uint32_t w0 = word((addr + n * 2) * 2), w1 = word((addr + n * 2) * 2 + 1), w2 = word((addr + n * 2) * 2 + 2);
            uint32_t op = w0 & 31u, unit = (w0 >> 8) & 0xFFu, src = (w0 >> 16) & 0x7Fu, dst = w1 & 0x7Fu;
            if (vertex_clause && !use_ring_fetch()) {
                using enum spv::Op;
                const auto fetch = detail::vertex_fetch(w0, w1, w2);
                if ((!is_vs && !is_cs) || fetch.buffer >= 16 || !fetch.format) {
                    error = "invalid vertex fetch descriptor";
                    continue;
                }
                const auto &fetches = is_vs ? vs_ref->vertex_fetches : cs_ref->vertex_fetches;
                const auto it = std::find(fetches.begin(), fetches.end(), fetch);
                if (it == fetches.end()) {
                    error = "missing vertex fetch descriptor";
                    continue;
                }
                const auto slot = m.c_u32(attribute_count + uint32_t(it - fetches.begin()));
                const auto base = load_push_uvec2(fn, 3u);
                const auto limit = fn.load(u32, fn.ac(m.t_ptr(spv::StorageClass::PushConstant, u32), v_push, m.c_i32(5)));
                auto valid = fn.res(m.t_bool(), OpLogicalAnd, emit_has_bda(fn, base), fn.res(m.t_bool(), OpULessThan, slot, limit));
                if (!act_known_true) valid = fn.res(m.t_bool(), OpLogicalAnd, valid, fn.load(m.t_bool(), v_act));
                const auto pull = m.fresh(), done = m.fresh();
                fn.if_cond(valid, done, pull, done);
                fn.label(pull);
                const auto span = fn.res(ptr_psb_fetch_rec_span, OpBitcast, base);
                const auto ptr = m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, t_fetch_rec);
                auto rec = fn.load_psb(t_fetch_rec, fn.ac(ptr, span, m.c_i32(0), slot), 16);
                const auto index = fn.res(i32, OpBitcast, fn.load(f32, reg_ch_ptr(fn, src, (w0 >> 24) & 3u)));
                auto value = fixed_fetch(fn, {fetch.format,0x688}, rec, index, m.c_u32(0));
                if (!value) value = fn.res(v4f, OpFunctionCall, get_fn_pull_attr(), rec, index, m.c_u32(0));
                store_dst_channels(dst, w1, value, ((w1 >> 28) & 3u) == 1, true);
                fn.branch(done);
                fn.label(done);
                continue;
            }
            const bool zero = snap.register_draw && !snap.is_vertex && detail::tex_zero_result(op, w0, w1);
            const bool integer_one = zero && detail::tex_typed_one(op, w1) &&
                                     resolve_view_class(unit, false).numeric != abi::NumericClass::Float;
            if (zero && op != 0x0E) {
                uint32_t done = 0;
                if (!act_known_true) {
                    const auto active = m.fresh();
                    done = m.fresh();
                    fn.if_cond(fn.load(m.t_bool(), v_act), done, active, done);
                    fn.label(active);
                }
                store_dst_channels(dst, w1, m.c_v4f_zero(), integer_one, true);
                if (done) { fn.branch(done); fn.label(done); }
                continue;
            }

            if (op == 0 && unit == 159 && use_ring_fetch()) {
                uint32_t l_done = 0;
                if (!act_known_true) {
                    uint32_t l_act = m.fresh();
                    l_done = m.fresh();
                    fn.if_cond(fn.load(m.t_bool(), v_act), l_done, l_act, l_done);
                    fn.label(l_act);
                }
                uint32_t src_ch = (w0 >> 24) & 3u;
                uint32_t src_f = fn.load(f32, reg_ch_ptr(fn, src, src_ch));
                uint32_t base_addr = fn.res(u32, spv::Op::OpIAdd, fn.res(u32, spv::Op::OpBitcast, src_f), m.c_u32((w2 & 65535u) / 4u));
                uint32_t bref15 = fn.hoisted_block_ref[15u];
                uint32_t rfn = bref15 ? get_fn_read_vec4_ref() : get_fn_read_block();
                std::array<uint32_t, 4> fetched{};
                for (uint32_t k = 0; k < 4; ++k) {
                    uint32_t ak = fn.res(u32, spv::Op::OpIAdd, base_addr, m.c_u32(k));
                    uint32_t vidx = fn.res(u32, spv::Op::OpShiftRightLogical, ak, m.c_u32(2u));
                    uint32_t v = bref15
                        ? fn.res(v4f, spv::Op::OpFunctionCall, rfn, bref15, vidx)
                        : fn.res(v4f, spv::Op::OpFunctionCall, rfn, m.c_u32(15u), fn.res(i32, spv::Op::OpBitcast, vidx));
                    uint32_t rem = fn.res(u32, spv::Op::OpBitwiseAnd, ak, m.c_u32(3u));
                    uint32_t v_tmp = fn.local_var(v4f, v);
                    fetched[k] = fn.load(f32, fn.ac(m.t_ptr(spv::StorageClass::Function, f32), v_tmp, rem));
                }
                uint32_t fv4 = fn.res(v4f, spv::Op::OpCompositeConstruct, fetched[0], fetched[1], fetched[2], fetched[3]);
                store_dst_channels(dst, w1, fv4, false, false);
                if (l_done) {
                    fn.branch(l_done);
                    fn.label(l_done);
                }
                continue;
            }
            if (op == 0x00 && ((w0 >> 5) & 3u) == 2 && unit >= 128 && unit < 144) {
                uint32_t block = unit - 128u + (snap.register_draw ? 16u : 0u);
                uint32_t src_sel = (w0 >> 24) & 3u, offset = (w2 & 0xFFFFu) / 16u;
                uint32_t l_done = 0;
                if (!act_known_true) {
                    uint32_t l_act = m.fresh();
                    l_done = m.fresh();
                    fn.if_cond(fn.load(m.t_bool(), v_act), l_done, l_act, l_done);
                    fn.label(l_act);
                }
                uint32_t rf = fn.load(f32, reg_ch_ptr(fn, src, src_sel));
                uint32_t bidx = fn.res(i32, spv::Op::OpIAdd, fn.res(i32, spv::Op::OpBitcast, rf), m.c_i32(int32_t(offset)));
                uint32_t bref = (block < 32u) ? fn.hoisted_block_ref[block] : 0u;
                uint32_t t = bref
                    ? fn.res(v4f, spv::Op::OpFunctionCall, get_fn_read_vec4_ref(), bref, fn.res(u32, spv::Op::OpBitcast, bidx))
                    : fn.res(v4f, spv::Op::OpFunctionCall, get_fn_read_block(), m.c_u32(block), bidx);
                store_dst_channels(dst, w1, t, false, false);
                if (l_done) {
                    fn.branch(l_done);
                    fn.label(l_done);
                }
                continue;
            }
            if (snap.is_vertex && unit >= 160 && unit < 176) unit -= 160;
            bool get_g = op == 7 || op == 8, set_g = op == 11 || op == 12;
            bool gradient = snap.register_draw && (get_g || set_g);
            if (!gradient && unit >= abi::kMaxTextureUnits) continue;
            bool load = op == 0x03, query = detail::tex_size_query(op);
            bool compare = op >= 0x18 && op <= 0x1F;

            auto src_comp = [&](uint32_t k, bool integer) -> uint32_t {
                uint32_t sel = (w2 >> (20 + 3 * k)) & 7u;
                if (sel < 4) {
                    uint32_t fv = fn.load(f32, reg_ch_ptr(fn, src, sel));
                    return integer ? fn.res(i32, spv::Op::OpBitcast, fv) : fv;
                }
                if (integer) return m.c_i32(sel == 5 ? 1 : 0);
                return m.c_f32(sel == 5 ? 1.0f : 0.0f);
            };

            if (op == 0x0E) {
                uint32_t l_done = 0;
                if (!act_known_true) {
                    uint32_t l_act = m.fresh();
                    l_done = m.fresh();
                    fn.if_cond(fn.load(m.t_bool(), v_act), l_done, l_act, l_done);
                    fn.label(l_act);
                }
                fn.store(v_cube_indices[unit], src_comp(0, false));
                if (zero) store_dst_channels(dst, w1, m.c_v4f_zero(), integer_one, true);
                if (l_done) { fn.branch(l_done); fn.label(l_done); }
                continue;
            }

            if (gradient) {
                uint32_t c0 = src_comp(0, false), c1 = src_comp(1, false), c2 = src_comp(2, false), c3 = src_comp(3, false);
                uint32_t coords = fn.res(v4f, spv::Op::OpCompositeConstruct, c0, c1, c2, c3);
                bool horiz = op == 7 || op == 11;
                if (set_g) {
                    if (act_known_true) {
                        fn.store(horiz ? v_gradH : v_gradV, coords);
                    } else {
                        uint32_t l_a = m.fresh(), l_d = m.fresh();
                        fn.if_cond(fn.load(m.t_bool(), v_act), l_d, l_a, l_d);
                        fn.label(l_a);
                        fn.store(horiz ? v_gradH : v_gradV, coords);
                        fn.branch(l_d);
                        fn.label(l_d);
                    }
                } else {
                    const auto tv = coarse_gradient(fn, coords, horiz, 4);
                    if (act_known_true) {
                        store_dst_channels(dst, w1, tv, false, true);
                    } else {
                        uint32_t l_a = m.fresh(), l_d = m.fresh();
                        fn.if_cond(fn.load(m.t_bool(), v_act), l_d, l_a, l_d);
                        fn.label(l_a);
                        store_dst_channels(dst, w1, tv, false, true);
                        fn.branch(l_d);
                        fn.label(l_d);
                    }
                }
                continue;
            }

            abi::ViewClass vc = resolve_view_class(unit, compare).instruction_view(op);
            if (vc.dim == abi::ViewDim::D2 && vc.msaa && vc.aspect == abi::ViewAspect::Color && !load && !query) vc.msaa = false;
            uint32_t sampler_unit = abi::kSamplerlessSlot;
            if (!load && !query) sampler_unit = snap.register_draw ? ((w2 >> 15) & 31u) : unit;
            uint32_t rec_idx = find_tex_rec_idx(unit, sampler_unit, vc, compare, op, w1);
            const float lod_bias = detail::tex_lod_bias(op, w1);
            auto add_bias = [&](uint32_t lod) {
                return lod_bias != 0.0f ? fn.res(f32, spv::Op::OpFAdd, lod, m.c_f32(lod_bias)) : lod;
            };
            unsigned arr_bit = vk_image_array_bit(vc);
            uint32_t img_t = t_img_arr[arr_bit];
            uint32_t img_arr_v = v_img_arr[arr_bit];
            bool int_result = vc.numeric != abi::NumericClass::Float;

            int32_t off_x = 0, off_y = 0, off_z = 0;
            bool has_offset = false;
            // Offsets are in half texels. Odd ones cannot be a ConstOffset and shift the coordinates instead,
            // except for LD, which reads offset >> 1 texels away.
            bool half_offset = false;
            float half_x = 0.0f, half_y = 0.0f, half_z = 0.0f;
            if (snap.register_draw && !query && (w2 & 0x7FFFu)) {
                auto toff = [&](unsigned sh) { int bits = (w2 >> sh) & 31; return bits >= 16 ? bits - 32 : bits; };
                int x = toff(0), y = toff(5), z = vc.dim == abi::ViewDim::D3 ? toff(10) : 0;
                const bool volume = vc.dim == abi::ViewDim::D3 && (op == 0x13 || op == 0x17);
                if (!vc.is_cube() && (load || (!volume && !((x | y | z) & 1)))) {
                    has_offset = true;
                    off_x = x >> 1; off_y = y >> 1; off_z = z >> 1;
                } else if (!vc.is_cube() && !load) {
                    half_offset = true;
                    half_x = x * 0.5f; half_y = y * 0.5f; half_z = z * 0.5f;
                }
            }
            uint32_t const_off = 0;
            if (has_offset) {
                const_off = (vc.dim == abi::ViewDim::D3)
                    ? m.c_comp(m.t_v3i(), {m.c_i32(off_x), m.c_i32(off_y), m.c_i32(off_z)})
                    : m.c_comp(m.t_v2i(), {m.c_i32(off_x), m.c_i32(off_y)});
            }

            bool implicit = snap.register_draw && !snap.is_vertex && (op == 0x06 || op == 0x10 || op == 0x12 || op == 0x18 || op == 0x1A);
            uint32_t l_done = 0;
            if (!act_known_true) {
                l_done = m.fresh();
                if (!implicit) {
                    uint32_t l_run = m.fresh();
                    fn.if_cond(fn.load(m.t_bool(), v_act), l_done, l_run, l_done);
                    fn.label(l_run);
                }
            }

            uint32_t tslots = (rec_idx < fn.hoisted_tex_slots.size()) ? fn.hoisted_tex_slots[rec_idx] : 0u;
            if (!tslots && !fn.terminated) {
                if (auto it = fn.bb_tex_slots_cache.find(rec_idx); it != fn.bb_tex_slots_cache.end())
                    tslots = it->second;
            }
            if (!tslots) {
                if (fn.hoisted_tex_addr) {
                    tslots = fn.res(m.t_v2u(), spv::Op::OpFunctionCall, get_fn_read_tex_slots(), fn.hoisted_tex_addr, m.c_u32(rec_idx));
                } else {
                    uint32_t tr = fn.res(t_tex_rec, spv::Op::OpFunctionCall, get_fn_read_tex_rec(), m.c_u32(rec_idx));
                    tslots = fn.res(m.t_v2u(), spv::Op::OpCompositeConstruct,
                                    fn.res(u32, spv::Op::OpCompositeExtract, tr, 0u),
                                    fn.res(u32, spv::Op::OpCompositeExtract, tr, 1u));
                }
                if (!fn.terminated) fn.bb_tex_slots_cache.emplace(rec_idx, tslots);
            }
            uint32_t img_slot = fn.res(u32, spv::Op::OpCompositeExtract, tslots, 0u);
            uint32_t samp_slot = fn.res(u32, spv::Op::OpCompositeExtract, tslots, 1u);
            uint32_t img_val = fn.load(img_t, fn.ac(m.t_ptr(spv::StorageClass::UniformConstant, img_t), img_arr_v, img_slot));

            uint32_t final_t = m.c_v4f_zero();
            uint32_t layer_outside = 0, layer_border = 0;

            if (query) {
                if (vc.msaa) {
                    uint32_t sz_t = vc.dim == abi::ViewDim::D2Array ? m.t_v3i() : m.t_v2i();
                    uint32_t sz = fn.res(sz_t, spv::Op::OpImageQuerySize, img_val);
                    uint32_t sx = fn.res(i32, spv::Op::OpCompositeExtract, sz, 0u);
                    uint32_t sy = fn.res(i32, spv::Op::OpCompositeExtract, sz, 1u);
                    uint32_t szz = vc.dim == abi::ViewDim::D2Array ? fn.res(i32, spv::Op::OpCompositeExtract, sz, 2u) : m.c_i32(0);
                    uint32_t count = op == 0x05 ? fn.res(i32, spv::Op::OpImageQuerySamples, img_val) : m.c_i32(1);
                    uint32_t in_view = fn.res(m.t_bool(), spv::Op::OpULessThan, fn.res(u32, spv::Op::OpBitcast, src_comp(3, true)),
                                              fn.res(u32, spv::Op::OpBitcast, count));
                    auto size = [&](uint32_t v) { return fn.res(i32, spv::Op::OpSelect, in_view, v, m.c_i32(0)); };
                    uint32_t iv = fn.res(v4i, spv::Op::OpCompositeConstruct, size(sx), size(sy), size(szz), count);
                    final_t = fn.res(v4f, spv::Op::OpBitcast, iv);
                } else {
                    uint32_t lvls = fn.res(i32, spv::Op::OpImageQueryLevels, img_val);
                    uint32_t raw_mip = src_comp(3, true);
                    uint32_t mip = fn.glsl(i32, GLSLstd450SClamp, raw_mip, m.c_i32(0), fn.res(i32, spv::Op::OpISub, lvls, m.c_i32(1)));
                    bool has_z = vc.dim == abi::ViewDim::D3 || vc.dim == abi::ViewDim::D2Array || vc.dim == abi::ViewDim::CubeArray;
                    uint32_t sz_t = has_z ? m.t_v3i() : m.t_v2i();
                    uint32_t sz = fn.res(sz_t, spv::Op::OpImageQuerySizeLod, img_val, mip);
                    uint32_t sx = fn.res(i32, spv::Op::OpCompositeExtract, sz, 0u);
                    uint32_t sy = fn.res(i32, spv::Op::OpCompositeExtract, sz, 1u);
                    uint32_t szz = has_z && vc.dim != abi::ViewDim::CubeArray
                        ? fn.res(i32, spv::Op::OpCompositeExtract, sz, 2u) : m.c_i32(0);
                    // A mip outside the view returns a zero size.
                    uint32_t in_view = fn.res(m.t_bool(), spv::Op::OpULessThan, fn.res(u32, spv::Op::OpBitcast, raw_mip),
                                              fn.res(u32, spv::Op::OpBitcast, lvls));
                    auto size = [&](uint32_t v) { return fn.res(i32, spv::Op::OpSelect, in_view, v, m.c_i32(0)); };
                    if (vc.dim == abi::ViewDim::D2) {
                        uint32_t tr_q = fn.hoisted_tex_addr
                            ? fn.res(t_tex_rec, spv::Op::OpFunctionCall, get_fn_read_tex_border(), fn.hoisted_tex_addr, m.c_u32(rec_idx))
                            : fn.res(t_tex_rec, spv::Op::OpFunctionCall, get_fn_read_tex_rec(), m.c_u32(rec_idx));
                        uint32_t map_z = fn.res(u32, spv::Op::OpCompositeExtract, tr_q, 4u, 2u);
                        uint32_t one_d = fn.res(m.t_bool(), spv::Op::OpINotEqual,
                                                fn.res(u32, spv::Op::OpBitwiseAnd, map_z, m.c_u32(abi::kTexMap1D)), m.c_u32(0u));
                        uint32_t slices = fn.res(u32, spv::Op::OpShiftRightLogical, map_z, m.c_u32(abi::kTexMap1DSlicesShift));
                        sy = fn.res(i32, spv::Op::OpSelect, one_d, fn.res(i32, spv::Op::OpBitcast, slices), sy);
                    }
                    sx = size(sx); sy = size(sy); szz = size(szz);
                    uint32_t iv = fn.res(v4i, spv::Op::OpCompositeConstruct, sx, sy, szz, op == 0x05 ? m.c_i32(1) : lvls);
                    final_t = fn.res(v4f, spv::Op::OpBitcast, iv);
                }
            } else {
                uint32_t folded_cube_dir = 0;
                const bool face_grid = vc.is_cube() && lod_bias == 0 &&
                    (op == 0x13 || op == 0x17 || (op == 0x0F && vc.cube_linear_gather));
                if (!load && !face_grid && op != 0x06 && vc.is_cube() && ((w1 >> 28) & 3) == 3) {
                    const uint32_t s0 = (w2 >> 20) & 7u, s1 = (w2 >> 23) & 7u, s2 = (w2 >> 26) & 7u;
                    CubeTag t0 = (src < 128u && s0 < 4u) ? cube_reg_tags[src][s0] : CubeTag{};
                    CubeTag t1 = (src < 128u && s1 < 4u) ? cube_reg_tags[src][s1] : CubeTag{};
                    CubeTag t2 = (src < 128u && s2 < 4u) ? cube_reg_tags[src][s2] : CubeTag{};
                    if (t0.id && t0.kind == 6 && t1.id == t0.id && t1.kind == 7 && t2.id == t0.id && t2.kind == 4)
                        folded_cube_dir = cube_dirs[t0.id - 1u];
                }
                uint32_t c0 = folded_cube_dir ? 0u : src_comp(0, load);
                uint32_t c1 = folded_cube_dir ? 0u : src_comp(1, load);
                uint32_t c2 = folded_cube_dir ? 0u : src_comp(2, load);
                uint32_t c3 = src_comp(3, load);
                if (detail::tex_compare_level(op)) std::swap(c2, c3);
                uint32_t cx = c0, cy = c1, cz = c2;
                uint32_t samp_val = 0;
                auto sampler_value = [&]() {
                    uint32_t samp_arr_v = compare ? v_shadow_samplers : v_samplers;
                    if (!samp_val)
                        samp_val = fn.load(t_sampler, fn.ac(m.t_ptr(spv::StorageClass::UniformConstant, t_sampler), samp_arr_v, samp_slot));
                    return samp_val;
                };
                const uint32_t sz_t = (vc.dim == abi::ViewDim::D3 || vc.dim == abi::ViewDim::D2Array ||
                                       vc.dim == abi::ViewDim::CubeArray) ? m.t_v3i() : m.t_v2i();
                uint32_t sz0 = 0;
                auto size0 = [&]() {
                    m.cap(spv::Capability::ImageQuery);
                    if (!sz0) sz0 = vc.msaa ? fn.res(sz_t, spv::Op::OpImageQuerySize, img_val)
                                            : fn.res(sz_t, spv::Op::OpImageQuerySizeLod, img_val, m.c_i32(0));
                    return sz0;
                };
                auto size_axis = [&](uint32_t sz, uint32_t k) {
                    return fn.res(f32, spv::Op::OpConvertSToF, fn.res(i32, spv::Op::OpCompositeExtract, sz, k));
                };
                if (!load && !vc.is_cube()) {
                    if (!(w1 & (1u << 28))) cx = fn.res(f32, spv::Op::OpFDiv, cx, size_axis(size0(), 0u));
                    if (!(w1 & (1u << 29))) cy = fn.res(f32, spv::Op::OpFDiv, cy, size_axis(size0(), 1u));
                    if (!(w1 & (1u << 30)) && vc.dim == abi::ViewDim::D3)
                        cz = fn.res(f32, spv::Op::OpFDiv, cz, size_axis(size0(), 2u));
                }
                uint32_t minor = 0, minor_lod = 0, minor_biased = 0;
                if (minor_axis && implicit && detail::implicit_lod_2d(vc, op)) {
                    using enum spv::Op;
                    m.cap(spv::Capability::DerivativeControl);
                    const auto rec = fn.hoisted_tex_addr
                        ? fn.res(t_tex_rec, OpFunctionCall, get_fn_read_tex_border(), fn.hoisted_tex_addr, m.c_u32(rec_idx))
                        : fn.res(t_tex_rec, OpFunctionCall, get_fn_read_tex_rec(), m.c_u32(rec_idx));
                    const auto flags = fn.res(u32, OpCompositeExtract, rec, 4u, 2u);
                    minor = fn.res(m.t_bool(), OpINotEqual, fn.res(u32, OpBitwiseAnd, flags, m.c_u32(abi::kTexMapMinorAxis)), m.c_u32(0));
                    const auto xy = fn.res(m.t_v2f(), OpCompositeConstruct, cx, cy);
                    const auto size = fn.res(m.t_v2f(), OpConvertSToF, size0());
                    auto footprint = [&](spv::Op derivative) {
                        auto d = fn.res(m.t_v2f(), OpFMul, fn.res(m.t_v2f(), derivative, xy), size);
                        return fn.res(f32, OpDot, d, d);
                    };
                    const auto axis = fn.glsl(f32, GLSLstd450FMin, footprint(OpDPdxFine), footprint(OpDPdyFine));
                    const auto safe = fn.glsl(f32, GLSLstd450FMax, axis, m.c_f32(1e-30f));
                    minor_lod = fn.res(f32, OpFMul, m.c_f32(0.5f), fn.glsl(f32, GLSLstd450Log2, safe));
                    // Native explicit LOD includes sampler bias. Manual offsets and border taps need it here.
                    const auto mode = fn.res(u32, OpCompositeExtract, rec, 4u, 3u);
                    auto bias = fn.res(i32, OpShiftRightArithmetic, fn.res(i32, OpBitcast, mode), m.c_u32(20));
                    minor_biased = fn.res(f32, OpFAdd, minor_lod, fn.res(f32, OpFMul, fn.res(f32, OpConvertSToF, bias), m.c_f32(1.f/64)));
                }
                const bool volume_lod = detail::explicit_volume_lod(vc, op);
                uint32_t volume_sample_lod = 0;
                if (half_offset || volume_lod) {
                    m.cap(spv::Capability::ImageQuery);
                    // Half offsets and point Z need the dimensions of the sampled level.
                    uint32_t level = 0;
                    if (op == 0x11 || op == 0x15 || (op == 0x12 && snap.is_vertex)) level = c3;
                    else if (op == 0x19 || op == 0x1D || (op == 0x1A && snap.is_vertex)) level = c2;
                    else if ((op == 0x10 || op == 0x12 || op == 0x18 || op == 0x1A) && !snap.is_vertex) {
                        uint32_t q = vc.dim == abi::ViewDim::D3 ? fn.res(m.t_v3f(), spv::Op::OpCompositeConstruct, cx, cy, cz)
                                                                : fn.res(m.t_v2f(), spv::Op::OpCompositeConstruct, cx, cy);
                        uint32_t comb = fn.res(m.t_sampled_img(img_t), spv::Op::OpSampledImage, img_val, sampler_value());
                        level = fn.res(f32, spv::Op::OpCompositeExtract, fn.res(m.t_v2f(), spv::Op::OpImageQueryLod, comb, q), 1u);
                        if (minor) level = fn.res(f32, spv::Op::OpSelect, minor, minor_biased, level);
                        if (op == 0x12) level = fn.res(f32, spv::Op::OpFAdd, level, c3);
                        if (op == 0x1A) level = fn.res(f32, spv::Op::OpFAdd, level, c2);
                    } else if (detail::tex_gradients(op)) {
                        const bool d3 = vc.dim == abi::ViewDim::D3;
                        const uint32_t gv_t = d3 ? m.t_v3f() : m.t_v2f();
                        uint32_t s_n = d3 ? fn.res(gv_t, spv::Op::OpCompositeConstruct, size_axis(size0(), 0u), size_axis(size0(), 1u),
                                                   size_axis(size0(), 2u))
                                          : fn.res(gv_t, spv::Op::OpCompositeConstruct, size_axis(size0(), 0u), size_axis(size0(), 1u));
                        auto scaled_length = [&](uint32_t g) {
                            uint32_t part = d3 ? fn.res(gv_t, spv::Op::OpVectorShuffle, g, g, 0u, 1u, 2u)
                                               : fn.res(gv_t, spv::Op::OpVectorShuffle, g, g, 0u, 1u);
                            return fn.glsl(f32, GLSLstd450Length, fn.res(gv_t, spv::Op::OpFMul, part, s_n));
                        };
                        uint32_t lh = scaled_length(fn.load(v4f, v_gradH)), lv = scaled_length(fn.load(v4f, v_gradV));
                        level = fn.glsl(f32, GLSLstd450Log2, fn.glsl(f32, GLSLstd450FMax, lh, lv));
                        if (op == 0x16) level = fn.res(f32, spv::Op::OpFAdd, level, c3);
                        if (op == 0x1E) level = fn.res(f32, spv::Op::OpFAdd, level, c2);
                    }
                    if (!level) level = m.c_f32(0.0f);
                    // The sampler LOD limits clamp the level before the nearest one is picked.
                    uint32_t tr_o = fn.hoisted_tex_addr
                        ? fn.res(t_tex_rec, spv::Op::OpFunctionCall, get_fn_read_tex_border(), fn.hoisted_tex_addr, m.c_u32(rec_idx))
                        : fn.res(t_tex_rec, spv::Op::OpFunctionCall, get_fn_read_tex_rec(), m.c_u32(rec_idx));
                    uint32_t lim = fn.res(u32, spv::Op::OpShiftRightLogical, fn.res(u32, spv::Op::OpCompositeExtract, tr_o, 4u, 1u),
                                          m.c_u32(abi::kTexMapLodLimitsShift));
                    auto lod_field = [&](uint32_t shift) {
                        uint32_t bits = fn.res(u32, spv::Op::OpBitwiseAnd, fn.res(u32, spv::Op::OpShiftRightLogical, lim, m.c_u32(shift)),
                                               m.c_u32(1023u));
                        return fn.res(f32, spv::Op::OpFDiv, fn.res(f32, spv::Op::OpConvertUToF, bits), m.c_f32(64.0f));
                    };
                    uint32_t lod_lo = lod_field(0u);
                    uint32_t flags = 0, point_z = 0;
                    auto z_mode = [&](unsigned shift) {
                        using enum spv::Op;
                        return fn.res(m.t_bool(), OpINotEqual, fn.res(u32, OpBitwiseAnd, flags, m.c_u32(4u << shift)), m.c_u32(0));
                    };
                    level = add_bias(level);
                    if (volume_lod) {
                        using enum spv::Op;
                        volume_sample_lod = level;
                        flags = fn.res(u32, OpCompositeExtract, tr_o, 4u, 3u);
                        point_z = z_mode(abi::kTexMapVolumePointShift);
                        auto bias = fn.res(i32, OpShiftRightArithmetic, fn.res(i32, OpBitcast, flags), m.c_u32(20));
                        level = fn.res(f32, OpFAdd, level, fn.res(f32, OpFMul, fn.res(f32, OpConvertSToF, bias), m.c_f32(1.f/64)));
                    }
                    const auto limited = fn.glsl(f32, GLSLstd450FClamp, level, lod_lo, fn.glsl(f32, GLSLstd450FMax, lod_lo, lod_field(10u)));
                    uint32_t top = fn.res(f32, spv::Op::OpConvertSToF,
                                          fn.res(i32, spv::Op::OpISub, fn.res(i32, spv::Op::OpImageQueryLevels, img_val), m.c_i32(1)));
                    auto rounding = m.c_f32(0.5f);
                    if (volume_lod) rounding = fn.res(f32, spv::Op::OpSelect, point_z, m.c_f32(0.5f + 1.f/128), rounding);
                    level = fn.glsl(f32, GLSLstd450Floor, fn.res(f32, spv::Op::OpFAdd, limited, rounding));
                    level = fn.glsl(f32, GLSLstd450FClamp, level, m.c_f32(0.0f), top);
                    uint32_t sz = fn.res(sz_t, spv::Op::OpImageQuerySizeLod, img_val, fn.res(i32, spv::Op::OpConvertFToS, level));
                    if (half_x) cx = fn.res(f32, spv::Op::OpFAdd, cx, fn.res(f32, spv::Op::OpFDiv, m.c_f32(half_x), size_axis(sz, 0u)));
                    if (half_y) cy = fn.res(f32, spv::Op::OpFAdd, cy, fn.res(f32, spv::Op::OpFDiv, m.c_f32(half_y), size_axis(sz, 1u)));
                    if (vc.dim == abi::ViewDim::D3 && half_z != 0.0f)
                        cz = fn.res(f32, spv::Op::OpFAdd, cz, fn.res(f32, spv::Op::OpFDiv, m.c_f32(half_z), size_axis(sz, 2u)));
                    if (volume_lod) {
                        using enum spv::Op;
                        // Positive sub-mip LODs still use the minification filter on level zero.
                        const auto lod = fn.glsl(f32, GLSLstd450FMax, level, fn.glsl(f32, GLSLstd450FMin, limited, m.c_f32(0.25f)));
                        volume_sample_lod = fn.res(f32, OpSelect, point_z, lod, volume_sample_lod);
                        const auto depth = size_axis(sz, 2u);
                        const auto grid = fn.res(f32, OpFMul, depth, m.c_f32(64.f));
                        const auto q = fn.glsl(f32, GLSLstd450RoundEven, fn.res(f32, OpFMul, cz, grid));
                        const auto pos = fn.res(f32, OpFMul, q, m.c_f32(1.f/64));
                        auto tap = fn.res(f32, OpFAdd, fn.glsl(f32, GLSLstd450Floor, pos), m.c_f32(0.5f));
                        auto mirror = off_z ? fn.res(f32, OpFAdd, tap, m.c_f32(float(off_z))) : tap;
                        mirror = fn.glsl(f32, GLSLstd450FAbs, mirror);
                        if (off_z) mirror = fn.res(f32, OpFSub, mirror, m.c_f32(float(off_z)));
                        tap = fn.res(f32, OpSelect, z_mode(abi::kTexMapVolumeMirrorShift), mirror, tap);
                        cz = fn.res(f32, OpSelect, point_z, fn.res(f32, OpFDiv, tap, depth), cz);
                    }
                }

                if (vc.dim == abi::ViewDim::D2Array && op >= 0x10 && op <= 0x1F && !vc.msaa) {
                    const auto tr = fn.hoisted_tex_addr
                        ? fn.res(t_tex_rec, spv::Op::OpFunctionCall, get_fn_read_tex_border(), fn.hoisted_tex_addr, m.c_u32(rec_idx))
                        : fn.res(t_tex_rec, spv::Op::OpFunctionCall, get_fn_read_tex_rec(), m.c_u32(rec_idx));
                    const auto layers = fn.res(i32, spv::Op::OpCompositeExtract, size0(), 2u);
                    const auto mode = fn.res(u32, spv::Op::OpCompositeExtract, tr, 4u, 3u);
                    auto wrap = fn.res(u32, spv::Op::OpBitFieldUExtract, mode, m.c_u32(abi::kTexMapLayerWrapShift), m.c_u32(3));
                    if (w1 & (1u << 30))
                        cz = fn.res(f32, spv::Op::OpFMul, cz, fn.res(f32, spv::Op::OpConvertSToF, layers));
                    else
                        wrap = fn.res(u32, spv::Op::OpSelect, fn.res(m.t_bool(), spv::Op::OpIEqual, wrap, m.c_u32(0)), m.c_u32(2), wrap);
                    if (snap.register_draw && detail::tex_layer_offset(w2))
                        cz = fn.res(f32, spv::Op::OpFAdd, cz, m.c_f32(detail::tex_layer_offset(w2)));
                    const auto grid = fn.glsl(f32, GLSLstd450RoundEven, fn.res(f32, spv::Op::OpFMul, cz, m.c_f32(64.f)));
                    const auto index = fn.res(i32, spv::Op::OpShiftRightArithmetic, fn.res(i32, spv::Op::OpConvertFToS, grid), m.c_u32(6));
                    const auto slice = fn.res(i32, spv::Op::OpFunctionCall, get_fn_border_idx(), index, layers, wrap);
                    cz = fn.res(f32, spv::Op::OpConvertSToF, slice);
                    layer_outside = fn.res(m.t_bool(), spv::Op::OpUGreaterThanEqual, slice, layers);
                    layer_border = fn.res(v4f, spv::Op::OpCompositeExtract, tr, 5u);
                }
                uint32_t coord = 0;
                if (load) {
                    if (vc.dim == abi::ViewDim::D2) coord = fn.res(m.t_v2i(), spv::Op::OpCompositeConstruct, cx, cy);
                    else coord = fn.res(m.t_v3i(), spv::Op::OpCompositeConstruct, cx, cy, c2);
                } else {
                    if (vc.dim == abi::ViewDim::D2) coord = fn.res(m.t_v2f(), spv::Op::OpCompositeConstruct, cx, cy);
                    else if (vc.is_cube()) {
                        if (folded_cube_dir) {
                            // Match cube_address(0,0,0) -> (0,0,0,4) -> cube_direction(1.5,1.5,4) = (0,0,1).
                            // Avoids the +1.5/-1.5 round-trip precision loss on finite directions.
                            uint32_t dx = fn.res(u32, spv::Op::OpBitcast, fn.res(f32, spv::Op::OpCompositeExtract, folded_cube_dir, 0u));
                            uint32_t dy = fn.res(u32, spv::Op::OpBitcast, fn.res(f32, spv::Op::OpCompositeExtract, folded_cube_dir, 1u));
                            uint32_t dz = fn.res(u32, spv::Op::OpBitcast, fn.res(f32, spv::Op::OpCompositeExtract, folded_cube_dir, 2u));
                            uint32_t mag = fn.res(u32, spv::Op::OpBitwiseAnd,
                                                  fn.res(u32, spv::Op::OpBitwiseOr, fn.res(u32, spv::Op::OpBitwiseOr, dx, dy), dz),
                                                  m.c_u32(0x7FFFFFFFu));
                            uint32_t isz = fn.res(m.t_bool(), spv::Op::OpIEqual, mag, m.c_u32(0u));
                            uint32_t fallback = m.c_comp(m.t_v3f(), {m.c_f32(0.0f), m.c_f32(0.0f), m.c_f32(1.0f)});
                            // Vulkan leaves ties between major axes open, so nudge the tied axes that lose
                            // to z, then y, then x (as cube_address picks) just below the winner.
                            uint32_t bt = m.t_bool();
                            uint32_t fx = fn.res(f32, spv::Op::OpCompositeExtract, folded_cube_dir, 0u);
                            uint32_t fy = fn.res(f32, spv::Op::OpCompositeExtract, folded_cube_dir, 1u);
                            uint32_t fz = fn.res(f32, spv::Op::OpCompositeExtract, folded_cube_dir, 2u);
                            uint32_t ax = fn.glsl(f32, GLSLstd450FAbs, fx), ay = fn.glsl(f32, GLSLstd450FAbs, fy), az = fn.glsl(f32, GLSLstd450FAbs, fz);
                            uint32_t z_wins = fn.res(bt, spv::Op::OpLogicalAnd, fn.res(bt, spv::Op::OpFOrdGreaterThanEqual, az, ay),
                                                     fn.res(bt, spv::Op::OpFOrdGreaterThanEqual, az, ax));
                            uint32_t y_wins = fn.res(bt, spv::Op::OpLogicalAnd, fn.res(bt, spv::Op::OpLogicalNot, z_wins),
                                                     fn.res(bt, spv::Op::OpFOrdGreaterThanEqual, ay, ax));
                            uint32_t major = fn.res(f32, spv::Op::OpSelect, z_wins, az, fn.res(f32, spv::Op::OpSelect, y_wins, ay, ax));
                            uint32_t x_ties = fn.res(bt, spv::Op::OpLogicalAnd, fn.res(bt, spv::Op::OpFOrdEqual, ax, major),
                                                     fn.res(bt, spv::Op::OpLogicalOr, z_wins, y_wins));
                            uint32_t y_ties = fn.res(bt, spv::Op::OpLogicalAnd, fn.res(bt, spv::Op::OpFOrdEqual, ay, major), z_wins);
                            const uint32_t below = m.c_f32(0.99999994f);
                            fx = fn.res(f32, spv::Op::OpSelect, x_ties, fn.res(f32, spv::Op::OpFMul, fx, below), fx);
                            fy = fn.res(f32, spv::Op::OpSelect, y_ties, fn.res(f32, spv::Op::OpFMul, fy, below), fy);
                            uint32_t nudged = fn.res(m.t_v3f(), spv::Op::OpCompositeConstruct, fx, fy, fz);
                            coord = fn.res(m.t_v3f(), spv::Op::OpSelect, isz, fallback, nudged);
                        } else {
                            if (op == 0x13 || op == 0x17 || (op == 0x0F && vc.cube_linear_gather)) {
                                auto face_axis = [&](uint32_t v, unsigned axis) {
                                    auto one = m.c_f32(1.f);
                                    auto p = fn.glsl(f32, GLSLstd450FClamp, v, one, m.c_f32(2.f));
                                    const bool normalized = w1 & (1u << (28+axis));
                                    if (normalized && !face_grid) return p;
                                    auto offset = fn.res(f32, spv::Op::OpFSub, p, one);
                                    const auto size = size_axis(size0(), axis);
                                    if (!normalized) {
                                        p = fn.res(f32, spv::Op::OpFAdd, one, fn.res(f32, spv::Op::OpFDiv, offset, size));
                                        if (!face_grid) return p;
                                        offset = fn.res(f32, spv::Op::OpFSub, p, one);
                                    }
                                    if (face_grid) {
                                        const auto grid = fn.res(f32, spv::Op::OpFMul, size, m.c_f32(64));
                                        const auto pos = fn.glsl(f32, GLSLstd450RoundEven, fn.res(f32, spv::Op::OpFMul, offset, grid));
                                        offset = fn.res(f32, spv::Op::OpFDiv, pos, grid);
                                    }
                                    return fn.res(f32, spv::Op::OpFAdd, one, offset);
                                };
                                cx = face_axis(cx, 0);
                                cy = face_axis(cy, 1);
                            }
                            uint32_t cv3 = fn.res(m.t_v3f(), spv::Op::OpCompositeConstruct, cx, cy, c2);
                            coord = fn.res(m.t_v3f(), spv::Op::OpFunctionCall, get_fn_cube_dir(), cv3);
                        }
                        if (vc.dim == abi::ViewDim::CubeArray)
                            coord = fn.res(v4f, spv::Op::OpCompositeConstruct, coord, fn.load(f32, v_cube_indices[unit]));
                    } else {
                        coord = fn.res(m.t_v3f(), spv::Op::OpCompositeConstruct, cx, cy, cz);
                    }
                }

                if ((op == 0x13 || op == 0x17) && lod_bias == 0 && vc.dim == abi::ViewDim::D3) {
                    const auto vec = m.t_v3f(), uv = m.t_v3u();
                    const auto tr = fn.hoisted_tex_addr
                        ? fn.res(t_tex_rec, spv::Op::OpFunctionCall, get_fn_read_tex_border(), fn.hoisted_tex_addr, m.c_u32(rec_idx))
                        : fn.res(t_tex_rec, spv::Op::OpFunctionCall, get_fn_read_tex_rec(), m.c_u32(rec_idx));
                    const auto flags = fn.res(u32, spv::Op::OpCompositeExtract, tr, 4u, 3u);
                    const auto modes = fn.res(uv, spv::Op::OpCompositeConstruct, flags,flags,flags);
                    auto axes = [&](unsigned shift) {
                        const auto bits = m.c_comp(uv, {m.c_u32(1u << shift),m.c_u32(2u << shift),m.c_u32(4u << shift)});
                        return fn.res(m.t_vec(m.t_bool(),3), spv::Op::OpINotEqual, fn.res(uv, spv::Op::OpBitwiseAnd, modes, bits),
                                      m.c_comp(uv, {m.c_u32(0),m.c_u32(0),m.c_u32(0)}));
                    };
                    const auto point = axes(abi::kTexMapVolumePointShift);
                    const auto size = fn.res(vec, spv::Op::OpConvertSToF, size0());
                    const auto grid = fn.res(vec, spv::Op::OpVectorTimesScalar, size, m.c_f32(64.f));
                    const auto q = fn.glsl(vec, GLSLstd450RoundEven, fn.res(vec, spv::Op::OpFMul, coord, grid));
                    const auto pos = fn.res(vec, spv::Op::OpVectorTimesScalar, q, m.c_f32(1.f/64));
                    const auto half = m.c_f32(0.5f);
                    const auto halves = m.c_comp(vec, {half,half,half});
                    const auto centers = fn.res(vec, spv::Op::OpFAdd, fn.glsl(vec, GLSLstd450Floor, pos), halves);
                    const auto tap = fn.res(vec, spv::Op::OpSelect, point, centers, pos);
                    const auto mirror = fn.glsl(vec, GLSLstd450FMax, fn.glsl(vec, GLSLstd450FAbs, tap), halves);
                    coord = fn.res(vec, spv::Op::OpFDiv, fn.res(vec, spv::Op::OpSelect, axes(abi::kTexMapVolumeMirrorShift), mirror, tap), size);
                    const auto zero = m.c_f32(0.f), one = m.c_f32(1.f);
                    const auto edge = fn.glsl(vec, GLSLstd450FClamp, coord, m.c_comp(vec, {zero,zero,zero}), m.c_comp(vec, {one,one,one}));
                    coord = fn.res(vec, spv::Op::OpSelect, axes(abi::kTexMapVolumeClampShift), edge, coord);
                }
                uint32_t raw_t = vc.numeric == abi::NumericClass::SInt ? v4i : vc.numeric == abi::NumericClass::UInt ? v4u : v4f;
                if (!load) sampler_value();
                auto make_combined = [&]() {
                    return fn.res(m.t_sampled_img(img_t), spv::Op::OpSampledImage, img_val, samp_val);
                };
                // Use a per-invocation LOD. Some implementations share explicit gradients across the quad.
                auto sample_minor = [&](uint32_t result, uint32_t dref) {
                    using enum spv::Op;
                    const auto yes = m.fresh(), no = m.fresh(), end = m.fresh();
                    fn.if_cond(minor, end, yes, no);
                    fn.label(yes);
                    auto level = minor_lod;
                    if (op == 0x12 || op == 0x1A) level = fn.res(f32, OpFAdd, level, compare ? c2 : c3);
                    std::vector<uint32_t> args{make_combined(), coord};
                    if (compare) args.push_back(dref);
                    args.push_back(uint32_t(spv::ImageOperandsMask::Lod) | (has_offset ? uint32_t(spv::ImageOperandsMask::ConstOffset) : 0u));
                    args.push_back(add_bias(level));
                    if (has_offset) args.push_back(const_off);
                    fn.store(result, fn.res_vec(compare ? f32 : raw_t, compare ? OpImageSampleDrefExplicitLod : OpImageSampleExplicitLod, args));
                    fn.branch(end);
                    fn.label(no);
                    return end;
                };

                if (op == 0x0F && vc.cube_linear_gather) {
                    final_t = fn.res(v4f, spv::Op::OpImageSampleExplicitLod, make_combined(), coord,
                                     uint32_t(spv::ImageOperandsMask::Lod), m.c_f32(0));
                } else if (op == 0x0F) {
                    // GATHER4: VkImageView::components applies the texture component swizzle in hardware.
                    auto gather = [&](uint32_t k) {
                        uint32_t comb = make_combined();
                        return has_offset
                            ? fn.res(raw_t, spv::Op::OpImageGather, comb, coord, m.c_u32(k),
                                     static_cast<uint32_t>(spv::ImageOperandsMask::ConstOffset), const_off)
                            : fn.res(raw_t, spv::Op::OpImageGather, comb, coord, m.c_u32(k));
                    };
                    uint32_t tr_g = fn.hoisted_tex_addr
                        ? fn.res(t_tex_rec, spv::Op::OpFunctionCall, get_fn_read_tex_border(), fn.hoisted_tex_addr, m.c_u32(rec_idx))
                        : fn.res(t_tex_rec, spv::Op::OpFunctionCall, get_fn_read_tex_rec(), m.c_u32(rec_idx));
                    uint32_t mode = fn.res(u32, spv::Op::OpBitwiseAnd,
                                           fn.res(u32, spv::Op::OpShiftRightLogical,
                                                  fn.res(u32, spv::Op::OpCompositeExtract, tr_g, 4u, 3u),
                                                  m.c_u32(abi::kTexMapGatherShift)), m.c_u32(7u));
                    uint32_t v_g = fn.local_var(v4f);
                    std::array<uint32_t, 4> l_comp{m.fresh(), m.fresh(), m.fresh(), m.fresh()};
                    uint32_t l_avg = m.fresh(), l_lin = m.fresh(), l_near = m.fresh(), l_merge = m.fresh();
                    const bool plane = vc.dim == abi::ViewDim::D2 || vc.dim == abi::ViewDim::D2Array;
                    std::vector<uint32_t> sw_ops{mode, l_comp[0], 1u, l_comp[1], 2u, l_comp[2], 3u, l_comp[3]};
                    if (!int_result) sw_ops.insert(sw_ops.end(), {abi::kTexGatherAverage, l_avg});
                    if (plane && !int_result) sw_ops.insert(sw_ops.end(), {abi::kTexGatherLinear, l_lin});
                    if (plane) sw_ops.insert(sw_ops.end(), {abi::kTexGatherNearest, l_near});
                    fn.sel_merge(l_merge);
                    SpvBuilder::emit_vec(fn.body, spv::Op::OpSwitch, sw_ops);
                    fn.terminated = true;
                    for (uint32_t k = 0; k < 4; ++k) {
                        fn.label(l_comp[k]);
                        // The hardware returns (x+1,y), (x,y+1), (x+1,y+1), (x,y); Vulkan returns (x,y+1), (x+1,y+1), (x+1,y), (x,y).
                        uint32_t g = gather(k);
                        g = fn.res(raw_t, spv::Op::OpVectorShuffle, g, g, 2u, 0u, 1u, 3u);
                        fn.store(v_g, raw_t == v4f ? g : fn.res(v4f, spv::Op::OpBitcast, g));
                        fn.branch(l_merge);
                    }
                    if (!int_result) {
                        fn.label(l_avg);
                        uint32_t quarter = m.c_comp(v4f, {m.c_f32(0.25f), m.c_f32(0.25f), m.c_f32(0.25f), m.c_f32(0.25f)});
                        std::array<uint32_t, 4> avg{};
                        for (uint32_t k = 0; k < 4; ++k) avg[k] = fn.res(f32, spv::Op::OpDot, gather(k), quarter);
                        fn.store(v_g, fn.res(v4f, spv::Op::OpCompositeConstruct, avg[0], avg[1], avg[2], avg[3]));
                        fn.branch(l_merge);
                    }
                    if (plane) {
                        // The bilinear filter or the nearest of the taps. The position rounds to 1/64 texel, from
                        // an unfused product so every driver finds the same one, and the gather reads the taps of
                        // the rounded position from the middle of their footprint. Returns 64 * the position
                        // within the footprint.
                        const uint32_t coord_in = coord;
                        auto footprint = [&]() {
                            m.cap(spv::Capability::ImageQuery);
                            uint32_t sz = fn.res(vc.dim == abi::ViewDim::D2Array ? m.t_v3i() : m.t_v2i(),
                                                 spv::Op::OpImageQuerySizeLod, img_val, m.c_i32(0));
                            if (vc.dim == abi::ViewDim::D2Array) sz = fn.res(m.t_v2i(), spv::Op::OpVectorShuffle, sz, sz, 0u, 1u);
                            uint32_t fsz = fn.res(m.t_v2f(), spv::Op::OpConvertSToF, sz);
                            uint32_t p = fn.res(m.t_v2f(), spv::Op::OpFMul, fn.res(m.t_v2f(), spv::Op::OpCompositeConstruct, cx, cy), fsz);
                            m.decorate(p, spv::Decoration::NoContraction);
                            p = fn.res(m.t_v2f(), spv::Op::OpFSub, p, m.c_comp(m.t_v2f(), {m.c_f32(0.5f), m.c_f32(0.5f)}));
                            p = fn.res(m.t_v2f(), spv::Op::OpFMul, p, m.c_comp(m.t_v2f(), {m.c_f32(64.0f), m.c_f32(64.0f)}));
                            uint32_t q = fn.res(m.t_v2i(), spv::Op::OpConvertFToS, fn.glsl(m.t_v2f(), GLSLstd450RoundEven, p));
                            uint32_t i = fn.res(m.t_v2i(), spv::Op::OpShiftRightArithmetic, q, m.c_comp(m.t_v2i(), {m.c_i32(6), m.c_i32(6)}));
                            uint32_t mid = fn.res(m.t_v2f(), spv::Op::OpFDiv,
                                                  fn.res(m.t_v2f(), spv::Op::OpFAdd, fn.res(m.t_v2f(), spv::Op::OpConvertSToF, i),
                                                         m.c_comp(m.t_v2f(), {m.c_f32(1.0f), m.c_f32(1.0f)})), fsz);
                            coord = vc.dim == abi::ViewDim::D2 ? mid
                                : fn.res(m.t_v3f(), spv::Op::OpCompositeConstruct, fn.res(f32, spv::Op::OpCompositeExtract, mid, 0u),
                                         fn.res(f32, spv::Op::OpCompositeExtract, mid, 1u), fn.res(f32, spv::Op::OpCompositeExtract, coord_in, 2u));
                            return fn.res(m.t_v2i(), spv::Op::OpBitwiseAnd, q, m.c_comp(m.t_v2i(), {m.c_i32(63), m.c_i32(63)}));
                        };
                        std::array<uint32_t, 4> g{};
                        // The taps of view component k, for tap t of Vulkan's order (x,y+1), (x+1,y+1), (x+1,y), (x,y).
                        auto tap = [&](uint32_t t, uint32_t type) {
                            return fn.res(type, spv::Op::OpCompositeConstruct, fn.res(f32, spv::Op::OpCompositeExtract, g[0], t),
                                          fn.res(f32, spv::Op::OpCompositeExtract, g[1], t), fn.res(f32, spv::Op::OpCompositeExtract, g[2], t),
                                          fn.res(f32, spv::Op::OpCompositeExtract, g[3], t));
                        };
                        if (!int_result) {
                            fn.label(l_lin);
                            uint32_t f = fn.res(m.t_v2f(), spv::Op::OpFMul, fn.res(m.t_v2f(), spv::Op::OpConvertSToF, footprint()),
                                                m.c_comp(m.t_v2f(), {m.c_f32(1.0f / 64), m.c_f32(1.0f / 64)}));
                            for (uint32_t k = 0; k < 4; ++k) g[k] = gather(k);
                            coord = coord_in;
                            uint32_t fx = fn.res(f32, spv::Op::OpCompositeExtract, f, 0u), fy = fn.res(f32, spv::Op::OpCompositeExtract, f, 1u);
                            uint32_t top = emit_exact_mix(fn, tap(3, v4f), tap(2, v4f), fx);
                            uint32_t bottom = emit_exact_mix(fn, tap(0, v4f), tap(1, v4f), fx);
                            fn.store(v_g, emit_exact_mix(fn, top, bottom, fy));
                            fn.branch(l_merge);
                        }
                        fn.label(l_near);
                        uint32_t qf = footprint();
                        auto past_half = [&](uint32_t axis) {
                            return fn.res(m.t_bool(), spv::Op::OpSGreaterThanEqual, fn.res(i32, spv::Op::OpCompositeExtract, qf, axis),
                                          m.c_i32(32));
                        };
                        uint32_t hx = past_half(0), hy = past_half(1);
                        uint32_t t = fn.res(u32, spv::Op::OpSelect, hy, fn.res(u32, spv::Op::OpSelect, hx, m.c_u32(1), m.c_u32(0)),
                                            fn.res(u32, spv::Op::OpSelect, hx, m.c_u32(2), m.c_u32(3)));
                        const uint32_t scalar = raw_t == v4i ? i32 : raw_t == v4u ? u32 : f32;
                        std::array<uint32_t, 4> near{};
                        for (uint32_t k = 0; k < 4; ++k) near[k] = fn.res(scalar, spv::Op::OpVectorExtractDynamic, gather(k), t);
                        coord = coord_in;
                        uint32_t nv = fn.res(raw_t, spv::Op::OpCompositeConstruct, near[0], near[1], near[2], near[3]);
                        fn.store(v_g, raw_t == v4f ? nv : fn.res(v4f, spv::Op::OpBitcast, nv));
                        fn.branch(l_merge);
                    }
                    fn.label(l_merge);
                    if (!omit_soft_border && !int_result && snap.register_draw && vc.dim == abi::ViewDim::D2 && !vc.msaa) {
                        uint32_t wrap = fn.res(u32, spv::Op::OpShiftRightLogical, fn.res(u32, spv::Op::OpCompositeExtract, tr_g, 4u, 0u),
                                               m.c_u32(8u));
                        uint32_t soft = fn.res(m.t_bool(), spv::Op::OpLogicalAnd,
                                               fn.res(m.t_bool(), spv::Op::OpINotEqual, c_spec_soft_border, m.c_u32(0u)),
                                               fn.res(m.t_bool(), spv::Op::OpINotEqual, wrap, m.c_u32(0u)));
                        uint32_t l_sb = m.fresh(), l_sb_end = m.fresh();
                        fn.if_cond(soft, l_sb_end, l_sb, l_sb_end);
                        fn.label(l_sb);
                        uint32_t tap = has_offset ? const_off : m.c_comp(m.t_v2i(), {m.c_i32(0), m.c_i32(0)});
                        uint32_t c_xy = fn.res(m.t_v2f(), spv::Op::OpCompositeConstruct, cx, cy);
                        fn.store(v_g, fn.res(v4f, spv::Op::OpFunctionCall, get_fn_border_gather(), img_slot, c_xy, tap, wrap,
                                             fn.res(v4f, spv::Op::OpCompositeExtract, tr_g, 5u), mode));
                        fn.branch(l_sb_end);
                        fn.label(l_sb_end);
                    }
                    final_t = fn.load(v4f, v_g);
                } else {
                    const bool soft = !omit_soft_border && snap.register_draw && vc.dim == abi::ViewDim::D2 && !vc.msaa && !load &&
                                      !compare && op != 0x06;
                    const bool defer = soft && !int_result && (op == 0x13 || op == 0x17);
                    auto explicit_sample = [&]() {
                        uint32_t comb = make_combined();
                        uint32_t lod_v = volume_lod ? volume_sample_lod :
                            add_bias((op == 0x11 || op == 0x15 || (op == 0x12 && snap.is_vertex)) ? c3 : m.c_f32(0.0f));
                        uint32_t mask = static_cast<uint32_t>(spv::ImageOperandsMask::Lod) |
                                        (has_offset ? static_cast<uint32_t>(spv::ImageOperandsMask::ConstOffset) : 0u);
                        return has_offset
                            ? fn.res(raw_t, spv::Op::OpImageSampleExplicitLod, comb, coord, mask, lod_v, const_off)
                            : fn.res(raw_t, spv::Op::OpImageSampleExplicitLod, comb, coord, mask, lod_v);
                    };
                    uint32_t fetched = 0;
                    if (op == 0x03) {
                        if (vc.msaa) {
                            uint32_t sample = (vc.aspect == abi::ViewAspect::Depth) ? m.c_i32(0) : c3;
                            if (has_offset) {
                                if (vc.dim == abi::ViewDim::D2Array) {
                                    uint32_t cxy = fn.res(m.t_v2i(), spv::Op::OpIAdd, fn.res(m.t_v2i(), spv::Op::OpCompositeConstruct, cx, cy), const_off);
                                    coord = fn.res(m.t_v3i(), spv::Op::OpCompositeConstruct,
                                                   fn.res(i32, spv::Op::OpCompositeExtract, cxy, 0u),
                                                   fn.res(i32, spv::Op::OpCompositeExtract, cxy, 1u), c2);
                                } else {
                                    coord = fn.res(m.t_v2i(), spv::Op::OpIAdd, coord, const_off);
                                }
                            }
                            fetched = fn.res(raw_t, spv::Op::OpImageFetch, img_val, coord,
                                             static_cast<uint32_t>(spv::ImageOperandsMask::Sample), sample);
                        } else {
                            uint32_t mask = static_cast<uint32_t>(spv::ImageOperandsMask::Lod) |
                                            (has_offset ? static_cast<uint32_t>(spv::ImageOperandsMask::ConstOffset) : 0u);
                            fetched = has_offset
                                ? fn.res(raw_t, spv::Op::OpImageFetch, img_val, coord, mask, c3, const_off)
                                : fn.res(raw_t, spv::Op::OpImageFetch, img_val, coord, mask, c3);
                        }
                    } else if (op == 0x06) {
                        // GET_LOD returns the computed LOD in x and z and the clamped one in y and w.
                        if (snap.is_vertex) {
                            fetched = m.c_v4f_zero();
                        } else if (vc.gradient_lod()) {
                            auto rec = fn.hoisted_tex_addr
                                ? fn.res(t_tex_rec, spv::Op::OpFunctionCall, get_fn_read_tex_border(), fn.hoisted_tex_addr, m.c_u32(rec_idx))
                                : fn.res(t_tex_rec, spv::Op::OpFunctionCall, get_fn_read_tex_rec(), m.c_u32(rec_idx));
                            const bool array = vc.dim == abi::ViewDim::D2Array;
                            auto uv = array ? fn.res(m.t_v2f(), spv::Op::OpVectorShuffle, coord, coord, 0u, 1u) : coord;
                            if (vc.is_cube()) {
                                auto limit = [&](uint32_t x) { return fn.glsl(f32, GLSLstd450FClamp, x, m.c_f32(1), m.c_f32(2)); };
                                uv = fn.res(m.t_v2f(), spv::Op::OpCompositeConstruct, limit(cx), limit(cy));
                            }
                            fetched = gradient_lod(fn, img_val, uv, vc.dim, rec, detail::query_bias(w1));
                            if (vc.is_cube()) {
                                using enum spv::Op;
                                auto face = fn.res(f32, OpFAdd, c2, m.c_f32(1.f/128));
                                face = fn.glsl(f32, GLSLstd450Floor, fn.glsl(f32, GLSLstd450FClamp, face, m.c_f32(0), m.c_f32(5)));
                                auto changes = [&](spv::Op op) {
                                    return fn.res(m.t_bool(), OpFUnordNotEqual, fn.res(f32, op, face), m.c_f32(0));
                                };
                                auto seam = fn.res(m.t_bool(), OpLogicalOr, changes(OpDPdxFine), changes(OpDPdyFine));
                                auto q = fn.res(m.t_v2f(), OpImageQueryLod, make_combined(),
                                                fn.res(m.t_v3f(), OpVectorShuffle, coord, coord, 0u, 1u, 2u));
                                auto projected = fn.res(v4f, OpVectorShuffle, q, q, 1u, 0u, 1u, 0u);
                                fetched = fn.res(v4f, OpSelect, seam, projected, fetched);
                            }
                        } else {
                            uint32_t lod_coord = coord;
                            if (vc.dim == abi::ViewDim::D2Array)
                                lod_coord = fn.res(m.t_v2f(), spv::Op::OpVectorShuffle, coord, coord, 0u, 1u);
                            uint32_t ql = fn.res(m.t_v2f(), spv::Op::OpImageQueryLod, make_combined(), lod_coord);
                            uint32_t computed = fn.res(f32, spv::Op::OpCompositeExtract, ql, 1u);
                            uint32_t clamped = fn.res(f32, spv::Op::OpCompositeExtract, ql, 0u);
                            fetched = fn.res(v4f, spv::Op::OpCompositeConstruct, computed, clamped, computed, clamped);
                        }
                        int_result = false;
                    } else if (compare) {
                        const bool broadcast_depth = omit_soft_border && vc.unorm_shadow_rrrr && !half_offset;
                        uint32_t tr_c = 0, tr_map = 0;
                        uint32_t dref = fn.glsl(f32, GLSLstd450FClamp, c3, m.c_f32(0.0f), m.c_f32(1.0f));
                        if (!broadcast_depth) {
                            tr_c = fn.hoisted_tex_addr
                                ? fn.res(t_tex_rec, spv::Op::OpFunctionCall, get_fn_read_tex_border(), fn.hoisted_tex_addr, m.c_u32(rec_idx))
                                : fn.res(t_tex_rec, spv::Op::OpFunctionCall, get_fn_read_tex_rec(), m.c_u32(rec_idx));
                            tr_map = fn.res(v4u, spv::Op::OpCompositeExtract, tr_c, 4u);
                            const auto mode = fn.res(u32, spv::Op::OpCompositeExtract, tr_map, 2u);
                            const auto clamp = fn.res(u32, spv::Op::OpBitwiseAnd, mode, m.c_u32(abi::kTexMapClampDref));
                            dref = fn.res(f32, spv::Op::OpSelect, fn.res(m.t_bool(), spv::Op::OpINotEqual, clamp, m.c_u32(0u)), dref, c3);
                        }
                        std::vector<uint32_t> ops{make_combined(), coord, dref};
                        uint32_t mask = 0;
                        spv::Op sample = spv::Op::OpImageSampleDrefExplicitLod;
                        if ((op == 0x18 || op == 0x1A) && !snap.is_vertex) {
                            sample = spv::Op::OpImageSampleDrefImplicitLod;
                            if (op == 0x1A || lod_bias != 0.0f) {
                                mask |= static_cast<uint32_t>(spv::ImageOperandsMask::Bias);
                                ops.push_back(op == 0x1A ? add_bias(c2) : m.c_f32(lod_bias));
                            }
                        } else if (op == 0x1C || op == 0x1E) {
                            uint32_t gh = fn.load(v4f, v_gradH), gv = fn.load(v4f, v_gradV);
                            gh = fn.res(m.t_v2f(), spv::Op::OpVectorShuffle, gh, gh, 0u, 1u);
                            gv = fn.res(m.t_v2f(), spv::Op::OpVectorShuffle, gv, gv, 0u, 1u);
                            if (op == 0x1E) {
                                // A bias on user gradients scales them, which moves the LOD by the same amount.
                                uint32_t scale = fn.glsl(f32, GLSLstd450Exp2, c2);
                                gh = fn.res(m.t_v2f(), spv::Op::OpVectorTimesScalar, gh, scale);
                                gv = fn.res(m.t_v2f(), spv::Op::OpVectorTimesScalar, gv, scale);
                            }
                            mask |= static_cast<uint32_t>(spv::ImageOperandsMask::Grad);
                            ops.insert(ops.end(), {gh, gv});
                        } else {
                            const bool level = op == 0x19 || op == 0x1D || op == 0x1A;
                            mask |= static_cast<uint32_t>(spv::ImageOperandsMask::Lod);
                            ops.push_back(add_bias(level ? c2 : m.c_f32(0.0f)));
                        }
                        if (has_offset) {
                            mask |= static_cast<uint32_t>(spv::ImageOperandsMask::ConstOffset);
                            ops.push_back(const_off);
                        }
                        if (mask) ops.insert(ops.begin() + 3, mask);
                        uint32_t d = 0;
                        if (!omit_soft_border && snap.register_draw && vc.dim == abi::ViewDim::D2 && !vc.msaa) {
                            // The compare of a color view's texels, where the record asks for it.
                            uint32_t func = fn.res(u32, spv::Op::OpBitwiseAnd,
                                                   fn.res(u32, spv::Op::OpShiftRightLogical, fn.res(u32, spv::Op::OpCompositeExtract, tr_map, 2u),
                                                          m.c_u32(abi::kTexMapCompareShift)), m.c_u32(15u));
                            uint32_t v_d = fn.local_var(f32, m.c_f32(0.0f));
                            uint32_t l_soft = m.fresh(), l_hw = m.fresh(), l_end = m.fresh();
                            fn.if_cond(fn.res(m.t_bool(), spv::Op::OpINotEqual, func, m.c_u32(0u)), l_end, l_soft, l_hw);
                            fn.label(l_soft);
                            {
                                func = fn.res(u32, spv::Op::OpISub, func, m.c_u32(1u));
                                uint32_t wrap = fn.res(u32, spv::Op::OpShiftRightLogical, fn.res(u32, spv::Op::OpCompositeExtract, tr_map, 0u),
                                                       m.c_u32(8u));
                                uint32_t c_xy = fn.res(m.t_v2f(), spv::Op::OpCompositeConstruct, cx, cy);
                                auto grad_level = [&](uint32_t gh, uint32_t gv) {
                                    uint32_t sz = fn.res(m.t_v2f(), spv::Op::OpConvertSToF,
                                                         fn.res(m.t_v2i(), spv::Op::OpImageQuerySizeLod, img_val, m.c_i32(0)));
                                    uint32_t lh = fn.glsl(f32, GLSLstd450Length, fn.res(m.t_v2f(), spv::Op::OpFMul, gh, sz));
                                    uint32_t lv = fn.glsl(f32, GLSLstd450Length, fn.res(m.t_v2f(), spv::Op::OpFMul, gv, sz));
                                    return fn.glsl(f32, GLSLstd450Log2, fn.glsl(f32, GLSLstd450FMax, lh, lv));
                                };
                                uint32_t lvl = m.c_f32(0.0f);
                                if (op == 0x19 || op == 0x1D || (op == 0x1A && snap.is_vertex)) lvl = c2;
                                else if ((op == 0x18 || op == 0x1A) && !snap.is_vertex) {
                                    lvl = grad_level(fn.res(m.t_v2f(), spv::Op::OpDPdx, c_xy), fn.res(m.t_v2f(), spv::Op::OpDPdy, c_xy));
                                    if (minor) lvl = fn.res(f32, spv::Op::OpSelect, minor, minor_biased, lvl);
                                    if (op == 0x1A) lvl = fn.res(f32, spv::Op::OpFAdd, lvl, c2);
                                }
                                lvl = add_bias(lvl);
                                if (op == 0x1C || op == 0x1E) {
                                    uint32_t gh = fn.res(m.t_v2f(), spv::Op::OpVectorShuffle, fn.load(v4f, v_gradH), fn.load(v4f, v_gradH), 0u, 1u);
                                    uint32_t gv = fn.res(m.t_v2f(), spv::Op::OpVectorShuffle, fn.load(v4f, v_gradV), fn.load(v4f, v_gradV), 0u, 1u);
                                    lvl = grad_level(gh, gv);
                                    if (op == 0x1E) lvl = fn.res(f32, spv::Op::OpFAdd, lvl, c2);
                                }
                                uint32_t limits = fn.res(u32, spv::Op::OpShiftRightLogical, fn.res(u32, spv::Op::OpCompositeExtract, tr_map, 1u),
                                                         m.c_u32(8u));
                                uint32_t lo = fn.res(f32, spv::Op::OpFDiv,
                                                     fn.res(f32, spv::Op::OpConvertUToF, fn.res(u32, spv::Op::OpBitwiseAnd, limits, m.c_u32(1023u))),
                                                     m.c_f32(64.0f));
                                uint32_t hi = fn.res(f32, spv::Op::OpFDiv,
                                                     fn.res(f32, spv::Op::OpConvertUToF, fn.res(u32, spv::Op::OpShiftRightLogical, limits, m.c_u32(10u))),
                                                     m.c_f32(64.0f));
                                lvl = fn.glsl(f32, GLSLstd450FClamp, lvl, lo, fn.glsl(f32, GLSLstd450FMax, lo, hi));
                                // Above LOD 0 the minification filter (bit 9) replaces the magnification one (bit 6).
                                uint32_t min_filter = fn.res(u32, spv::Op::OpBitwiseOr, fn.res(u32, spv::Op::OpBitwiseAnd, wrap, m.c_u32(~64u)),
                                                             fn.res(u32, spv::Op::OpBitwiseAnd,
                                                                    fn.res(u32, spv::Op::OpShiftRightLogical, wrap, m.c_u32(3u)), m.c_u32(64u)));
                                wrap = fn.res(u32, spv::Op::OpSelect, fn.res(m.t_bool(), spv::Op::OpFOrdGreaterThan, lvl, m.c_f32(0.0f)),
                                              min_filter, wrap);
                                uint32_t max_lvl = fn.res(f32, spv::Op::OpConvertSToF,
                                                          fn.res(i32, spv::Op::OpISub, fn.res(i32, spv::Op::OpImageQueryLevels, img_val), m.c_i32(1)));
                                lvl = fn.glsl(f32, GLSLstd450FMin, lvl, max_lvl);
                                uint32_t w7 = fn.res(u32, spv::Op::OpBitwiseAnd, fn.res(u32, spv::Op::OpShiftRightLogical, wrap, m.c_u32(7u)),
                                                     m.c_u32(3u));
                                lvl = fn.res(f32, spv::Op::OpSelect, fn.res(m.t_bool(), spv::Op::OpIEqual, w7, m.c_u32(1u)),
                                             fn.glsl(f32, GLSLstd450Floor, fn.res(f32, spv::Op::OpFAdd, lvl, m.c_f32(0.5f))), lvl);
                                lvl = fn.res(f32, spv::Op::OpSelect, fn.res(m.t_bool(), spv::Op::OpIEqual, w7, m.c_u32(0u)), m.c_f32(0.0f), lvl);
                                uint32_t tap = has_offset ? const_off : m.c_comp(m.t_v2i(), {m.c_i32(0), m.c_i32(0)});
                                uint32_t tr_border = fn.res(v4f, spv::Op::OpCompositeExtract, tr_c, 5u);
                                uint32_t clvl = get_fn_compare_lvl();
                                uint32_t r = fn.res(f32, spv::Op::OpFunctionCall, clvl, img_slot, c_xy, tap, wrap, tr_border, c3, func,
                                                    fn.res(i32, spv::Op::OpConvertFToS, lvl));
                                fn.store(v_d, r);
                                uint32_t fl = fn.glsl(f32, GLSLstd450Fract, lvl);
                                uint32_t l_m = m.fresh(), l_md = m.fresh();
                                fn.if_cond(fn.res(m.t_bool(), spv::Op::OpFOrdGreaterThan, fl, m.c_f32(0.0f)), l_md, l_m, l_md);
                                fn.label(l_m);
                                uint32_t r1 = fn.res(f32, spv::Op::OpFunctionCall, clvl, img_slot, c_xy, tap, wrap, tr_border, c3, func,
                                                     fn.res(i32, spv::Op::OpConvertFToS, fn.glsl(f32, GLSLstd450Ceil, lvl)));
                                uint32_t x = fn.res(f32, spv::Op::OpFMul, r, fn.res(f32, spv::Op::OpFSub, m.c_f32(1.0f), fl));
                                uint32_t y = fn.res(f32, spv::Op::OpFMul, r1, fl);
                                uint32_t blend = fn.res(f32, spv::Op::OpFAdd, x, y);
                                for (uint32_t id : {x, y, blend}) m.decorate(id, spv::Decoration::NoContraction);
                                fn.store(v_d, blend);
                                fn.branch(l_md);
                                fn.label(l_md);
                                fn.branch(l_end);
                            }
                            fn.label(l_hw);
                            const auto merge = minor ? sample_minor(v_d, dref) : 0u;
                            ops[0] = make_combined();
                            fn.store(v_d, fn.res_vec(f32, sample, ops));
                            if (merge) {
                                fn.branch(merge);
                                fn.label(merge);
                            }
                            fn.branch(l_end);
                            fn.label(l_end);
                            d = fn.load(f32, v_d);
                        } else {
                            d = fn.res_vec(f32, sample, ops);
                        }
                        if (layer_outside) {
                            const auto mode = fn.res(u32, spv::Op::OpCompositeExtract, tr_map, 2u);
                            auto func = fn.res(u32, spv::Op::OpBitFieldUExtract, mode, m.c_u32(abi::kTexMapCompareShift), m.c_u32(4));
                            func = fn.res(u32, spv::Op::OpISub, func, m.c_u32(1));
                            d = fn.res(f32, spv::Op::OpSelect, layer_outside, emit_depth_compare(fn, dref, layer_border, func), d);
                        }
                        // The result takes the place of red in the component map; green, blue and alpha read 0.
                        std::array<uint32_t, 4> lanes{d, d, d, d};
                        if (!broadcast_depth) for (uint32_t k = 0; k < 4; ++k) {
                            uint32_t sel = fn.res(u32, spv::Op::OpBitwiseAnd, fn.res(u32, spv::Op::OpCompositeExtract, tr_map, k), m.c_u32(7u));
                            uint32_t one_or_zero = fn.res(f32, spv::Op::OpSelect, fn.res(m.t_bool(), spv::Op::OpIEqual, sel, m.c_u32(5u)),
                                                          m.c_f32(1.0f), m.c_f32(0.0f));
                            lanes[k] = fn.res(f32, spv::Op::OpSelect, fn.res(m.t_bool(), spv::Op::OpIEqual, sel, m.c_u32(0u)), d, one_or_zero);
                        }
                        fetched = fn.res(v4f, spv::Op::OpCompositeConstruct, lanes[0], lanes[1], lanes[2], lanes[3]);
                    } else if ((op == 0x10 || op == 0x12) && !snap.is_vertex) {
                        const auto result = minor ? fn.local_var(raw_t) : 0u;
                        const auto merge = minor ? sample_minor(result, 0) : 0u;
                        uint32_t comb = make_combined();
                        const bool biased = op == 0x12 || lod_bias != 0.0f;
                        uint32_t bias = op == 0x12 ? add_bias(c3) : m.c_f32(lod_bias);
                        uint32_t mask = (biased ? static_cast<uint32_t>(spv::ImageOperandsMask::Bias) : 0u) |
                                        (has_offset ? static_cast<uint32_t>(spv::ImageOperandsMask::ConstOffset) : 0u);
                        if (mask == 0u) fetched = fn.res(raw_t, spv::Op::OpImageSampleImplicitLod, comb, coord);
                        else if (biased && has_offset)
                            fetched = fn.res(raw_t, spv::Op::OpImageSampleImplicitLod, comb, coord, mask, bias, const_off);
                        else if (biased)
                            fetched = fn.res(raw_t, spv::Op::OpImageSampleImplicitLod, comb, coord, mask, bias);
                        else
                            fetched = fn.res(raw_t, spv::Op::OpImageSampleImplicitLod, comb, coord, mask, const_off);
                        if (merge) {
                            fn.store(result, fetched);
                            fn.branch(merge);
                            fn.label(merge);
                            fetched = fn.load(raw_t, result);
                        }
                    } else if (op == 0x14 || op == 0x16) {
                        uint32_t comb = make_combined();
                        uint32_t gh = fn.load(v4f, v_gradH), gv = fn.load(v4f, v_gradV);
                        uint32_t g_t = (vc.dim == abi::ViewDim::D3) ? m.t_v3f() : m.t_v2f();
                        uint32_t scale = op == 0x16 ? fn.glsl(f32, GLSLstd450Exp2, c3) : 0u;
                        auto swz = [&](uint32_t v) {
                            uint32_t g = (vc.dim == abi::ViewDim::D3)
                                ? fn.res(g_t, spv::Op::OpVectorShuffle, v, v, 0u, 1u, 2u)
                                : fn.res(g_t, spv::Op::OpVectorShuffle, v, v, 0u, 1u);
                            return scale ? fn.res(g_t, spv::Op::OpVectorTimesScalar, g, scale) : g;
                        };
                        uint32_t mask = static_cast<uint32_t>(spv::ImageOperandsMask::Grad) |
                                        (has_offset ? static_cast<uint32_t>(spv::ImageOperandsMask::ConstOffset) : 0u);
                        fetched = has_offset
                            ? fn.res(raw_t, spv::Op::OpImageSampleExplicitLod, comb, coord, mask, swz(gh), swz(gv), const_off)
                            : fn.res(raw_t, spv::Op::OpImageSampleExplicitLod, comb, coord, mask, swz(gh), swz(gv));
                    } else {
                        fetched = defer ? m.c_v4f_zero() : explicit_sample();
                    }

                    // VkImageView::components applies component swizzling in hardware.
                    if (int_result && !soft) {
                        final_t = fn.res(v4f, spv::Op::OpBitcast, fetched);
                    } else if (soft) {
                        const unsigned arr = !int_result ? 0u : vc.numeric == abi::NumericClass::SInt ? 1u : 2u;
                        uint32_t v_t = fn.local_var(v4f, int_result ? fn.res(v4f, spv::Op::OpBitcast, fetched) : fetched);
                        uint32_t l_sb = m.fresh(), l_sb_end = m.fresh();
                        const auto active = fn.res(m.t_bool(), spv::Op::OpINotEqual, c_spec_soft_border, m.c_u32(0u));
                        const auto normal = defer ? m.fresh() : l_sb_end;
                        fn.if_cond(active, l_sb_end, l_sb, normal);
                        if (defer) {
                            fn.label(normal);
                            fn.store(v_t, explicit_sample());
                            fn.branch(l_sb_end);
                        }
                        fn.label(l_sb);
                        uint32_t tr_b = fn.hoisted_tex_addr
                            ? fn.res(t_tex_rec, spv::Op::OpFunctionCall, get_fn_read_tex_border(), fn.hoisted_tex_addr, m.c_u32(rec_idx))
                            : fn.res(t_tex_rec, spv::Op::OpFunctionCall, get_fn_read_tex_rec(), m.c_u32(rec_idx));
                        uint32_t tr_map = fn.res(v4u, spv::Op::OpCompositeExtract, tr_b, 4u);
                        uint32_t tr_border = fn.res(v4f, spv::Op::OpCompositeExtract, tr_b, 5u);
                        uint32_t wrap = fn.res(u32, spv::Op::OpShiftRightLogical,
                                               fn.res(u32, spv::Op::OpCompositeExtract, tr_map, 0u), m.c_u32(8u));
                        uint32_t l_wrap = m.fresh(), l_wend = m.fresh();
                        const auto plain = defer ? m.fresh() : l_wend;
                        fn.if_cond(fn.res(m.t_bool(), spv::Op::OpINotEqual, wrap, m.c_u32(0u)), l_wend, l_wrap, plain);
                        if (defer) {
                            fn.label(plain);
                            fn.store(v_t, explicit_sample());
                            fn.branch(l_wend);
                        }
                        fn.label(l_wrap);
                        {
                            uint32_t blvl = get_fn_border_lvl(arr);
                            uint32_t lvl = m.c_f32(0.0f);
                            // The level of gradients gh and gv across the level 0 texels.
                            auto grad_level = [&](uint32_t gh, uint32_t gv) {
                                uint32_t sz = fn.res(m.t_v2f(), spv::Op::OpConvertSToF,
                                                     fn.res(m.t_v2i(), spv::Op::OpImageQuerySizeLod, img_val, m.c_i32(0)));
                                uint32_t lh = fn.glsl(f32, GLSLstd450Length, fn.res(m.t_v2f(), spv::Op::OpFMul, gh, sz));
                                uint32_t lv = fn.glsl(f32, GLSLstd450Length, fn.res(m.t_v2f(), spv::Op::OpFMul, gv, sz));
                                return fn.glsl(f32, GLSLstd450Log2, fn.glsl(f32, GLSLstd450FMax, lh, lv));
                            };
                            if (op == 0x11 || op == 0x15 || (op == 0x12 && snap.is_vertex)) lvl = c3;
                            else if ((op == 0x10 || op == 0x12) && !snap.is_vertex) {
                                if (int_result) {
                                    uint32_t c_xy = fn.res(m.t_v2f(), spv::Op::OpCompositeConstruct, cx, cy);
                                    lvl = grad_level(fn.res(m.t_v2f(), spv::Op::OpDPdx, c_xy), fn.res(m.t_v2f(), spv::Op::OpDPdy, c_xy));
                                } else {
                                    uint32_t ql = fn.res(m.t_v2f(), spv::Op::OpImageQueryLod, make_combined(), coord);
                                    lvl = fn.res(f32, spv::Op::OpCompositeExtract, ql, 1u);
                                }
                                if (minor) lvl = fn.res(f32, spv::Op::OpSelect, minor, minor_biased, lvl);
                                if (op == 0x12) lvl = fn.res(f32, spv::Op::OpFAdd, lvl, c3);
                            } else if (op == 0x14 || op == 0x16) {
                                uint32_t gh = fn.res(m.t_v2f(), spv::Op::OpVectorShuffle, fn.load(v4f, v_gradH), fn.load(v4f, v_gradH), 0u, 1u);
                                uint32_t gv = fn.res(m.t_v2f(), spv::Op::OpVectorShuffle, fn.load(v4f, v_gradV), fn.load(v4f, v_gradV), 0u, 1u);
                                lvl = grad_level(gh, gv);
                                if (op == 0x16) lvl = fn.res(f32, spv::Op::OpFAdd, lvl, c3);
                            }
                            lvl = add_bias(lvl);
                            uint32_t limits = fn.res(u32, spv::Op::OpShiftRightLogical,
                                                     fn.res(u32, spv::Op::OpCompositeExtract, tr_map, 1u), m.c_u32(8u));
                            uint32_t lo = fn.res(f32, spv::Op::OpFDiv,
                                                 fn.res(f32, spv::Op::OpConvertUToF, fn.res(u32, spv::Op::OpBitwiseAnd, limits, m.c_u32(1023u))),
                                                 m.c_f32(64.0f));
                            uint32_t hi = fn.res(f32, spv::Op::OpFDiv,
                                                 fn.res(f32, spv::Op::OpConvertUToF, fn.res(u32, spv::Op::OpShiftRightLogical, limits, m.c_u32(10u))),
                                                 m.c_f32(64.0f));
                            lvl = fn.glsl(f32, GLSLstd450FClamp, lvl, lo, fn.glsl(f32, GLSLstd450FMax, lo, hi));
                            // Above LOD 0 the minification filter (bit 9) replaces the magnification one (bit 6).
                            uint32_t min_filter = fn.res(u32, spv::Op::OpBitwiseOr, fn.res(u32, spv::Op::OpBitwiseAnd, wrap, m.c_u32(~64u)),
                                                         fn.res(u32, spv::Op::OpBitwiseAnd,
                                                                fn.res(u32, spv::Op::OpShiftRightLogical, wrap, m.c_u32(3u)), m.c_u32(64u)));
                            wrap = fn.res(u32, spv::Op::OpSelect, fn.res(m.t_bool(), spv::Op::OpFOrdGreaterThan, lvl, m.c_f32(0.0f)),
                                          min_filter, wrap);
                            uint32_t max_lvl = fn.res(f32, spv::Op::OpConvertSToF,
                                                      fn.res(i32, spv::Op::OpISub, fn.res(i32, spv::Op::OpImageQueryLevels, img_val), m.c_i32(1)));
                            lvl = fn.glsl(f32, GLSLstd450FMin, lvl, max_lvl);
                            uint32_t w7 = fn.res(u32, spv::Op::OpBitwiseAnd, fn.res(u32, spv::Op::OpShiftRightLogical, wrap, m.c_u32(7u)),
                                                 m.c_u32(3u));
                            // Integer views read the nearest level.
                            uint32_t nearest_mip = int_result ? m.c_bool(true) : fn.res(m.t_bool(), spv::Op::OpIEqual, w7, m.c_u32(1u));
                            lvl = fn.res(f32, spv::Op::OpSelect, nearest_mip,
                                         fn.glsl(f32, GLSLstd450Floor, fn.res(f32, spv::Op::OpFAdd, lvl, m.c_f32(0.5f))), lvl);
                            lvl = fn.res(f32, spv::Op::OpSelect, fn.res(m.t_bool(), spv::Op::OpIEqual, w7, m.c_u32(0u)),
                                         m.c_f32(0.0f), lvl);
                            uint32_t tap = has_offset ? const_off : m.c_comp(m.t_v2i(), {m.c_i32(0), m.c_i32(0)});
                            uint32_t c_xy = fn.res(m.t_v2f(), spv::Op::OpCompositeConstruct, cx, cy);
                            uint32_t t_base = fn.res(v4f, spv::Op::OpFunctionCall, blvl, img_slot, c_xy, tap, wrap, tr_border,
                                                     fn.res(i32, spv::Op::OpConvertFToS, lvl));
                            fn.store(v_t, t_base);
                            if (!int_result) {
                                uint32_t fl = fn.glsl(f32, GLSLstd450Fract, lvl);
                                uint32_t l_m = m.fresh(), l_md = m.fresh();
                                fn.if_cond(fn.res(m.t_bool(), spv::Op::OpFOrdGreaterThan, fl, m.c_f32(0.0f)), l_md, l_m, l_md);
                                fn.label(l_m);
                                uint32_t t_ceil = fn.res(v4f, spv::Op::OpFunctionCall, blvl, img_slot, c_xy, tap, wrap, tr_border,
                                                         fn.res(i32, spv::Op::OpConvertFToS, fn.glsl(f32, GLSLstd450Ceil, lvl)));
                                uint32_t fl4 = fn.res(v4f, spv::Op::OpCompositeConstruct, fl, fl, fl, fl);
                                fn.store(v_t, fn.glsl(v4f, GLSLstd450FMix, t_base, t_ceil, fl4));
                                fn.branch(l_md);
                                fn.label(l_md);
                            }
                            fn.branch(l_wend);
                        }
                        fn.label(l_wend);
                        fn.branch(l_sb_end);
                        fn.label(l_sb_end);
                        final_t = fn.load(v4f, v_t);
                    } else {
                        final_t = fetched;
                    }
                }
            }

            if (vc.decode_snorm_rgb10(op)) {
                uint32_t tr = fn.hoisted_tex_addr
                    ? fn.res(t_tex_rec, spv::Op::OpFunctionCall, get_fn_read_tex_border(), fn.hoisted_tex_addr, m.c_u32(rec_idx))
                    : fn.res(t_tex_rec, spv::Op::OpFunctionCall, get_fn_read_tex_rec(), m.c_u32(rec_idx));
                const auto map = fn.res(v4u, spv::Op::OpCompositeExtract, tr, 4u);
                auto splat = [&](uint32_t type, uint32_t c) { return m.c_comp(type, {c,c,c,c}); };
                const auto selectors = fn.res(v4u, spv::Op::OpBitwiseAnd, map, splat(v4u, m.c_u32(7)));
                auto scaled = fn.res(v4f, spv::Op::OpVectorTimesScalar, final_t, m.c_f32(1023));
                auto code = fn.res(v4i, spv::Op::OpConvertFToS, fn.glsl(v4f, GLSLstd450RoundEven, scaled));
                code = fn.res(v4i, spv::Op::OpBitFieldSExtract, code, m.c_i32(0), m.c_i32(10));
                auto n = fn.res(v4f, spv::Op::OpConvertSToF, fn.glsl(v4i, GLSLstd450SMax, code, splat(v4i, m.c_i32(-511))));
                auto sum = fn.res(v4f, spv::Op::OpFDiv, n, splat(v4f, m.c_f32(511)));
                auto rgb = fn.res(m.t_vec(m.t_bool(),4), spv::Op::OpULessThan, selectors, splat(v4u, m.c_u32(3)));
                auto decoded = fn.res(v4f, spv::Op::OpSelect, rgb, sum, final_t);
                if (!load) {
                    auto mode = fn.res(u32, spv::Op::OpCompositeExtract, map, 3u);
                    auto point = fn.res(m.t_bool(), spv::Op::OpINotEqual,
                                        fn.res(u32, spv::Op::OpBitwiseAnd, mode, m.c_u32(abi::kTexMapPoint)), m.c_u32(0));
                    decoded = fn.res(v4f, spv::Op::OpSelect, point, decoded, final_t);
                }
                final_t = decoded;
            }
            if (layer_outside && !compare) final_t = fn.res(v4f, spv::Op::OpSelect, layer_outside, layer_border, final_t);
            if (vc.signed_rgb10 && !vc.snorm_rgb10() && !query && !compare && op != 0x06) {
                const auto bits = fn.res(v4i, spv::Op::OpBitcast, final_t);
                const auto rgb = fn.res(v4i, spv::Op::OpBitFieldSExtract, bits, m.c_i32(0), m.c_i32(10));
                final_t = fn.res(v4f, spv::Op::OpBitcast, rgb);
            }
            if (!act_known_true && implicit) {
                uint32_t l_a = m.fresh();
                fn.if_cond(fn.load(m.t_bool(), v_act), l_done, l_a, l_done);
                fn.label(l_a);
            }
            store_dst_channels(dst, w1, final_t, query, true);
            if (l_done) {
                fn.branch(l_done);
                fn.label(l_done);
            }
        }
    }

    void emit_export_values(FnBuilder &fn, uint32_t w0, uint32_t w1) {
        uint32_t base = w0 & 0x1FFFu, type = (w0 >> 13) & 3u, reg = (w0 >> 15) & 0x7Fu;
        uint32_t burst = ((w1 >> 17) & 15u) + 1u;
        uint32_t f32 = m.t_f32(), v4f = m.t_v4f();
        for (uint32_t n = 0; n < burst; ++n) {
            std::array<uint32_t, 4> c{};
            for (uint32_t k = 0; k < 4; ++k) {
                uint32_t sel = (w1 >> (3 * k)) & 7u;
                if (sel < 4) c[k] = fn.load(f32, reg_ch_ptr(fn, reg + n, sel));
                else c[k] = m.c_f32(sel == 5 ? 1.0f : 0.0f);
            }
            uint32_t val = fn.res(v4f, spv::Op::OpCompositeConstruct, c[0], c[1], c[2], c[3]);
            uint32_t index = base + n;
            if (snap.is_vertex && type == 1 && index == 60) {
                fn.store(v_exported_pos, val);
            } else if (v_point_extent && type == 1 && index == 61) {
                fn.store(v_point_extent, c[0]);
            } else if (snap.is_vertex && type == 1 && snap.clip_exports.handles(index)) {
                for (unsigned bank = 0; bank < 2; ++bank)
                    if (v_clip_export[bank] && index == snap.clip_exports.slot(bank)) fn.store(v_clip_export[bank], val);
            } else if (snap.is_vertex && type == 2 && index < 32 && (params_written_mask & (1u << index))) {
                fn.store(v_param[index], val);
            } else if (!snap.is_vertex && type == 0 && index < 8 && v_color[index]) {
                fn.store(v_color[index], val);
            } else if (!snap.is_vertex && type == 0 && index == 61 && v_gl_FragDepth) {
                fn.store(v_gl_FragDepth, c[0]);
            }
        }
    }

    void emit_memory_export(FnBuilder &fn, unsigned op, uint32_t w0, uint32_t w1) {
        const unsigned base = w0 & 8191u, type = (w0 >> 13) & 3u, reg = (w0 >> 15) & 127u;
        const bool relative = (w0 & (1u << 22)) != 0;
        const unsigned index_gpr = (w0 >> 23) & 127u, elem = (w0 >> 30) + 1u;
        const unsigned size = (w1 & 4095u) + 1u, mask = (w1 >> 12) & 15u, burst = ((w1 >> 17) & 15u) + 1u;
        if (!is_cs || !snap.register_draw || !snap.is_vertex || type >= 2 || op == 0x24 || op == 0x25 ||
            (elem == 3 && (op >= 0x24 || type || burst != 1))) return;
        bool ring = op == 0x26;
        if (ring && snap.ring_stage != RingStage::Export && snap.ring_stage != RingStage::Geometry) return;
        unsigned slot = ring ? 0u : op - 0x20u;
        if (!ring && (snap.ring_stage == RingStage::Export || snap.ring_stage == RingStage::Geometry)) return;

        uint32_t sw_fn = get_fn_stream_word();
        uint32_t l_act = m.fresh(), l_done = m.fresh();
        fn.if_cond(fn.load(m.t_bool(), v_act), l_done, l_act, l_done);
        fn.label(l_act);
        uint32_t u32 = m.t_u32(), i32 = m.t_i32(), f32 = m.t_f32(), b_t = m.t_bool();
        uint32_t idx = m.c_u32(0u);
        if (type & 1u) {
            uint32_t rf = fn.load(f32, fn.ac(m.t_ptr(spv::StorageClass::Private, f32), v_R, m.c_i32(int32_t(index_gpr)), m.c_u32(0u)));
            idx = fn.res(u32, spv::Op::OpBitcast, rf);
        }
        uint32_t first_r = m.c_i32(int32_t(reg));
        if (relative) first_r = fn.res(i32, spv::Op::OpIAdd, first_r, fn.load(i32, v_aL));
        for (unsigned b = 0; b < burst; ++b) {
            if (b >= size) break;
            uint32_t rb = fn.res(i32, spv::Op::OpIAdd, first_r, m.c_i32(int32_t(b)));
            uint32_t cond = fn.res(b_t, spv::Op::OpLogicalAnd,
                                   fn.res(b_t, spv::Op::OpULessThan, idx, m.c_u32(size - b)),
                                   fn.res(b_t, spv::Op::OpULessThan, fn.res(u32, spv::Op::OpBitcast, rb), m.c_u32(working_regs)));
            uint32_t l_in = m.fresh(), l_next = m.fresh();
            fn.if_cond(cond, l_next, l_in, l_next);
            fn.label(l_in);
            for (unsigned c = 0; c < 4; ++c) {
                if (!(mask & (1u << c)) || (b * elem + c >= size * elem)) continue;
                uint32_t max_idx = (size * elem - b * elem - c - 1u) / elem;
                uint32_t l_c = m.fresh(), l_cd = m.fresh();
                fn.if_cond(fn.res(b_t, spv::Op::OpULessThanEqual, idx, m.c_u32(max_idx)), l_cd, l_c, l_cd);
                fn.label(l_c);
                uint32_t fv = fn.load(f32, fn.ac(m.t_ptr(spv::StorageClass::Private, f32), v_R, rb, m.c_u32(c)));
                uint32_t uv = fn.res(u32, spv::Op::OpBitcast, fv);
                uint32_t off = fn.res(u32, spv::Op::OpIAdd, m.c_u32(base + b * elem + c),
                                      fn.res(u32, spv::Op::OpIMul, idx, m.c_u32(elem)));
                fn.res(m.t_void(), spv::Op::OpFunctionCall, sw_fn, m.c_u32(slot), off, uv);
                fn.branch(l_cd);
                fn.label(l_cd);
            }
            fn.branch(l_next);
            fn.label(l_next);
        }
        fn.branch(l_done);
        fn.label(l_done);
    }

    void emit_emit_vertex(FnBuilder &fn, unsigned op) {
        if (!is_cs || snap.ring_stage != RingStage::Geometry) return;
        uint32_t sw_fn = get_fn_stream_word();
        uint32_t l_a = m.fresh(), l_d = m.fresh();
        fn.if_cond(fn.load(m.t_bool(), v_act), l_d, l_a, l_d);
        fn.label(l_a);
        if (op != 0x17) {
            uint32_t e = fn.load(m.t_u32(), v_emitted);
            fn.store(v_emitted, fn.res(m.t_u32(), spv::Op::OpIAdd, e, m.c_u32(1u)));
            fn.res(m.t_void(), spv::Op::OpFunctionCall, sw_fn, m.c_u32(1u), e, m.c_u32(1u));
        }
        if (op != 0x15) {
            uint32_t e = fn.load(m.t_u32(), v_emitted);
            uint32_t l_nz = m.fresh(), l_nzd = m.fresh();
            fn.if_cond(fn.res(m.t_bool(), spv::Op::OpINotEqual, e, m.c_u32(0u)), l_nzd, l_nz, l_nzd);
            fn.label(l_nz);
            fn.res(m.t_void(), spv::Op::OpFunctionCall, sw_fn, m.c_u32(1u),
                   fn.res(m.t_u32(), spv::Op::OpISub, e, m.c_u32(1u)), m.c_u32(2u));
            fn.branch(l_nzd);
            fn.label(l_nzd);
        }
        fn.branch(l_d);
        fn.label(l_d);
    }

    void emit_pops(FnBuilder &fn, uint32_t n, uint32_t pc_var = 0, uint32_t break_lbl = 0) {
        if (!n) return;
        uint32_t i32 = m.t_i32(), b_t = m.t_bool();
        uint32_t cur_sp = fn.load(i32, v_sp);
        uint32_t under = fn.res(b_t, spv::Op::OpSLessThan, cur_sp, m.c_i32(int32_t(n)));
        if (pc_var) {
            uint32_t l_bad = m.fresh(), l_ok = m.fresh();
            fn.if_cond(under, l_ok, l_bad, l_ok);
            fn.label(l_bad);
            fn.store(pc_var, m.c_i32(-1));
            fn.branch(break_lbl);
            fn.label(l_ok);
        } else if (snap.register_draw) {
            uint32_t l_bad = m.fresh(), l_ok = m.fresh();
            fn.if_cond(under, l_ok, l_bad, l_ok);
            fn.label(l_bad);
            fn.ret();
            fn.label(l_ok);
        }
        uint32_t nsp = fn.res(i32, spv::Op::OpISub, cur_sp, m.c_i32(int32_t(n)));
        fn.store(v_sp, nsp);
        fn.store(v_act, fn.load(b_t, fn.ac(m.t_ptr(spv::StorageClass::Private, b_t), v_stk, nsp)));
    }

    void emit_cf_body(FnBuilder &fn) {
        if (dispatched) emit_dispatch(fn);
        else emit_straight_line(fn);
    }

    void emit_straight_line(FnBuilder &fn) {
        struct Jump { uint32_t target, pop, else_lbl, merge_lbl; };
        struct Loop { uint32_t first, end, hdr_lbl, body_lbl, cont_lbl, merge_lbl, old_idx, old_sp, saved_act, if_merge; };
        std::vector<Jump> jumps;
        std::vector<Loop> loops;
        uint32_t i32 = m.t_i32(), b_t = m.t_bool();
        bool act_known_true = true;
        clear_cube_tags();
        cube_dirs.clear();

        for (uint32_t pc = 0; pc * 8 < snap.code.size(); ++pc) {
            while (!jumps.empty() && jumps.back().target == pc) {
                act_known_true = false;
                clear_cube_tags();
                auto j = jumps.back();
                jumps.pop_back();
                if (j.pop) {
                    if (!fn.terminated) fn.branch(j.merge_lbl);
                    fn.label(j.else_lbl);
                    emit_pops(fn, j.pop);
                    if (!fn.terminated) fn.branch(j.merge_lbl);
                } else {
                    if (!fn.terminated) fn.branch(j.merge_lbl);
                }
                fn.label(j.merge_lbl);
            }
            uint32_t w0 = word(pc * 2), w1 = word(pc * 2 + 1);
            if ((w1 >> 29) & 1) {
                uint32_t op = (w1 >> 26) & 15u;
                bool loop_alu = snap.register_draw && !loops.empty() && (op == 13 || op == 14);
                uint32_t was_act = loop_alu ? fn.load(b_t, v_act) : 0u;
                if (op == 9) {
                    uint32_t spv = fn.load(i32, v_sp);
                    fn.store(fn.ac(m.t_ptr(spv::StorageClass::Private, b_t), v_stk, spv), fn.load(b_t, v_act));
                    fn.store(v_sp, fn.res(i32, spv::Op::OpIAdd, spv, m.c_i32(1)));
                }
                emit_alu_clause(fn, w0, w1, act_known_true);
                if (loop_alu) {
                    act_known_true = false;
                clear_cube_tags();
                    uint32_t test = fn.res(b_t, spv::Op::OpLogicalAnd, was_act, fn.res(b_t, spv::Op::OpLogicalNot, fn.load(b_t, v_act)));
                    uint32_t l_br = m.fresh(), l_ok = m.fresh();
                    fn.if_cond(test, l_ok, l_br, l_ok);
                    fn.label(l_br);
                    fn.branch(op == 14 ? loops.back().merge_lbl : loops.back().cont_lbl);
                    fn.label(l_ok);
                }
                if (op == 10 || op == 11) { act_known_true = false; clear_cube_tags(); emit_pops(fn, op - 9u); }
                if (op == 15) {
                    act_known_true = false;
                clear_cube_tags();
                    emit_pops(fn, 0u);
                    if (snap.register_draw) {
                        uint32_t cur_sp = fn.load(i32, v_sp);
                        uint32_t l_bad = m.fresh(), l_ok = m.fresh();
                        fn.if_cond(fn.res(b_t, spv::Op::OpSLessThan, cur_sp, m.c_i32(1)), l_ok, l_bad, l_ok);
                        fn.label(l_bad); fn.ret(); fn.label(l_ok);
                    }
                    uint32_t spm1 = fn.res(i32, spv::Op::OpISub, fn.load(i32, v_sp), m.c_i32(1));
                    uint32_t top = fn.load(b_t, fn.ac(m.t_ptr(spv::StorageClass::Private, b_t), v_stk, spm1));
                    fn.store(v_act, fn.res(b_t, spv::Op::OpLogicalAnd, top, fn.res(b_t, spv::Op::OpLogicalNot, fn.load(b_t, v_act))));
                }
                continue;
            }
            uint32_t op = (w1 >> 23) & 0x7Fu;
            bool end = ((w1 >> 21) & 1) != 0;
            if ((w1 >> 28) & 1) {
                if (op == 0x27 || op == 0x28) {
                    if (snap.register_draw) {
                        bool need_guard = !act_known_true || whole_quad(w1) || (!snap.is_vertex && (w1 & (1u << 22)));
                        if (need_guard) {
                            uint32_t l_in = m.fresh(), l_out = m.fresh();
                            fn.if_cond(emit_cf_mask(fn, w1), l_out, l_in, l_out);
                            fn.label(l_in);
                            emit_export_values(fn, w0, w1);
                            fn.branch(l_out);
                            fn.label(l_out);
                        } else {
                            emit_export_values(fn, w0, w1);
                        }
                    } else {
                        emit_export_values(fn, w0, w1);
                    }
                } else if (op >= 0x20 && op <= 0x26) {
                    emit_memory_export(fn, op, w0, w1);
                }
            } else {
                uint32_t count = (((w1 >> 10) & 7u) | (snap.register_draw ? ((w1 >> 16) & 8u) : 0u)) + 1u;
                uint32_t pop = w1 & 7u, cf_const = (w1 >> 3) & 31u;
                if ((op == 0x0A || op == 0x0D) && !jumps.empty() && w0 > jumps.back().target)
                    share_branch_pops(snap.code, jumps.back().target, w0, pop);
                switch (op) {
                case 0x00: break;
                case 0x01: {
                    bool mask = snap.register_draw && !snap.is_vertex && (w1 & ((1u << 30) | (1u << 22)));
                    uint32_t saved = 0;
                    if (mask) {
                        saved = fn.load(b_t, v_act);
                        fn.store(v_act, emit_cf_condition(fn, w1));
                    }
                    emit_tex_clause(fn, w0, count, mask ? false : act_known_true);
                    if (mask) fn.store(v_act, saved);
                    break;
                }
                case 0x02: case 0x03: emit_tex_clause(fn, w0, count, act_known_true, true); break;
                case 0x15: case 0x16: case 0x17: emit_emit_vertex(fn, op); break;
                case 0x04: case 0x06: case 0x07: {
                    act_known_true = false;
                clear_cube_tags();
                    Loop lp{};
                    lp.first = pc + 1;
                    lp.end = w0 - 1;
                    lp.old_idx = fn.local_var(i32, fn.load(i32, v_aL));
                    lp.old_sp = fn.local_var(i32, fn.load(i32, v_sp));
                    lp.saved_act = fn.local_var(b_t, fn.load(b_t, v_act));
                    lp.if_merge = m.fresh();
                    uint32_t l_enter = m.fresh();
                    fn.if_cond(emit_cf_condition(fn, w1), lp.if_merge, l_enter, lp.if_merge);
                    fn.label(l_enter);
                    lp.hdr_lbl = m.fresh();
                    lp.body_lbl = m.fresh();
                    lp.cont_lbl = m.fresh();
                    lp.merge_lbl = m.fresh();
                    if (op == 6) {
                        // Same step cap as dispatch(), shared by every DX10 loop of the invocation: a break that
                        // never fires must not hang the GPU, and nested loops must not multiply the cap.
                        fn.branch(lp.hdr_lbl);
                        fn.label(lp.hdr_lbl);
                        uint32_t under_cap = fn.res(b_t, spv::Op::OpULessThan, fn.load(m.t_u32(), v_loop_steps), m.c_u32(1048576u));
                        fn.loop_merge(lp.merge_lbl, lp.cont_lbl);
                        fn.branch_cond(under_cap, lp.body_lbl, lp.merge_lbl);
                        fn.label(lp.body_lbl);
                        lp.body_lbl = v_loop_steps;
                    } else {
                        uint32_t lvec = fn.hoisted_loops_addr
                            ? fn.res(m.t_v4u(), spv::Op::OpFunctionCall, get_fn_read_loop_from(), fn.hoisted_loops_addr, m.c_u32(cf_const / 4u))
                            : fn.res(m.t_v4u(), spv::Op::OpFunctionCall, get_fn_read_loop(), m.c_u32(cf_const / 4u));
                        uint32_t cfg = fn.res(m.t_u32(), spv::Op::OpCompositeExtract, lvec, cf_const % 4u);
                        uint32_t limit = fn.res(i32, spv::Op::OpBitcast, fn.res(m.t_u32(), spv::Op::OpBitwiseAnd, cfg, m.c_u32(4095u)));
                        uint32_t init_aL = fn.res(i32, spv::Op::OpBitcast, fn.res(m.t_u32(), spv::Op::OpBitwiseAnd,
                                                  fn.res(m.t_u32(), spv::Op::OpShiftRightLogical, cfg, m.c_u32(12u)), m.c_u32(4095u)));
                        uint32_t step = fn.res(i32, spv::Op::OpShiftRightArithmetic, fn.res(i32, spv::Op::OpBitcast, cfg), m.c_i32(24));
                        uint32_t v_i = fn.local_var(i32, m.c_i32(0));
                        fn.branch(lp.hdr_lbl);
                        fn.label(lp.hdr_lbl);
                        uint32_t i_val = fn.load(i32, v_i);
                        uint32_t l_b_pre = m.fresh();
                        uint32_t cond_lp = fn.res(b_t, spv::Op::OpSLessThan, i_val, limit);
                        fn.loop_merge(lp.merge_lbl, lp.cont_lbl);
                        fn.branch_cond(cond_lp, l_b_pre, lp.merge_lbl);
                        fn.label(l_b_pre);
                        if (op == 4) fn.store(v_aL, fn.res(i32, spv::Op::OpIAdd, init_aL, fn.res(i32, spv::Op::OpIMul, i_val, step)));
                        // Cont increments i
                        // Wait: we emit cont_lbl at loop end (case 0x05)! Store v_i in a temp? Look: we can't emit cont_lbl now, so save v_i!
                        lp.body_lbl = v_i; // reuse field temporarily? Better: add v_iter to Loop? Wait: we only need v_i!
                        // Let's keep Loop struct clean: use old_idx? No, add v_iter!
                        // Actually emit cont block logic at case 0x05 using a stored lambda or v_i! Wait: v_i is a local var!
                        // Store limit? No, limit is in hdr_lbl! Let's save v_i in lp.body_lbl!
                    }
                    uint32_t osp = fn.load(i32, lp.old_sp);
                    fn.store(v_sp, fn.res(i32, spv::Op::OpIAdd, osp, m.c_i32(1)));
                    fn.store(v_act, m.c_bool(true));
                    fn.store(fn.ac(m.t_ptr(spv::StorageClass::Private, b_t), v_stk, osp), m.c_bool(true));
                    loops.push_back(lp);
                    break;
                }
                case 0x05: {
                    act_known_true = false;
                clear_cube_tags();
                    Loop lp = loops.back();
                    loops.pop_back();
                    if ((w1 >> 8) & 3u) {
                        uint32_t l_br = m.fresh(), l_ok = m.fresh();
                        fn.if_cond(fn.res(b_t, spv::Op::OpLogicalNot, emit_cf_condition(fn, w1)), l_ok, l_br, l_ok);
                        fn.label(l_br);
                        fn.branch(lp.merge_lbl);
                        fn.label(l_ok);
                    }
                    if (!fn.terminated) fn.branch(lp.cont_lbl);
                    fn.label(lp.cont_lbl);
                    if (lp.body_lbl == v_loop_steps) {
                        fn.store(v_loop_steps, fn.res(m.t_u32(), spv::Op::OpIAdd, fn.load(m.t_u32(), v_loop_steps), m.c_u32(1u)));
                    } else {
                        uint32_t iv = fn.load(i32, lp.body_lbl);
                        fn.store(lp.body_lbl, fn.res(i32, spv::Op::OpIAdd, iv, m.c_i32(1)));
                    }
                    fn.branch(lp.hdr_lbl);
                    fn.label(lp.merge_lbl);
                    fn.branch(lp.if_merge);
                    fn.label(lp.if_merge);
                    fn.store(v_sp, fn.load(i32, lp.old_sp));
                    fn.store(v_aL, fn.load(i32, lp.old_idx));
                    fn.store(v_act, fn.load(b_t, lp.saved_act));
                    break;
                }
                case 0x08: case 0x09: {
                    uint32_t l_br = m.fresh(), l_ok = m.fresh();
                    fn.if_cond(emit_cf_condition(fn, w1), l_ok, l_br, l_ok);
                    fn.label(l_br);
                    fn.branch(op == 8 ? loops.back().cont_lbl : loops.back().merge_lbl);
                    fn.label(l_ok);
                    break;
                }
                case 0x0A:
                    act_known_true = false;
                clear_cube_tags();
                    if (snap.register_draw) {
                        uint32_t l_then = m.fresh(), l_else = pop ? m.fresh() : 0u, l_merge = m.fresh();
                        fn.if_cond(emit_cf_condition(fn, w1), l_merge, l_then, pop ? l_else : l_merge);
                        fn.label(l_then);
                        jumps.push_back({w0, pop, l_else, l_merge});
                    }
                    break;
                case 0x0B: {
                    uint32_t spv = fn.load(i32, v_sp);
                    fn.store(fn.ac(m.t_ptr(spv::StorageClass::Private, b_t), v_stk, spv), fn.load(b_t, v_act));
                    fn.store(v_sp, fn.res(i32, spv::Op::OpIAdd, spv, m.c_i32(1)));
                    break;
                }
                case 0x0D:
                    act_known_true = false;
                clear_cube_tags();
                    if (!snap.register_draw) {
                        uint32_t spm1 = fn.res(i32, spv::Op::OpISub, fn.load(i32, v_sp), m.c_i32(1));
                        uint32_t top = fn.load(b_t, fn.ac(m.t_ptr(spv::StorageClass::Private, b_t), v_stk, spm1));
                        fn.store(v_act, fn.res(b_t, spv::Op::OpLogicalAnd, top, fn.res(b_t, spv::Op::OpLogicalNot, fn.load(b_t, v_act))));
                    } else {
                        emit_pops(fn, 0u);
                        uint32_t cur_sp = fn.load(i32, v_sp);
                        uint32_t l_bad = m.fresh(), l_ok = m.fresh();
                        fn.if_cond(fn.res(b_t, spv::Op::OpSLessThan, cur_sp, m.c_i32(1)), l_ok, l_bad, l_ok);
                        fn.label(l_bad); fn.ret(); fn.label(l_ok);
                        uint32_t spm1 = fn.res(i32, spv::Op::OpISub, fn.load(i32, v_sp), m.c_i32(1));
                        uint32_t top = fn.load(b_t, fn.ac(m.t_ptr(spv::StorageClass::Private, b_t), v_stk, spm1));
                        uint32_t nact = fn.res(b_t, spv::Op::OpLogicalAnd, fn.res(b_t, spv::Op::OpLogicalNot, fn.load(b_t, v_act)),
                                               emit_cf_condition(fn, w1, top));
                        fn.store(v_act, nact);
                        uint32_t l_then = m.fresh(), l_else = pop ? m.fresh() : 0u, l_merge = m.fresh();
                        fn.if_cond(nact, l_merge, l_then, pop ? l_else : l_merge);
                        fn.label(l_then);
                        jumps.push_back({w0, pop, l_else, l_merge});
                    }
                    break;
                case 0x0E: act_known_true = false; clear_cube_tags(); emit_pops(fn, pop); break;
                case 0x13: clear_cube_tags(); fn.res(m.t_void(), spv::Op::OpFunctionCall, get_fn_fetch_attrs()); break;
                case 0x14: break;
                default: break;
                }
            }
            if (end) break;
        }
    }

    void emit_dispatch(FnBuilder &fn) {
        uint32_t i32 = m.t_i32(), u32 = m.t_u32(), b_t = m.t_bool();
        uint32_t v_pc = fn.local_var(i32, m.c_i32(0));
        uint32_t v_calls = fn.local_var(i32, m.c_i32(0));
        uint32_t v_depth = fn.local_var(i32, m.c_i32(0));
        uint32_t v_lp = fn.local_var(i32, m.c_i32(0));
        uint32_t v_steps = fn.local_var(u32, m.c_u32(0u));
        uint32_t t_a64_v4i = m.t_arr(m.t_v4i(), 64);
        uint32_t t_a64_v3i = m.t_arr(m.t_v3i(), 64);
        uint32_t v_ret = fn.local_var(t_a64_v4i);
        uint32_t v_loopState = fn.local_var(t_a64_v4i);
        uint32_t v_loopSave = fn.local_var(t_a64_v3i);

        std::set<unsigned> todo{0}, visited;
        while (!todo.empty()) {
            unsigned pc = *todo.begin();
            todo.erase(todo.begin());
            if (!visited.insert(pc).second || pc >= snap.code.size() / 8) continue;
            uint32_t lo = word(pc * 2), hi = word(pc * 2 + 1);
            bool alu = (hi & (1u << 29)) != 0, end = !alu && ((hi & (1u << 21)) != 0);
            unsigned op = (hi >> 23) & 127u;
            if (!end && (alu || op != 0x14)) todo.insert(pc + 1);
            if (!alu && !((hi >> 28) & 1)) {
                if ((op >= 4 && op <= 0x12 && op != 5 && op != 0x0E)) todo.insert(lo);
            }
        }

        uint32_t l_hdr = m.fresh(), l_body = m.fresh(), l_cont = m.fresh(), l_merge = m.fresh();
        fn.branch(l_hdr);
        fn.label(l_hdr);
        uint32_t cond_loop = fn.res(b_t, spv::Op::OpLogicalAnd,
                                    fn.res(b_t, spv::Op::OpSGreaterThanEqual, fn.load(i32, v_pc), m.c_i32(0)),
                                    fn.res(b_t, spv::Op::OpULessThan, fn.load(u32, v_steps), m.c_u32(1048576u)));
        fn.loop_merge(l_merge, l_cont);
        fn.branch_cond(cond_loop, l_body, l_merge);

        fn.label(l_body);
        uint32_t l_sw_def = m.fresh(), l_sw_merge = m.fresh();
        std::vector<std::pair<unsigned, uint32_t>> cases;
        for (unsigned pc : visited) cases.emplace_back(pc, m.fresh());
        std::vector<uint32_t> sw_ops{fn.load(i32, v_pc), l_sw_def};
        for (auto [pc, lbl] : cases) { sw_ops.push_back(pc); sw_ops.push_back(lbl); }
        fn.sel_merge(l_sw_merge);
        SpvBuilder::emit_vec(fn.body, spv::Op::OpSwitch, sw_ops);
        fn.terminated = true;

        auto push_stk = [&]() {
            uint32_t cur = fn.load(i32, v_sp);
            uint32_t l_bad = m.fresh(), l_ok = m.fresh();
            fn.if_cond(fn.res(b_t, spv::Op::OpSGreaterThanEqual, cur, m.c_i32(256)), l_ok, l_bad, l_ok);
            fn.label(l_bad); fn.store(v_pc, m.c_i32(-1)); fn.branch(l_sw_merge);
            fn.label(l_ok);
            fn.store(fn.ac(m.t_ptr(spv::StorageClass::Private, b_t), v_stk, cur), fn.load(b_t, v_act));
            fn.store(v_sp, fn.res(i32, spv::Op::OpIAdd, cur, m.c_i32(1)));
        };

        auto loop_branch = [&](bool stop) {
            uint32_t lp = fn.load(i32, v_lp);
            uint32_t l_bad = m.fresh(), l_ok = m.fresh();
            fn.if_cond(fn.res(b_t, spv::Op::OpIEqual, lp, m.c_i32(0)), l_ok, l_bad, l_ok);
            fn.label(l_bad); fn.store(v_pc, m.c_i32(-1)); fn.branch(l_sw_merge);
            fn.label(l_ok);
            uint32_t lm1 = fn.res(i32, spv::Op::OpISub, lp, m.c_i32(1));
            fn.store(v_sp, fn.load(i32, fn.ac(m.t_ptr(spv::StorageClass::Function, i32), v_loopSave, lm1, m.c_u32(1u))));
            fn.store(v_act, m.c_bool(true));
            fn.store(v_pc, fn.load(i32, fn.ac(m.t_ptr(spv::StorageClass::Function, i32), v_loopState, lm1, m.c_u32(0u))));
            if (stop) fn.store(fn.ac(m.t_ptr(spv::StorageClass::Function, i32), v_loopState, lm1, m.c_u32(1u)), m.c_i32(1));
        };

        for (auto [pc, c_lbl] : cases) {
            fn.label(c_lbl);
            uint32_t lo = word(pc * 2), hi = word(pc * 2 + 1);
            bool alu = (hi & (1u << 29)) != 0, end = !alu && ((hi & (1u << 21)) != 0);
            unsigned op = (hi >> 23) & 127u, pop = hi & 7u, cf_const = (hi >> 3) & 31u;
            int next = end ? -1 : int(pc + 1);
            fn.store(v_pc, m.c_i32(next));

            if (alu) {
                unsigned a = (hi >> 26) & 15u;
                if (a == 9) push_stk();
                uint32_t was_act = (a == 13 || a == 14) ? fn.load(b_t, v_act) : 0u;
                bool disp_act_known = false;
        clear_cube_tags();
        cube_dirs.clear();
                emit_alu_clause(fn, lo, hi, disp_act_known);
                if (a == 10 || a == 11) emit_pops(fn, a - 9u, v_pc, l_sw_merge);
                if (a == 15) {
                    uint32_t spv = fn.load(i32, v_sp);
                    uint32_t l_bad = m.fresh(), l_ok = m.fresh();
                    fn.if_cond(fn.res(b_t, spv::Op::OpIEqual, spv, m.c_i32(0)), l_ok, l_bad, l_ok);
                    fn.label(l_bad); fn.store(v_pc, m.c_i32(-1)); fn.branch(l_sw_merge);
                    fn.label(l_ok);
                    uint32_t top = fn.load(b_t, fn.ac(m.t_ptr(spv::StorageClass::Private, b_t), v_stk, fn.res(i32, spv::Op::OpISub, spv, m.c_i32(1))));
                    fn.store(v_act, fn.res(b_t, spv::Op::OpLogicalAnd, top, fn.res(b_t, spv::Op::OpLogicalNot, fn.load(b_t, v_act))));
                }
                if (a == 13 || a == 14) {
                    uint32_t cond = fn.res(b_t, spv::Op::OpLogicalAnd, was_act, fn.res(b_t, spv::Op::OpLogicalNot, fn.load(b_t, v_act)));
                    uint32_t l_lb = m.fresh(), l_lbd = m.fresh();
                    fn.if_cond(cond, l_lbd, l_lb, l_lbd);
                    fn.label(l_lb);
                    loop_branch(a == 14);
                    fn.branch(l_lbd);
                    fn.label(l_lbd);
                }
            } else if (op >= 0x20) {
                if (op == 0x27 || op == 0x28) {
                    uint32_t l_in = m.fresh(), l_out = m.fresh();
                    fn.if_cond(emit_cf_mask(fn, hi), l_out, l_in, l_out);
                    fn.label(l_in);
                    emit_export_values(fn, lo, hi);
                    fn.branch(l_out);
                    fn.label(l_out);
                } else if (op <= 0x26) {
                    emit_memory_export(fn, op, lo, hi);
                }
            } else {
                uint32_t count = (((hi >> 10) & 7u) | ((hi >> 16) & 8u)) + 1u;
                switch (op) {
                case 0: break;
                case 1: {
                    bool mask = snap.register_draw && !snap.is_vertex && (hi & ((1u << 30) | (1u << 22)));
                    uint32_t saved = 0;
                    if (mask) {
                        saved = fn.load(b_t, v_act);
                        fn.store(v_act, emit_cf_condition(fn, hi));
                    }
                    emit_tex_clause(fn, lo, count, false);
                    if (mask) fn.store(v_act, saved);
                    break;
                }
                case 2: case 3: emit_tex_clause(fn, lo, count, false, true); break;
                case 4: case 6: case 7: {
                    uint32_t cond = emit_cf_condition(fn, hi);
                    uint32_t left = m.c_i32(-1), step = m.c_i32(0), cfg = 0;
                    if (op != 6) {
                        uint32_t lvec = fn.hoisted_loops_addr
                            ? fn.res(m.t_v4u(), spv::Op::OpFunctionCall, get_fn_read_loop_from(), fn.hoisted_loops_addr, m.c_u32(cf_const / 4u))
                            : fn.res(m.t_v4u(), spv::Op::OpFunctionCall, get_fn_read_loop(), m.c_u32(cf_const / 4u));
                        cfg = fn.res(u32, spv::Op::OpCompositeExtract, lvec, cf_const % 4u);
                        left = fn.res(i32, spv::Op::OpBitcast, fn.res(u32, spv::Op::OpBitwiseAnd, cfg, m.c_u32(4095u)));
                        if (op != 7) step = fn.res(i32, spv::Op::OpShiftRightArithmetic, fn.res(i32, spv::Op::OpBitcast, cfg), m.c_i32(24));
                    }
                    uint32_t skip = fn.res(b_t, spv::Op::OpLogicalOr,
                                           fn.res(b_t, spv::Op::OpIEqual, left, m.c_i32(0)),
                                           fn.res(b_t, spv::Op::OpLogicalNot, cond));
                    uint32_t l_s = m.fresh(), l_e = m.fresh(), l_d = m.fresh();
                    fn.if_cond(skip, l_d, l_s, l_e);
                    fn.label(l_s);
                    emit_pops(fn, pop, v_pc, l_sw_merge);
                    fn.store(v_pc, m.c_i32(int32_t(lo)));
                    fn.branch(l_d);
                    fn.label(l_e);
                    uint32_t lpv = fn.load(i32, v_lp), spv = fn.load(i32, v_sp);
                    uint32_t ov = fn.res(b_t, spv::Op::OpLogicalOr,
                                         fn.res(b_t, spv::Op::OpSGreaterThanEqual, lpv, m.c_i32(64)),
                                         fn.res(b_t, spv::Op::OpSGreaterThanEqual, spv, m.c_i32(256)));
                    uint32_t l_bad = m.fresh(), l_ok = m.fresh();
                    fn.if_cond(ov, l_ok, l_bad, l_ok);
                    fn.label(l_bad); fn.store(v_pc, m.c_i32(-1)); fn.branch(l_sw_merge);
                    fn.label(l_ok);
                    uint32_t actv = fn.load(b_t, v_act);
                    fn.store(fn.ac(m.t_ptr(spv::StorageClass::Private, b_t), v_stk, spv), actv);
                    fn.store(v_sp, fn.res(i32, spv::Op::OpIAdd, spv, m.c_i32(1)));
                    fn.store(fn.ac(m.t_ptr(spv::StorageClass::Function, m.t_v4i()), v_loopState, lpv),
                             fn.res(m.t_v4i(), spv::Op::OpCompositeConstruct, m.c_i32(int32_t(lo - 1)), left, step, m.c_i32(0)));
                    fn.store(fn.ac(m.t_ptr(spv::StorageClass::Function, m.t_v3i()), v_loopSave, lpv),
                             fn.res(m.t_v3i(), spv::Op::OpCompositeConstruct, fn.load(i32, v_aL),
                                    fn.res(i32, spv::Op::OpIAdd, spv, m.c_i32(1)),
                                    fn.res(i32, spv::Op::OpSelect, actv, m.c_i32(1), m.c_i32(0))));
                    fn.store(v_lp, fn.res(i32, spv::Op::OpIAdd, lpv, m.c_i32(1)));
                    if (op == 4) {
                        uint32_t na = fn.res(i32, spv::Op::OpBitcast, fn.res(u32, spv::Op::OpBitwiseAnd,
                                             fn.res(u32, spv::Op::OpShiftRightLogical, cfg, m.c_u32(12u)), m.c_u32(4095u)));
                        fn.store(v_aL, na);
                    }
                    fn.branch(l_d);
                    fn.label(l_d);
                    break;
                }
                case 5: {
                    uint32_t lpv = fn.load(i32, v_lp);
                    uint32_t lm1 = fn.res(i32, spv::Op::OpISub, lpv, m.c_i32(1));
                    uint32_t bad_lp = fn.res(b_t, spv::Op::OpIEqual, lpv, m.c_i32(0));
                    uint32_t l_chk = m.fresh(), l_bad = m.fresh(), l_ok = m.fresh();
                    fn.if_cond(bad_lp, l_ok, l_bad, l_chk);
                    fn.label(l_chk);
                    uint32_t match = fn.res(b_t, spv::Op::OpINotEqual,
                                            fn.load(i32, fn.ac(m.t_ptr(spv::StorageClass::Function, i32), v_loopState, lm1, m.c_u32(0u))),
                                            m.c_i32(int32_t(pc)));
                    fn.branch_cond(match, l_bad, l_ok);
                    fn.label(l_bad); fn.store(v_pc, m.c_i32(-1)); fn.branch(l_sw_merge);
                    fn.label(l_ok);
                    fn.store(v_sp, fn.load(i32, fn.ac(m.t_ptr(spv::StorageClass::Function, i32), v_loopSave, lm1, m.c_u32(1u))));
                    uint32_t go = emit_cf_condition(fn, hi);
                    fn.store(v_act, m.c_bool(true));
                    uint32_t lcnt = fn.load(i32, fn.ac(m.t_ptr(spv::StorageClass::Function, i32), v_loopState, lm1, m.c_u32(1u)));
                    uint32_t keep = fn.res(b_t, spv::Op::OpLogicalAnd, go, fn.res(b_t, spv::Op::OpINotEqual, lcnt, m.c_i32(1)));
                    uint32_t l_k = m.fresh(), l_ex = m.fresh(), l_ed = m.fresh();
                    fn.if_cond(keep, l_ed, l_k, l_ex);
                    fn.label(l_k);
                    {
                        uint32_t pos_c = fn.res(b_t, spv::Op::OpSGreaterThan, lcnt, m.c_i32(0));
                        fn.store(fn.ac(m.t_ptr(spv::StorageClass::Function, i32), v_loopState, lm1, m.c_u32(1u)),
                                 fn.res(i32, spv::Op::OpSelect, pos_c, fn.res(i32, spv::Op::OpISub, lcnt, m.c_i32(1)), lcnt));
                        uint32_t step = fn.load(i32, fn.ac(m.t_ptr(spv::StorageClass::Function, i32), v_loopState, lm1, m.c_u32(2u)));
                        fn.store(v_aL, fn.res(i32, spv::Op::OpIAdd, fn.load(i32, v_aL), step));
                        fn.store(v_pc, m.c_i32(int32_t(lo)));
                        fn.branch(l_ed);
                    }
                    fn.label(l_ex);
                    {
                        fn.store(v_lp, lm1);
                        fn.store(v_sp, fn.res(i32, spv::Op::OpISub, fn.load(i32, v_sp), m.c_i32(1)));
                        fn.store(v_aL, fn.load(i32, fn.ac(m.t_ptr(spv::StorageClass::Function, i32), v_loopSave, lm1, m.c_u32(0u))));
                        uint32_t sa = fn.load(i32, fn.ac(m.t_ptr(spv::StorageClass::Function, i32), v_loopSave, lm1, m.c_u32(2u)));
                        fn.store(v_act, fn.res(b_t, spv::Op::OpINotEqual, sa, m.c_i32(0)));
                        fn.branch(l_ed);
                    }
                    fn.label(l_ed);
                    break;
                }
                case 8: case 9: {
                    uint32_t cond = emit_cf_condition(fn, hi);
                    uint32_t l_go = m.fresh(), l_done = m.fresh();
                    fn.if_cond(cond, l_done, l_go, l_done);
                    fn.label(l_go);
                    uint32_t lh = m.fresh(), l_c = m.fresh(), lm = m.fresh();
                    fn.branch(lh);
                    fn.label(lh);
                    uint32_t lpv = fn.load(i32, v_lp);
                    uint32_t l_chk = m.fresh(), l_unw = m.fresh();
                    uint32_t cond_lp = fn.res(b_t, spv::Op::OpSGreaterThan, lpv, m.c_i32(0));
                    fn.loop_merge(lm, l_c);
                    fn.branch_cond(cond_lp, l_chk, lm);
                    fn.label(l_chk);
                    uint32_t lm1 = fn.res(i32, spv::Op::OpISub, lpv, m.c_i32(1));
                    uint32_t ne = fn.res(b_t, spv::Op::OpINotEqual,
                                         fn.load(i32, fn.ac(m.t_ptr(spv::StorageClass::Function, i32), v_loopState, lm1, m.c_u32(0u))),
                                         m.c_i32(int32_t(lo)));
                    fn.branch_cond(ne, l_unw, lm);
                    fn.label(l_unw);
                    fn.store(v_lp, lm1);
                    fn.store(v_aL, fn.load(i32, fn.ac(m.t_ptr(spv::StorageClass::Function, i32), v_loopSave, lm1, m.c_u32(0u))));
                    fn.branch(l_c);
                    fn.label(l_c);
                    fn.branch(lh);
                    fn.label(lm);
                    loop_branch(op == 9);
                    fn.branch(l_done);
                    fn.label(l_done);
                    break;
                }
                case 0x0A: case 0x0F: {
                    if (op == 0x0F) emit_pops(fn, pop, v_pc, l_sw_merge);
                    uint32_t cond = emit_cf_condition(fn, hi);
                    uint32_t l_t = m.fresh(), l_d = m.fresh();
                    fn.if_cond(fn.res(b_t, spv::Op::OpLogicalNot, cond), l_d, l_t, l_d);
                    fn.label(l_t);
                    if (op == 0x0A) emit_pops(fn, pop, v_pc, l_sw_merge);
                    fn.store(v_pc, m.c_i32(int32_t(lo)));
                    fn.branch(l_d);
                    fn.label(l_d);
                    break;
                }
                case 0x0B: case 0x10: {
                    if (op == 0x10) emit_pops(fn, pop, v_pc, l_sw_merge);
                    uint32_t cond = emit_cf_condition(fn, hi);
                    uint32_t l_t = m.fresh(), l_f = m.fresh(), l_d = m.fresh();
                    fn.if_cond(cond, l_d, l_t, l_f);
                    fn.label(l_t); push_stk(); fn.branch(l_d);
                    fn.label(l_f); if (op == 0x0B) emit_pops(fn, pop, v_pc, l_sw_merge); fn.store(v_pc, m.c_i32(int32_t(lo))); fn.branch(l_d);
                    fn.label(l_d);
                    break;
                }
                case 0x0C: case 0x11: {
                    if (op == 0x11) emit_pops(fn, pop, v_pc, l_sw_merge);
                    uint32_t cond = emit_cf_condition(fn, hi);
                    push_stk();
                    uint32_t nact = fn.res(b_t, spv::Op::OpLogicalAnd, fn.load(b_t, v_act), fn.res(b_t, spv::Op::OpLogicalNot, cond));
                    fn.store(v_act, nact);
                    uint32_t l_t = m.fresh(), l_d = m.fresh();
                    fn.if_cond(fn.res(b_t, spv::Op::OpLogicalNot, nact), l_d, l_t, l_d);
                    fn.label(l_t); fn.store(v_pc, m.c_i32(int32_t(lo))); fn.branch(l_d);
                    fn.label(l_d);
                    break;
                }
                case 0x0D: {
                    uint32_t spv = fn.load(i32, v_sp);
                    uint32_t l_bad = m.fresh(), l_ok = m.fresh();
                    fn.if_cond(fn.res(b_t, spv::Op::OpIEqual, spv, m.c_i32(0)), l_ok, l_bad, l_ok);
                    fn.label(l_bad); fn.store(v_pc, m.c_i32(-1)); fn.branch(l_sw_merge);
                    fn.label(l_ok);
                    uint32_t top = fn.load(b_t, fn.ac(m.t_ptr(spv::StorageClass::Private, b_t), v_stk, fn.res(i32, spv::Op::OpISub, spv, m.c_i32(1))));
                    uint32_t nact = fn.res(b_t, spv::Op::OpLogicalAnd, fn.res(b_t, spv::Op::OpLogicalNot, fn.load(b_t, v_act)),
                                           emit_cf_condition(fn, hi, top));
                    fn.store(v_act, nact);
                    uint32_t l_t = m.fresh(), l_d = m.fresh();
                    fn.if_cond(fn.res(b_t, spv::Op::OpLogicalNot, nact), l_d, l_t, l_d);
                    fn.label(l_t); emit_pops(fn, pop, v_pc, l_sw_merge); fn.store(v_pc, m.c_i32(int32_t(lo))); fn.branch(l_d);
                    fn.label(l_d);
                    break;
                }
                case 0x0E: {
                    emit_pops(fn, pop, v_pc, l_sw_merge);
                    uint32_t cond = emit_cf_condition(fn, hi);
                    fn.store(v_act, cond);
                    break;
                }
                case 0x12: {
                    unsigned inc = (hi >> 13) & 63u;
                    uint32_t cond = emit_cf_condition(fn, hi);
                    uint32_t dep = fn.load(i32, v_depth);
                    uint32_t ok = fn.res(b_t, spv::Op::OpLogicalAnd, cond,
                                         fn.res(b_t, spv::Op::OpSLessThanEqual, fn.res(i32, spv::Op::OpIAdd, dep, m.c_i32(int32_t(inc))), m.c_i32(32)));
                    uint32_t l_c = m.fresh(), l_d = m.fresh();
                    fn.if_cond(ok, l_d, l_c, l_d);
                    fn.label(l_c);
                    uint32_t calls = fn.load(i32, v_calls);
                    uint32_t l_bad = m.fresh(), l_ok = m.fresh();
                    fn.if_cond(fn.res(b_t, spv::Op::OpSGreaterThanEqual, calls, m.c_i32(64)), l_ok, l_bad, l_ok);
                    fn.label(l_bad); fn.store(v_pc, m.c_i32(-1)); fn.branch(l_sw_merge);
                    fn.label(l_ok);
                    fn.store(fn.ac(m.t_ptr(spv::StorageClass::Function, m.t_v4i()), v_ret, calls),
                             fn.res(m.t_v4i(), spv::Op::OpCompositeConstruct, m.c_i32(next), dep, fn.load(i32, v_sp), fn.load(i32, v_lp)));
                    fn.store(v_calls, fn.res(i32, spv::Op::OpIAdd, calls, m.c_i32(1)));
                    fn.store(v_depth, fn.res(i32, spv::Op::OpIAdd, dep, m.c_i32(int32_t(inc))));
                    fn.store(v_pc, m.c_i32(int32_t(lo)));
                    fn.branch(l_d);
                    fn.label(l_d);
                    break;
                }
                case 0x13: {
                    uint32_t cond = emit_cf_condition(fn, hi);
                    uint32_t l_f = m.fresh(), l_d = m.fresh();
                    fn.if_cond(cond, l_d, l_f, l_d);
                    fn.label(l_f);
                    fn.res(m.t_void(), spv::Op::OpFunctionCall, get_fn_fetch_attrs());
                    fn.branch(l_d);
                    fn.label(l_d);
                    break;
                }
                case 0x14: {
                    uint32_t calls = fn.load(i32, v_calls);
                    uint32_t l_bad = m.fresh(), l_ok = m.fresh();
                    fn.if_cond(fn.res(b_t, spv::Op::OpIEqual, calls, m.c_i32(0)), l_ok, l_bad, l_ok);
                    fn.label(l_bad); fn.store(v_pc, m.c_i32(-1)); fn.branch(l_sw_merge);
                    fn.label(l_ok);
                    uint32_t cm1 = fn.res(i32, spv::Op::OpISub, calls, m.c_i32(1));
                    fn.store(v_calls, cm1);
                    uint32_t r = fn.load(m.t_v4i(), fn.ac(m.t_ptr(spv::StorageClass::Function, m.t_v4i()), v_ret, cm1));
                    fn.store(v_pc, fn.res(i32, spv::Op::OpCompositeExtract, r, 0u));
                    fn.store(v_depth, fn.res(i32, spv::Op::OpCompositeExtract, r, 1u));
                    fn.store(v_sp, fn.res(i32, spv::Op::OpCompositeExtract, r, 2u));
                    uint32_t target_lp = fn.res(i32, spv::Op::OpCompositeExtract, r, 3u);
                    uint32_t lh2 = m.fresh(), lb2 = m.fresh(), lc2 = m.fresh(), lm2 = m.fresh();
                    fn.branch(lh2);
                    fn.label(lh2);
                    uint32_t lpv = fn.load(i32, v_lp);
                    uint32_t cond_lp = fn.res(b_t, spv::Op::OpSGreaterThan, lpv, target_lp);
                    fn.loop_merge(lm2, lc2);
                    fn.branch_cond(cond_lp, lb2, lm2);
                    fn.label(lb2);
                    uint32_t lm1 = fn.res(i32, spv::Op::OpISub, lpv, m.c_i32(1));
                    fn.store(v_lp, lm1);
                    fn.store(v_aL, fn.load(i32, fn.ac(m.t_ptr(spv::StorageClass::Function, i32), v_loopSave, lm1, m.c_u32(0u))));
                    fn.branch(lc2);
                    fn.label(lc2);
                    fn.branch(lh2);
                    fn.label(lm2);
                    fn.store(v_act, m.c_bool(true));
                    break;
                }
                case 0x18: {
                    uint32_t cond = emit_cf_condition(fn, hi);
                    uint32_t l_k = m.fresh(), l_d = m.fresh();
                    fn.if_cond(cond, l_d, l_k, l_d);
                    fn.label(l_k);
                    if (use_demote) { enable_demote(); fn.demote(); }
                    else fn.store(v_killed, m.c_bool(true));
                    fn.branch(l_d);
                    fn.label(l_d);
                    break;
                }
                case 0x15: case 0x16: case 0x17: emit_emit_vertex(fn, op); break;
                default: break;
                }
            }
            if (!fn.terminated) fn.branch(l_sw_merge);
        }
        fn.label(l_sw_def);
        fn.store(v_pc, m.c_i32(-1));
        fn.branch(l_sw_merge);

        fn.label(l_sw_merge);
        fn.branch(l_cont);
        fn.label(l_cont);
        fn.store(v_steps, fn.res(u32, spv::Op::OpIAdd, fn.load(u32, v_steps), m.c_u32(1u)));
        fn.branch(l_hdr);
        fn.label(l_merge);
    }

    void init_globals(FnBuilder &fn) {
        fn.store(v_PV, m.c_v4f_zero());
        fn.store(v_PS, m.c_f32(0.0f));
        for (uint32_t index : v_cube_indices) if (index) fn.store(index, m.c_f32(0.0f));
        if (v_gradH) fn.store(v_gradH, m.c_v4f_zero());
        if (v_gradV) fn.store(v_gradV, m.c_v4f_zero());
        if (v_AR) fn.store(v_AR, m.c_v4i_zero());
        if (v_aL) fn.store(v_aL, m.c_i32(0));
        if (v_act) fn.store(v_act, m.c_bool(true));
        if (v_pred) fn.store(v_pred, m.c_bool(false));
        if (v_sp) fn.store(v_sp, m.c_i32(0));
        if (v_loop_steps) fn.store(v_loop_steps, m.c_u32(0u));
        if (v_killed) fn.store(v_killed, m.c_bool(false));
        if (v_emitted) fn.store(v_emitted, m.c_u32(0u));
        for (auto var : v_clip_export)
            if (var) fn.store(var, m.c_comp(m.t_v4f(), {m.c_f32(1),m.c_f32(1),m.c_f32(1),m.c_f32(1)}));
        if (v_point_extent) fn.store(v_point_extent, m.c_f32(0));
        if (v_exported_pos) fn.store(v_exported_pos, m.c_v4f_zero());
        if (v_cur_vert_idx) fn.store(v_cur_vert_idx, m.c_i32(0));
        for (uint32_t p = 0; p < 32; ++p) {
            if (v_param[p]) fn.store(v_param[p], m.c_v4f_zero());
        }
        for (uint32_t c = 0; c < 8; ++c) {
            if (v_color[c]) fn.store(v_color[c], m.c_v4f_zero());
        }
    }

    void clear_working_regs(FnBuilder &fn, uint64_t skip_lo64 = 0) {
        if (!uses_relative_R) {
            for (uint32_t r = 0; r < 128u; ++r) {
                if (!v_R_elem[r]) continue;
                if (r < 64u && (skip_lo64 & (1ull << r))) continue;
                fn.store(v_R_elem[r], m.c_v4f_zero());
            }
            return;
        }
        uint32_t v_i = fn.local_var(m.t_i32(), m.c_i32(0));
        uint32_t lh = m.fresh(), lb = m.fresh(), lc = m.fresh(), lm = m.fresh();
        fn.branch(lh);
        fn.label(lh);
        uint32_t iv = fn.load(m.t_i32(), v_i);
        uint32_t cond_clr = fn.res(m.t_bool(), spv::Op::OpSLessThan, iv, m.c_i32(int32_t(working_regs)));
        fn.loop_merge(lm, lc);
        fn.branch_cond(cond_clr, lb, lm);
        fn.label(lb);
        fn.store(fn.ac(m.t_ptr(spv::StorageClass::Private, m.t_v4f()), v_R, iv), m.c_v4f_zero());
        fn.branch(lc);
        fn.label(lc);
        fn.store(v_i, fn.res(m.t_i32(), spv::Op::OpIAdd, iv, m.c_i32(1)));
        fn.branch(lh);
        fn.label(lm);
    }

    void emit_vertex_body(FnBuilder &fn, uint32_t vert_idx, bool in_run_vertex) {
        for (uint32_t index : v_cube_indices) if (index) fn.store(index, m.c_f32(0.0f));
        fn.store(v_cur_vert_idx, vert_idx);
        const bool write_r0 = snap.vertex_id && (uses_relative_R || (r_used_mask[0] & 1ull));
        clear_working_regs(fn, write_r0 ? 1ull : 0ull);
        if (write_r0) {
            uint32_t id = fn.res(m.t_u32(), spv::Op::OpBitcast, fn.load(m.t_i32(), v_gl_InstanceIndex));
            auto step_div = [&](uint32_t step_rate) {
                uint32_t zero = fn.res(m.t_bool(), spv::Op::OpIEqual, step_rate, m.c_u32(0u));
                uint32_t safe = fn.res(m.t_u32(), spv::Op::OpSelect, zero, m.c_u32(1u), step_rate);
                return fn.res(m.t_u32(), spv::Op::OpSelect, zero, m.c_u32(0u), fn.res(m.t_u32(), spv::Op::OpUDiv, id, safe));
            };
            uint32_t d0 = ((r0_read_ch_mask & 2u) != 0u && fn.hoisted_sr0) ? step_div(fn.hoisted_sr0) : m.c_u32(0u);
            uint32_t d1 = ((r0_read_ch_mask & 4u) != 0u && fn.hoisted_sr1) ? step_div(fn.hoisted_sr1) : m.c_u32(0u);
            uint32_t r0u = fn.res(m.t_v4u(), spv::Op::OpCompositeConstruct,
                                  fn.res(m.t_u32(), spv::Op::OpBitcast, vert_idx), d0, d1, id);
            fn.store(reg_vec_ptr(fn, 0u), fn.res(m.t_v4f(), spv::Op::OpBitcast, r0u));
        }
        if (snap.ring_stage == RingStage::Copy) {
            uint32_t off = fn.res(m.t_u32(), spv::Op::OpIMul, fn.res(m.t_u32(), spv::Op::OpBitcast, vert_idx), m.c_u32(snap.copy_stride));
            fn.store(reg_ch_ptr(fn, 0u, 0u), fn.res(m.t_f32(), spv::Op::OpBitcast, off));
        }
        if (in_run_vertex && snap.rectangle) {
            if (v_AR) fn.store(v_AR, m.c_v4i_zero());
            if (v_sp) fn.store(v_sp, m.c_i32(0));
            if (v_loop_steps) fn.store(v_loop_steps, m.c_u32(0u));
            if (v_aL) fn.store(v_aL, m.c_i32(0));
            if (v_act) fn.store(v_act, m.c_bool(true));
            if (v_pred) fn.store(v_pred, m.c_bool(false));
            fn.store(v_PV, m.c_v4f_zero());
            fn.store(v_PS, m.c_f32(0.0f));
        }
        emit_cf_body(fn);
    }

    uint32_t emit_run_vertex() {
        std::vector<uint32_t> ptypes{m.t_i32()};
        FnBuilder fn(m, m.t_void(), ptypes, "run_vertex");
        uint32_t rvf = fn.fn_id;
        emit_hoist_stage_data(fn, true);
        emit_vertex_body(fn, fn.params[0], true);
        fn.ret();
        fn.finish(ptypes);
        return rvf;
    }

    void fetched_rectangle(FnBuilder &fn, uint32_t run, uint32_t base, uint32_t corner) {
        using enum spv::Op;
        const auto f = m.t_f32(), v = m.t_v4f(), b = m.t_bool();
        auto position = [&](unsigned n) {
            fn.res(m.t_void(), OpFunctionCall, run, fn.res(m.t_i32(), OpIAdd, base, m.c_i32(n)));
            return fn.load(v, v_exported_pos);
        };
        auto lane = [&](uint32_t p, unsigned k) { return fn.res(f, OpCompositeExtract, p, k); };
        const auto p = position(0), q = position(1), r = position(2);
        const auto w = lane(p,3);
        std::array<uint32_t,2> xy{}, u{}, delta{};
        for (unsigned k = 0; k < 2; ++k) {
            auto a = fn.res(f, OpFDiv, lane(p,k), w);
            auto other = fn.res(f, OpFDiv, lane(q,k), lane(q,3));
            auto c = fn.res(f, OpFDiv, lane(r,k), lane(r,3));
            u[k] = fn.res(f, OpFSub, other, a);
            delta[k] = fn.res(f, OpFSub, c, a);
            auto edge = fn.res(f, OpSelect, fn.res(b, OpFOrdEqual, a, c), other, c);
            auto keep = fn.res(b, OpIEqual, corner, m.c_i32(k ? 1 : 3));
            xy[k] = fn.res(f, OpSelect, keep, lane(p,k), fn.res(f, OpFMul, edge, w));
        }
        auto det = fn.res(f, OpFSub, fn.res(f, OpFMul, u[0], delta[1]), fn.res(f, OpFMul, u[1], delta[0]));
        m.decorate(det, spv::Decoration::NoContraction);
        auto pos = fn.res(v, OpCompositeConstruct, xy[0], xy[1], lane(p,2), w);
        fn.store(v_exported_pos, fn.res(v, OpSelect, fn.res(b, OpFOrdEqual, det, m.c_f32(0)), p, pos));
    }

    std::vector<uint32_t> build() {
        prescan();
        setup_abi_and_globals();

        if (is_vs) {
            uint32_t run_v_fn = snap.rectangle ? emit_run_vertex() : 0u;
            FnBuilder main_fn(m, m.t_void(), {});
            main_fn.fn_id = m.main_fn_id;
            init_globals(main_fn);
            uint32_t vid = main_fn.load(m.t_i32(), v_gl_VertexIndex);
            uint32_t vp = 0, al = 0;
            if (snap.rectangle) {
                uint32_t base = main_fn.res(m.t_i32(), spv::Op::OpShiftRightArithmetic, vid, m.c_i32(2));
                uint32_t corner = main_fn.res(m.t_i32(), spv::Op::OpBitwiseAnd, vid, m.c_i32(3));
                uint32_t l_c3 = m.fresh(), l_nc3 = m.fresh(), l_d = m.fresh();
                const bool fetched = !vs_ref->attribute_semantics.empty();
                auto simple = fetched ? main_fn.res(m.t_bool(), spv::Op::OpIEqual, corner, m.c_i32(0))
                                      : main_fn.res(m.t_bool(), spv::Op::OpINotEqual, corner, m.c_i32(3));
                main_fn.if_cond(simple, l_d, l_nc3, l_c3);
                main_fn.label(l_nc3);
                main_fn.res(m.t_void(), spv::Op::OpFunctionCall, run_v_fn, main_fn.res(m.t_i32(), spv::Op::OpIAdd, base, corner));
                main_fn.branch(l_d);
                main_fn.label(l_c3);
                if (fetched) {
                    fetched_rectangle(main_fn, run_v_fn, base, corner);
                    main_fn.branch(l_d);
                } else {
                    main_fn.res(m.t_void(), spv::Op::OpFunctionCall, run_v_fn, base);
                    uint32_t pos = main_fn.local_var(m.t_v4f(), main_fn.load(m.t_v4f(), v_exported_pos));
                    std::array<uint32_t, 32> pv{};
                    for (const auto &v : vs_ref->varyings) pv[v.param] = main_fn.local_var(m.t_v4f(), main_fn.load(m.t_v4f(), v_param[v.param]));
                    main_fn.res(m.t_void(), spv::Op::OpFunctionCall, run_v_fn, main_fn.res(m.t_i32(), spv::Op::OpIAdd, base, m.c_i32(1)));
                    main_fn.store(pos, main_fn.res(m.t_v4f(), spv::Op::OpFSub, main_fn.load(m.t_v4f(), pos), main_fn.load(m.t_v4f(), v_exported_pos)));
                    for (const auto &v : vs_ref->varyings)
                        main_fn.store(pv[v.param], main_fn.res(m.t_v4f(), spv::Op::OpFSub, main_fn.load(m.t_v4f(), pv[v.param]), main_fn.load(m.t_v4f(), v_param[v.param])));
                    main_fn.res(m.t_void(), spv::Op::OpFunctionCall, run_v_fn, main_fn.res(m.t_i32(), spv::Op::OpIAdd, base, m.c_i32(2)));
                    main_fn.store(v_exported_pos, main_fn.res(m.t_v4f(), spv::Op::OpFAdd, main_fn.load(m.t_v4f(), v_exported_pos), main_fn.load(m.t_v4f(), pos)));
                    for (const auto &v : vs_ref->varyings)
                        main_fn.store(v_param[v.param], main_fn.res(m.t_v4f(), spv::Op::OpFAdd, main_fn.load(m.t_v4f(), v_param[v.param]), main_fn.load(m.t_v4f(), pv[v.param])));
                    main_fn.branch(l_d);
                }
                main_fn.label(l_d);
                uint32_t v_vp = main_fn.local_var(m.t_v4f(), m.c_comp(m.t_v4f(), {m.c_f32(1.0f), m.c_f32(1.0f), m.c_f32(0.0f), m.c_f32(0.0f)}));
                uint32_t v_al = snap.points ? main_fn.local_var(m.t_v4f(), m.c_comp(m.t_v4f(), {m.c_f32(7.0f), m.c_f32(0.0f), m.c_f32(0.0f), m.c_f32(0.0f)})) : 0u;
                uint32_t st_addr = load_push_uvec2(main_fn, 0u);
                uint32_t l_st = m.fresh(), l_sd = m.fresh();
                main_fn.if_cond(emit_has_bda(main_fn, st_addr), l_sd, l_st, l_sd);
                main_fn.label(l_st);
                uint32_t st_ptr = main_fn.res(ptr_psb_stage_data, spv::Op::OpBitcast, st_addr);
                main_fn.store(v_vp, main_fn.load_psb(m.t_v4f(), main_fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v4f()), st_ptr, m.c_i32(9)), 16));
                if (snap.points)
                    main_fn.store(v_al, main_fn.load_psb(m.t_v4f(), main_fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v4f()), st_ptr, m.c_i32(8)), 16));
                main_fn.branch(l_sd);
                main_fn.label(l_sd);
                vp = main_fn.load(m.t_v4f(), v_vp);
                if (snap.points) al = main_fn.load(m.t_v4f(), v_al);
            } else {
                emit_hoist_stage_data(main_fn, false);
                uint32_t vert_idx = snap.points
                    ? main_fn.res(m.t_i32(), spv::Op::OpShiftRightArithmetic, vid, m.c_i32(2))
                    : vid;
                emit_vertex_body(main_fn, vert_idx, false);
                vp = main_fn.hoisted_vp;
                if (snap.points || snap.native_points) al = main_fn.hoisted_al;
            }
            for (const auto &v : vs_ref->varyings) {
                main_fn.store(v_varying[v.param], main_fn.load(m.t_v4f(), v_param[v.param]));
            }

            uint32_t ep = main_fn.load(m.t_v4f(), v_exported_pos);
            if (clip_distances) emit_clip_distances(main_fn, ep);
            if (snap.clip_exports.cull) {
                const auto ptr = m.t_ptr(spv::StorageClass::Output, m.t_f32());
                unsigned dst = 0;
                for (unsigned lane = 0; lane < 8; ++lane) {
                    if (!(snap.clip_exports.cull & (1u << lane))) continue;
                    auto vec = main_fn.load(m.t_v4f(), v_clip_export[lane / 4]);
                    auto value = main_fn.res(m.t_f32(), spv::Op::OpCompositeExtract, vec, lane % 4);
                    main_fn.store(main_fn.ac(ptr, v_gl_PerVertex, m.c_i32(3), m.c_i32(dst++)), value);
                }
            }
            uint32_t epx = main_fn.res(m.t_f32(), spv::Op::OpCompositeExtract, ep, 0u);
            uint32_t epy = main_fn.res(m.t_f32(), spv::Op::OpCompositeExtract, ep, 1u);
            uint32_t epz = main_fn.res(m.t_f32(), spv::Op::OpCompositeExtract, ep, 2u);
            uint32_t epw = main_fn.res(m.t_f32(), spv::Op::OpCompositeExtract, ep, 3u);
            uint32_t vpx = main_fn.res(m.t_f32(), spv::Op::OpCompositeExtract, vp, 0u);
            uint32_t vpy = main_fn.res(m.t_f32(), spv::Op::OpCompositeExtract, vp, 1u);
            uint32_t vpz = main_fn.res(m.t_f32(), spv::Op::OpCompositeExtract, vp, 2u);
            uint32_t vpw = main_fn.res(m.t_f32(), spv::Op::OpCompositeExtract, vp, 3u);
            epx = main_fn.res(m.t_f32(), spv::Op::OpFAdd, main_fn.res(m.t_f32(), spv::Op::OpFMul, epx, vpx), main_fn.res(m.t_f32(), spv::Op::OpFMul, epw, vpz));
            epy = main_fn.res(m.t_f32(), spv::Op::OpFAdd, main_fn.res(m.t_f32(), spv::Op::OpFMul, epy, vpy), main_fn.res(m.t_f32(), spv::Op::OpFMul, epw, vpw));
            if (snap.points) {
                uint32_t c_arr = m.t_arr(m.t_v2f(), 4);
                uint32_t c_const = m.c_comp(c_arr, {
                    m.c_comp(m.t_v2f(), {m.c_f32(-1.0f), m.c_f32(-1.0f)}),
                    m.c_comp(m.t_v2f(), {m.c_f32(1.0f), m.c_f32(-1.0f)}),
                    m.c_comp(m.t_v2f(), {m.c_f32(1.0f), m.c_f32(1.0f)}),
                    m.c_comp(m.t_v2f(), {m.c_f32(-1.0f), m.c_f32(1.0f)}),
                });
                uint32_t v_c = main_fn.local_var(c_arr, c_const);
                uint32_t ci = main_fn.res(m.t_i32(), spv::Op::OpBitwiseAnd, vid, m.c_i32(3));
                uint32_t cv = main_fn.load(m.t_v2f(), main_fn.ac(m.t_ptr(spv::StorageClass::Function, m.t_v2f()), v_c, ci));
                uint32_t cx = main_fn.res(m.t_f32(), spv::Op::OpCompositeExtract, cv, 0u);
                uint32_t cy = main_fn.res(m.t_f32(), spv::Op::OpCompositeExtract, cv, 1u);
                uint32_t alzw_x = main_fn.res(m.t_f32(), spv::Op::OpCompositeExtract, al, 2u);
                uint32_t alzw_y = main_fn.res(m.t_f32(), spv::Op::OpCompositeExtract, al, 3u);
                if (v_point_extent) {
                    const auto f = m.t_f32();
                    auto lo = main_fn.res(f, spv::Op::OpCompositeExtract, al, 0u);
                    auto hi = main_fn.res(f, spv::Op::OpCompositeExtract, al, 1u);
                    auto size = main_fn.glsl(f, GLSLstd450FClamp, main_fn.load(f, v_point_extent), lo, hi);
                    alzw_x = main_fn.res(f, spv::Op::OpFMul, alzw_x, size);
                    alzw_y = main_fn.res(f, spv::Op::OpFMul, alzw_y, size);
                }
                epx = main_fn.res(m.t_f32(), spv::Op::OpFAdd, epx, main_fn.res(m.t_f32(), spv::Op::OpFMul, main_fn.res(m.t_f32(), spv::Op::OpFMul, cx, alzw_x), epw));
                epy = main_fn.res(m.t_f32(), spv::Op::OpFAdd, epy, main_fn.res(m.t_f32(), spv::Op::OpFMul, main_fn.res(m.t_f32(), spv::Op::OpFMul, cy, alzw_y), epw));
            }
            uint32_t z_remap = main_fn.res(m.t_f32(), spv::Op::OpFMul, main_fn.res(m.t_f32(), spv::Op::OpFAdd, epz, epw), m.c_f32(0.5f));
            epz = main_fn.res(m.t_f32(), spv::Op::OpSelect,
                              main_fn.res(m.t_bool(), spv::Op::OpINotEqual, c_spec_z_remap, m.c_u32(0u)), z_remap, epz);
            uint32_t z_cl = main_fn.glsl(m.t_f32(), GLSLstd450FClamp, epz, m.c_f32(0.0f), epw);
            uint32_t do_cl = main_fn.res(m.t_bool(), spv::Op::OpLogicalAnd,
                                         main_fn.res(m.t_bool(), spv::Op::OpINotEqual, c_spec_z_clamp, m.c_u32(0u)),
                                         main_fn.res(m.t_bool(), spv::Op::OpFOrdGreaterThan, epw, m.c_f32(0.0f)));
            epz = main_fn.res(m.t_f32(), spv::Op::OpSelect, do_cl, z_cl, epz);
            uint32_t final_pos = main_fn.res(m.t_v4f(), spv::Op::OpCompositeConstruct, epx, epy, epz, epw);
            main_fn.store(main_fn.ac(m.t_ptr(spv::StorageClass::Output, m.t_v4f()), v_gl_PerVertex, m.c_i32(0)), final_pos);
            const uint32_t point_size = snap.native_points
                ? main_fn.res(m.t_f32(), spv::Op::OpCompositeExtract, al, 2u) : m.c_f32(1.0f);
            main_fn.store(main_fn.ac(m.t_ptr(spv::StorageClass::Output, m.t_f32()), v_gl_PerVertex, m.c_i32(1)), point_size);
            main_fn.ret();
            main_fn.finish({});
        } else if (is_ps) {
            FnBuilder main_fn(m, m.t_void(), {});
            main_fn.fn_id = m.main_fn_id;
            init_globals(main_fn);
            emit_hoist_stage_data(main_fn, false);

            uint32_t input_count = std::min<uint32_t>(snap.regs[4], abi::kMaxAttributes);
            uint64_t ps_skip = (input_count < 64u) ? ((1ull << input_count) - 1ull) : ~0ull;
            if (ps_ref->caps.uses_frag_coord) ps_skip |= (1ull << ((snap.regs[2] >> 10) & 31u));
            clear_working_regs(main_fn, ps_skip);

            for (uint32_t n = 0; n < input_count; ++n) {
                uint32_t cntl = snap.regs[5 + n];
                uint32_t semantic = cntl & 0xFFu;
                uint32_t loc = UINT32_MAX;
                for (const auto &v : snap.vs_varyings) {
                    if (v.semantic == semantic) { loc = v.location; break; }
                }
                uint32_t rptr = reg_vec_ptr(main_fn, n);
                if (loc == UINT32_MAX) {
                    uint32_t mode = snap.register_draw ? ((cntl >> 8) & 3u) : 1u;
                    float d0 = (mode >= 2u) ? 1.0f : 0.0f;
                    float d3 = (mode == 1u || mode == 3u) ? 1.0f : 0.0f;
                    main_fn.store(rptr, m.c_comp(m.t_v4f(), {m.c_f32(d0), m.c_f32(d0), m.c_f32(d0), m.c_f32(d3)}));
                } else {
                    main_fn.store(rptr, main_fn.load(m.t_v4f(), v_in_loc.at(loc)));
                }
            }
            if (ps_ref->caps.uses_frag_coord) {
                uint32_t dst_r = (snap.regs[2] >> 10) & 31u;
                // Scaled render targets map gl_FragCoord back to guest pixels.
                uint32_t fc = main_fn.load(m.t_v4f(), v_gl_FragCoord);
                uint32_t scale = main_fn.res(m.t_v4f(), spv::Op::OpVectorShuffle, main_fn.hoisted_vp,
                                                m.c_comp(m.t_v4f(), {m.c_f32(1.0f), m.c_f32(1.0f), m.c_f32(1.0f), m.c_f32(1.0f)}), 0u, 1u, 4u, 4u);
                // GX2 supplies clip W, while FragCoord.w holds its reciprocal.
                const auto inv_w = main_fn.res(m.t_f32(), spv::Op::OpCompositeExtract, fc, 3u);
                const auto w = main_fn.res(m.t_f32(), spv::Op::OpFDiv, m.c_f32(1.f), inv_w);
                const auto scaled = main_fn.res(m.t_v4f(), spv::Op::OpFMul, fc, scale);
                main_fn.store(reg_vec_ptr(main_fn, dst_r), main_fn.res(m.t_v4f(), spv::Op::OpCompositeInsert, w, scaled, 3u));
            }
            if (ps_ref->caps.uses_front_face) {
                const uint32_t ff_chan = (snap.regs[3] >> 9) & 3u;
                const bool ff_all_bits = ((snap.regs[3] >> 11) & 1u) != 0u;
                const uint32_t ff_addr = (snap.regs[3] >> 12) & 31u;
                const uint32_t ff = main_fn.load(m.t_bool(), v_gl_FrontFacing);
                const uint32_t val = ff_all_bits
                    ? main_fn.res(m.t_f32(), spv::Op::OpBitcast,
                                  main_fn.res(m.t_u32(), spv::Op::OpSelect, ff, m.c_u32(1u), m.c_u32(0u)))
                    : main_fn.res(m.t_f32(), spv::Op::OpSelect, ff, m.c_f32(1.0f), m.c_f32(-1.0f));
                main_fn.store(reg_ch_ptr(main_fn, ff_addr, ff_chan), val);
            }
            if (uses_frag_depth) {
                uint32_t fcz = main_fn.load(m.t_f32(), main_fn.ac(m.t_ptr(spv::StorageClass::Input, m.t_f32()), v_gl_FragCoord, m.c_u32(2u)));
                main_fn.store(v_gl_FragDepth, fcz);
            }
            emit_cf_body(main_fn);
            for (uint32_t i = 0; fragment_clip && i < (clip_distances + 3) / 4; ++i) {
                uint32_t d = main_fn.load(m.t_v4f(), v_clip_varying[i]);
                uint32_t neg = main_fn.res(m.t_vec(m.t_bool(), 4), spv::Op::OpFOrdLessThan, d, m.c_comp(m.t_v4f(), {m.c_f32(0.0f), m.c_f32(0.0f), m.c_f32(0.0f), m.c_f32(0.0f)}));
                uint32_t l_k = m.fresh(), l_d = m.fresh();
                main_fn.if_cond(main_fn.res(m.t_bool(), spv::Op::OpAny, neg), l_d, l_k, l_d);
                main_fn.label(l_k);
                main_fn.kill();
                main_fn.label(l_d);
            }
            if (defers_kill && v_killed) {
                uint32_t l_k = m.fresh(), l_d = m.fresh();
                main_fn.if_cond(main_fn.load(m.t_bool(), v_killed), l_d, l_k, l_d);
                main_fn.label(l_k);
                main_fn.kill();
                main_fn.label(l_d);
            }
            if (colors_written_mask & 1u) {
                uint32_t l_at = m.fresh(), l_at_done = m.fresh();
                main_fn.if_cond(main_fn.res(m.t_bool(), spv::Op::OpINotEqual, c_spec_alpha_test, m.c_u32(0u)), l_at_done, l_at, l_at_done);
                main_fn.label(l_at);
                const auto u32 = m.t_u32(), b_t = m.t_bool();
                auto spec_bit = [&](uint32_t bit) {
                    return main_fn.res(b_t, spv::Op::OpINotEqual,
                                       main_fn.res(u32, spv::Op::OpBitwiseAnd, c_spec_alpha_test, m.c_u32(bit)), m.c_u32(0u));
                };
                uint32_t c0a = main_fn.load(m.t_f32(), main_fn.ac(m.t_ptr(spv::StorageClass::Private, m.t_f32()), v_color[0], m.c_u32(3u)));
                uint32_t pass = main_fn.res(b_t, spv::Op::OpFunctionCall, get_fn_alpha_passes(), c0a, main_fn.hoisted_al);
                uint32_t test_fails = main_fn.res(b_t, spv::Op::OpLogicalAnd, spec_bit(abi::kAlphaTestEnable),
                                                  main_fn.res(b_t, spv::Op::OpLogicalNot, pass));
                // DB_ALPHA_TO_MASK keeps a pixel once alpha plus its 2x2 quad offset / 4 reaches 1.
                uint32_t fc = main_fn.load(m.t_v4f(), v_gl_FragCoord);
                uint32_t scale = main_fn.res(m.t_v2f(), spv::Op::OpVectorShuffle, main_fn.hoisted_vp, main_fn.hoisted_vp, 0u, 1u);
                uint32_t px = main_fn.res(m.t_v2f(), spv::Op::OpFMul,
                                          main_fn.res(m.t_v2f(), spv::Op::OpVectorShuffle, fc, fc, 0u, 1u), scale);
                uint32_t q = main_fn.res(m.t_v2u(), spv::Op::OpBitwiseAnd, main_fn.res(m.t_v2u(), spv::Op::OpConvertFToU, px),
                                         m.c_comp(m.t_v2u(), {m.c_u32(1u), m.c_u32(1u)}));
                uint32_t index = main_fn.res(u32, spv::Op::OpBitwiseOr, main_fn.res(u32, spv::Op::OpCompositeExtract, q, 0u),
                                             main_fn.res(u32, spv::Op::OpShiftLeftLogical,
                                                         main_fn.res(u32, spv::Op::OpCompositeExtract, q, 1u), m.c_u32(1u)));
                uint32_t shift = main_fn.res(u32, spv::Op::OpIAdd, m.c_u32(8u), main_fn.res(u32, spv::Op::OpShiftLeftLogical, index, m.c_u32(1u)));
                uint32_t offset = main_fn.res(u32, spv::Op::OpBitwiseAnd,
                                              main_fn.res(u32, spv::Op::OpShiftRightLogical, c_spec_alpha_test, shift), m.c_u32(3u));
                uint32_t level = main_fn.glsl(m.t_f32(), GLSLstd450Fma, main_fn.res(m.t_f32(), spv::Op::OpConvertUToF, offset),
                                              m.c_f32(0.25f), c0a);
                uint32_t mask_fails = main_fn.res(b_t, spv::Op::OpLogicalAnd, spec_bit(abi::kAlphaToMaskDiscard),
                                                  main_fn.res(b_t, spv::Op::OpFOrdLessThan, level, m.c_f32(1.0f)));
                uint32_t l_k = m.fresh(), l_d = m.fresh();
                main_fn.if_cond(main_fn.res(b_t, spv::Op::OpLogicalOr, test_fails, mask_fails), l_d, l_k, l_d);
                main_fn.label(l_k);
                if (use_demote) { enable_demote(); main_fn.demote(); main_fn.ret(); }
                else main_fn.kill();
                main_fn.label(l_d);
                main_fn.branch(l_at_done);
                main_fn.label(l_at_done);
            }
            for (const auto &o : ps_ref->outputs) {
                uint32_t cv = main_fn.load(m.t_v4f(), v_color[o.guest_cb_slot]);
                if (o.numeric == abi::NumericClass::SInt)
                    main_fn.store(v_out_color[o.guest_cb_slot], main_fn.res(m.t_v4i(), spv::Op::OpBitcast, cv));
                else if (o.numeric == abi::NumericClass::UInt)
                    main_fn.store(v_out_color[o.guest_cb_slot], main_fn.res(m.t_v4u(), spv::Op::OpBitcast, cv));
                else
                    main_fn.store(v_out_color[o.guest_cb_slot], cv);
            }
            main_fn.ret();
            main_fn.finish({});
        } else if (is_cs) {
            FnBuilder main_fn(m, m.t_void(), {});
            main_fn.fn_id = m.main_fn_id;
            init_globals(main_fn);
            uint32_t j_addr = load_push_uvec2(main_fn, 4u);
            uint32_t l_jok = m.fresh(), l_jbad = m.fresh();
            main_fn.if_cond(emit_has_bda(main_fn, j_addr), l_jbad, l_jok, l_jbad);
            main_fn.label(l_jbad);
            main_fn.ret();
            main_fn.label(l_jok);
            uint32_t jptr = main_fn.res(ptr_psb_sc_job, spv::Op::OpBitcast, j_addr);
            uint32_t vcnt = main_fn.load_psb(m.t_u32(), main_fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_u32()), jptr, m.c_i32(2)), 4);
            uint32_t gid = main_fn.res(m.t_u32(), spv::Op::OpCompositeExtract, main_fn.load(m.t_v3u(), v_gl_GlobalInvocationID), 0u);
            uint32_t l_run = m.fresh(), l_oob = m.fresh();
            main_fn.if_cond(main_fn.res(m.t_bool(), spv::Op::OpUGreaterThanEqual, gid, vcnt), l_oob, l_oob, l_run);
            main_fn.label(l_oob);
            main_fn.ret();
            main_fn.label(l_run);

            emit_hoist_stage_data(main_fn, false);
            clear_working_regs(main_fn);
            uint32_t in_addr = main_fn.load_psb(m.t_v2u(), main_fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v2u()), jptr, m.c_i32(4)), 8);
            uint32_t iwpv = main_fn.load_psb(m.t_u32(), main_fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_u32()), jptr, m.c_i32(3)), 4);
            uint32_t has_in = main_fn.res(m.t_bool(), spv::Op::OpLogicalAnd, emit_has_bda(main_fn, in_addr),
                                          main_fn.res(m.t_bool(), spv::Op::OpUGreaterThanEqual, iwpv, m.c_u32(4u)));
            uint32_t l_in = m.fresh(), l_nin = m.fresh(), l_ind = m.fresh();
            main_fn.if_cond(has_in, l_ind, l_in, l_nin);
            main_fn.label(l_in);
            {
                uint32_t vspan = main_fn.res(ptr_psb_vec4_span, spv::Op::OpBitcast, in_addr);
                uint32_t bvec = main_fn.res(m.t_u32(), spv::Op::OpIMul, gid, main_fn.res(m.t_u32(), spv::Op::OpUDiv, iwpv, m.c_u32(4u)));
                uint32_t r0u = main_fn.load_psb(m.t_v4u(), main_fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v4u()), vspan, m.c_i32(0), bvec), 16);
                main_fn.store(main_fn.ac(m.t_ptr(spv::StorageClass::Private, m.t_v4f()), v_R, m.c_i32(0)), main_fn.res(m.t_v4f(), spv::Op::OpBitcast, r0u));
                if (snap.ring_stage == RingStage::Geometry) {
                    uint32_t l_r1 = m.fresh(), l_r1d = m.fresh();
                    main_fn.if_cond(main_fn.res(m.t_bool(), spv::Op::OpUGreaterThanEqual, iwpv, m.c_u32(8u)), l_r1d, l_r1, l_r1d);
                    main_fn.label(l_r1);
                    uint32_t r1u = main_fn.load_psb(m.t_v4u(), main_fn.ac(m.t_ptr(spv::StorageClass::PhysicalStorageBuffer, m.t_v4u()), vspan, m.c_i32(0),
                                                      main_fn.res(m.t_u32(), spv::Op::OpIAdd, bvec, m.c_u32(1u))), 16);
                    main_fn.store(main_fn.ac(m.t_ptr(spv::StorageClass::Private, m.t_v4f()), v_R, m.c_i32(1)), main_fn.res(m.t_v4f(), spv::Op::OpBitcast, r1u));
                    main_fn.branch(l_r1d);
                    main_fn.label(l_r1d);
                }
                main_fn.branch(l_ind);
            }
            main_fn.label(l_nin);
            if (snap.ring_stage == RingStage::Copy) {
                uint32_t bv = main_fn.res(m.t_u32(), spv::Op::OpBitcast,
                                          main_fn.load(m.t_i32(), main_fn.ac(m.t_ptr(spv::StorageClass::PushConstant, m.t_i32()), v_push, m.c_i32(6))));
                uint32_t x = main_fn.res(m.t_u32(), spv::Op::OpIMul, main_fn.res(m.t_u32(), spv::Op::OpIAdd, bv, gid), m.c_u32(snap.copy_stride));
                main_fn.store(main_fn.ac(m.t_ptr(spv::StorageClass::Private, m.t_f32()), v_R, m.c_i32(0), m.c_u32(0u)),
                              main_fn.res(m.t_f32(), spv::Op::OpBitcast, x));
            } else if (snap.ring_stage != RingStage::Geometry && snap.vertex_id) {
                uint32_t r0u = main_fn.res(m.t_v4u(), spv::Op::OpCompositeConstruct, gid, m.c_u32(0u), m.c_u32(0u), m.c_u32(0u));
                main_fn.store(main_fn.ac(m.t_ptr(spv::StorageClass::Private, m.t_v4f()), v_R, m.c_i32(0)), main_fn.res(m.t_v4f(), spv::Op::OpBitcast, r0u));
            }
            main_fn.branch(l_ind);
            main_fn.label(l_ind);

            emit_cf_body(main_fn);
            main_fn.ret();
            main_fn.finish({});
        }
        return m.finalize();
    }
};

inline std::vector<uint32_t> emit_stage_spirv_direct(const StageSourceSnapshot &snap,
                                                     const abi::VsReflection *vs_ref,
                                                     const abi::PsReflection *ps_ref,
                                                     const StreamCaptureKernel *cs_ref,
                                                     std::string &error,
                                                     const abi::StageCompileOptions &options = {}) {
    DirectSpvTranslator tr(snap, vs_ref, ps_ref, cs_ref, options.use_demote);
    tr.omit_soft_border = options.omit_soft_border;
    tr.minor_axis = options.minor_axis;
    if (ps_ref && options.omit_soft_border && !ps_ref->textures.empty() && ps_ref->textures.size() <= abi::kPushTextureCount)
        tr.texture_binding = options.texture_binding;
    const auto *caps = vs_ref ? &vs_ref->caps : ps_ref ? &ps_ref->caps : nullptr;
    if (caps && caps->alu_vector_count) tr.register_binding = options.register_binding;
    if (caps && options.inline_blocks) tr.inline_block_mask = abi::inline_blocks(*caps).mask;
    tr.fast_math = options.fast_math;
    tr.exact_muladd = options.exact_muladd;
    tr.float_controls2 = options.float_controls2;
    tr.quad_derivatives = options.quad_derivatives;
    tr.fetch_formats = options.fetch_formats;
    if (vs_ref || ps_ref) {
        tr.clip_distances = std::min(options.clip_distances, abi::kMaxClipDistances);
        tr.fragment_clip = options.fragment_clip && tr.clip_distances;
        if (ps_ref && !tr.fragment_clip) tr.clip_distances = 0;
    }
    if (snap.clip_exports.count() > tr.clip_distances) {
        error = "vertex shader: inconsistent clip export mask";
        return {};
    }
    auto spv = tr.build();
    if (!tr.error.empty()) {
        error = tr.error;
        return {};
    }
    return spv;
}

} // namespace gx2::detail
