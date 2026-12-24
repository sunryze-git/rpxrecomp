// Translation of the console GPU's shader bytecode to GLSL.
//
// A program is a list of control-flow instructions. Each either changes the execution state or
// runs a clause: a block of arithmetic (ALU) instructions or of texture fetches. Registers are
// vec4 and hold raw 32-bit values, so integer operations go through bit casts.
#include "gx2_shader.h"
#include <bit>
#include <cstdarg>
#include <cstring>
#include <map>
#include <optional>
#include <set>

namespace gx2 {
bool detail::shader_needs_dispatch(std::span<const uint8_t> code) {
    auto word = [&](uint32_t index) {
        uint32_t value;
        memcpy(&value, code.data() + index * 4, 4);
        return value;
    };
    uint32_t pushes = 0, count = code.size() / 8;
    for (uint32_t pc = 0; pc < count; ++pc) {
        uint32_t hi = word(pc * 2 + 1);
        if (hi & (1u << 29)) {
            if (((hi >> 26) & 15) == 9) ++pushes;
            continue;
        }
        uint32_t op = (hi >> 23) & 127;
        // The structured path restores POP masks directly and fetches attributes unconditionally.
        if (op == 0x0B || op == 0x0C || (op >= 0x0F && op <= 0x12) || op == 0x14 || op == 0x18 ||
            (op == 0x0E && (hi & ((1u << 30) | (1u << 22) | (3u << 8)))) ||
            (op == 0x13 && (pc || (hi & (3u << 8))))) return true;
        if (op == 4 || op == 6 || op == 7) ++pushes;
        if (hi & (1u << 21)) { count = pc + 1; break; }
    }
    if (pushes <= 16) return false;

    // Many disjoint branches can still fit the 16-entry stack. Bound both incoming paths at each join.
    std::vector<uint32_t> incoming(count);
    struct Loop { uint32_t first, end, depth; };
    std::vector<Loop> loops;
    uint32_t depth = 0;
    for (uint32_t pc = 0; pc < count; ++pc) {
        depth = std::max(depth, incoming[pc]);
        uint32_t hi = word(pc * 2 + 1);
        if (hi & (1u << 29)) {
            uint32_t a = (hi >> 26) & 15;
            if (a == 9 && ++depth > 16) return true;
            if (a == 10 || a == 11) {
                if (depth < a - 9) return true;
                depth -= a - 9;
            }
            continue;
        }
        uint32_t op = (hi >> 23) & 127, pop = hi & 7;
        if (op == 4 || op == 6 || op == 7) {
            uint32_t target = word(pc * 2);
            if (pop || target <= pc + 1 || target > count || depth == 16) return true;
            // Each iteration starts at the saved depth plus one. All exits restore it.
            loops.push_back({pc + 1, target - 1, depth});
            ++depth;
        } else if (op == 5) {
            if (loops.empty() || loops.back().end != pc || loops.back().first != word(pc * 2)) return true;
            depth = loops.back().depth;
            loops.pop_back();
        } else if (op == 0x0A || op == 0x0D) {
            uint32_t target = word(pc * 2);
            if (target <= pc || target >= count || pop > depth) return true;
            incoming[target] = std::max(incoming[target], depth - pop);
        } else if (op == 0x0E) {
            if (pop > depth) return true;
            depth -= pop;
        }
    }
    return !loops.empty();
}

// A branch can skip the enclosing join by folding its trailing POPs into its own pop count.
// Reuse those POPs on both paths to keep the branch structured.
void detail::share_branch_pops(std::span<const uint8_t> code, uint32_t join, uint32_t &target, uint32_t &pop) {
    if (target <= join || target >= code.size() / 8 || target - join > pop) return;
    uint32_t left = pop;
    for (uint32_t pc = join; pc < target; ++pc) {
        uint32_t hi;
        memcpy(&hi, code.data() + pc * 8 + 4, 4);
        uint32_t n = hi & 7;
        if (((hi >> 23) & 127) != 0x0E || (hi & ((1u << 30) | (1u << 22) | (1u << 21) | (3u << 8))) ||
            !n || n > left) return;
        left -= n;
    }
    target = join;
    pop = left;
}

namespace {

std::string format(const char *text, ...) {
    char buffer[512];
    va_list args;
    va_start(args, text);
    int count = vsnprintf(buffer, sizeof buffer, text, args);
    va_end(args);
    if (count < int(sizeof buffer)) return buffer;
    std::string result(count, '\0');
    va_start(args, text);
    vsnprintf(result.data(), result.size() + 1, text, args);
    va_end(args);
    return result;
}

const char kChannels[] = "xyzw";

// Operations that only the scalar unit can run. Their result goes to PS instead of PV.
// The integer shifts (0x70 to 0x72) sit in this range but run in the vector units: the title's
// shaders compute int(x) + (int(y) << 1) with the shift read back from PV and the conversion from PS.
bool is_scalar_only(uint32_t op) { return op >= 0x61 && op <= 0x79 && (op < 0x70 || op > 0x72); }

// OP2 operations with integer results, which the console leaves unchanged by OMOD and CLAMP.
bool int_result_op(uint32_t op) {
    return (op >= 0x0C && op <= 0x0F) || op == 0x15 || op == 0x16 || op == 0x18 || (op >= 0x30 && op <= 0x3F) ||
           op == 0x60 || op == 0x6B || (op >= 0x70 && op <= 0x79);
}

// Inputs and invalid classes of unary_special in kAluHelpers, per OP2 opcode. invalid: 1 for negative
// inputs, 2 for infinities.
struct UnarySpecial { uint32_t at_zero = 0; bool keep_sign = false; uint8_t invalid = 0; };
std::optional<UnarySpecial> unary_special(uint32_t op) {
    switch (op) {
    case 0x10: return UnarySpecial{0, false, 2};                            // FRACT
    case 0x11: case 0x12: case 0x13: case 0x14: return UnarySpecial{0, true}; // TRUNC, CEIL, RNDNE, FLOOR
    case 0x61: return UnarySpecial{0x3F800000u};                              // EXP_IEEE
    case 0x62: return UnarySpecial{0xFF7FFFFFu, false, 1};                  // LOG_CLAMPED
    case 0x63: return UnarySpecial{0xFF800000u, false, 1};                  // LOG_IEEE
    case 0x64: return UnarySpecial{0x7F7FFFFFu, true};                        // RECIP_CLAMPED
    case 0x65: return UnarySpecial{0, true};                                  // RECIP_FF
    case 0x66: return UnarySpecial{0x7F800000u, true};                        // RECIP_IEEE
    case 0x67: return UnarySpecial{0x7F7FFFFFu, true, 1};                   // RECIPSQRT_CLAMPED
    case 0x68: return UnarySpecial{0, true, 1};                             // RECIPSQRT_FF
    case 0x69: return UnarySpecial{0x7F800000u, true, 1};                   // RECIPSQRT_IEEE
    case 0x6A: return UnarySpecial{0, true, 1};                             // SQRT_IEEE
    case 0x6E: return UnarySpecial{0, true, 2};                             // SIN
    case 0x6F: return UnarySpecial{0x3F800000u, false, 2};                  // COS
    default: return std::nullopt;
    }
}

using detail::tex_gradients;

bool tex_supported(uint32_t op) {
    return op == 0x03 || detail::tex_size_query(op) || op == 0x06 || (op >= 0x0F && op <= 0x1F);
}

using detail::tex_compare_level;

const char *tex_view_error(uint32_t op, const abi::ViewClass &vc, bool vertex) {
    if (op == 0x03 && vc.is_cube()) return "texel fetch from a cube texture";
    if (op == 0x0F && (vc.dim == abi::ViewDim::D3 || vc.msaa)) return "texture gather on 3D or multisample texture";
    if (tex_gradients(op) && (vc.is_cube() || vc.msaa)) return "gradients for cube or multisample texture";
    if (op >= 0x18 && op <= 0x1F) {
        if (vc.dim == abi::ViewDim::D3 || (tex_compare_level(op) && vc.dim != abi::ViewDim::D2))
            return "shadow sampler dimension or stage";
    }
    return nullptr;
}

struct Translator {
    const uint8_t *code = nullptr;
    uint32_t size = 0;
    bool vertex = false;
    std::string body{}, error{};
    ShaderUse use{};
    const uint32_t *sampler_dims = nullptr;
    bool register_draw = false;
    std::vector<std::string> approximations{};
    bool dispatched = false;
    bool static_exports = true;
    std::array<StreamCaptureKernel::StaticExports,4> exports{};
    RingStage ring_stage = RingStage::None;
    bool defers_kill = false;
    bool vulkan_abi = false;
    bool vertex_point_size = false;
    ClipExports clip_exports{};
    bool emit_glsl = true;
    bool writes_frag_depth = false;
    bool has_discard = false;
    const abi::ViewClass *vk_texture_classes = nullptr;
    std::vector<abi::TextureUseDesc> vk_textures{};
    std::map<uint32_t, bool> static_alu_regs{};
    uint32_t vk_image_array_mask = 0;
    uint16_t typed_constant_mask = 0;
    std::vector<abi::VertexFetch> vertex_fetches;
    uint32_t cube_index_mask = 0;
    bool vk_uses_plain_sampler = false;
    bool vk_uses_shadow_sampler = false;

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

    static const char *vk_image_array_name(const abi::ViewClass &vc) {
        static constexpr const char *kNames[21] = {
            "uTex2DF",       "uTex2DS",       "uTex2DU",
            "uTex2DArrayF",  "uTex2DArrayS",  "uTex2DArrayU",
            "uTexCubeF",     "uTexCubeS",     "uTexCubeU",
            "uTex3DF",       "uTex3DS",       "uTex3DU",
            "uTex2DMSF",     "uTex2DMSS",     "uTex2DMSU",
            "uTex2DMSArrayF","uTex2DMSArrayS","uTex2DMSArrayU",
            "uTexCubeArrayF","uTexCubeArrayS","uTexCubeArrayU",
        };
        return kNames[vk_image_array_bit(vc)];
    }

    abi::ViewClass resolve_view_class(uint32_t unit, bool compare) const {
        if (vk_texture_classes) {
            abi::ViewClass vc = vk_texture_classes[unit];
            if (compare) {
                vc.aspect = abi::ViewAspect::Depth;
                vc.numeric = abi::NumericClass::Float;
            }
            return vc;
        }
        uint32_t dim = sampler_dims ? sampler_dims[unit] : kSampler2D;
        abi::ViewClass vc;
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

    uint32_t record_vk_texture(uint32_t unit, uint32_t sampler_unit, const abi::ViewClass &vc, bool compare, uint32_t op, uint32_t w1) {
        const bool gather = op == 0x0F;
        const bool volume_lod = detail::explicit_volume_lod(vc, op);
        const auto axes = detail::texel_axes(vc, op, w1);
        vk_image_array_mask |= 1u << vk_image_array_bit(vc);
        if (vc.dim == abi::ViewDim::CubeArray) cube_index_mask |= 1u << unit;
        if (sampler_unit != abi::kSamplerlessSlot) {
            if (compare) vk_uses_shadow_sampler = true;
            else vk_uses_plain_sampler = true;
        }
        const bool implicit = register_draw && !vertex && detail::implicit_lod_2d(vc, op);
        for (auto &existing : vk_textures) {
            if (existing.texture_unit == unit && existing.sampler_unit == sampler_unit &&
                existing.view_class == vc && existing.comparison == compare && existing.gather == gather &&
                existing.texel_axes == axes && existing.explicit_volume_lod == volume_lod) {
                existing.implicit_lod_2d |= implicit;
                return existing.record_index;
            }
        }
        uint32_t idx = static_cast<uint32_t>(vk_textures.size());
        vk_textures.push_back({idx, unit, sampler_unit, vc, compare, false});
        vk_textures.back().gather = gather;
        vk_textures.back().texel_axes = axes;
        vk_textures.back().implicit_lod_2d = implicit;
        vk_textures.back().explicit_volume_lod = volume_lod;
        return idx;
    }

    bool whole_quad(uint32_t word) const { return register_draw && !vertex && (word & (1u << 30)); }

    void approximate(const char *name) {
        if (register_draw && std::find(approximations.begin(), approximations.end(), name) == approximations.end())
            approximations.emplace_back(name);
    }

    uint32_t word(uint32_t index) const {
        if (index * 4 + 4 > size) return 0;
        uint32_t value;
        memcpy(&value, code + index * 4, 4);
        return value;
    }

    void fail(const std::string &why) {
        if (error.empty()) error = why;
        approximate(why.c_str());
    }

    void line(const std::string &text) { if (emit_glsl) body += "    " + text + "\n"; }

    // Notes a working register as used. Relative addressing can reach any of them.
    void touch(uint32_t reg, bool relative = false) {
        use.working_registers = relative ? 128 : std::max(use.working_registers, std::min<uint32_t>(reg + 1, 128));
    }

    // Constant buffers selected by the clause.
    uint32_t kcache_bank[2] = {}, kcache_addr[2] = {}, kcache_mode[2] = {};
    uint32_t index_mode = 0;

    const char *index(bool constant) {
        if (!register_draw) return " + AR.x";
        if (index_mode < 4) {
            static const char *channels[] = {" + AR.x", " + AR.y", " + AR.z", " + AR.w"};
            return channels[constant ? index_mode : 0];
        }
        if (index_mode == 4) return " + aL";
        fail(format("ALU index mode %u", index_mode));
        return "";
    }

    std::string source(uint32_t select, bool relative, uint32_t channel, const uint32_t *literals) {
        char chan = kChannels[channel];
        if (select < 128) {
            touch(select, relative);
            if (!emit_glsl) {
                if (relative) index(false);
                return {};
            }
            if (relative && register_draw)
                return format("R[uint(%u%s) < 128u ? %u%s : 0].%c", select, index(false), select, index(false), chan);
            return format("R[%u%s].%c", select, relative ? index(false) : "", chan);
        }
        if (select < 192) {
            // Each of the two constant caches covers 32 consecutive entries.
            uint32_t set = (select - 128) / 32, entry = (select - 128) % 32;
            uint32_t block = kcache_bank[set];
            use.blocks |= 1u << block;
            uint32_t last = kcache_addr[set] * 16 + entry;
            uint32_t mode = kcache_mode[set];
            if (register_draw && (mode == 0 || (mode == 1 && entry >= 16))) approximate("unlocked constant cache line");
            bool loop_window = register_draw && mode == 3;
            bool indexed = register_draw && relative;
            if (indexed && index_mode != 4) fail("constant cache requires loop index");
            use.block_entries[block] = std::max(use.block_entries[block], indexed || loop_window ? 4096u : last + 1);
            if (!emit_glsl) return {};
            std::string entry_index = std::to_string(entry);
            if (indexed) entry_index += loop_window ? " + (aL & 15)" : " + aL";
            std::string addr = std::to_string(kcache_addr[set] * 16) + " + " + entry_index;
            if (loop_window) addr += " + (aL & ~15)";
            auto value = vulkan_abi ? format("read_block(%uu, %s).%c", block, addr.c_str(), chan)
                                    : format("%cB%u(%s).%c", vertex ? 'V' : 'P', block, addr.c_str(), chan);
            if (indexed || loop_window)
                value = format("(uint(%s) < %uu && uint(%s) < 4096u ? %s : uintBitsToFloat(0x7fffffffu))",
                               entry_index.c_str(), mode == 1 ? 16 : 32, addr.c_str(), value.c_str());
            return value;
        }
        if (select >= 256) {
            use.registers = true;
            use.register_count = relative ? 256 : std::max(use.register_count, select - 256 + 1);
            if (!emit_glsl) {
                if (relative) index(true);
                return {};
            }
            if (vulkan_abi && !relative) {
                static_alu_regs.try_emplace(select - 256, false);
                return format("alu_reg_%u.%c", select - 256, chan);
            }
            std::string address = std::to_string(select - 256) + (relative ? index(true) : "");
            if (vulkan_abi) return format("read_alu_reg(%s).%c", address.c_str(), chan);
            std::string value = format("%cR(%s).%c", vertex ? 'V' : 'P', address.c_str(), chan);
            return relative && register_draw ? "(uint(" + address + ") < 256u ? " + value + " : uintBitsToFloat(0x7fffffffu))" : value;
        }
        if (!emit_glsl) {
            if (select < 248) fail(format("source select %u", select));
            return {};
        }
        switch (select) {
        case 248: return "0.0";
        case 249: return "1.0";
        case 250: return "intBitsToFloat(1)";
        case 251: return "intBitsToFloat(-1)";
        case 252: return "0.5";
        case 253: {
            // glslang folds float constants through doubles, which quiets signaling NaNs.
            const uint32_t bits = literals[channel];
            const bool signaling_nan = (bits & 0x7FC00000u) == 0x7F800000u && (bits & 0x003FFFFFu);
            return format(signaling_nan ? "literal_bits(0x%08Xu)" : "uintBitsToFloat(0x%08Xu)", bits);
        }
        case 254: return format("PV.%c", chan);
        case 255: return "PS";
        default:
            fail(format("source select %u", select));
            return "0.0";
        }
    }

    struct Slot {
        std::string value;
        uint32_t dst = 0, channel = 0;
        bool write = false, to_scalar = false, relative = false;
        uint32_t index_mode = 0;
        uint32_t pred_sel = 0;
        bool update_pred = false, update_exec = false;
        enum ArLoad : uint8_t { ArNone, ArFromValue, ArClampedValue } ar = ArNone; // how MOVA* load AR
        std::string after; // statements run once the slot's value is known
    };

    static std::string scale_output(std::string value, uint32_t word) {
        switch ((word >> 5) & 3) {
        case 1: return "omod_up(" + value + ", 2.0)";
        case 2: return "omod_up(" + value + ", 4.0)";
        case 3: return "omod_half(" + value + ")";
        default: return value;
        }
    }

    // Translates one group of instructions that execute together, reading the previous group's results.
    void alu_group(uint32_t first, uint32_t count, const uint32_t *literals) {
        if (!emit_glsl) {
            bool unit_used[4] = {};
            for (uint32_t n = 0; n < count; n++) {
                uint32_t w0 = word(first + 2 * n), w1 = word(first + 2 * n + 1);
                index_mode = (w0 >> 26) & 7;
                bool three = ((w1 >> 15) & 7) != 0;
                if (!three && (w1 & 4u)) static_exports = false;
                source(w0 & 0x1FF, (w0 >> 9) & 1, (w0 >> 10) & 3, literals);
                source((w0 >> 13) & 0x1FF, (w0 >> 22) & 1, (w0 >> 23) & 3, literals);
                uint32_t pred_sel = register_draw ? (w0 >> 29) & 3 : 0;
                if (pred_sel == 1) fail("reserved ALU predicate selector");
                uint32_t dst = (w1 >> 21) & 0x7F;
                bool relative = (w1 >> 28) & 1;
                touch(dst, relative);
                uint32_t channel = (w1 >> 29) & 3;
                bool write = false, to_scalar = false;
                if (three) {
                    source(w1 & 0x1FF, (w1 >> 9) & 1, (w1 >> 10) & 3, literals);
                    uint32_t op = (w1 >> 13) & 31;
                    write = true;
                    switch (op) {
                    case 0x0C: case 0x0D: case 0x0E: case 0x0F:
                    case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15: case 0x16: case 0x17:
                    case 0x18: case 0x19: case 0x1A: case 0x1C: case 0x1D: case 0x1E: break;
                    default: fail(format("three-operand opcode %02X", op)); break;
                    }
                    to_scalar = unit_used[channel];
                } else {
                    uint32_t op = (w1 >> 7) & 0x7FF;
                    write = (w1 >> 4) & 1;
                    if (op == 0x50 || op == 0x51) {
                        if (n + 4 > count) {
                            fail("short dot product");
                        } else {
                            for (uint32_t k = 0; k < 4; k++) {
                                uint32_t v0 = word(first + 2 * (n + k)), v1 = word(first + 2 * (n + k) + 1);
                                index_mode = (v0 >> 26) & 7;
                                source(v0 & 0x1FF, (v0 >> 9) & 1, (v0 >> 10) & 3, literals);
                                source((v0 >> 13) & 0x1FF, (v0 >> 22) & 1, (v0 >> 23) & 3, literals);
                                bool prel = (v1 >> 28) & 1;
                                touch((v1 >> 21) & 0x7F, prel);
                                if (((v1 >> 4) & 1) && prel) index(false);
                                unit_used[(v1 >> 29) & 3] = true;
                            }
                            n += 3;
                            continue;
                        }
                    } else if (op == 0x52) {
                        if (n + 4 > count) {
                            fail("short cube instruction");
                        } else {
                            for (uint32_t k = 0; k < 4; k++) {
                                uint32_t v0 = word(first + 2 * (n + k)), v1 = word(first + 2 * (n + k) + 1);
                                index_mode = (v0 >> 26) & 7;
                                source(v0 & 0x1FF, (v0 >> 9) & 1, (v0 >> 10) & 3, literals);
                                if (k != 2) source((v0 >> 13) & 0x1FF, (v0 >> 22) & 1, (v0 >> 23) & 3, literals);
                                bool prel = (v1 >> 28) & 1;
                                touch((v1 >> 21) & 0x7F, prel);
                                if (((v1 >> 4) & 1) && prel) index(false);
                                unit_used[(v1 >> 29) & 3] = true;
                            }
                            n += 3;
                            continue;
                        }
                    } else if (detail::alu_kill(op)) {
                        if (vertex) fail("kill in a vertex shader");
                        defers_kill = register_draw && !vertex;
                        if (!defers_kill) has_discard = true;
                    } else if (!detail::predicate_stack(op)) {
                        switch (op) {
                        case 0x00: case 0x01: case 0x02: case 0x03: case 0x04: case 0x05: case 0x06:
                        case 0x08: case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D: case 0x0E: case 0x0F:
                        case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15: case 0x16:
                        case 0x18: case 0x19: case 0x1A: case 0x1E: case 0x1F:
                        case 0x20: case 0x21: case 0x22: case 0x23:
                        case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35: case 0x36: case 0x37:
                        case 0x38: case 0x39: case 0x3A: case 0x3B: case 0x3C: case 0x3D: case 0x3E: case 0x3F:
                        case 0x42: case 0x43: case 0x44: case 0x45:
                        case 0x53:
                        case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65: case 0x66: case 0x67:
                        case 0x68: case 0x69: case 0x6A: case 0x6B: case 0x6C: case 0x6D: case 0x6E: case 0x6F:
                        case 0x70: case 0x71: case 0x72: case 0x73: case 0x74: case 0x75: case 0x76: case 0x77: case 0x78: case 0x79:
                            break;
                        default: fail(format("opcode %02X", op)); break;
                        }
                    }
                    to_scalar = is_scalar_only(op) || unit_used[channel];
                }
                if (write && relative) index(false);
                if (!to_scalar) unit_used[channel] = true;
            }
            return;
        }
        std::vector<Slot> slots;
        bool unit_used[4] = {};
        for (uint32_t n = 0; n < count; n++) {
            uint32_t w0 = word(first + 2 * n), w1 = word(first + 2 * n + 1);
            index_mode = (w0 >> 26) & 7;
            bool three = ((w1 >> 15) & 7) != 0;
            if (!three && (w1 & 4u)) static_exports = false;
            auto operand = [&](uint32_t select, bool relative, uint32_t channel, bool negate, bool absolute) {
                std::string text = source(select, relative, channel, literals);
                if (!absolute && !negate) return text;
                // NEG and ABS only change the sign bit, which - and abs() may not do for NaN and subnormals.
                std::string bits = "floatBitsToUint(" + text + ")";
                if (absolute) bits = "(" + bits + " & 0x7FFFFFFFu)";
                if (negate) bits = "(" + bits + " ^ 0x80000000u)";
                return "uintBitsToFloat(" + bits + ")";
            };
            std::string a = operand(w0 & 0x1FF, (w0 >> 9) & 1, (w0 >> 10) & 3, (w0 >> 12) & 1, !three && (w1 & 1));
            std::string b = operand((w0 >> 13) & 0x1FF, (w0 >> 22) & 1, (w0 >> 23) & 3, (w0 >> 25) & 1, !three && (w1 & 2));
            std::string ia = "floatBitsToInt(" + a + ")", ib = "floatBitsToInt(" + b + ")";
            std::string ua = "floatBitsToUint(" + a + ")", ub = "floatBitsToUint(" + b + ")";

            Slot slot;
            slot.index_mode = index_mode;
            slot.pred_sel = register_draw ? (w0 >> 29) & 3 : 0;
            if (slot.pred_sel == 1) fail("reserved ALU predicate selector");
            slot.dst = (w1 >> 21) & 0x7F;
            slot.relative = (w1 >> 28) & 1;
            touch(slot.dst, slot.relative);
            slot.channel = (w1 >> 29) & 3;
            bool clamp = w1 >> 31;
            auto boolean = [](const std::string &test) { return "((" + test + ") ? 1.0 : 0.0)"; };
            auto mask = [](const std::string &test) { return "intBitsToFloat((" + test + ") ? -1 : 0)"; };
            auto from_int = [](const std::string &expr) { return "intBitsToFloat(" + expr + ")"; };
            auto from_uint = [](const std::string &expr) { return "uintBitsToFloat(" + expr + ")"; };
            auto multiplier_mask = [&]() -> std::string {
                if (!vulkan_abi || !detail::static_alu_multiplier(w0)) return {};
                const uint32_t reg = (w0 >> 13) & 255u;
                static_alu_regs[reg] = true;
                return format(", alu_mask_%u.%c", reg, kChannels[(w0 >> 23) & 3u]);
            };
            std::string value;

            if (three) {
                std::string c = operand(w1 & 0x1FF, (w1 >> 9) & 1, (w1 >> 10) & 3, (w1 >> 12) & 1, false);
                uint32_t op = (w1 >> 13) & 31;
                slot.write = true;
                switch (op) {
                case 0x0C: case 0x0D: case 0x0E: case 0x0F:
                    value = scale_output(format("mul_lit(%s, %s, %s)", a.c_str(), b.c_str(), c.c_str()), (op & 3) << 5);
                    break;
                case 0x10: case 0x11: case 0x12: case 0x13:
                    value = scale_output(format("muladd_dx9(%s, %s, %s%s)", a.c_str(), b.c_str(), c.c_str(),
                                                multiplier_mask().c_str()), (op & 3) << 5);
                    break;
                case 0x14: case 0x15: case 0x16: case 0x17:
                    value = scale_output(format("muladd_ieee(%s, %s, %s)", a.c_str(), b.c_str(), c.c_str()), (op & 3) << 5);
                    break;
                case 0x18: value = format("cnd(cnd_zero(%s), %s, %s)", a.c_str(), b.c_str(), c.c_str()); break;
                case 0x19: value = format("cnd(cnd_positive(%s), %s, %s)", a.c_str(), b.c_str(), c.c_str()); break;
                case 0x1A: value = format("cnd(cnd_zero(%s) || cnd_positive(%s), %s, %s)", a.c_str(), a.c_str(), b.c_str(), c.c_str()); break;
                case 0x1C: value = format("cnd(%s == 0, %s, %s)", ia.c_str(), b.c_str(), c.c_str()); break;
                case 0x1D: value = format("cnd(%s > 0, %s, %s)", ia.c_str(), b.c_str(), c.c_str()); break;
                case 0x1E: value = format("cnd(%s >= 0, %s, %s)", ia.c_str(), b.c_str(), c.c_str()); break;
                default: fail(format("three-operand opcode %02X", op)); value = "0.0";
                }
                slot.to_scalar = unit_used[slot.channel];
            } else {
                uint32_t op = (w1 >> 7) & 0x7FF;
                bool update_state = (w1 >> 2) & 1;
                slot.write = (w1 >> 4) & 1;
                const char *A = a.c_str(), *B = b.c_str();
                // The PRED_SET* ops write 0.0 to the destination when the predicate holds and 1.0 when it fails.
                auto predicate = [&](const std::string &test) {
                    if (register_draw) {
                        slot.update_pred = w1 & 8;
                        slot.update_exec = update_state;
                    } else slot.after = "pred = " + test + ";" + (update_state ? " act = pred;" : "");
                    return "((" + test + ") ? 0.0 : 1.0)";
                };
                auto kill = [&](const std::string &test) {
                    if (vertex) fail("kill in a vertex shader");
                    defers_kill = register_draw && !vertex;
                    if (!defers_kill) has_discard = true;
                    slot.after = "if (" + test + (defers_kill ? ") killed = true;" : ") discard;");
                    return std::string("0.0");
                };
                switch (op) {
                case 0x00: value = format("add_ieee(%s, %s)", A, B); break;
                case 0x01: value = format("mul_dx9(%s, %s%s)", A, B, multiplier_mask().c_str()); break;
                case 0x02: value = format("mul_ieee(%s, %s)", A, B); break;
                case 0x03: value = format("max_dx9(%s, %s)", A, B); break;
                case 0x04: value = format("min_dx9(%s, %s)", A, B); break;
                case 0x05: value = format("max_dx10(%s, %s)", A, B); break;
                case 0x06: value = format("min_dx10(%s, %s)", A, B); break;
                case 0x08: value = boolean(format("%s == %s", A, B)); break;
                case 0x09: value = boolean(format("%s > %s", A, B)); break;
                case 0x0A: value = boolean(format("%s >= %s", A, B)); break;
                case 0x0B: value = boolean(format("%s != %s", A, B)); break;
                case 0x0C: value = mask(format("%s == %s", A, B)); break;
                case 0x0D: value = mask(format("%s > %s", A, B)); break;
                case 0x0E: value = mask(format("%s >= %s", A, B)); break;
                case 0x0F: value = mask(format("%s != %s", A, B)); break;
                // Some drivers truncate fract in (-0.5, 0), even for x that round up to 1.0.
                case 0x10: value = format("fract_exact(%s)", A); break;
                case 0x11: value = format("trunc(%s)", A); break;
                case 0x12: value = format("ceil(%s)", A); break;
                case 0x13: value = format("roundEven(%s)", A); break;
                case 0x14: value = format("floor(%s)", A); break;
                case 0x15: case 0x16:
                    value = format("intBitsToFloat(%s(%s))", op == 0x15 ? "mova" : "mova_floor", A);
                    slot.ar = Slot::ArFromValue;
                    break;
                case 0x18: case 0x60:
                    // The destination keeps the source bits.
                    value = a;
                    slot.ar = Slot::ArClampedValue;
                    break;
                case 0x19: value = a; break;
                case 0x1A: value = "0.0"; slot.write = false; break;
                case 0x1E: value = predicate(ua + " > " + ub); break;
                case 0x1F: value = predicate(ua + " >= " + ub); break;
                case 0x20: value = predicate(format("%s == %s", A, B)); break;
                case 0x21: value = predicate(format("%s > %s", A, B)); break;
                case 0x22: value = predicate(format("%s >= %s", A, B)); break;
                case 0x23: value = predicate(format("%s != %s", A, B)); break;
                case 0x24: value = format("cnd(cnd_zero(%s), 1.0, cnd(%s == 1.0, 0.0, %s))", A, A, A); break;
                case 0x25: value = format("pred_pop(%s, %s)", A, B); break;
                case 0x26: value = "uintBitsToFloat(0x7f7fffffu)"; break;
                case 0x27: value = format("cnd(cnd_zero(%s), 0.0, %s)", A, A); break;
                case 0x28: case 0x29: case 0x2A: case 0x2B:
                case 0x4A: case 0x4B: case 0x4C: case 0x4D: case 0x4E: case 0x4F: {
                    static constexpr const char *ops[] = {"==", ">", ">=", "!=", "<", "<="};
                    std::string test = op < 0x4A ? format("cnd(cnd_zero(%s), 0.0, %s) %s 0.0", B, B, ops[op-0x28])
                                                 : format("%s %s 0", ib.c_str(), ops[op-0x4A]);
                    value = format("pred_push(%s, %s)", A, test.c_str());
                    break;
                }
                case 0x2C: value = kill(format("%s == %s", A, B)); break;
                case 0x2D: value = kill(format("%s > %s", A, B)); break;
                case 0x2E: value = kill(format("%s >= %s", A, B)); break;
                case 0x2F: value = kill(format("%s != %s", A, B)); break;
                case 0x30: value = from_int(ia + " & " + ib); break;
                case 0x31: value = from_int(ia + " | " + ib); break;
                case 0x32: value = from_int(ia + " ^ " + ib); break;
                case 0x33: value = from_int("~" + ia); break;
                case 0x34: value = from_int(ia + " + " + ib); break;
                case 0x35: value = from_int(ia + " - " + ib); break;
                case 0x36: value = from_int("max(" + ia + ", " + ib + ")"); break;
                case 0x37: value = from_int("min(" + ia + ", " + ib + ")"); break;
                case 0x38: value = from_uint("max(" + ua + ", " + ub + ")"); break;
                case 0x39: value = from_uint("min(" + ua + ", " + ub + ")"); break;
                case 0x3A: value = mask(ia + " == " + ib); break;
                case 0x3B: value = mask(ia + " > " + ib); break;
                case 0x3C: value = mask(ia + " >= " + ib); break;
                case 0x3D: value = mask(ia + " != " + ib); break;
                case 0x3E: value = mask(ua + " > " + ub); break;
                case 0x3F: value = mask(ua + " >= " + ub); break;
                case 0x40: value = kill(ua + " > " + ub); break;
                case 0x41: value = kill(ua + " >= " + ub); break;
                case 0x42: value = predicate(ia + " == " + ib); break;
                case 0x43: value = predicate(ia + " > " + ib); break;
                case 0x44: value = predicate(ia + " >= " + ib); break;
                case 0x45: value = predicate(ia + " != " + ib); break;
                case 0x46: value = kill(ia + " == " + ib); break;
                case 0x47: value = kill(ia + " > " + ib); break;
                case 0x48: value = kill(ia + " >= " + ib); break;
                case 0x49: value = kill(ia + " != " + ib); break;
                case 0x50: case 0x51: case 0x53: {
                    const unsigned width = op == 0x53 ? detail::max4_width(count-n, [&](unsigned k) {
                        return word(first + 2 * (n + k) + 1);
                    }) : 4;
                    // A dot product spans four slots, one component pair each.
                    if (n + width > count) {
                        fail("short dot product");
                        value = "0.0";
                        break;
                    }
                    std::string left, right;
                    std::array<std::string,4> inputs;
                    for (uint32_t k = 0; k < width; k++) {
                        uint32_t v0 = word(first + 2 * (n + k)), v1 = word(first + 2 * (n + k) + 1);
                        index_mode = (v0 >> 26) & 7;
                        inputs[k] = operand(v0 & 0x1FF, (v0 >> 9) & 1, (v0 >> 10) & 3, (v0 >> 12) & 1, v1 & 1);
                        if (op == 0x53) continue;
                        left += (k ? ", " : "") + inputs[k];
                        right += (k ? ", " : "") + operand((v0 >> 13) & 0x1FF, (v0 >> 22) & 1, (v0 >> 23) & 3, (v0 >> 25) & 1, v1 & 2);
                    }
                    if (op == 0x53) {
                        value = detail::max4(inputs, width, [](const std::string &x, const std::string &y, bool first) {
                            return std::string(first ? "max_first(" : "max_dx9(") + x + ", " + y + ")";
                        });
                    } else value = std::string(op == 0x50 ? "dot_dx9" : "dot_ieee") + "(vec4(" + left + "), vec4(" + right + "))";
                    // Only a two-slot MAX4 applies the second slot's own modifiers.
                    uint32_t first_lane = word(first + 2 * n + 1);
                    value = scale_output(value, first_lane);
                    if (first_lane >> 31) value = "saturate_output(" + value + ")";
                    const size_t first_slot = slots.size();
                    for (uint32_t k = 0; k < width; k++) {
                        uint32_t lane = word(first + 2 * (n + k) + 1);
                        Slot part;
                        part.index_mode = (word(first + 2 * (n + k)) >> 26) & 7;
                        part.pred_sel = register_draw ? (word(first + 2 * (n + k)) >> 29) & 3 : 0;
                        part.dst = (lane >> 21) & 0x7F;
                        part.relative = (lane >> 28) & 1;
                        touch(part.dst, part.relative);
                        part.channel = (lane >> 29) & 3;
                        part.write = (lane >> 4) & 1;
                        if (width == 2 && k == 1) {
                            part.value = scale_output("max_dx9(" + inputs[1] + ", " + inputs[0] + ")", lane);
                            if (lane >> 31) part.value = "saturate_output(" + part.value + ")";
                        } else part.value = k ? format("t%zu", first_slot) : value;
                        unit_used[part.channel] = true;
                        slots.push_back(part);
                    }
                    n += width - 1;
                    continue;
                }
                case 0x52: {
                    // Slots XY supply the projected coordinates. ZW choose the major axis and face.
                    if (n + 4 > count) {
                        fail("short cube instruction");
                        value = "0.0";
                        break;
                    }
                    std::string a0[4], a1[4];
                    for (uint32_t k = 0; k < 4; k++) {
                        uint32_t v0 = word(first + 2 * (n + k)), v1 = word(first + 2 * (n + k) + 1);
                        index_mode = (v0 >> 26) & 7;
                        a0[k] = operand(v0 & 0x1FF, (v0 >> 9) & 1, (v0 >> 10) & 3, (v0 >> 12) & 1, v1 & 1);
                        if (k != 2) a1[k] = operand((v0 >> 13) & 0x1FF, (v0 >> 22) & 1, (v0 >> 23) & 3, (v0 >> 25) & 1, v1 & 2);
                    }
                    std::string cube = "cube_address(vec3(" + a0[2] + ", " + a0[3] + ", " + a1[3] + "), vec4(" +
                                       a0[0] + ", " + a1[0] + ", " + a0[1] + ", " + a1[1] + "))";
                    for (uint32_t k = 0; k < 4; k++) {
                        uint32_t v1 = word(first + 2 * (n + k) + 1);
                        Slot part;
                        part.index_mode = (word(first + 2 * (n + k)) >> 26) & 7;
                        part.relative = (v1 >> 28) & 1;
                        part.pred_sel = register_draw ? (word(first + 2 * (n + k)) >> 29) & 3 : 0;
                        part.channel = (v1 >> 29) & 3;
                        part.value = cube + "." + kChannels[part.channel];
                        if (part.channel != 3) {
                            part.value = scale_output(part.value, v1);
                            if (v1 >> 31) part.value = "saturate_output(" + part.value + ")";
                        }
                        part.dst = (v1 >> 21) & 0x7F;
                        touch(part.dst, part.relative);
                        part.write = (v1 >> 4) & 1;
                        unit_used[part.channel] = true;
                        slots.push_back(part);
                    }
                    n += 3;
                    continue;
                }
                case 0x61: value = format("exp2(%s)", A); break;
                case 0x62: value = format("log2(%s)", A); break;
                case 0x63: value = format("log2(%s)", A); break;
                case 0x64: case 0x65: value = format("(1.0 / %s)", A); break;
                case 0x66: value = format("(1.0 / %s)", A); break;
                case 0x67: case 0x68: value = format("inversesqrt(%s)", A); break;
                case 0x69: value = format("inversesqrt(%s)", A); break;
                case 0x6A: value = format("sqrt(%s)", A); break;
                case 0x6B: value = from_int("int(" + a + ")"); break;
                case 0x6C: value = "int_to_flt(" + ia + ")"; break;
                case 0x6D: value = "uint_to_flt(" + ua + ")"; break;
                // SIN and COS take revolutions, reduced to [-pi, pi) where Vulkan bounds their error.
                case 0x6E: value = format("sin_turns(%s)", A); break;
                case 0x6F: value = format("cos_turns(%s)", A); break;
                // The shifts use the low 5 bits of the count.
                case 0x70: value = from_int(ia + " >> (" + ib + " & 31)"); break;
                case 0x71: value = from_uint(ua + " >> (" + ub + " & 31u)"); break;
                case 0x72: value = from_int(ia + " << (" + ib + " & 31)"); break;
                case 0x73: value = from_int(ia + " * " + ib); break;
                case 0x74: value = from_int("mul_high(" + ia + ", " + ib + ")"); break;
                case 0x75: value = from_uint(ua + " * " + ub); break;
                case 0x76: value = from_uint("mul_high(" + ua + ", " + ub + ")"); break;
                case 0x77: value = from_int("(" + ua + " <= 1u ? 2147483647 : int(2147483648.0 / float(" + ia + ")))"); break;
                case 0x78: value = from_uint("(" + ua + " <= 1u ? 0xffffffffu : uint(4294967296.0 / float(" + ua + ")))"); break;
                case 0x79: value = from_uint("uint(" + a + ")"); break;
                default: fail(format("opcode %02X", op)); value = "0.0";
                }
                if (detail::predicate_stack(op)) {
                    slot.update_pred = !register_draw || (w1 & 8);
                    slot.update_exec = update_state;
                }
                if (const auto special = unary_special(op))
                    value = format("unary_special(%s, %s, 0x%08Xu, %s, %uu, %s)", A, value.c_str(), special->at_zero,
                                   special->keep_sign ? "true" : "false", unsigned(special->invalid),
                                   special->keep_sign && op != 0x6E ? "true" : "false");
                if (int_result_op(op)) clamp = false;
                else value = scale_output(value, w1);
                slot.to_scalar = is_scalar_only(op) || unit_used[slot.channel];
            }
            if (clamp) value = "saturate_output(" + value + ")";
            if (!slot.to_scalar) unit_used[slot.channel] = true;
            slot.value = value;
            slots.push_back(slot);
        }

        // All slots read the state from before the group, so evaluate everything first.
        line(register_draw ? "if (clauseActive) {" : "if (act) {");
        if (std::any_of(slots.begin(), slots.end(), [](const Slot &s) { return s.pred_sel != 0; }))
            line("    bool old_pred = pred;");
        for (size_t n = 0; n < slots.size(); n++) line(format("    float t%zu = %s;", n, slots[n].value.c_str()));
        for (size_t n = 0; n < slots.size(); n++) {
            const Slot &slot = slots[n];
            if (slot.pred_sel) line(slot.pred_sel == 2 ? "    if (!old_pred) {" : "    if (old_pred) {");
            if (slot.write) {
                index_mode = slot.index_mode;
                std::string dest = std::to_string(slot.dst) + (slot.relative ? index(false) : "");
                std::string guard = register_draw && slot.relative ? "if (uint(" + dest + ") < 128u) " : "";
                line(format("    %sR[%s].%c = t%zu;", guard.c_str(), dest.c_str(), kChannels[slot.channel], n));
            }
            if (slot.to_scalar) line(format("    PS = t%zu;", n));
            else line(format("    PV.%c = t%zu;", kChannels[slot.channel], n));
            if (!slot.after.empty()) line("    " + slot.after);
            // AR comes from the evaluated value, since the slot may have overwritten its source. Without register
            // draws every relative access reads AR.x.
            if (slot.ar != Slot::ArNone)
                line(format(slot.ar == Slot::ArFromValue ? "    AR.%c = floatBitsToInt(t%zu);"
                                                            : "    AR.%c = clamp(floatBitsToInt(t%zu), -256, 255);",
                            register_draw ? kChannels[slot.channel] : 'x', n));
            if (slot.update_pred) line(format("    pred = t%zu == 0.0;", n));
            if (slot.update_exec) line(format("    act = t%zu == 0.0;", n));
            if (slot.pred_sel) line("    }");
        }
        line("}");
    }

    void alu_clause(uint32_t w0, uint32_t w1) {
        uint32_t addr = w0 & 0x3FFFFF, count = ((w1 >> 18) & 0x7F) + 1;
        if ((uint64_t(addr) + count) * 8 > size) { fail("ALU clause range"); return; }
        kcache_bank[0] = (w0 >> 22) & 15;
        kcache_bank[1] = (w0 >> 26) & 15;
        kcache_mode[0] = w0 >> 30;
        kcache_mode[1] = w1 & 3;
        kcache_addr[0] = (w1 >> 2) & 0xFF;
        kcache_addr[1] = (w1 >> 10) & 0xFF;
        // R700 samples EXEC at clause entry. PRED_SET can change EXEC for the
        // following CF instruction while later groups in this clause still run.
        if (register_draw) line(whole_quad(w1) ? "{ bool clauseActive = quad_active(act);" : "{ bool clauseActive = act;");
        for (uint32_t slot = 0; slot < count;) {
            // A group runs to the instruction marked last. Its literal values follow it.
            uint32_t length = 0, literal_words = 0;
            for (;; length++) {
                if (slot + length >= count) {
                    fail("unterminated group");
                    return;
                }
                uint32_t v0 = word((addr + slot + length) * 2), v1 = word((addr + slot + length) * 2 + 1);
                bool three = ((v1 >> 15) & 7) != 0;
                auto note = [&](uint32_t select, uint32_t channel) {
                    if (select == 253) literal_words = std::max(literal_words, channel + 1);
                };
                note(v0 & 0x1FF, (v0 >> 10) & 3);
                note((v0 >> 13) & 0x1FF, (v0 >> 23) & 3);
                if (three) note(v1 & 0x1FF, (v1 >> 10) & 3);
                if (v0 >> 31) break;
            }
            length++;
            uint32_t literals[4] = {};
            for (uint32_t n = 0; n < literal_words; n++) literals[n] = word((addr + slot + length) * 2 + n);
            alu_group((addr + slot) * 2, length, literals);
            slot += length + (literal_words + 1) / 2;
        }
        if (register_draw) line("}");
    }

    void texture_cf(uint32_t lo, uint32_t hi, unsigned count) {
        bool mask = register_draw && !vertex && (hi & ((1u << 30) | (1u << 22)));
        if (mask) line("{ bool saved = act; act = " + cf_condition(hi) + ";");
        tex_clause(lo, count);
        if (mask) line("act = saved; }");
    }

    void vertex_clause(uint32_t addr, uint32_t count) {
        if (use_ring_fetch()) return tex_clause(addr, count);
        if (!vertex || !register_draw || !vulkan_abi || uint64_t(addr) * 8 + uint64_t(count) * 16 > size) {
            fail("unsupported vertex fetch clause");
            return;
        }
        for (uint32_t n = 0; n < count; ++n) {
            const auto pos = (addr + n * 2) * 2;
            const auto w0 = word(pos), w1 = word(pos+1), w2 = word(pos+2);
            const auto fetch = detail::vertex_fetch(w0, w1, w2);
            if (fetch.buffer >= 16 || !fetch.format) { fail("vertex fetch descriptor"); continue; }
            const auto it = std::find(vertex_fetches.begin(), vertex_fetches.end(), fetch);
            const auto index = uint32_t(it - vertex_fetches.begin());
            if (it == vertex_fetches.end()) vertex_fetches.push_back(fetch);
            const auto src = (w0 >> 16) & 127u, dst = w1 & 127u;
            touch(src); touch(dst);
            if (!emit_glsl) continue;
            line(format("if (act && has_bda(push.fetch_records) && kVertexFetchBase + %uu < push.fetch_record_count) {", index));
            line(format("    FetchRecord rec = FetchRecordSpan(push.fetch_records).recs[kVertexFetchBase + %uu];", index));
            line(format("    vec4 value = pull_attribute(rec, floatBitsToInt(R[%u].%c), 0u);", src, kChannels[(w0 >> 24) & 3u]));
            for (unsigned k = 0; k < 4; ++k) {
                const auto sel = (w1 >> (9 + 3*k)) & 7u;
                if (sel >= 6) continue;
                const char *one = ((w1 >> 28) & 3u) == 1 ? "intBitsToFloat(1)" : "1.0";
                const auto value = sel < 4 ? format("value.%c", kChannels[sel]) : sel == 5 ? one : "0.0";
                line(format("    R[%u].%c = %s;", dst, kChannels[k], value.c_str()));
            }
            line("}");
        }
    }

    void tex_clause(uint32_t addr, uint32_t count) {
        if (uint64_t(addr) * 8 + uint64_t(count) * 16 > size) { fail("TEX clause range"); return; }
        for (uint32_t n = 0; n < count; n++) {
            uint32_t w0 = word((addr + n * 2) * 2), w1 = word((addr + n * 2) * 2 + 1), w2 = word((addr + n * 2) * 2 + 2);
            uint32_t op = w0 & 31, unit = (w0 >> 8) & 0xFF, src = (w0 >> 16) & 0x7F, dst = w1 & 0x7F;
            if (op == 0 && unit == 159 && (ring_stage == RingStage::Copy || ring_stage == RingStage::Geometry)) {
                unsigned fmt = (w1 >> 22) & 63;
                if (((w0 >> 5) & 3) != 2 || (w2 & 0x30003) || (fmt != 0x23 && !(w1 & (1 << 21))) ||
                    (w0 & (1u << 23)) || (w1 & (1u << 7))) { fail("ring fetch descriptor"); continue; }
                use.ring_read = true;
                touch(src); touch(dst);
                if (!emit_glsl) continue;
                line(format("if (act) { uint addr = floatBitsToUint(R[%u].%c) + %uu; vec4 fetched;",
                            src,kChannels[(w0 >> 24) & 3],(w2 & 65535)/4));
                for (unsigned k = 0; k < 4; k++)
                    line(vulkan_abi ? format("fetched.%c = read_block(15u, int((addr+%uu)/4u))[(addr+%uu)%%4u];",kChannels[k],k,k)
                                    : format("fetched.%c = VB15(int((addr+%uu)/4u))[(addr+%uu)%%4u];",kChannels[k],k,k));
                for (unsigned k = 0; k < 4; k++) {
                    unsigned sel = (w1 >> (9 + k*3)) & 7;
                    if (sel < 6) line(format("R[%u].%c = ",dst,kChannels[k]) +
                                      (sel < 4 ? format("fetched.%c;",kChannels[sel]) : sel == 5 ? "1.0;" : "0.0;"));
                }
                line("}");
                continue;
            }
            // VTX_FETCH from a uniform block (buffer 128..143) for dynamically indexed arrays such as bone matrices.
            if (op == 0x00 && ((w0 >> 5) & 3) == 2 && unit >= 128 && unit < 144) {
                uint32_t block = unit - 128 + (register_draw ? 16 : 0);
                uint32_t src_sel = (w0 >> 24) & 3;
                uint32_t offset = (w2 & 0xFFFF) / 16;
                use.blocks |= 1u << block;
                use.block_entries[block] = 4096;
                touch(src);
                touch(dst);
                if (!emit_glsl) continue;
                line("if (act) {");
                line(vulkan_abi ? format("    vec4 t = read_block(%uu, floatBitsToInt(R[%u].%c) + %u);",
                                         block, src, kChannels[src_sel], offset)
                                : format("    vec4 t = %cB%u(floatBitsToInt(R[%u].%c) + %u);",
                                         vertex ? 'V' : 'P', block, src, kChannels[src_sel], offset));
                for (uint32_t k = 0; k < 4; k++) {
                    uint32_t select = (w1 >> (9 + 3 * k)) & 7;
                    if (select == 7) continue;
                    std::string value = select < 4 ? format("t.%c", kChannels[select]) : select == 5 ? "1.0" : "0.0";
                    line(format("    R[%u].%c = %s;", dst, kChannels[k], value.c_str()));
                }
                line("}");
                continue;
            }
            if (vertex && unit >= 160 && unit < 176) unit -= 160;
            const bool zero = vulkan_abi && register_draw && !vertex && detail::tex_zero_result(op, w0, w1);
            if (op == 0x0E) {
                if (unit >= 16) { fail(format("texture unit %u out of range", unit)); continue; }
                uint32_t select = (w2 >> 20) & 7;
                if (select < 4) touch(src);
                if (w0 & (1u << 23)) approximate("TEX relative register");
                cube_index_mask |= 1u << unit;
                if (emit_glsl) {
                    std::string value = select < 4 ? format("R[%u].%c", src, kChannels[select]) : select == 5 ? "1.0" : "0.0";
                    line(format("if (act) cubeIndex%u = %s;", unit, value.c_str()));
                }
                if (!zero) continue;
            }
            if (zero) {
                touch(dst);
                const char *one = "1.0";
                if (unit < abi::kMaxTextureUnits && detail::tex_typed_one(op, w1)) {
                    const auto vc = resolve_view_class(unit, false);
                    typed_constant_mask |= uint16_t(1u << unit);
                    if (vc.numeric != abi::NumericClass::Float) one = "intBitsToFloat(1)";
                }
                if (!emit_glsl) continue;
                line("if (act) {");
                for (unsigned k = 0; k < 4; ++k) {
                    const unsigned sel = (w1 >> (9 + 3*k)) & 7u;
                    if (sel >= 6) continue;
                    line(format("    R[%u].%c = %s;",dst,kChannels[k],sel == 5 ? one : "0.0"));
                }
                line("}");
                continue;
            }
            bool get_gradient = op == 7 || op == 8, set_gradient = op == 11 || op == 12;
            bool gradient = register_draw && (get_gradient || set_gradient);
            if (!gradient && unit >= 16) {
                fail(format("texture unit %u out of range", unit));
                continue;
            }
            if (!gradient) use.samplers |= 1u << unit;
            touch(src);
            touch(dst);
            bool load = op == 0x03, query = detail::tex_size_query(op);
            // GATHER4 ignores the instruction bias for both signs.
            const bool gradient_lod = op == 0x06 && !vertex && vulkan_abi && resolve_view_class(unit, false).gradient_lod();
            if (((w1 >> 21) & 0x7F) && op != 0x0F && !gradient_lod && !detail::tex_measured_bias(op))
                approximate("TEX instruction LOD bias");
            if ((w0 & (1 << 23)) || (w1 & (1 << 7))) approximate("TEX relative register");
            bool compare = op >= 0x18 && op <= 0x1F;
            if (!vulkan_abi && !gradient && !query) {
                (compare ? use.compare_samplers : use.plain_samplers) |= 1u << unit;
                if (use.compare_samplers & use.plain_samplers) fail(format("mixed shadow and data sampler %u", unit));
            } else if (!gradient && !query) {
                (compare ? use.compare_samplers : use.plain_samplers) |= 1u << unit;
            }
            uint32_t sampler_unit = abi::kSamplerlessSlot;
            if (!gradient && !load && !query) {
                if (register_draw) {
                    sampler_unit = (w2 >> 15) & 31;
                    if (sampler_unit >= 16 || (!vulkan_abi && (use.sampled & (1u << unit)) && use.sampler_ids[unit] != sampler_unit)) {
                        fail(format("resource %u requires sampler %u", unit, sampler_unit));
                        continue;
                    }
                    use.sampled |= 1u << unit;
                    use.sampler_ids[unit] = sampler_unit;
                } else {
                    sampler_unit = unit;
                }
            }
            const bool native_texels = load || query || op == 0x0F || ((w1 >> 28) & 3u) != 3u ||
                                       (register_draw && (w2 & 0x7fff));
            if (!emit_glsl) {
                if (gradient) {
                    if (!set_gradient && vertex) fail("gradient query in vertex stage");
                    continue;
                }
                if (vulkan_abi) {
                    abi::ViewClass vc = resolve_view_class(unit, compare).instruction_view(op);
                    if (!vc.is_valid()) {
                        fail(format("invalid view class on texture unit %u", unit));
                        continue;
                    }
                    if (vc.dim == abi::ViewDim::D2 && vc.msaa && vc.aspect == abi::ViewAspect::Color && !load && !query)
                        vc.msaa = false;
                    if (vc.dim == abi::ViewDim::D2Array && vc.msaa && !load && !query) {
                        fail("filtered multisample array");
                        continue;
                    }
                    if (vc.dim == abi::ViewDim::D2 && vc.msaa && !load && !query) {
                        fail("filtered multisample depth/stencil");
                        continue;
                    }
                    if (const char *error = tex_view_error(op, vc, vertex)) {
                        fail(error);
                        continue;
                    }
                    bool half_offset = false;
                    if (register_draw && !query && (w2 & 0x7FFF)) {
                        auto texel_offset = [&](unsigned shift) {
                            int bits = (w2 >> shift) & 31;
                            return bits >= 16 ? bits - 32 : bits;
                        };
                        int x = texel_offset(0), y = texel_offset(5), z = vc.dim == abi::ViewDim::D3 ? texel_offset(10) : 0;
                        if (vc.is_cube()) approximate("cube TEX offset");
                        half_offset = !vc.is_cube() && !load && (((x | y | z) & 1) ||
                                      (vc.dim == abi::ViewDim::D3 && (op == 0x13 || op == 0x17)));
                    }
                    const auto idx = record_vk_texture(unit, sampler_unit, vc, compare, op, w1);
                    vk_textures[idx].native_texels |= native_texels || (vc.dim == abi::ViewDim::D3 && !(w1 & (1u << 30)));
                    vk_textures[idx].level_zero_only &= (op == 0x13 || op == 0x17) && detail::tex_lod_bias(op, w1) == 0;
                    vk_textures[idx].half_offset |= half_offset;
                    vk_textures[idx].size_query |= query && !vc.msaa && vc.dim == abi::ViewDim::D2;
                    vk_textures[idx].lod_query |= gradient_lod;
                    if (!tex_supported(op)) fail(format("texture instruction %02X", op));
                    else if (tex_gradients(op) && !((w1 >> 28) & 1)) approximate("unnormalized user gradients");
                    continue;
                }
            }
            auto source_component = [&](uint32_t component, bool integer) -> std::string {
                uint32_t select = (w2 >> (20 + 3 * component)) & 7;
                if (select < 4)
                    return format(integer ? "floatBitsToInt(R[%u].%c)" : "R[%u].%c", src, kChannels[select]);
                if (integer) return select == 5 ? "1" : "0";
                return select == 5 ? "1.0" : "0.0";
            };
            std::string coords = load ? "ivec4(" : "vec4(";
            for (uint32_t k = 0; k < 4; k++) {
                coords += (k ? ", " : "");
                coords += source_component(k, load);
            }
            coords += ")";
            if (gradient) {
                bool horizontal = op == 7 || op == 11;
                if (set_gradient)
                    line(std::string("if (act) ") + (horizontal ? "gradH" : "gradV") + " = " + coords + ";");
                else {
                    if (vertex) { fail("gradient query in vertex stage"); continue; }
                    // The console's coarse derivative is the fine one of the quad's top-left pixel, which
                    // Vulkan's coarse derivative need not be. Without quad operations, the fine derivative across
                    // the quad's other axis of the first row's (column's) negated value and 0 elsewhere moves it
                    // to every pixel exactly.
                    line("#ifdef RECOMP_QUAD_DERIVATIVES");
                    line("{ vec4 t = subgroupQuadBroadcast(" + std::string(horizontal ? "dFdxFine(" : "dFdyFine(") + coords + "), 0u); if (act) {");
                    line("#else");
                    line(std::string("{ vec4 w = ") + (horizontal ? "dFdxFine(" : "dFdyFine(") + coords + "); bool first = (uint(gl_FragCoord." +
                         (horizontal ? "y" : "x") + ") & 1u) == 0u;");
                    line(std::string("  vec4 t = ") + (horizontal ? "dFdyFine" : "dFdxFine") + "(first ? -w : vec4(0.0)); if (act) {");
                    line("#endif");
                    for (unsigned k = 0; k < 4; ++k) {
                        unsigned sel = (w1 >> (9 + 3*k)) & 7;
                        if (sel < 6) line(format("R[%u].%c = %s;", dst, kChannels[k],
                            sel < 4 ? format("t.%c", kChannels[sel]).c_str() : sel == 5 ? "1.0" : "0.0"));
                    }
                    line("} }");
                }
                continue;
            }
            if (vulkan_abi) {
                abi::ViewClass vc = resolve_view_class(unit, compare).instruction_view(op);
                if (!vc.is_valid()) {
                    fail(format("invalid view class on texture unit %u", unit));
                    continue;
                }
                // Filtered reads of 2D multisample color use a single-sample view, as the control did.
                if (vc.dim == abi::ViewDim::D2 && vc.msaa && vc.aspect == abi::ViewAspect::Color && !load && !query)
                    vc.msaa = false;
                if (vc.dim == abi::ViewDim::D2Array && vc.msaa && !load && !query) {
                    fail("filtered multisample array");
                    continue;
                }
                if (vc.dim == abi::ViewDim::D2 && vc.msaa && !load && !query) {
                    fail("filtered multisample depth/stencil");
                    continue;
                }
                if (const char *error = tex_view_error(op, vc, vertex)) {
                    fail(error);
                    continue;
                }
                std::string offset;
                // Offsets are in half texels. Odd ones cannot be a constant offset and shift the coordinates instead,
                // except for LD, which reads offset >> 1 texels away.
                int half_x = 0, half_y = 0, half_z = 0;
                if (register_draw && !query && (w2 & 0x7FFF)) {
                    auto texel_offset = [&](unsigned shift) {
                        int bits = (w2 >> shift) & 31;
                        return bits >= 16 ? bits - 32 : bits;
                    };
                    int x = texel_offset(0), y = texel_offset(5), z = vc.dim == abi::ViewDim::D3 ? texel_offset(10) : 0;
                    if (vc.is_cube()) approximate("cube TEX offset");
                    else if (!load && (((x | y | z) & 1) || (vc.dim == abi::ViewDim::D3 && (op == 0x13 || op == 0x17))))
                        half_x = x, half_y = y, half_z = z;
                    else offset = vc.dim == abi::ViewDim::D3 ? format("ivec3(%d,%d,%d)", x >> 1, y >> 1, z >> 1)
                                                             : format("ivec2(%d,%d)", x >> 1, y >> 1);
                }
                uint32_t rec_idx = record_vk_texture(unit, sampler_unit, vc, compare, op, w1);
                vk_textures[rec_idx].native_texels |= native_texels || (vc.dim == abi::ViewDim::D3 && !(w1 & (1u << 30)));
                vk_textures[rec_idx].level_zero_only &= (op == 0x13 || op == 0x17) && detail::tex_lod_bias(op, w1) == 0;
                vk_textures[rec_idx].half_offset |= (half_x | half_y | half_z) != 0;
                vk_textures[rec_idx].size_query |= query && !vc.msaa && vc.dim == abi::ViewDim::D2;
                vk_textures[rec_idx].lod_query |= gradient_lod;
                const bool broadcast_depth = compare && vc.unorm_shadow_rrrr && !vk_textures[rec_idx].half_offset;
                const char *arr = vk_image_array_name(vc);
                std::string img_slot_expr = format("%s[tr.image_slot]", arr);
                const char *sampler_prefix = vc.numeric == abi::NumericClass::SInt ? "isampler"
                                           : vc.numeric == abi::NumericClass::UInt ? "usampler" : "sampler";
                const char *sampler_dim = vc.dim == abi::ViewDim::CubeArray ? "CubeArray"
                                        : vc.dim == abi::ViewDim::Cube ? "Cube"
                                        : vc.dim == abi::ViewDim::D2Array ? "2DArray"
                                        : vc.dim == abi::ViewDim::D3 ? "3D" : "2D";
                std::string combined = compare
                    ? format("sampler%sShadow(%s, uShadowSamplers[tr.sampler_slot])", sampler_dim, img_slot_expr.c_str())
                    : format("%s%s(%s, uSamplers[tr.sampler_slot])", sampler_prefix, sampler_dim, img_slot_expr.c_str());
                const char *suffix = offset.empty() ? "" : "Offset";
                std::string offset_arg = offset.empty() ? "" : ", " + offset;
                const char *swizzle = vc.dim == abi::ViewDim::D2 ? "xy" : vc.dim == abi::ViewDim::Cube ? "xyz)" : "xyz";
                const char *cube = vc.dim == abi::ViewDim::Cube ? "cube_direction(" : "";
                std::string coord_expr = format("%sc.%s", cube, swizzle);
                if (vc.dim == abi::ViewDim::CubeArray)
                    coord_expr = format("vec4(cube_direction(c.xyz), cubeIndex%u)", unit);
                std::string args = combined + ", " + coord_expr;
                const float lod_bias = detail::tex_lod_bias(op, w1);
                const bool volume_lod = detail::explicit_volume_lod(vc, op);
                auto biased = [&](const std::string &level) {
                    return lod_bias != 0.0f ? "(" + level + format(" + %.4f)", lod_bias) : level;
                };
                auto lod = [&](const std::string &level) {
                    return std::string("textureLod") + suffix + "(" + args + ", " + (volume_lod ? "volumeLod" : biased(level)) + offset_arg + ")";
                };
                const std::string bias_arg = lod_bias != 0.0f ? format(", %.4f", lod_bias) : "";
                std::string fetch;
                bool int_result = vc.numeric != abi::NumericClass::Float;
                switch (op) {
                case 0x03: {
                    if (vc.msaa) {
                        std::string xy = offset.empty() ? "c.xy" : "c.xy + " + offset;
                        // Depth views read sample 0 to match the control (M15); not confirmed on hardware.
                        const char *sample = vc.aspect == abi::ViewAspect::Depth ? "0" : "c.w";
                        if (vc.dim == abi::ViewDim::D2Array)
                            fetch = format("texelFetch(%s, ivec3(%s, c.z), %s)", img_slot_expr.c_str(), xy.c_str(), sample);
                        else
                            fetch = format("texelFetch(%s, %s, %s)", img_slot_expr.c_str(), xy.c_str(), sample);
                    } else {
                        fetch = std::string("texelFetch") + suffix + "(" + img_slot_expr + ", " + coord_expr + ", c.w" + offset_arg + ")";
                    }
                    break;
                }
                case 0x04: case 0x05: break;
                case 0x0F: break;
                case 0x10:
                    fetch = vertex ? lod("0.0") : std::string("texture") + suffix + "(" + args + offset_arg + bias_arg + ")";
                    break;
                case 0x06: {
                    // GET_LOD returns the computed LOD in x and z and the clamped one in y and w.
                    const std::string lod_coord = vc.dim == abi::ViewDim::D2Array ? "c.xy"
                                                : vc.dim == abi::ViewDim::CubeArray ? "cube_direction(c.xyz)" : coord_expr;
                    fetch = vertex ? "vec4(0.0)" : "vec4(textureQueryLod(" + combined + ", " + lod_coord + ").yxyx)";
                    int_result = false;
                    break;
                }
                case 0x11: case 0x15: fetch = lod("c.w"); break;
                case 0x12:
                    fetch = vertex ? lod("c.w") : std::string("texture") + suffix + "(" + args + offset_arg + ", " + biased("c.w") + ")";
                    break;
                case 0x13: case 0x17: fetch = lod("0.0"); break;
                case 0x14: case 0x16: {
                    std::string axes = vc.dim == abi::ViewDim::D3 ? "xyz" : "xy";
                    // A bias on user gradients scales them, which moves the LOD by the same amount.
                    std::string scale = op == 0x16 ? " * exp2(c.w)" : "";
                    fetch = "textureGrad" + std::string(suffix) + "(" + args + ", gradH." + axes + scale + ", gradV." + axes +
                            scale + offset_arg + ")";
                    if (!((w1 >> 28) & 1)) approximate("unnormalized user gradients");
                    break;
                }
                case 0x18: case 0x19: case 0x1A: case 0x1B: case 0x1C: case 0x1D: case 0x1E: case 0x1F: {
                    const std::string dref = "c.w";
                    args = combined + (vc.dim == abi::ViewDim::D2Array ? ", vec4(c.xyz, " + dref + ")"
                                     : vc.dim == abi::ViewDim::Cube ? ", vec4(cube_direction(c.xyz), " + dref + ")"
                                     : vc.dim == abi::ViewDim::CubeArray ? ", " + coord_expr + ", " + dref
                                     : ", vec3(c.xy, " + dref + ")");
                    const char *zero = vc.dim == abi::ViewDim::Cube ? "vec3(0)" : "vec2(0)";
                    const bool level = op == 0x19 || op == 0x1D || (op == 0x1A && vertex);
                    // GLSL has no bias argument for array shadow samplers.
                    const bool bias_overload = vc.dim == abi::ViewDim::D2 || vc.is_cube();
                    if (op == 0x18 && !vertex && lod_bias != 0.0f && !bias_overload) approximate("TEX instruction LOD bias");
                    if ((op == 0x18 || op == 0x1A) && !vertex)
                        fetch = "texture" + std::string(suffix) + "(" + args + offset_arg +
                                (op == 0x1A ? ", " + biased("c.z") + ")" : (bias_overload ? bias_arg : "") + ")");
                    else if (op == 0x1C || op == 0x1E) {
                        std::string scale = op == 0x1E ? " * exp2(c.z)" : "";
                        fetch = "textureGrad" + std::string(suffix) + "(" + args + ", gradH.xy" + scale + ", gradV.xy" + scale +
                                offset_arg + ")";
                        if (!((w1 >> 28) & 1)) approximate("unnormalized user gradients");
                    } else if (vc.dim == abi::ViewDim::D2) fetch = lod(level ? "c.z" : "0.0");
                    else if (vc.dim == abi::ViewDim::CubeArray) fetch = lod("0.0");
                    // GLSL has no explicit-LOD compare for arrays and cubes; zero gradients select level 0.
                    else {
                        if (lod_bias != 0.0f) approximate("TEX instruction LOD bias");
                        fetch = "textureGrad" + std::string(suffix) + "(" + args + ", " + zero + ", " + zero + offset_arg + ")";
                    }
                    fetch = "vec4(" + fetch + ")";
                    break;
                }
                default:
                    fail(format("texture instruction %02X", op));
                    continue;
                }
                bool implicit = register_draw && !vertex && (op == 0x06 || op == 0x10 || op == 0x12 || op == 0x18 || op == 0x1A);
                const bool minor = implicit && detail::implicit_lod_2d(vc, op);
                auto minor_or = [&](const std::string &value, const std::string &normal) {
                    return minor ? "(\n#ifdef RECOMP_MINOR_AXIS\nminorAxis ? " + value + " :\n#endif\n" + normal + ")" : normal;
                };
                line(implicit ? "{" : "if (act) {");
                line(format("    TextureRecord tr = read_tex_record(%uu);", rec_idx));
                const bool array_layer = vc.dim == abi::ViewDim::D2Array && op >= 0x10 && op <= 0x1F && !vc.msaa;
                if (query) {
                    const char *depth = (vc.dim == abi::ViewDim::D3 || vc.dim == abi::ViewDim::D2Array || vc.dim == abi::ViewDim::CubeArray) ? "" : ", 0";
                    if (vc.msaa) {
                        // The sample query indexes samples, while RESINFO indexes the single mip.
                        const auto count = op == 0x05 ? "textureSamples(" + img_slot_expr + ")" : "1";
                        line(format("    ivec4 info = ivec4(textureSize(%s)%s, %s);", img_slot_expr.c_str(), depth, count.c_str()));
                        line("    if (uint(" + source_component(3, true) + ") >= uint(info.w)) info.xyz = ivec3(0);");
                    } else {
                        line(format("    int levels = textureQueryLevels(%s);", img_slot_expr.c_str()));
                        line("    int raw_mip = " + source_component(3, true) + ";");
                        line(format("    ivec4 info = ivec4(textureSize(%s, clamp(raw_mip, 0, levels - 1))%s, levels);",
                                    img_slot_expr.c_str(), depth));
                        // A mip outside the view returns a zero size.
                        line("    if (uint(raw_mip) >= uint(levels)) info.xyz = ivec3(0);");
                        if (vc.dim == abi::ViewDim::D2)
                            line(format("    if ((tr.map.z & %uu) != 0u && info.x != 0) info.y = int(tr.map.z >> %uu);",
                                        abi::kTexMap1D, abi::kTexMap1DSlicesShift));
                        if (vc.dim == abi::ViewDim::CubeArray) line("    info.z = 0;");
                        if (op == 0x05) line("    info.w = 1;");
                    }
                    line("    vec4 t = intBitsToFloat(info);");
                } else {
                    line(std::string(load ? "    ivec4 c = " : "    vec4 c = ") + coords + ";");
                    // Normalize the operand order so the comparison below always reads its reference from w.
                    if (tex_compare_level(op)) line("    c.zw = c.wz;");
                    if (broadcast_depth) {
                        line("    c.w = clamp(c.w, 0.0, 1.0);");
                    } else if (compare) {
                        line(format("    if ((tr.map.z & %uu) != 0u) c.w = clamp(c.w, 0.0, 1.0);", abi::kTexMapClampDref));
                    }
                    if (!load && !vc.is_cube()) {
                        const unsigned axes = vc.dim == abi::ViewDim::D3 ? 3 : 2;
                        for (unsigned axis = 0; axis < axes; ++axis) {
                            if (w1 & (1u << (28+axis))) continue;
                            const char lane = kChannels[axis];
                            line(format("    c.%c /= float(textureSize(%s%s).%c);", lane, img_slot_expr.c_str(), vc.msaa ? "" : ", 0", lane));
                        }
                    }
                    if (minor) {
                        line("#ifdef RECOMP_MINOR_AXIS");
                        line(format("    bool minorAxis = (tr.map.z & %uu) != 0u;", abi::kTexMapMinorAxis));
                        line("    vec2 size = vec2(textureSize(" + img_slot_expr + ", 0));");
                        line("    vec2 dx = dFdxFine(c.xy) * size, dy = dFdyFine(c.xy) * size;");
                        line("    float minorLod = 0.5 * log2(max(min(dot(dx,dx), dot(dy,dy)), 1e-30));");
                        line("    float minorBiased = minorLod + float(int(tr.map.w) >> 20) / 64.0;");
                        line("#endif");
                        auto sample = lod(op == 0x12 ? "minorLod + c.w" : op == 0x1A ? "minorLod + c.z" : "minorLod");
                        fetch = minor_or(compare ? "vec4(" + sample + ")" : sample, fetch);
                    }
                    if ((half_x | half_y | half_z) || volume_lod) {
                        // Half offsets and point Z need the dimensions of the sampled level.
                        std::string level;
                        if (op == 0x11 || op == 0x15 || (op == 0x12 && vertex)) level = "c.w";
                        else if (op == 0x19 || op == 0x1D || (op == 0x1A && vertex)) level = "c.z";
                        else if ((op == 0x10 || op == 0x12 || op == 0x18 || op == 0x1A) && !vertex) {
                            level = "textureQueryLod(" + combined + (vc.dim == abi::ViewDim::D3 ? ", c.xyz).y" : ", c.xy).y");
                            level = minor_or("minorBiased", level);
                            if (op == 0x12) level += " + c.w";
                            if (op == 0x1A) level += " + c.z";
                        } else if (tex_gradients(op)) {
                            const std::string axes = vc.dim == abi::ViewDim::D3 ? "xyz" : "xy";
                            const std::string size = format("vec%zu(textureSize(%s, 0).%s)", axes.size(), img_slot_expr.c_str(), axes.c_str());
                            level = "log2(max(length(gradH." + axes + " * " + size + "), length(gradV." + axes + " * " + size + ")))";
                            if (op == 0x16) level += " + c.w";
                            if (op == 0x1E) level += " + c.z";
                        }
                        if (level.empty()) level = "0.0";
                        // The sampler LOD limits clamp the level before the nearest one is picked.
                        line(format("    uint lod_lim = tr.map.y >> %uu; float lod_lo = float(lod_lim & 1023u) / 64.0;",
                                    abi::kTexMapLodLimitsShift));
                        level = biased(level);
                        if (volume_lod) {
                            line(format("    bool pointZ = (tr.map.w & %uu) != 0u;", 4u << abi::kTexMapVolumePointShift));
                            line("    float volumeLod = " + level + ";");
                            level = "volumeLod + float(int(tr.map.w) >> 20) / 64.0";
                        }
                        line("    float sampleLevel = clamp(" + level + ", lod_lo, max(lod_lo, float((lod_lim >> 10) & 1023u) / 64.0));");
                        // Latte rounds the LOD to 1/64 before choosing the nearest mip.
                        line(format("    int lvl = int(clamp(floor(sampleLevel + %s), 0.0, float(textureQueryLevels(%s) - 1)));",
                                    volume_lod ? "(pointZ ? 0.5 + 1.0/128.0 : 0.5)" : "0.5", img_slot_expr.c_str()));
                        if (half_x || half_y)
                            line(format("    c.xy += vec2(%.1f, %.1f) / vec2(textureSize(%s, lvl).xy);",
                                        half_x * 0.5, half_y * 0.5, img_slot_expr.c_str()));
                        if (half_z)
                            line(format("    c.z += %.1f / float(textureSize(%s, lvl).z);", half_z * 0.5, img_slot_expr.c_str()));
                        if (volume_lod) {
                            line("    if (pointZ) {");
                            line("        volumeLod = max(float(lvl), min(sampleLevel, 0.25));");
                            line(format("        float depth = float(textureSize(%s, lvl).z);", img_slot_expr.c_str()));
                            line("        float tap = floor(roundEven(c.z * (depth * 64.0)) / 64.0) + 0.5;");
                            const float dz = offset.empty() ? 0.f : detail::tex_layer_offset(w2);
                            line(format("        if ((tr.map.w & %uu) != 0u) tap = abs(tap + %.1f) - %.1f;",
                                        4u << abi::kTexMapVolumeMirrorShift, dz, dz));
                            line("        c.z = tap / depth;");
                            line("    }");
                        }
                    }
                    if (array_layer) {
                        // Latte selects the containing slice on a 1/64 grid. Vulkan rounds to the nearest layer.
                        line(format("    int layers = textureSize(%s, 0).z;", img_slot_expr.c_str()));
                        line(format("    uint wrapZ = (tr.map.w >> %uu) & 7u;", abi::kTexMapLayerWrapShift));
                        if (w1 & (1u << 30)) line("    c.z *= float(layers);");
                        else line("    if (wrapZ == 0u) wrapZ = 2u;");
                        if (register_draw && detail::tex_layer_offset(w2))
                            line(format("    c.z += %.1f;", detail::tex_layer_offset(w2)));
                        line("    int slice = border_index(int(roundEven(c.z * 64.0)) >> 6, layers, wrapZ);");
                        line("    c.z = float(slice);");
                    }
                    if (((op == 0x13 || op == 0x17) && vc.is_cube()) || (op == 0x0F && vc.cube_linear_gather)) {
                        line("    c.xy = clamp(c.xy, vec2(1.0), vec2(2.0));");
                        // Cube coordinates start at one. The face clamp precedes texel normalization.
                        for (unsigned axis = 0; axis < 2; ++axis) {
                            if (w1 & (1u << (28+axis))) continue;
                            const char lane = kChannels[axis];
                            line(format("    c.%c = 1.0 + (c.%c - 1.0) / float(textureSize(%s, 0).%c);",
                                        lane, lane, img_slot_expr.c_str(), lane));
                        }
                        if (vc.is_cube() && lod_bias == 0) {
                            line(format("    vec2 faceGrid = vec2(textureSize(%s, 0).xy) * 64.0;", img_slot_expr.c_str()));
                            line("    c.xy = 1.0 + roundEven((c.xy - 1.0) * faceGrid) / faceGrid;");
                        }
                    }
                    if ((op == 0x13 || op == 0x17) && lod_bias == 0 && vc.dim == abi::ViewDim::D3) {
                        line(format("    vec3 size = vec3(textureSize(%s, 0));", img_slot_expr.c_str()));
                        line("    vec3 pos = roundEven(c.xyz * (size * 64.0)) / 64.0;");
                        line(format("    bvec3 point = notEqual(uvec3(tr.map.w >> %uu) & uvec3(1,2,4), uvec3(0));", abi::kTexMapVolumePointShift));
                        line("    pos = mix(pos, floor(pos) + 0.5, point);");
                        line(format("    bvec3 mirror = notEqual(uvec3(tr.map.w >> %uu) & uvec3(1,2,4), uvec3(0));", abi::kTexMapVolumeMirrorShift));
                        line(format("    bvec3 edge = notEqual(uvec3(tr.map.w >> %uu) & uvec3(1,2,4), uvec3(0));", abi::kTexMapVolumeClampShift));
                        line("    c.xyz = mix(pos, max(abs(pos), vec3(0.5)), mirror) / size;");
                        line("    c.xyz = mix(c.xyz, clamp(c.xyz, 0.0, 1.0), edge);");
                    }
                }
                if (op == 0x0F && vc.cube_linear_gather) {
                    line("    vec4 t = textureLod(" + args + ", 0.0);");
                } else if (op == 0x0F) {
                    const char *gather_type = vc.numeric == abi::NumericClass::SInt ? "ivec4"
                                            : vc.numeric == abi::NumericClass::UInt ? "uvec4" : "vec4";
                    auto gather = [&](unsigned k) {
                        return format("textureGather%s(%s%s, %u)", suffix, args.c_str(), offset_arg.c_str(), k);
                    };
                    // The hardware returns (x+1,y), (x,y+1), (x+1,y+1), (x,y); GLSL returns (x,y+1), (x+1,y+1), (x+1,y), (x,y).
                    line(format("    %s tg; switch ((tr.map.w >> %uu) & 7u) {", gather_type, abi::kTexMapGatherShift));
                    for (unsigned k = 1; k < 4; ++k) line(format("    case %uu: tg = %s.zxyw; break;", k, gather(k).c_str()));
                    if (!int_result) {
                        line(format("    case %uu: tg = vec4(dot(%s, vec4(0.25)), dot(%s, vec4(0.25)), dot(%s, vec4(0.25)), "
                                    "dot(%s, vec4(0.25))); break;", abi::kTexGatherAverage, gather(0).c_str(),
                                    gather(1).c_str(), gather(2).c_str(), gather(3).c_str()));
                    }
                    // The bilinear filter or the nearest of the taps. The position rounds to 1/64 texel, from an
                    // unfused product so every driver finds the same one, and the gather reads the taps of the
                    // rounded position from the middle of their footprint.
                    if (vc.dim == abi::ViewDim::D2 || vc.dim == abi::ViewDim::D2Array) {
                        const std::string f = format("vec4 cin = c; vec2 sz = vec2(textureSize(%s, 0).xy); precise vec2 p = c.xy * sz; "
                                                     "ivec2 q = ivec2(roundEven((p - 0.5) * 64.0)); vec2 f = vec2(q & 63) / 64.0; "
                                                     "c.xy = (vec2(q >> 6) + 1.0) / sz;", img_slot_expr.c_str());
                        if (!int_result) {
                            line(format("    case %uu: { %s mat4 g = transpose(mat4(%s, %s, %s, %s)); c = cin;", abi::kTexGatherLinear,
                                        f.c_str(), gather(0).c_str(), gather(1).c_str(), gather(2).c_str(), gather(3).c_str()));
                            line("        precise vec4 top = g[3] * (1.0 - f.x) + g[2] * f.x, bottom = g[0] * (1.0 - f.x) + g[1] * f.x;");
                            line("        precise vec4 r = top * (1.0 - f.y) + bottom * f.y; tg = r; break; }");
                        }
                        line(format("    case %uu: { %s bvec2 h = greaterThanEqual(q & 63, ivec2(32)); int t = h.y ? (h.x ? 1 : 0) : (h.x ? 2 : 3);",
                                    abi::kTexGatherNearest, f.c_str()));
                        line(format("        tg = %s(%s[t], %s[t], %s[t], %s[t]); c = cin; break; }", gather_type, gather(0).c_str(),
                                    gather(1).c_str(), gather(2).c_str(), gather(3).c_str()));
                    }
                    line("    default: tg = " + gather(0) + ".zxyw; break;\n    }");
                    if (int_result)
                        line(vc.numeric == abi::NumericClass::SInt ? "    vec4 t = intBitsToFloat(tg);" : "    vec4 t = uintBitsToFloat(tg);");
                    else
                        line("    vec4 t = tg;");
                    if (!int_result && register_draw && vc.dim == abi::ViewDim::D2 && !vc.msaa) {
                        const std::string tap = offset.empty() ? "ivec2(0)" : offset;
                        line(format("    if (kSpecSoftBorder != 0u && (tr.map.x >> 8) != 0u) t = border_gather_vk(tr.image_slot, c.xy, %s, "
                                    "tr.map.x >> 8, tr.border, (tr.map.w >> %uu) & 7u);", tap.c_str(), abi::kTexMapGatherShift));
                    }
                } else if (gradient_lod) {
                    line(format("    vec2 size = vec2(textureSize(%s, 0).xy);", img_slot_expr.c_str()));
                    if (vc.is_cube()) {
                        line("    vec2 uv = clamp(c.xy, vec2(1.0), vec2(2.0));");
                        line("    vec2 dx = dFdxFine(uv), dy = dFdyFine(uv);");
                        line("#ifdef RECOMP_QUAD_DERIVATIVES");
                        line("    vec4 d = abs(subgroupQuadBroadcast(vec4(dx, dy), 0u)) * size.xyxy;");
                        line("#else");
                        line("    dx = dFdyFine((uint(gl_FragCoord.y) & 1u) == 0u ? -dx : vec2(0.0));");
                        line("    dy = dFdxFine((uint(gl_FragCoord.x) & 1u) == 0u ? -dy : vec2(0.0));");
                        line("    vec4 d = abs(vec4(dx, dy)) * size.xyxy;");
                        line("#endif");
                    } else line("    vec4 d = abs(vec4(dFdxFine(c.xy), dFdyFine(c.xy))) * size.xyxy;");
                    line("    vec4 r = uintBitsToFloat(min((floatBitsToUint(d) + 32768u) & 0xfffe0000u, 0x7f7e0000u));");
                    line("    vec4 l = mix(floor(log2(max(r, vec4(1.17549435e-38))) * 64.0 + 0.25), vec4(-32768.0), equal(r, vec4(0.0)));");
                    line("    vec2 major = max(l.xz, l.yw), middle = min(l.xz, l.yw);");
                    if (vc.dim == abi::ViewDim::D3) {
                        line(format("    vec2 dz = abs(vec2(dFdxFine(c.z), dFdyFine(c.z))) * float(textureSize(%s, 0).z);", img_slot_expr.c_str()));
                        line("    vec2 rz = uintBitsToFloat(min((floatBitsToUint(dz) + 32768u) & 0xfffe0000u, 0x7f7e0000u));");
                        line("    vec2 z = mix(floor(log2(max(rz, vec2(1.17549435e-38))) * 64.0 + 0.25), vec2(-32768.0), equal(rz, vec2(0.0)));");
                        line("    vec2 minor = min(middle, z); middle = max(middle, min(major, z)); major = max(major, z);");
                    }
                    line("    vec2 gap = min(major - middle, vec2(384.0));");
                    line("    vec2 axes = major + floor(uintBitsToFloat(0x42000000u - uvec2(gap * 131072.0)));");
                    if (vc.dim == abi::ViewDim::D3)
                        line("    axes += floor(uintBitsToFloat(0x41800000u - uvec2(min(major - minor, vec2(384.0)) * 131072.0)));");
                    line(format("    float bias = float(int(tr.map.w) >> 20) + %.1f;", detail::query_bias(w1)));
                    line("    float level = max(axes.x, axes.y) < -16384.0 ? -512.0 : (max(axes.x, axes.y) + bias) / 64.0;");
                    line("    float lo = float((tr.map.y >> 8) & 1023u) / 64.0, hi = float((tr.map.y >> 18) & 1023u) / 64.0;");
                    line(format("    float limited = min(clamp(level, lo, max(lo,hi)), float(textureQueryLevels(%s)-1));", img_slot_expr.c_str()));
                    line(format("    if (((tr.map.w >> %uu) & 3u) == 1u) limited = floor(limited + 0.5);", abi::kTexMapMipShift));
                    line("    vec4 t = vec4(level, limited, level, limited);");
                    if (vc.is_cube()) {
                        // Gradients across different faces still need the direction-space query.
                        line("    float face = floor(clamp(c.z + 1.0 / 128.0, 0.0, 5.0));");
                        line("    bool seam = any(notEqual(vec2(dFdxFine(face), dFdyFine(face)), vec2(0.0)));");
                        line("    vec4 projected = " + fetch + ";");
                        line("    if (seam) t = projected;");
                    }
                } else if (!query) {
                    const bool soft = register_draw && vc.dim == abi::ViewDim::D2 && !vc.msaa && !load && !compare && op != 0x06;
                    // The software border's level, clamped to the sampler limits and the view's levels.
                    auto soft_level = [&](const std::string &lod) {
                        std::string level = "0.0";
                        if (op == 0x11 || op == 0x15 || (op == 0x12 && vertex)) level = "c.w";
                        if ((op == 0x10 || op == 0x12) && !vertex) level = minor_or("minorBiased", lod) + (op == 0x12 ? " + c.w" : "");
                        level = biased(level);
                        if (op == 0x14 || op == 0x16)
                            level = "log2(max(length(gradH.xy * vec2(textureSize(" + img_slot_expr + ", 0))), "
                                    "length(gradV.xy * vec2(textureSize(" + img_slot_expr + ", 0)))))" +
                                    (op == 0x16 ? " + c.w" : "");
                        line("        uint limits = tr.map.y >> 8; float lo = float(limits & 1023u) / 64.0;");
                        line("        float level = clamp(" + level + ", lo, max(lo, float(limits >> 10) / 64.0));");
                    };
                    if (int_result) {
                        const char *raw_type = vc.numeric == abi::NumericClass::SInt ? "ivec4" : "uvec4";
                        line(format("    %s traw = %s;", raw_type, fetch.c_str()));
                        line(vc.numeric == abi::NumericClass::SInt ? "    vec4 t = intBitsToFloat(traw);" : "    vec4 t = uintBitsToFloat(traw);");
                        if (soft) {
                            // Integer views read the nearest texel of the nearest level.
                            line("    if (kSpecSoftBorder != 0u) { uint wrap = tr.map.x >> 8; if (wrap != 0u) {");
                            soft_level("log2(max(length(dFdx(c.xy) * vec2(textureSize(" + img_slot_expr + ", 0))), "
                                       "length(dFdy(c.xy) * vec2(textureSize(" + img_slot_expr + ", 0)))))");
                            line(format("        level = min(level, float(textureQueryLevels(%s) - 1));", img_slot_expr.c_str()));
                            line("        level = ((wrap >> 7) & 3u) == 0u ? 0.0 : floor(level + 0.5);");
                            line(format("        t = border_point_vk_%s(tr.image_slot, c.xy, %s, wrap, tr.border, int(level)); } }",
                                        vc.numeric == abi::NumericClass::SInt ? "S" : "U", offset.empty() ? "ivec2(0)" : offset.c_str()));
                        }
                    } else if (compare && !broadcast_depth && register_draw && vc.dim == abi::ViewDim::D2 && !vc.msaa) {
                        // The compare of a color view's texels, where the record asks for it.
                        line(format("    vec4 t; if ((tr.map.z >> %uu & 15u) != 0u) { uint wrap = tr.map.x >> 8;",
                                    abi::kTexMapCompareShift));
                        std::string level = "0.0";
                        if (op == 0x19 || op == 0x1D || (op == 0x1A && vertex)) level = "c.z";
                        else if ((op == 0x18 || op == 0x1A) && !vertex)
                            level = minor_or("minorBiased", "log2(max(length(dFdx(c.xy) * vec2(textureSize(" + img_slot_expr + ", 0))), "
                                             "length(dFdy(c.xy) * vec2(textureSize(" + img_slot_expr + ", 0)))))") +
                                    (op == 0x1A ? " + c.z" : "");
                        level = biased(level);
                        if (op == 0x1C || op == 0x1E)
                            level = "log2(max(length(gradH.xy * vec2(textureSize(" + img_slot_expr + ", 0))), "
                                    "length(gradV.xy * vec2(textureSize(" + img_slot_expr + ", 0)))))" + (op == 0x1E ? " + c.z" : "");
                        line("        uint limits = tr.map.y >> 8; float lo = float(limits & 1023u) / 64.0;");
                        line("        float level = clamp(" + level + ", lo, max(lo, float(limits >> 10) / 64.0));");
                        line("        if (level > 0.0) wrap = (wrap & ~64u) | ((wrap >> 3) & 64u);");
                        line(format("        level = min(level, float(textureQueryLevels(%s) - 1));", img_slot_expr.c_str()));
                        line("        if (((wrap >> 7) & 3u) == 0u) level = 0.0; else if (((wrap >> 7) & 3u) == 1u) level = floor(level + 0.5);");
                        line(format("        uint func = (tr.map.z >> %uu & 15u) - 1u;", abi::kTexMapCompareShift));
                        const std::string params = "tr.image_slot, c.xy, " + (offset.empty() ? std::string("ivec2(0)") : offset) +
                                                   ", wrap, tr.border, c.w, func";
                        line("        float r = compare_level_vk(" + params + ", int(level)), f = fract(level);");
                        line("        if (f > 0.0) { float r1 = compare_level_vk(" + params + ", int(ceil(level))); "
                             "precise float m = r * (1.0 - f) + r1 * f; r = m; }");
                        line("        t = vec4(r);");
                        line("    } else t = " + fetch + ";");
                    } else {
                        const bool defer = soft && (op == 0x13 || op == 0x17);
                        line(defer ? "    vec4 t;" : "    vec4 t = " + fetch + ";");
                        if (soft) {
                            line("    if (kSpecSoftBorder != 0u && (tr.map.x >> 8) != 0u) { uint wrap = tr.map.x >> 8;");
                            soft_level("textureQueryLod(" + combined + ", c.xy).y");
                            line("        if (level > 0.0) wrap = (wrap & ~64u) | ((wrap >> 3) & 64u);");
                            line(format("        level = min(level, float(textureQueryLevels(%s) - 1));", img_slot_expr.c_str()));
                            line("        if (((wrap >> 7) & 3u) == 0u) level = 0.0; else if (((wrap >> 7) & 3u) == 1u) level = floor(level + 0.5);");
                            std::string tap = offset.empty() ? "ivec2(0)" : offset;
                            std::string params = "tr.image_slot, c.xy, " + tap + ", wrap, tr.border";
                            line("        t = border_level_vk(" + params + ", int(level));");
                            line("        if (fract(level) > 0.0) t = mix(t, border_level_vk(" + params + ", int(ceil(level))), fract(level));");
                            line("    }");
                            if (defer) line("    else t = " + fetch + ";");
                        }
                    }
                }
                if (compare && !broadcast_depth) {
                    if (array_layer)
                        line(format("    if (uint(slice) >= uint(layers)) t.x = compare_vk(c.w, tr.border.x, ((tr.map.z >> %uu) & 15u) - 1u);",
                                    abi::kTexMapCompareShift));
                    // The filtered comparison replaces red before applying the component map.
                    line("    { uvec4 s = tr.map & 7u; t = mix(mix(vec4(0.0), vec4(1.0), equal(s, uvec4(5u))), t.xxxx, equal(s, uvec4(0u))); }");
                }
                if (vc.decode_snorm_rgb10(op)) {
                    if (!load) line(format("    if ((tr.map.w & %uu) != 0u) {", abi::kTexMapPoint));
                    line("    ivec4 code = bitfieldExtract(ivec4(roundEven(t * 1023.0)), 0, 10);");
                    line("    vec4 decoded = vec4(max(code, ivec4(-511))) / 511.0;");
                    line("    t = mix(t, decoded, lessThan(tr.map & 7u, uvec4(3u)));");
                    if (!load) line("    }");
                }
                if (array_layer && !compare) line("    if (uint(slice) >= uint(layers)) t = tr.border;");
                // The two-bit alpha stays unsigned even after a component swizzle.
                if (vc.signed_rgb10 && !vc.snorm_rgb10() && !query && !compare && op != 0x06)
                    line("    t = intBitsToFloat(bitfieldExtract(floatBitsToInt(t), 0, 10));");
                if (implicit) line("    if (act) {");
                // TEX leaves a lane with DST_SEL 6 unchanged, like 7.
                for (uint32_t k = 0; k < 4; k++) {
                    uint32_t select = (w1 >> (9 + 3 * k)) & 7;
                    if (select >= 6) continue;
                    std::string value = select < 4 ? format("t.%c", kChannels[select])
                                      : select == 5 ? (query ? "intBitsToFloat(1)" : "1.0") : "0.0";
                    line(format("    R[%u].%c = %s;", dst, kChannels[k], value.c_str()));
                }
                if (implicit) line("    }");
                line("}");
                continue;
            }
            uint32_t dim = sampler_dims ? sampler_dims[unit] : kSampler2D;
            if (op == 0x05 && dim != kSampler2D) {
                fail("sample count query on unmeasured texture type");
                continue;
            }
            if (dim == kSamplerCubeArray) cube_index_mask |= 1u << unit;
            if (dim == kSampler2DArrayMSAA && !load && !query) {
                fail("filtered multisample array");
                continue;
            }
            const char *prefix = vertex ? "vtex" : "tex";
            std::string offset;
            if (register_draw && !query && (w2 & 0x7FFF)) {
                auto texel_offset = [&](unsigned shift) {
                    int bits = (w2 >> shift) & 31;
                    return bits >= 16 ? bits - 32 : bits;
                };
                int x = texel_offset(0), y = texel_offset(5), z = dim == kSampler3D ? texel_offset(10) : 0;
                if (dim == kSamplerCube || dim == kSamplerCubeArray || ((x | y | z) & 1)) approximate("fractional or cube TEX offset");
                else offset = dim == kSampler3D ? format("ivec3(%d,%d,%d)", x/2, y/2, z/2)
                                                : format("ivec2(%d,%d)", x/2, y/2);
            }
            const char *suffix = offset.empty() ? "" : "Offset";
            std::string offset_arg = offset.empty() ? "" : ", " + offset;
            // Cube coordinates arrive in the hardware's (s, t, face) form.
            bool msaa = dim == kSampler2DMSAA || dim == kSampler2DMSAARead;
            const char *swizzle = dim == kSampler2D || msaa ? "xy" : dim == kSamplerCube ? "xyz)" : "xyz";
            const char *cube = dim == kSamplerCube ? "cube_direction(" : "";
            std::string args = format("%s%u, %sc.%s", prefix, unit, cube, swizzle);
            if (dim == kSamplerCubeArray)
                args = format("%s%u, vec4(cube_direction(c.xyz), cubeIndex%u)", prefix, unit, unit);
            auto lod = [&](const char *level) {
                return std::string("textureLod") + suffix + "(" + args + ", " + level + offset_arg + ")";
            };
            std::string fetch;
            switch (op) {
            case 0x03: // LD
                if (dim == kSamplerCube || dim == kSamplerCubeArray) {
                    fail("texel fetch from a cube texture");
                    continue;
                }
                if (dim == kSampler2DMSAARead) {
                    use.sample_loads |= 1u << unit;
                    std::string xy = offset.empty() ? "c.xy" : "c.xy + " + offset;
                    fetch = format("texelFetch(ms%u, %s, c.w)", unit, xy.c_str());
                    break;
                }
                if (dim == kSampler2DArrayMSAA) {
                    std::string xy = offset.empty() ? "c.xy" : "c.xy + " + offset;
                    fetch = format("texelFetch(%s%u, ivec3(%s, (c.z << int(Map[%u].w >> 8)) + c.w), 0)",
                                   prefix, unit, xy.c_str(), unit);
                    break;
                }
                if (dim == kSampler2DMSAA) approximate("MSAA texel load from resolved color");
                fetch = std::string("texelFetch") + suffix + "(" + args +
                        (dim == kSampler2DMSAA ? ", 0" : ", c.w") + offset_arg + ")";
                break;
            case 0x04: case 0x05: break;
            case 0x0F: break;
            case 0x10:
                fetch = vertex ? lod("0.0") : std::string("texture") + suffix + "(" + args + offset_arg + ")";
                break;
            case 0x11: fetch = lod("c.w"); break;
            case 0x12:
                fetch = vertex ? lod("c.w") : std::string("texture") + suffix + "(" + args + offset_arg + ", c.w)";
                break;
            case 0x13: fetch = lod("0.0"); break;
            case 0x14:
                if (dim == kSamplerCube || dim == kSamplerCubeArray || msaa) { fail("gradients for cube or multisample texture"); continue; }
                {
                    std::string axes = dim == kSampler3D ? "xyz" : "xy";
                    fetch = "textureGrad" + std::string(suffix) + "(" + args + ", gradH." + axes + ", gradV." + axes + offset_arg + ")";
                    if (!((w1 >> 28) & 1)) approximate("unnormalized user gradients");
                }
                break;
            case 0x18: case 0x1B:
                if (dim != kSampler2D || (op == 0x18 && vertex)) { fail("shadow sampler dimension or stage"); continue; }
                args = format("%s%u, vec3(c.xy, clamp(c.w, 0.0, 1.0))", prefix, unit);
                fetch = op == 0x18 ? "texture" + std::string(suffix) + "(" + args + offset_arg + ")" : lod("0.0");
                fetch = "vec4(" + fetch + ")";
                break;
            default:
                fail(format("texture instruction %02X", op));
                continue;
            }
            // Evaluate implicit gradients with all four raster lanes present.
            // Only the lanes selected by the guest clause update their GPRs.
            bool implicit = register_draw && !vertex && (op == 0x10 || op == 0x12 || op == 0x18 || op == 0x1A);
            line(implicit ? "{" : "if (act) {");
            if (query) {
                line(format("    int levels = textureQueryLevels(%s%u);", prefix, unit));
                line("    int raw_mip = " + source_component(3, true) + ";");
                const char *depth = dim == kSampler3D || dim == kSampler2DArray || dim == kSampler2DArrayMSAA || dim == kSamplerCubeArray ? "" : ", 0";
                line(format("    ivec4 info = ivec4(textureSize(%s%u, clamp(raw_mip, 0, levels - 1))%s, levels);", prefix, unit, depth));
                line("    if (uint(raw_mip) >= uint(levels)) info.xyz = ivec3(0);");
                if (dim == kSampler2DArrayMSAA) line(format("info.z >>= int(Map[%u].w >> 8);", unit));
                if (op == 0x05) line("    info.w = 1;");
                line("    vec4 t = intBitsToFloat(info);");
            } else {
                line(std::string(load ? "    ivec4 c = " : "    vec4 c = ") + coords + ";");
                // Unnormalized coordinates are in texels.
                if (!load && !((w1 >> 28) & 1) && dim != kSamplerCube && dim != kSamplerCubeArray)
                    line(format("    c.xy /= vec2(textureSize(%s%u, 0).xy);", prefix, unit));
            }
            // SDL GPU has no texture-view swizzle. Apply the GX2 map after sampling.
            if (op == 0x0F) {
                line(format("    vec4 t;\n    switch (Map[%u].x & 7u) {", unit));
                for (uint32_t k = 0; k < 4; k++)
                    line(format("    case %u: t = textureGather%s(%s%s, %u).zxyw; break;",
                                k, suffix, args.c_str(), offset_arg.c_str(), k));
                line("    case 4: t = vec4(0); break;\n    default: t = vec4(1); break;\n    }");
            } else if (!query) {
                line("    vec4 t = " + fetch + ";");
                if (register_draw && dim == kSampler2D && !load && !compare) {
                    line(format("    uint wrap = Map[%u].x >> 8; if (wrap != 0u) {", unit));
                    std::string sampler = format("%s%u", prefix, unit);
                    std::string level = "0.0";
                    if (op == 0x11 || (op == 0x12 && vertex)) level = "c.w";
                    if ((op == 0x10 || op == 0x12) && !vertex)
                        level = "textureQueryLod(" + sampler + ", c.xy).y" + (op == 0x12 ? " + c.w" : "");
                    if (op == 0x14)
                        level = "log2(max(length(gradH.xy * vec2(textureSize(" + sampler + ",0))), "
                                "length(gradV.xy * vec2(textureSize(" + sampler + ",0)))))";
                    line(format("        uint limits = Map[%u].y >> 8; float lo = float(limits & 1023u) / 64.0;", unit));
                    line("        float level = clamp(" + level + ", lo, max(lo,float(limits >> 10)/64.0));");
                    line("        if (level > 0.0) wrap = (wrap & ~64u) | ((wrap >> 3) & 64u);");
                    line("        level = min(level, float(textureQueryLevels(" + sampler + ")-1));");
                    line("        if (((wrap >> 7) & 3u) == 0u) level = 0.0; else if (((wrap >> 7) & 3u) == 1u) level = floor(level + 0.5);");
                    std::string tap = offset.empty() ? "ivec2(0)" : offset;
                    std::string params = sampler + ", c.xy, " + tap + ", wrap, " + format("Border[%u]", unit);
                    line("        t = border_level(" + params + ", int(level));");
                    line("        if (fract(level) > 0.0) t = mix(t, border_level(" + params + ", int(ceil(level))), fract(level)); }");
                }
                if (!compare) line(format("    t = map_components(t, Map[%u]);", unit));
            }
            if (implicit) line("    if (act) {");
            for (uint32_t k = 0; k < 4; k++) {
                uint32_t select = (w1 >> (9 + 3 * k)) & 7;
                if (select >= 6) continue;
                std::string value = select < 4 ? format("t.%c", kChannels[select])
                                  : select == 5 ? (query ? "intBitsToFloat(1)" : "1.0") : "0.0";
                line(format("    R[%u].%c = %s;", dst, kChannels[k], value.c_str()));
            }
            if (implicit) line("    }");
            line("}");
        }
    }

    void export_values(uint32_t w0, uint32_t w1) {
        uint32_t base = w0 & 0x1FFF, type = (w0 >> 13) & 3, reg = (w0 >> 15) & 0x7F;
        if (w0 & (1 << 22)) approximate("relative export register");
        uint32_t burst = ((w1 >> 17) & 15) + 1;
        if (reg + burst > 128) {
            fail("export register out of range");
            return;
        }
        touch(reg + burst - 1);
        for (uint32_t n = 0; n < burst; n++) {
            uint32_t index = base + n;
            if (!emit_glsl) {
                if (vertex && type == 1 && (index == 60 || (index == 61 && vertex_point_size) || clip_exports.handles(index))) {}
                else if (vertex && type == 2 && index < 32) use.params |= 1u << index;
                else if (!vertex && type == 0 && index < 8) use.colors |= 1u << index;
                else if (!vertex && type == 0 && index == 61) writes_frag_depth = true;
                else approximate("export destination");
                continue;
            }
            std::string value = "vec4(";
            for (uint32_t k = 0; k < 4; k++) {
                uint32_t select = (w1 >> (3 * k)) & 7;
                value += (k ? ", " : "");
                value += select < 4 ? format("R[%u].%c", reg + n, kChannels[select]) : select == 5 ? "1.0" : "0.0";
            }
            value += ")";
            if (vertex && type == 1 && index == 60) line(vulkan_abi ? "exported_position = " + value + ";" : "gl_Position = " + value + ";");
            else if (vertex && type == 1 && index == 61 && vertex_point_size) line("point_extent = " + value + ".x;");
            else if (vertex && type == 1 && clip_exports.handles(index)) {
                for (unsigned bank = 0; bank < 2; ++bank)
                    if (clip_exports.used(bank) && index == clip_exports.slot(bank))
                        line(format("exported_clip%u = %s;", bank, value.c_str()));
            } else if (vertex && type == 2 && index < 32) {
                use.params |= 1u << index;
                line(format("param%u = %s;", index, value.c_str()));
            } else if (!vertex && type == 0 && index < 8) {
                use.colors |= 1u << index;
                line(format("color%u = %s;", index, value.c_str()));
            } else if (!vertex && type == 0 && index == 61) {
                writes_frag_depth = true;
                line("gl_FragDepth = " + value + ".x;");
            } else approximate("export destination");
        }
    }

    void memory_export(unsigned op, uint32_t w0, uint32_t w1) {
        const unsigned base = w0 & 8191, type = (w0 >> 13) & 3, reg = (w0 >> 15) & 127;
        const bool relative = w0 & (1u << 22);
        const unsigned index_gpr = (w0 >> 23) & 127, elem = (w0 >> 30) + 1;
        const unsigned size = (w1 & 4095) + 1, mask = (w1 >> 12) & 15, burst = ((w1 >> 17) & 15) + 1;
        if (register_draw && (op == 0x24 || op == 0x25)) {
            approximate(op == 0x24 ? "scratch ring unavailable" : "reduction ring unavailable");
            return;
        }
        // ELEM_SIZE 2 is valid for direct, single-register stream writes.
        if (!register_draw || !vertex || type >= 2 || (elem == 3 && (op >= 0x24 || type || burst != 1))) {
            fail(format("memory instruction %02X type %u element %u", op, type, elem));
            return;
        }
        bool ring = op == 0x26;
        if (ring && ring_stage != RingStage::Export && ring_stage != RingStage::Geometry) {
            fail("MEM_RING outside export or geometry stage"); return;
        }
        unsigned slot = ring ? 0 : op - 0x20;
        if (!ring && (ring_stage == RingStage::Export || ring_stage == RingStage::Geometry)) {
            fail("stream export outside vertex or copy stage"); return;
        }
        use.streams |= 1u << slot;
        if (ring || type || relative || burst != 1 || base > 60 || slot >= exports.size()) {
            static_exports = false;
        } else {
            auto &layout = exports[slot];
            const unsigned lanes = mask & ((1u << std::min(4u, size * elem)) - 1);
            if (lanes && base + std::countr_zero(lanes) < unsigned(std::bit_width(layout.words))) static_exports = false;
            layout.words |= uint64_t(lanes) << base;
            layout.export_ends |= uint64_t(std::bit_floor(lanes)) << base;
        }
        touch(reg + burst - 1, relative);
        std::string index = "0u";
        if (type & 1) {
            touch(index_gpr);
            if (emit_glsl) index = format("floatBitsToUint(R[%u].x)", index_gpr);
        }
        if (!emit_glsl) return;
        line("#ifdef GX2_CAPTURE");
        line(format("if (act) { uint idx = %s; int first = %u%s;", index.c_str(), reg, relative ? " + aL" : ""));
        for (unsigned b = 0; b < burst; b++) {
            if (b >= size) break;
            line(format("if (idx < %uu && uint(first + %u) < %uu) {", size-b, b, use.working_registers));
            for (unsigned c = 0; c < 4; c++) {
                if (!(mask & (1u << c))) continue;
                auto r = format("R[first + %u].%c", b, kChannels[c]);
                if (b * elem + c >= size * elem) continue;
                line(format("if (idx <= %uu) stream_word(%uu, %uu + idx * %uu, floatBitsToUint(%s));",
                            (size * elem - b * elem - c - 1) / elem, slot,
                            base+b*elem+c, elem, r.c_str()));
            }
            line("}");
        }
        line("}");
        line("#endif");
    }

    std::string cf_mask(uint32_t w1, std::string active = "act") {
        if (whole_quad(w1)) active = "quad_active(" + active + ")";
        if (register_draw && !vertex && (w1 & (1u << 22))) active += " && !gl_HelperInvocation && !killed";
        return active;
    }

    std::string cf_condition(uint32_t w1, std::string active = "act") {
        unsigned cond = (w1 >> 8) & 3;
        if (!emit_glsl) {
            if (cond >= 2) use.flow_constants = true;
            return {};
        }
        active = cf_mask(w1, active);
        if (!cond) return active;
        if (cond == 1) return "false";
        use.flow_constants = true;
        return active + format(" && ((Bools >> %u) & 1u) == %uu", (w1 >> 3) & 31, cond == 2);
    }

    void emit_vertex(unsigned op) {
        if (ring_stage != RingStage::Geometry) { fail("emit outside geometry stage"); return; }
        use.streams |= 2;
        if (!emit_glsl) return;
        line("#ifdef GX2_CAPTURE");
        line("if (act) {");
        if (op != 0x17) line("stream_word(1u, emitted++, 1u);");
        if (op != 0x15) line("if (emitted != 0u) stream_word(1u, emitted-1u, 2u);");
        line("}");
        line("#endif");
    }

    // Compile reachable CF words only. Shader data and subroutine bodies can both follow EOP.
    void dispatch() {
        dispatched = true;
        std::set<unsigned> todo{0}, visited;
        line("int pc = 0, calls = 0, depth = 0, lp = 0;");
        line("ivec4 ret[64]; ivec4 loopState[64]; ivec3 loopSave[64];");
        line("for (uint steps=0u; pc >= 0 && steps < 1048576u; steps++) { switch (pc) {");
        while (!todo.empty()) {
            unsigned pc = *todo.begin();
            todo.erase(todo.begin());
            if (!visited.insert(pc).second) continue;
            if (pc >= size/8) { fail("control-flow target outside shader"); return; }
            uint32_t lo = word(pc*2), hi = word(pc*2+1);
            bool alu = hi & (1u << 29), end = !alu && (hi & (1u << 21));
            unsigned op = (hi >> 23) & 127, pop = hi & 7, cf_const = (hi >> 3) & 31;
            if (whole_quad(hi)) approximate("whole-quad divergent dispatcher");
            if (!end && (alu || op != 0x14)) todo.insert(pc+1);
            int next = end ? -1 : int(pc+1);
            line(format("case %u: { pc = %d;", pc, next));
            auto pops = [&](unsigned n) {
                if (n) line(format("if (sp < %u) { pc = -1; break; } sp -= %u; act = stk[sp];", n, n));
            };
            auto push = [&]() { line("if (sp >= 256) { pc = -1; break; } stk[sp++] = act;"); };
            auto loop_branch = [&](bool stop) {
                line("if (lp == 0) { pc = -1; break; }");
                line("sp = loopSave[lp-1].y; act = true; pc = loopState[lp-1].x;");
                if (stop) line("loopState[lp-1].y = 1;");
            };
            if (alu) {
                unsigned a = (hi >> 26) & 15;
                if (a == 9) push();
                if (a == 13 || a == 14) line("bool was_active = act;");
                if (a == 12) fail("ALU extended clause");
                alu_clause(lo, hi);
                if (a == 10 || a == 11) pops(a-9);
                if (a == 15) line("if (sp == 0) { pc = -1; break; } act = stk[sp-1] && !act;");
                if (a == 13 || a == 14) {
                    line("if (was_active && !act) {"); loop_branch(a == 14); line("}");
                }
            } else if (op >= 0x20) {
                if (op == 0x27 || op == 0x28) {
                    line("if (" + cf_mask(hi) + ") {"); export_values(lo, hi); line("}");
                } else if (op <= 0x26) memory_export(op, lo, hi);
                else fail(format("export instruction %02X", op));
            } else {
                auto target = [&]() { todo.insert(lo); line(format("pc = %u;", lo)); };
                std::string condition = cf_condition(hi);
                switch (op) {
                case 0: break;
                case 1: texture_cf(lo, hi, (((hi >> 10) & 7) | ((hi >> 16) & 8)) + 1); break;
                case 2: case 3:
                    vertex_clause(lo, (((hi >> 10) & 7) | ((hi >> 16) & 8)) + 1);
                    break;
                case 4: case 6: case 7: {
                    if (!lo || lo > size/8) { fail("loop exit outside shader"); break; }
                    if (op == 6) line("int left = -1, step = 0;");
                    else {
                        use.flow_constants = true;
                        line(format(vulkan_abi ? "uint cfg = read_loop(%uu).%c; int left = int(cfg & 4095u), step = %s;"
                                               : "uint cfg = Loop[%u].%c; int left = int(cfg & 4095u), step = %s;",
                                    cf_const/4, kChannels[cf_const%4], op == 7 ? "0" : "int(cfg) >> 24"));
                    }
                    line("if (left == 0 || !(" + condition + ")) {"); pops(pop); target();
                    line("} else { if (lp >= 64 || sp >= 256) { pc = -1; break; }");
                    line(format("stk[sp++] = act; loopState[lp] = ivec4(%u,left,step,0);",lo-1));
                    line("loopSave[lp++] = ivec3(aL,sp,int(act));");
                    if (op == 4) line("aL = int((cfg >> 12) & 4095u);");
                    line("}"); break;
                }
                case 5:
                    line(format("if (lp == 0 || loopState[lp-1].x != %u) { pc = -1; break; }", pc));
                    line("int l = lp-1; sp = loopSave[l].y; bool go = " + condition + "; act = true;");
                    line("if (go && loopState[l].y != 1) { if (loopState[l].y > 0) loopState[l].y--; aL += loopState[l].z;");
                    target(); line("} else { lp--; sp--; aL = loopSave[l].x; act = bool(loopSave[l].z); }");
                    break;
                case 8: case 9:
                    line("if (" + condition + ") {");
                    line(format("while (lp > 0 && loopState[lp-1].x != %u) { aL = loopSave[--lp].x; }", lo));
                    loop_branch(op == 9); todo.insert(lo); line("}"); break;
                case 0x0A: case 0x0F:
                    if (op == 0x0F) pops(pop);
                    line("if (!(" + condition + ")) {");
                    if (op == 0x0A) pops(pop);
                    target(); line("}"); break;
                case 0x0B: case 0x10:
                    if (op == 0x10) pops(pop);
                    line("if (" + condition + ") {"); push();
                    line("} else {"); if (op == 0x0B) pops(pop);
                    target(); line("}"); break;
                case 0x0C: case 0x11:
                    if (op == 0x11) pops(pop);
                    push(); line("act = act && !(" + condition + ");");
                    line("if (!act) {"); target(); line("}"); break;
                case 0x0D:
                    // The failing side skips the clause that would have popped this mask.
                    line("if (sp == 0) { pc = -1; break; } act = !act && (" + cf_condition(hi, "stk[sp-1]") + ");");
                    line("if (!act) {"); pops(pop); target(); line("}"); break;
                case 0x0E: pops(pop); line("act = " + condition + ";"); break;
                case 0x12: {
                    unsigned increment = (hi >> 13) & 63;
                    line(format("if ((%s) && depth + %u <= 32) {", condition.c_str(), increment));
                    line(format("if (calls >= 64) { pc = -1; break; } ret[calls++] = ivec4(%d,depth,sp,lp); depth += %u;",next,increment));
                    target(); line("}"); break;
                }
                case 0x13: if (vertex) line("if (" + condition + ") fetch_attributes();"); else fail("pixel CALL_FS"); break;
                case 0x14:
                    line("if (calls == 0) { pc = -1; break; } ivec4 r = ret[--calls]; pc = r.x; depth = r.y; sp = r.z;");
                    line("while (lp > r.w) aL = loopSave[--lp].x; act = true;");
                    break;
                case 0x18: if (vertex) fail("kill in a vertex shader");
                           else { defers_kill = true; line("if (" + condition + ") killed = true;"); } break;
                case 0x15: case 0x16: case 0x17: emit_vertex(op); break;
                default: fail(format("control-flow instruction %02X", op));
                }
            }
            line("break; }");
        }
        line("default: pc = -1; break; } }");
    }

    bool use_ring_fetch() const { return ring_stage == RingStage::Geometry || ring_stage == RingStage::Copy; }

    void run() {
        translate_body();
        if (static_alu_regs.empty()) return;
        std::string locals;
        for (auto [reg, needs_mask] : static_alu_regs) {
            locals += format("    vec4 alu_reg_%u = read_alu_reg(%u);\n", reg, reg);
            if (needs_mask)
                locals += format("    uvec4 alu_mask_%u = multiplier_mask(alu_reg_%u);\n", reg, reg);
        }
        body.insert(0, locals);
    }

    void translate_body() {
        if (register_draw && detail::shader_needs_dispatch({code, size})) return dispatch();
        straight_line();
        if (register_draw && (error.find("loop") != std::string::npos || error == "unstructured ELSE" ||
            error == "JUMP outside control-flow program" ||
            std::find(approximations.begin(), approximations.end(), "unstructured or boolean JUMP") != approximations.end())) {
            body.clear(); error.clear(); use = {}; approximations.clear();
            static_alu_regs.clear();
            defers_kill = false; writes_frag_depth = false; has_discard = false;
            vertex_fetches.clear(); vk_textures.clear(); typed_constant_mask = 0; vk_image_array_mask = 0; vk_uses_plain_sampler = false; vk_uses_shadow_sampler = false;
            cube_index_mask = 0;
            dispatch();
        }
    }

    void straight_line() {
        // GX2's forward JUMPs enclose structured blocks. The taken path skips
        // their stack operations and performs the JUMP's own pops.
        struct Jump { uint32_t target, pop; };
        std::vector<Jump> jumps;
        struct Loop { uint32_t first, end; bool explicit_break; };
        std::vector<Loop> loops;
        auto guard = [&](uint32_t count) {
            if (register_draw && count) line(format("if (sp < %u) return;", count));
        };
        for (uint32_t pc = 0; pc * 8 < size; pc++) {
            while (!jumps.empty() && jumps.back().target == pc) {
                uint32_t pop = jumps.back().pop;
                if (pop) {
                    line("} else {");
                    guard(pop);
                    line(format("sp -= %u; act = stk[sp];", pop));
                }
                line("}");
                jumps.pop_back();
            }
            uint32_t w0 = word(pc * 2), w1 = word(pc * 2 + 1);
            if ((w1 >> 29) & 1) {
                uint32_t op = (w1 >> 26) & 15;
                bool loop_alu = register_draw && !loops.empty() && (op == 13 || op == 14);
                if (op != 8) static_exports = false;
                if (loop_alu && op == 14) loops.back().explicit_break = true;
                if (loop_alu) line("{ bool was_active = act;");
                if (op == 9) line("stk[sp++] = act;");
                else if (!loop_alu && op != 8 && op != 10 && op != 11 && op != 15) fail(format("ALU clause type %X", op));
                alu_clause(w0, w1);
                if (loop_alu) line(op == 14 ? "if (was_active && !act) break; }" : "if (was_active && !act) continue; }");
                if (op == 10 || op == 11) {
                    guard(op-9);
                    line(format("sp -= %u; act = stk[sp];", op-9));
                }
                if (op == 15) { guard(1); line("act = stk[sp - 1] && !act;"); }
                continue;
            }
            uint32_t op = (w1 >> 23) & 0x7F;
            bool end = (w1 >> 21) & 1;
            if ((w1 >> 28) & 1) {
                if (op == 0x27 || op == 0x28) {
                    if (register_draw) line("if (" + cf_mask(w1) + ") {");
                    export_values(w0, w1);
                    if (register_draw) line("}");
                }
                else if (op >= 0x20 && op <= 0x26) memory_export(op, w0, w1);
                else fail(format("export instruction %02X", op));
            } else {
                uint32_t count = (((w1 >> 10) & 7) | (register_draw ? (w1 >> 16) & 8 : 0)) + 1, pop = w1 & 7;
                if (op != 0 && op != 0x13) static_exports = false;
                if ((op == 0x0A || op == 0x0D) && !jumps.empty() && w0 > jumps.back().target)
                    detail::share_branch_pops({code, size}, jumps.back().target, w0, pop);
                uint32_t cf_const = (w1 >> 3) & 31;
                auto condition = [&]() -> std::string {
                    return cf_condition(w1);
                };
                switch (op) {
                case 0x00: break;
                case 0x01: texture_cf(w0, w1, count); break;
                case 0x02: case 0x03:
                    vertex_clause(w0, count);
                    break;
                case 0x15: case 0x16: case 0x17: emit_vertex(op); break;
                case 0x04: case 0x06: case 0x07: {
                    if (!register_draw || w0 <= pc+1 || w0 > size/8 ||
                        ((word(2*(w0-1)+1) >> 23) & 127) != 5 || word(2*(w0-1)) != pc+1 ||
                        (!loops.empty() && w0 > loops.back().end) || (!jumps.empty() && w0 > jumps.back().target)) {
                        fail(format("unstructured loop start %02X", op));
                        break;
                    }
                    loops.push_back({pc+1, w0-1, op != 6});
                    if (pop) approximate("conditional loop entry stack pop");
                    line("{ int old_index = aL, old_sp = sp; bool saved_act = act;");
                    line("if (" + condition() + ") {");
                    if (op == 6) line("for (; loop_steps < 1048576u; loop_steps++) {");
                    else {
                        use.flow_constants = true;
                        line(format(vulkan_abi ? "uint cfg = read_loop(%uu).%c;" : "uint cfg = Loop[%u].%c;",
                                    cf_const/4, kChannels[cf_const%4]));
                        line("for (int i = 0; i < int(cfg & 4095u); ++i) {");
                        if (op == 4)
                            line("aL = int((cfg >> 12) & 4095u) + i * (int(cfg) >> 24);");
                    }
                    line("sp = old_sp; act = true; stk[sp++] = act;");
                    break;
                }
                case 0x05:
                    if (loops.empty() || loops.back().end != pc || loops.back().first != w0) {
                        fail("unstructured loop end");
                        break;
                    }
                    if ((w1 >> 8) & 3) line("if (!(" + condition() + ")) break;");
                    else if (!loops.back().explicit_break) fail("DX10 loop without exit");
                    line("} } sp = old_sp; aL = old_index; act = saved_act; }");
                    loops.pop_back();
                    break;
                case 0x08: case 0x09:
                    if (loops.empty() || w0 != loops.back().end) fail(format("unstructured loop branch %02X", op));
                    else {
                        if (op == 9) loops.back().explicit_break = true;
                        line("if (" + condition() + ") " + (op == 8 ? "continue;" : "break;"));
                    }
                    break;
                case 0x0A:
                    if (register_draw) {
                        if (w0 > pc && w0 < size / 8 && (jumps.empty() || w0 <= jumps.back().target) &&
                            (loops.empty() || w0 <= loops.back().end)) {
                            line("if (" + condition() + ") {");
                            jumps.push_back({w0, pop});
                        } else approximate("unstructured or boolean JUMP");
                    }
                    break;
                case 0x0B: line("stk[sp++] = act;"); break;
                case 0x0D:
                    if (!register_draw) line("act = stk[sp - 1] && !act;");
                    else if (w0 <= pc || w0 >= size/8 || (!jumps.empty() && w0 > jumps.back().target) ||
                             (!loops.empty() && w0 > loops.back().end)) fail("unstructured ELSE");
                    else {
                        guard(1);
                        line("act = !act && (" + cf_condition(w1, "stk[sp - 1]") + "); if (act) {");
                        jumps.push_back({w0, pop});
                    }
                    break;
                case 0x0E:
                    if (pop) { guard(pop); line(format("sp -= %u; act = stk[sp];", pop)); }
                    break;
                case 0x13: line("fetch_attributes();"); break;
                case 0x14: break;
                default: fail(format("control-flow instruction %02X", op));
                }
            }
            if (end) {
                if (!jumps.empty()) fail("JUMP outside control-flow program");
                if (!loops.empty()) fail("loop outside control-flow program");
                return;
            }
        }
    }
};

constexpr const char *kAluHelpers =
    // MUL, MULADD and DOT4 give +0.0 when either operand is zero or subnormal. The console rounds a MUL or ADD
    // before a later instruction reads it, so those stay unfused.
    "bool zero_exponent(float a, float b) {\n"
    "    return (floatBitsToUint(a) & 0x7F800000u) == 0u || (floatBitsToUint(b) & 0x7F800000u) == 0u;\n"
    "}\n"
    // Fast shader math drops the zero rule, as in the direct emitter.
    "#ifdef RECOMP_FAST_MATH\n"
    "float product_dx9(float a, float b) { return a * b; }\n"
    "float mul_dx9(float a, float b) { precise float p = a * b; return p; }\n"
    "#else\n"
    "float product_dx9(float a, float b) { return zero_exponent(a, b) ? 0.0 : a * b; }\n"
    "float mul_dx9(float a, float b) { precise float p = a * b; return zero_exponent(a, b) ? 0.0 : p; }\n"
    "#endif\n"
    "float add_ieee(float a, float b) { precise float r = a + b; return r; }\n"
    "float mul_ieee(float a, float b) { precise float r = a * b; return r; }\n"
    "float native_dot_dx9(vec4 a, vec4 b) {\n"
    "    return product_dx9(a.w, b.w) + product_dx9(a.z, b.z) + product_dx9(a.y, b.y) + product_dx9(a.x, b.x);\n"
    "}\n"
    // Unfused, so pipelines sharing a vertex shader compute the same depth.
    "float native_muladd_ieee(float a, float b, float c) { precise float r = a * b + c; return r; }\n"
    "#ifdef RECOMP_EXACT_MULADD\n"
    // The console's MULADD and DOT4 datapath (docs/graphics.md, "Multiply-add rounding") on integers. A value
    // is ivec4(sign, magnitude in units of 2^(exponent - 28), unbiased exponent, bits lost).
    "ivec4 latte_product(uint a, uint b) {\n"
    "    uint hi, lo;\n"
    "    umulExtended(((a & 0x7FFFFFu) | 0x800000u) << 8, ((b & 0x7FFFFFu) | 0x800000u) << 8, hi, lo);\n"
    "    uint top = hi >> 31, shift = 5u + top;\n"
    "    bool lost = ((hi & ((1u << shift) - 1u)) | lo) != 0u;\n"
    "    int e = int(((a >> 23) & 255u) + ((b >> 23) & 255u) + top) - 254;\n"
    "    return ivec4((a ^ b) >> 31, (hi >> shift) << 3, e, lost ? 1 : 0);\n"
    "}\n"
    // The exact sum truncated toward zero to 26 bits below the larger operand's exponent, or the carry's.
    "ivec4 latte_add(ivec4 x, ivec4 y) {\n"
    "    bool swap = x.z < y.z;\n"
    "    ivec4 h = swap ? y : x, l = swap ? x : y;\n"
    "    int gap = min(h.z - l.z, 31);\n"
    "    uint l_mag = uint(l.y);\n"
    "    int aligned = int(l_mag >> gap);\n"
    "    bool l_lost = (l_mag & ((1u << gap) - 1u)) != 0u;\n"
    "    int sum = (h.x != 0 ? -h.y : h.y) + (l.x != 0 ? -aligned : aligned);\n"
    // Bits lost from an operand of the other sign borrow one unit from the sum.
    "    if (l_lost && sum != 0 && (sum < 0) != (l.x != 0)) sum += sum < 0 ? 1 : -1;\n"
    "    int magnitude = abs(sum);\n"
    "    bool carry = magnitude >= (1 << 29);\n"
    "    int unit = carry ? 15 : 7;\n"
    "    bool lost = l_lost || (magnitude & unit) != 0;\n"
    "    magnitude &= ~unit;\n"
    "    return ivec4(sum < 0 ? 1 : 0, carry ? magnitude >> 1 : magnitude, h.z + (carry ? 1 : 0), lost ? 1 : 0);\n"
    "}\n"
    // Round to nearest, ties to even or away from zero, and flush below FLT_MIN after rounding.
    "float latte_round(ivec4 v, bool away) {\n"
    "    uint magnitude = uint(v.y);\n"
    "    int msb = findMSB(magnitude);\n"
    "    int e = v.z + msb - 28;\n"
    "    int right = max(msb - 23, 0), left = max(23 - msb, 0);\n"
    "    uint q = (magnitude >> right) << left;\n"
    "    uint one_right = 1u << right;\n"
    "    uint rest = magnitude & (one_right - 1u), half_unit = one_right >> 1;\n"
    "    if (right > 0 && (rest > half_unit || (rest == half_unit && (away || (q & 1u) != 0u)))) q++;\n"
    "    if (q == 0x1000000u) { q >>= 1; e++; }\n"
    "    uint sign = uint(v.x) << 31;\n"
    "    uint bits = sign | (uint(e + 127) << 23) | (q & 0x7FFFFFu);\n"
    "    if (e > 127) bits = sign | 0x7F800000u;\n"
    "    if (e < -126) bits = sign;\n"
    "    return uintBitsToFloat(magnitude == 0u ? 0u : bits);\n"
    "}\n"
    "bool latte_exponent_is(uint x, uint e) { return (x & 0x7F800000u) == e; }\n"
    // MULADD of a finite nonzero product; native otherwise. The product does not overflow, so an infinite
    // addend passes through.
    "float latte_muladd(float fa, float fb, float fc, float native) {\n"
    "    uint a = floatBitsToUint(fa), b = floatBitsToUint(fb), c = floatBitsToUint(fc);\n"
    "    if (latte_exponent_is(a, 0x7F800000u) || latte_exponent_is(b, 0x7F800000u) || latte_exponent_is(a, 0u) ||\n"
    "        latte_exponent_is(b, 0u) || (c & 0x7FFFFFFFu) > 0x7F800000u) return native;\n"
    "    if ((c & 0x7FFFFFFFu) == 0x7F800000u) return fc;\n"
    "    ivec4 p = latte_product(a, b);\n"
    "    ivec4 cv = ivec4(c >> 31, ((c & 0x7FFFFFu) | 0x800000u) << 5, int((c >> 23) & 255u) - 127, 0);\n"
    "    ivec4 v = latte_exponent_is(c, 0u) ? p : latte_add(p, cv);\n"
    "    return latte_round(v, (v.w | p.w) != 0);\n"
    "}\n"
    // DOT4 of finite operands: products from w to x into an accumulator at the largest exponent so far.
    // Only bits lost by the last add round ties away from zero. Native when no product is nonzero.
    "float latte_dot(vec4 fa, vec4 fb, float native) {\n"
    "    uvec4 a = floatBitsToUint(fa), b = floatBitsToUint(fb);\n"
    "    ivec4 acc = ivec4(0);\n"
    "    bool special = false, any_product = false, last = false;\n"
    "    for (int k = 3; k >= 0; k--) {\n"
    "        special = special || latte_exponent_is(a[k], 0x7F800000u) || latte_exponent_is(b[k], 0x7F800000u);\n"
    "        bool zero = latte_exponent_is(a[k], 0u) || latte_exponent_is(b[k], 0u);\n"
    "        ivec4 p = latte_product(a[k], b[k]);\n"
    "        ivec4 sum = latte_add(acc, p);\n"
    "        bool empty = acc.y == 0;\n"
    "        last = !zero && !empty && sum.w != 0;\n"
    "        acc = zero ? acc : empty ? p : sum;\n"
    "        any_product = any_product || !zero;\n"
    "    }\n"
    "    return special || !any_product ? native : latte_round(acc, last);\n"
    "}\n"
    "float muladd_dx9(float a, float b, float c) { return latte_muladd(a, b, c, product_dx9(a, b) + c); }\n"
    "float muladd_ieee(float a, float b, float c) { return latte_muladd(a, b, c, native_muladd_ieee(a, b, c)); }\n"
    "float dot_dx9(vec4 a, vec4 b) { return latte_dot(a, b, native_dot_dx9(a, b)); }\n"
    "float dot_ieee(vec4 a, vec4 b) { return latte_dot(a, b, dot(a, b)); }\n"
    "#else\n"
    "float muladd_dx9(float a, float b, float c) { return product_dx9(a, b) + c; }\n"
    "float muladd_ieee(float a, float b, float c) { return native_muladd_ieee(a, b, c); }\n"
    "float dot_dx9(vec4 a, vec4 b) { return native_dot_dx9(a, b); }\n"
    "float dot_ieee(vec4 a, vec4 b) { return dot(a, b); }\n"
    "#endif\n"
    // A zero multiplier exponent makes every multiplicand test as zero, including infinity and NaN.
    "uvec4 multiplier_mask(vec4 b) {\n"
    "    uvec4 exponent = uvec4(0x7F800000u);\n"
    "    return mix(exponent, uvec4(0u), equal(floatBitsToUint(b) & exponent, uvec4(0u)));\n"
    "}\n"
    "#if defined(RECOMP_FAST_MATH) || defined(RECOMP_EXACT_MULADD)\n"
    "float mul_dx9(float a, float b, uint mask) { return mul_dx9(a, b); }\n"
    "float muladd_dx9(float a, float b, float c, uint mask) { return muladd_dx9(a, b, c); }\n"
    "#else\n"
    "float mul_dx9(float a, float b, uint mask) { precise float p = a * b; return (floatBitsToUint(a) & mask) == 0u ? 0.0 : p; }\n"
    "float muladd_dx9(float a, float b, float c, uint mask) { return ((floatBitsToUint(a) & mask) == 0u ? 0.0 : a * b) + c; }\n"
    "#endif\n"
    // The output CLAMP bit saturates to [0, 1] on the bits: NaN and negative values, -0.0 included, give
    // +0.0 and positive subnormals stay.
    "float saturate_output(float x) {\n"
    "    int i = floatBitsToInt(x);\n"
    "    return intBitsToFloat(i > 0x7F800000 ? 0 : clamp(i, 0, 0x3F800000));\n"
    "}\n"
    // OMOD gives +0.0 for a zero or subnormal result and keeps NaN bits. Halving flushes anything below
    // 2 * FLT_MIN to a signed zero, so tininess is detected before rounding.
    "float omod_up(float x, float scale) {\n"
    "    uint u = floatBitsToUint(x);\n"
    "    if ((u & 0x7FFFFFFFu) > 0x7F800000u) return x;\n"
    "    return (u & 0x7F800000u) == 0u ? 0.0 : x * scale;\n"
    "}\n"
    "float omod_half(float x) {\n"
    "    uint u = floatBitsToUint(x);\n"
    "    if ((u & 0x7FFFFFFFu) > 0x7F800000u) return x;\n"
    "    if ((u & 0x7F800000u) == 0u) return 0.0;\n"
    "    return (u & 0x7FFFFFFFu) < 0x01000000u ? uintBitsToFloat(u & 0x80000000u) : x * 0.5;\n"
    "}\n"
    // INT_TO_FLT and UINT_TO_FLT round to nearest even, which Vulkan does not require of the conversions.
    // Both halves convert exactly (at most 24 significant bits), so the rounded add gives the result.
    "float uint_to_flt(uint u) { return float(u & 0xFFFFFF00u) + float(u & 0xFFu); }\n"
    "float int_to_flt(int i) { return float(i & -256) + float(i & 255); }\n"
    // SIN and COS take turns. x - roundEven(x) reduces them exactly to [-0.5, 0.5], and so to [-pi, pi]
    // where Vulkan bounds the error. On quarter turns the console gives exact 0.0 and +-1.0, SIN +0.0 at
    // half turns. From 256 turns on it gives SIN +0.0 and COS 1.0.
    "bool large_turns(float x) { return (floatBitsToUint(x) & 0x7FFFFFFFu) >= 0x43800000u; }\n"
    "float sin_turns(float x) {\n"
    "    float turn = x - roundEven(x), quarters = turn * 4.0;\n"
    "    float r = abs(turn) == 0.5 ? 0.0 : abs(turn) == 0.25 ? quarters : sin(turn * 6.2831853);\n"
    // Only [2^-24, 256) turns can have nonzero sine. The unary input rule handles signed zero.
    "    return (floatBitsToUint(x) & 0x7fffffffu) - 0x33800000u >= 0x10000000u ? 0.0 : r;\n"
    "}\n"
    "float cos_turns(float x) {\n"
    "    float turn = x - roundEven(x), quarters = turn * 4.0;\n"
    "    float r = quarters == roundEven(quarters) ? 1.0 - abs(quarters) : cos(turn * 6.2831853);\n"
    "    return large_turns(x) ? 1.0 : r;\n"
    "}\n"
    "float fract_exact(float x) {\n"
    "    uint u = floatBitsToUint(x);\n"
    "    return u - 0x80000001u < 0x3effffffu ? 1.0 + x : fract(x);\n"
    "}\n"
    "float literal_bits(uint bits) { return uintBitsToFloat(bits); }\n"
    // CND* read a subnormal condition as zero and pass the raw bits of the chosen operand.
    "float cnd(bool test, float b, float c) { return uintBitsToFloat(test ? floatBitsToUint(b) : floatBitsToUint(c)); }\n"
    "bool cnd_zero(float x) { return (floatBitsToUint(x) & 0x7F800000u) == 0u; }\n"
    // Positive normals and +infinity: bits 0x00800000 to 0x7F800000.
    "bool cnd_positive(float x) { return floatBitsToUint(x) - 0x00800000u <= 0x7F000000u; }\n"
    // MUL_LIT rejects a nonpositive condition and an unordered or negative-infinite second operand.
    "float mul_lit(float a, float b, float c) {\n"
    "    if (!cnd_positive(c) || !(b > uintBitsToFloat(0xff800000u))) return uintBitsToFloat(0xff7fffffu);\n"
    "    float p = mul_dx9(a, b);\n"
    "    if (cnd_zero(p)) return 0.0;\n"
    "    return cnd((floatBitsToUint(a) & 0x7fffffffu) > 0x7f800000u, a, p);\n"
    "}\n"
    // The stack depth is a float even for the signed integer comparisons.
    "float pred_push(float a, bool test) {\n"
    "    if (cnd_zero(a)) return test ? 0.0 : 1.0;\n"
    "    return cnd((floatBitsToUint(a) & 0x7fffffffu) > 0x7f800000u, a, a + 1.0);\n"
    "}\n"
    "float pred_pop(float a, float b) {\n"
    "    if ((floatBitsToUint(a) & 0x7fffffffu) > 0x7f800000u) return a;\n"
    "    if ((floatBitsToUint(b) & 0x7fffffffu) > 0x7f800000u) return uintBitsToFloat(floatBitsToUint(b) ^ 0x80000000u);\n"
    "    float d = (cnd_zero(a) ? 0.0 : a) - (cnd_zero(b) ? 0.0 : b);\n"
    "    if (isnan(d)) return uintBitsToFloat(0xffc00000u);\n"
    "    return cnd_positive(d) ? d : 0.0;\n"
    "}\n"
    // MOVA rounds as floor(x + 0.5) and MOVA_FLOOR reads subnormals as zero. Results outside [-256, 255],
    // infinities and NaN give -256.
    // |x| >= 512, infinities and NaN are tested on the bits, so only finite values reach floor and compares.
    "bool mova_large(float x) { return (floatBitsToUint(x) & 0x7FFFFFFFu) >= 0x44000000u; }\n"
    "int mova_range(float x, float r) { return (!mova_large(x) && r >= -256.0 && r <= 255.0) ? int(r) : -256; }\n"
    "int mova(float x) {\n"
    "    float s = mova_large(x) ? 0.0 : x, r = floor(s);\n"
    "    return mova_range(x, s - r >= 0.5 ? r + 1.0 : r);\n"
    "}\n"
    "int mova_floor(float x) {\n"
    "    return mova_range(x, (floatBitsToUint(x) & 0x7F800000u) == 0u || mova_large(x) ? 0.0 : floor(x));\n"
    "}\n"
    // MAX and MIN compare with subnormals read as zero and return the raw bits of an operand. DX9 orders
    // -0.0 equal to +0.0 and returns src1 for any NaN. DX10 orders -0.0 below +0.0 and returns the operand
    // that is not NaN, or src0 when both are.
    "bool minmax_nan(uint u) { return (u & 0x7FFFFFFFu) > 0x7F800000u; }\n"
    "int minmax_key(uint u, bool dx10) {\n"
    "    int mag = int(u & 0x7FFFFFFFu);\n"
    "    mag = mag < 0x00800000 ? 0 : mag;\n"
    "    return int(u) < 0 ? (dx10 ? -1 - mag : -mag) : mag;\n"
    "}\n"
    "float max_dx9(float a, float b) {\n"
    "    uint ua = floatBitsToUint(a), ub = floatBitsToUint(b);\n"
    "    bool pick_a = !minmax_nan(ua) && !minmax_nan(ub) && minmax_key(ua, false) >= minmax_key(ub, false);\n"
    "    return uintBitsToFloat(pick_a ? ua : ub);\n"
    "}\n"
    "float max_first(float a, float b) {\n"
    "    uint ua = floatBitsToUint(a), ub = floatBitsToUint(b);\n"
    "    bool pick_b = !minmax_nan(ua) && !minmax_nan(ub) && minmax_key(ua, false) < minmax_key(ub, false);\n"
    "    return uintBitsToFloat(pick_b ? ub : ua);\n"
    "}\n"
    "float min_dx9(float a, float b) {\n"
    "    uint ua = floatBitsToUint(a), ub = floatBitsToUint(b);\n"
    "    bool pick_a = !minmax_nan(ua) && !minmax_nan(ub) && minmax_key(ua, false) < minmax_key(ub, false);\n"
    "    return uintBitsToFloat(pick_a ? ua : ub);\n"
    "}\n"
    "float max_dx10(float a, float b) {\n"
    "    uint ua = floatBitsToUint(a), ub = floatBitsToUint(b);\n"
    "    bool pick_a = minmax_nan(ub) || (!minmax_nan(ua) && minmax_key(ua, true) >= minmax_key(ub, true));\n"
    "    return uintBitsToFloat(pick_a ? ua : ub);\n"
    "}\n"
    "float min_dx10(float a, float b) {\n"
    "    uint ua = floatBitsToUint(a), ub = floatBitsToUint(b);\n"
    "    bool pick_a = minmax_nan(ub) || (!minmax_nan(ua) && minmax_key(ua, true) < minmax_key(ub, true));\n"
    "    return uintBitsToFloat(pick_a ? ua : ub);\n"
    "}\n"
    // Unary float ops read a zero or subnormal input as a signed zero and give at_zero for it, with its sign
    // when keep_sign. They pass NaN inputs unchanged, give 0xFFC00000 for invalid inputs (negative ones when
    // invalid is 1, infinities when it is 2) and flush subnormal results to a signed zero, with the input's
    // sign when zero_sign.
    "float unary_special(float x, float r, uint at_zero, bool keep_sign, uint invalid, bool zero_sign) {\n"
    "    uint u = floatBitsToUint(x), magnitude = u & 0x7FFFFFFFu, bits = floatBitsToUint(r);\n"
    "    if ((bits & 0x7F800000u) == 0u) bits = (zero_sign ? u : bits) & 0x80000000u;\n"
    "    if (magnitude < 0x00800000u) bits = keep_sign ? (u & 0x80000000u) | at_zero : at_zero;\n"
    "    if ((invalid == 1u && u > 0x807FFFFFu) || (invalid == 2u && magnitude == 0x7F800000u)) bits = 0xFFC00000u;\n"
    "    return uintBitsToFloat(magnitude > 0x7F800000u ? u : bits);\n"
    "}\n";

std::string cube_index_state(uint32_t mask, bool declare) {
    std::string text;
    for (uint32_t unit = 0; unit < 16; ++unit)
        if (mask & (1u << unit)) text += format("%scubeIndex%u = 0.0;\n", declare ? "float " : "", unit);
    return text;
}

std::string preamble(uint32_t registers, bool dispatched, uint32_t cube_indices) {
    return "#version 450 core\n#extension GL_EXT_samplerless_texture_functions : enable\n" + format("vec4 R[%u];\n", registers) +
           cube_index_state(cube_indices, true) + "vec4 PV = vec4(0.0);\n"
           "float PS = 0.0;\n"
           "vec4 gradH = vec4(0), gradV = vec4(0);\n"
           "ivec4 AR = ivec4(0); int aL = 0;\n"
           "bool act = true, pred = false;\n"
           + format("bool stk[%u];\n", dispatched ? 256 : 16) +
           "int sp = 0;\n"
           "uint loop_steps = 0u;\n"
           "int mul_high(int a, int b) { int hi, lo; imulExtended(a, b, hi, lo); return hi; }\n"
           "uint mul_high(uint a, uint b) { uint hi, lo; umulExtended(a, b, hi, lo); return hi; }\n" +
           std::string(kAluHelpers) +
           "vec4 map_components(vec4 color, uvec4 selectors) {\n"
           "    selectors &= 7u;\n"
           "    float c[6] = float[](color.r, color.g, color.b, color.a, 0.0, 1.0);\n"
           "    return vec4(c[selectors.r], c[selectors.g], c[selectors.b], c[selectors.a]);\n"
           "}\n"
           "int border_index(int i, int size, uint mode) {\n"
           "    if (mode == 0u) return (i % size + size) % size;\n"
           "    if (mode == 1u) { int p = (i % (2*size) + 2*size) % (2*size); return min(p, 2*size-1-p); }\n"
           // Modes 3, 5 and 7 mirror once before they clamp.
           "    if ((mode & 1u) != 0u && i < 0) i = -1 - i;\n"
           "    return mode == 2u || mode == 3u ? clamp(i, 0, size-1) : i;\n"
           "}\n"
           "vec4 border_tap(sampler2D tex, ivec2 pos, ivec2 size, uint wrap, vec4 border, int mip) {\n"
           "    pos = ivec2(border_index(pos.x,size.x,wrap & 7u), border_index(pos.y,size.y,(wrap >> 3) & 7u));\n"
           "    if (any(lessThan(pos,ivec2(0))) || any(greaterThanEqual(pos,size))) return border;\n"
           "    return texelFetch(tex,pos,mip);\n"
           "}\n"
           "vec4 border_level(sampler2D tex, vec2 uv, ivec2 offset, uint wrap, vec4 border, int mip) {\n"
           "    ivec2 size = textureSize(tex,mip); vec2 p = uv * vec2(size) + vec2(offset);\n"
           // Half borders (modes 4 and 5) clamp to the outer texel edge, where linear taps take half the border.
           "    uvec2 mode = uvec2(wrap & 7u, (wrap >> 3) & 7u);\n"
           "    p = mix(p, abs(p), equal(mode, uvec2(5u)));\n"
           "    p = mix(p, clamp(p,vec2(0.0),vec2(size)), equal(mode | 1u, uvec2(5u)));\n"
           "    if ((wrap & 64u) == 0u) return border_tap(tex,ivec2(floor(p)),size,wrap,border,mip);\n"
           "    p -= 0.5; ivec2 i = ivec2(floor(p)); vec2 f = fract(p);\n"
           "    vec4 a = mix(border_tap(tex,i,size,wrap,border,mip),border_tap(tex,i+ivec2(1,0),size,wrap,border,mip),f.x);\n"
           "    vec4 b = mix(border_tap(tex,i+ivec2(0,1),size,wrap,border,mip),border_tap(tex,i+ivec2(1),size,wrap,border,mip),f.x);\n"
           "    return mix(a,b,f.y);\n"
           "}\n"
           // The hardware's cube map form: (t, s, 2 * major axis, face), each scaled by the major axis. Ties go to z, then y, then x.
           "vec4 cube_address(vec3 d, vec4 p) {\n"
           "    d = mix(d, vec3(0.0), equal(floatBitsToUint(d) & 0x7f800000u, uvec3(0u)));\n"
           "    vec3 a = abs(d);\n"
           "    vec4 n = uintBitsToFloat(floatBitsToUint(p) ^ 0x80000000u);\n"
           "    if (a.z >= a.x && a.z >= a.y) return floatBitsToInt(d.z) >= 0 ? vec4(n.y, p.w, 2.0 * d.z, 4.0) : vec4(n.y, n.w, 2.0 * d.z, 5.0);\n"
           "    if (a.y >= a.x) return floatBitsToInt(d.y) >= 0 ? vec4(p.x, p.w, 2.0 * d.y, 2.0) : vec4(n.x, p.w, 2.0 * d.y, 3.0);\n"
           "    return d.x < 0.0 ? vec4(n.y, p.z, 2.0 * d.x, 1.0) : vec4(n.y, n.z, 2.0 * d.x, 0.0);\n"
           "}\n"
           // The reverse, from the (s, t, face) a cube fetch receives, with s and t in 1 to 2.
           "vec3 cube_direction(vec3 c) {\n"
           "    float s = (c.x - 1.5) * 2.0, t = (c.y - 1.5) * 2.0;\n"
           // Keep the face's axis strictly longest, since Vulkan picks tied faces as it likes.
           "    s *= 0.99999994; t *= 0.99999994;\n"
           "    int face = int(clamp(c.z + 1.0 / 128.0, 0.0, 5.0));\n"
           "    if (face == 0) return vec3(1.0, -t, -s);\n"
           "    if (face == 1) return vec3(-1.0, -t, s);\n"
           "    if (face == 2) return vec3(s, 1.0, t);\n"
           "    if (face == 3) return vec3(s, -1.0, -t);\n"
           "    if (face == 4) return vec3(s, -t, 1.0);\n"
           "    return vec3(-s, -t, -1.0);\n"
           "}\n";
}

std::string uniforms(const ShaderUse &use, char stage) {
    std::string text;
    const bool compute = stage == 'C', vertex = stage != 'P';
    if (compute) stage = 'V';
    unsigned binding = std::popcount(use.samplers);
    for (unsigned unit = 0; unit < 16; unit++)
        if (use.sample_loads & (1u << unit))
            text += format("layout(set = %u, binding = %u) uniform texture2DMS ms%u;\n",
                           vertex ? 0 : 2, binding++, unit);
    text += format("layout(std140, set = %u, binding = 0) uniform Params { vec4 Alpha; vec4 Viewport; "
                   "uvec4 Base; uvec4 Map[16]; uvec4 Loop[8]; uint Bools; vec4 Border[16]; };\n",
                   compute ? 2 : vertex ? 1 : 3);
    if (!use.registers && !use.blocks) return text;
    // The draw starts with its constant registers and one offset/length per block.
    text += format("layout(std430, set = %u, binding = %u) readonly buffer %cUniforms { vec4 Data[]; };\n",
                   vertex ? 0 : 2, binding, stage);
    if (use.registers) text += format("#define %cR(i) Data[Base.x + uint(i)]\n", stage);
    uint32_t descriptor = use.registers ? use.register_count : 0;
    for (uint32_t block = 0; block < std::size(use.block_entries); block++) {
        if (!(use.blocks & (1u << block))) continue;
        text += format("vec4 %cB%u(int i) { uvec2 d = floatBitsToUint(Data[Base.x + %uu]).xy; "
                       "return uint(i) < d.y ? Data[Base.x + d.x + uint(i)] : vec4(0); }\n",
                       stage, block, descriptor++);
    }
    return text;
}

} // namespace

TranslatedProgram translate_program(const ShaderSource &vertex, const ShaderSource &pixel,
                                    const uint32_t sampler_dims[16], const uint32_t vertex_sampler_dims[16],
                                    uint32_t unsigned_color_targets) {
    TranslatedProgram out;

    Translator vs;
    vs.code = vertex.code;
    vs.size = vertex.size;
    vs.vertex = true;
    vs.sampler_dims = vertex_sampler_dims;
    vs.register_draw = vertex.vertex_id;
    vs.ring_stage = vertex.ring_stage;
    vs.run();
    if (vs.use.ring_read) {
        if (vs.use.blocks & (1u << 15)) vs.fail("ring fetch and uniform block 15");
        vs.use.blocks |= 1u << 15;
        vs.use.block_entries[15] = 1u << 20;
    }
    Translator ps;
    ps.code = pixel.code;
    ps.size = pixel.size;
    ps.vertex = false;
    ps.sampler_dims = sampler_dims;
    ps.register_draw = vertex.vertex_id;
    ps.run();
    std::copy_n(vs.use.block_entries, std::size(vs.use.block_entries), vs.use.referenced_entries);
    std::copy_n(ps.use.block_entries, std::size(ps.use.block_entries), ps.use.referenced_entries);
    if (!vertex.vertex_id) {
        for (unsigned block = 0; block < 16; block++) {
            vs.use.block_entries[block] = std::max((vertex.block_sizes[block] + 15) / 16, 16u);
            ps.use.block_entries[block] = std::max((pixel.block_sizes[block] + 15) / 16, 16u);
        }
    }
    out.error = !vs.error.empty() ? "vertex shader: " + vs.error : !ps.error.empty() ? "pixel shader: " + ps.error : "";
    for (const Translator *stage : {&vs, &ps})
        for (const auto &feature : stage->approximations)
            out.unsupported.push_back((stage->vertex ? "VS " : "PS ") + feature);
    out.vertex_use = vs.use;
    out.pixel_use = ps.use;

    // Vertex outputs and pixel inputs are matched by semantic number.
    uint32_t param_semantics[32];
    for (uint32_t n = 0; n < 32; n++) param_semantics[n] = (vertex.regs[4 + n / 4] >> (8 * (n % 4))) & 0xFF;

    uint32_t attribute_count = std::min<uint32_t>(vertex.regs[16], 32);
    uint32_t input_count = std::min<uint32_t>(pixel.regs[4], 32);
    // Inputs land in the low registers before the program runs.
    vs.use.working_registers = std::max(vs.use.working_registers, attribute_count + 1);
    bool geometry = vertex.ring_stage == RingStage::Geometry;
    if (geometry) vs.use.working_registers = std::max(vs.use.working_registers, 2u);
    const bool ps_front_face = ((pixel.regs[3] >> 8) & 1u) != 0u;
    const uint32_t ps_ff_addr = (pixel.regs[3] >> 12) & 31u;
    ps.use.working_registers = std::max({ps.use.working_registers, input_count,
                                         ((pixel.regs[2] >> 10) & 31) + 1,
                                         ps_front_face ? (ps_ff_addr + 1u) : 0u});
    out.vertex_use = vs.use;
    out.pixel_use = ps.use;
    std::string text = preamble(vs.use.working_registers, vs.dispatched, vs.cube_index_mask) + uniforms(vs.use, 'V');
    size_t sampler_start = text.size();
    for (uint32_t unit = 0; unit < 16; unit++) {
        if (!(vs.use.samplers & (1u << unit))) continue;
        uint32_t dim = vertex_sampler_dims ? vertex_sampler_dims[unit] : kSampler2D;
        const char *type = dim == kSamplerCubeArray ? "samplerCubeArray" : dim == kSamplerCube ? "samplerCube" : (dim == kSampler2DArray || dim == kSampler2DArrayMSAA) ? "sampler2DArray" : dim == kSampler3D ? "sampler3D" : "sampler2D";
        if (vs.use.compare_samplers & (1u << unit)) type = "sampler2DShadow";
        text += format("layout(set = 0, binding = %u) uniform %s vtex%u;\n",
                       std::popcount(vs.use.samplers & ((1u << unit) - 1)), type, unit);
    }
    if (vs.use.streams) {
        unsigned inputs = std::popcount(vs.use.samplers) + std::popcount(vs.use.sample_loads) + bool(vs.use.registers || vs.use.blocks);
        auto &compute = out.stream_compute;
        compute = preamble(vs.use.working_registers, vs.dispatched, vs.cube_index_mask) + "#define GX2_CAPTURE\n" + uniforms(vs.use, 'C');
        compute += text.substr(sampler_start);
        compute += format("layout(std430,set=0,binding=%u) readonly buffer Vertices { vec4 inputs[]; };\n", inputs);
        compute += "layout(std430,set=1,binding=0) buffer Capture { uint words[]; };\n"
                   "layout(std140,set=2,binding=1) uniform Streams { uvec4 start, stride; uint vertices; };\n"
                   "layout(local_size_x=64) in;\n"
                   "void stream_word(uint slot, uint offset, uint value) {\n"
                   "    if (offset < stride[slot]) words[start[slot] + gl_GlobalInvocationID.x * stride[slot] + offset] = value;\n"
                   "}\nuint emitted = 0u; vec4 captured_position;\n#define gl_Position captured_position\n";
        for (unsigned i = 0; i < 32; i++)
            if (vs.use.params & (1u << i)) compute += format("vec4 param%u;\n", i);
        compute += "void fetch_attributes() {\n";
        for (unsigned i = 0; i < attribute_count; i++)
            compute += format("R[%u] = inputs[gl_GlobalInvocationID.x * %uu + %uu];\n", i+1, attribute_count+1, i+1);
        compute += format("}\nvoid main() { if (gl_GlobalInvocationID.x >= vertices) return;\n"
                          "for (int i=0; i<%u; i++) R[i]=vec4(0);\nR[0]=inputs[gl_GlobalInvocationID.x * %uu];\n",
                          vs.use.working_registers, geometry ? 2 : attribute_count+1);
        if (geometry) compute += "R[1]=inputs[gl_GlobalInvocationID.x * 2u + 1u];\n";
        compute += vs.body + "}\n";
    }
    for (uint32_t n = 0; n < attribute_count; n++) text += format("layout(location = %u) in vec4 attr%u;\n", n, n);
    for (uint32_t n = 0; n < 32; n++) {
        if (!(vs.use.params & (1u << n))) continue;
        text += format("vec4 param%u;\nlayout(location = %u) out vec4 varying%u;\n", n, n, n);
    }
    text += "void fetch_attributes() {\n";
    for (uint32_t n = 0; n < attribute_count; n++) {
        out.attribute_semantics.push_back(vertex.regs[17 + n] & 0xFF);
        text += format("    R[%u] = attr%u;\n", n + 1, n);
    }
    text += "}\nvoid run_vertex(int index) {\n";
    text += cube_index_state(vs.cube_index_mask, false);
    text += format("    for (int i = 0; i < %u; i++) R[i] = vec4(0.0);\n", vs.use.working_registers);
    if (vertex.vertex_id)
        text += "    uint id = uint(gl_InstanceIndex);\n"
                "    R[0] = uintBitsToFloat(uvec4(uint(index), Base.y == 0u ? 0u : id / Base.y,"
                " Base.z == 0u ? 0u : id / Base.z, id));\n";
    if (vertex.ring_stage == RingStage::Copy)
        text += format("R[0].x = uintBitsToFloat(uint(index) * %uu);\n",vertex.copy_stride);
    if (vertex.rectangle)
        text += "    AR = ivec4(0); sp = aL = 0; act = true; pred = false; PV = vec4(0); PS = 0.0; loop_steps = 0u;\n";
    text += vs.body + "}\nvoid main() {\n";
    if (vertex.rectangle) {
        // Each generated index encodes the first guest vertex and a corner.
        text += "    int base = gl_VertexIndex >> 2, corner = gl_VertexIndex & 3;\n"
                "    if (corner != 3) { run_vertex(base + corner); } else {\n"
                "        run_vertex(base); vec4 pos = gl_Position;\n";
        for (unsigned n = 0; n < 32; n++)
            if (vs.use.params & (1u << n)) text += format("        vec4 p%u = param%u;\n", n, n);
        text += "        run_vertex(base + 1); pos -= gl_Position;\n";
        for (unsigned n = 0; n < 32; n++)
            if (vs.use.params & (1u << n)) text += format("        p%u -= param%u;\n", n, n);
        text += "        run_vertex(base + 2); gl_Position += pos;\n";
        for (unsigned n = 0; n < 32; n++)
            if (vs.use.params & (1u << n)) text += format("        param%u += p%u;\n", n, n);
        text += "    }\n";
    } else if (vertex.points) text += "    run_vertex(gl_VertexIndex >> 2);\n";
    else text += "    run_vertex(gl_VertexIndex);\n";
    for (uint32_t n = 0; n < 32; n++)
        if (vs.use.params & (1u << n)) text += format("    varying%u = param%u;\n", n, n);
    text += "    gl_Position.xy = gl_Position.xy * Viewport.xy + gl_Position.w * Viewport.zw;\n";
    if (vertex.points)
        text += "    vec2 corner[4] = vec2[](vec2(-1,-1), vec2(1,-1), vec2(1,1), vec2(-1,1));\n"
                "    gl_Position.xy += corner[gl_VertexIndex & 3] * Alpha.zw * gl_Position.w;\n";
    if (!vertex.zero_to_one) text += "    gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5;\n";
    if (vertex.clip_disabled) text += "    gl_Position.z = clamp(gl_Position.z, 0.0, gl_Position.w);\n";
    text += "    gl_PointSize = 1.0;\n}\n";
    out.vertex = text;

    text = preamble(ps.use.working_registers, ps.dispatched, ps.cube_index_mask) + uniforms(ps.use, 'P');
    if (ps.register_draw && (ps.defers_kill || ps.body.find("!killed") != std::string::npos)) text += "bool killed = false;\n";
    if (ps.body.find("quad_active(") != std::string::npos)
        text += "bool quad_active(bool activeLane) {\n"
                "    float lane = float(activeLane);\n"
                "    float row = max(lane, abs(dFdxFine(lane)));\n"
                "    return max(row, abs(dFdyFine(row))) != 0.0;\n}\n";
    for (uint32_t unit = 0; unit < 16; unit++) {
        if (!(ps.use.samplers & (1u << unit))) continue;
        uint32_t dim = sampler_dims[unit];
        const char *type = dim == kSamplerCubeArray ? "samplerCubeArray" : dim == kSamplerCube ? "samplerCube" : (dim == kSampler2DArray || dim == kSampler2DArrayMSAA) ? "sampler2DArray" : dim == kSampler3D ? "sampler3D" : "sampler2D";
        if (ps.use.compare_samplers & (1u << unit)) type = "sampler2DShadow";
        text += format("layout(set = 2, binding = %u) uniform %s tex%u;\n",
                       std::popcount(ps.use.samplers & ((1u << unit) - 1)), type, unit);
    }
    std::string inputs;
    uint32_t declared[8] = {};
    for (uint32_t n = 0; n < input_count; n++) {
        uint32_t semantic = pixel.regs[5 + n] & 0xFF;
        uint32_t location = 0;
        while (location < 32 && (!(vs.use.params & (1u << location)) || param_semantics[location] != semantic))
            location++;
        if (location == 32) {
            inputs += format("    R[%u] = vec4(0.0, 0.0, 0.0, 1.0);\n", n);
            continue;
        }
        bool flat = vertex.vertex_id && (pixel.regs[5 + n] & (1 << 10));
        out.pixel_use.flat |= flat;
        if (!(declared[semantic / 32] & (1u << (semantic % 32))))
            text += format("layout(location = %u) %sin vec4 sem%u;\n", location, flat ? "flat " : "", semantic);
        declared[semantic / 32] |= 1u << (semantic % 32);
        inputs += format("    R[%u] = sem%u;\n", n, semantic);
    }
    // The fragment position can be requested in a register of its own.
    if ((pixel.regs[2] >> 8) & 1)
        inputs += format("    R[%u] = vec4(gl_FragCoord.xyz, 1.0 / gl_FragCoord.w);\n", (pixel.regs[2] >> 10) & 31);
    if (ps_front_face) {
        static constexpr char kChan[4] = {'x', 'y', 'z', 'w'};
        const uint32_t ff_chan = (pixel.regs[3] >> 9) & 3u;
        const bool ff_all_bits = ((pixel.regs[3] >> 11) & 1u) != 0u;
        inputs += format("    R[%u].%c = %s;\n", ps_ff_addr, kChan[ff_chan],
                         ff_all_bits ? "uintBitsToFloat(gl_FrontFacing ? 1u : 0u)"
                                     : "(gl_FrontFacing ? 1.0 : -1.0)");
    }
    for (uint32_t n = 0; n < 8; n++) {
        if (!(ps.use.colors & (1u << n))) continue;
        uint32_t location = std::popcount(ps.use.colors & ((1u << n) - 1));
        if (unsigned_color_targets & (1u << n))
            text += format("vec4 color%u;\nlayout(location = %u) out uvec4 uintColor%u;\n", n, location, n);
        else
            text += format("layout(location = %u) out vec4 color%u;\n", location, n);
    }
    text += "bool alpha_passes(float a) {\n"
            "    float alpha_ref = Alpha.y;\n"
            "    switch (int(Alpha.x)) {\n"
            "    case 0: return false;\n    case 1: return a < alpha_ref;\n    case 2: return a == alpha_ref;\n"
            "    case 3: return a <= alpha_ref;\n    case 4: return a > alpha_ref;\n    case 5: return a != alpha_ref;\n"
            "    case 6: return a >= alpha_ref;\n    default: return true;\n    }\n}\n";
    text += format("void main() {\n    for (int i = 0; i < %u; i++) R[i] = vec4(0.0);\n", ps.use.working_registers) + inputs;
    if (ps.body.find("gl_FragDepth =") != std::string::npos) text += "    gl_FragDepth = gl_FragCoord.z;\n";
    text += ps.body;
    if (ps.defers_kill) text += "    if (killed) discard;\n";
    if (ps.use.colors & 1) text += "    if (!alpha_passes(color0.a)) discard;\n";
    for (uint32_t n = 0; n < 8; n++)
        if ((ps.use.colors & unsigned_color_targets) & (1u << n))
            text += format("    uintColor%u = floatBitsToUint(color%u);\n", n, n);
    text += "}\n";
    out.pixel = text;
    return out;
}

namespace {

std::string vk_preamble(const Translator &t, const char *stage_field, bool is_vs, bool is_compute,
                        uint32_t attribute_count) {
    std::string s = "#version 450 core\n"
                    "#extension GL_EXT_buffer_reference : require\n"
                    "#extension GL_EXT_buffer_reference2 : require\n"
                    "#extension GL_EXT_buffer_reference_uvec2 : require\n"
                    "#extension GL_EXT_nonuniform_qualifier : require\n"
                    "#extension GL_EXT_samplerless_texture_functions : require\n"
                    "#ifdef RECOMP_QUAD_DERIVATIVES\n"
                    "#extension GL_KHR_shader_subgroup_quad : require\n"
                    "#endif\n";
    // Only comparisons on cube arrays take a bias or an explicit LOD that core GLSL lacks.
    if (t.body.find("samplerCubeArrayShadow") != std::string::npos) s += "#extension GL_EXT_texture_shadow_lod : require\n";
    if (is_vs) {
        s += format("layout(constant_id = %u) const uint kSpecZRemap = 0u;\n", abi::kSpecIdZRemap);
        s += format("layout(constant_id = %u) const uint kSpecZClamp = 0u;\n", abi::kSpecIdZClamp);
    } else if (!is_compute) {
        s += format("layout(constant_id = %u) const uint kSpecAlphaTest = 0u;\n", abi::kSpecIdAlphaTest);
    }
    s += format("layout(constant_id = %u) const uint kSpecSoftBorder = %uu;\n", abi::kSpecIdSoftBorder, is_compute ? 1u : 0u);
    s += "layout(push_constant, std430) uniform Push {\n"
         "    uvec2 vertex_stage;\n"
         "    uvec2 fragment_stage;\n"
         "    uvec2 compute_stage;\n"
         "    uvec2 fetch_records;\n"
         "    uvec2 job_records;\n"
         "    uint fetch_record_count;\n"
         "    int base_vertex;\n"
         "    uint start_instance;\n"
         "    uint reserved0;\n"
         "    uint reserved1;\n"
         "    uint reserved2;\n"
         "} push;\n";
    s += "layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer WordSpan {\n"
         "    uint words[];\n"
         "};\n"
         "layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Vec4Span {\n"
         "    uvec4 vecs[];\n"
         "};\n"
         "struct BlockRef {\n"
         "    uvec2 address;\n"
         "    uint vector_count;\n"
         "    uint reserved;\n"
         "};\n"
         "layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer BlockRefSpan {\n"
         "    BlockRef refs[];\n"
         "};\n"
         "struct TextureRecord {\n"
         "    uint image_slot;\n"
         "    uint sampler_slot;\n"
         "    uint reserved0;\n"
         "    uint reserved1;\n"
         "    uvec4 map;\n"
         "    vec4 border;\n"
         "};\n"
         "layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer TextureRecordSpan {\n"
         "    TextureRecord recs[];\n"
         "};\n"
         "struct FetchRecord {\n"
         "    uvec2 address;\n"
         "    uint byte_length;\n"
         "    uint stride;\n"
         "    uint attribute_offset;\n"
         "    uint divisor;\n"
         "    uint format;\n"
         "    uint selectors;\n"
         "};\n"
         "layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer FetchRecordSpan {\n"
         "    FetchRecord recs[];\n"
         "};\n"
         "layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer StageDataBuf {\n"
         "    uvec2 alu_constants;\n"
         "    uvec2 blocks;\n"
         "    uvec2 textures;\n"
         "    uvec2 loops;\n"
         "    uint alu_vector_count;\n"
         "    uint bool_mask;\n"
         "    uint step_rate0;\n"
         "    uint step_rate1;\n"
         "    vec4 alpha;\n"
         "    vec4 viewport;\n"
         "    uvec2 clip_planes;\n"
         "    uint reserved0;\n"
         "    uint reserved1;\n"
         "};\n";
    static constexpr struct {
        const char *glsl_type;
        const char *name;
    } kImageArrays[21] = {
        {"texture2D", "uTex2DF"},           {"itexture2D", "uTex2DS"},           {"utexture2D", "uTex2DU"},
        {"texture2DArray", "uTex2DArrayF"}, {"itexture2DArray", "uTex2DArrayS"}, {"utexture2DArray", "uTex2DArrayU"},
        {"textureCube", "uTexCubeF"},       {"itextureCube", "uTexCubeS"},       {"utextureCube", "uTexCubeU"},
        {"texture3D", "uTex3DF"},           {"itexture3D", "uTex3DS"},           {"utexture3D", "uTex3DU"},
        {"texture2DMS", "uTex2DMSF"},       {"itexture2DMS", "uTex2DMSS"},       {"utexture2DMS", "uTex2DMSU"},
        {"texture2DMSArray", "uTex2DMSArrayF"}, {"itexture2DMSArray", "uTex2DMSArrayS"}, {"utexture2DMSArray", "uTex2DMSArrayU"},
        {"textureCubeArray", "uTexCubeArrayF"}, {"itextureCubeArray", "uTexCubeArrayS"}, {"utextureCubeArray", "uTexCubeArrayU"},
    };
    for (unsigned i = 0; i < std::size(kImageArrays); ++i) {
        if (t.vk_image_array_mask & (1u << i)) {
            s += format("layout(set = %u, binding = %u) uniform %s %s[];\n",
                        abi::kBindlessSet, abi::kBindlessImageBinding, kImageArrays[i].glsl_type, kImageArrays[i].name);
        }
    }
    if (t.vk_uses_plain_sampler) {
        s += format("layout(set = %u, binding = %u) uniform sampler uSamplers[];\n",
                    abi::kBindlessSet, abi::kBindlessSamplerBinding);
    }
    if (t.vk_uses_shadow_sampler) {
        s += format("layout(set = %u, binding = %u) uniform samplerShadow uShadowSamplers[];\n",
                    abi::kBindlessSet, abi::kBindlessSamplerBinding);
    }
    s += format("vec4 R[%u];\n"
                "vec4 PV = vec4(0.0);\n"
                "float PS = 0.0;\n"
                "vec4 gradH = vec4(0), gradV = vec4(0);\n"
                "ivec4 AR = ivec4(0); int aL = 0;\n"
                "bool act = true, pred = false;\n"
                "bool stk[%u];\n"
                "int sp = 0;\n"
                "uint loop_steps = 0u;\n",
                t.use.working_registers, t.dispatched ? 256u : 16u);
    s += cube_index_state(t.cube_index_mask, true);
    s += "bool has_bda(uvec2 addr) { return (addr.x | addr.y) != 0u; }\n"
         "int mul_high(int a, int b) { int hi, lo; imulExtended(a, b, hi, lo); return hi; }\n"
         "uint mul_high(uint a, uint b) { uint hi, lo; umulExtended(a, b, hi, lo); return hi; }\n";
    s += kAluHelpers;
    s += format("vec4 read_alu_reg(int index) {\n"
                "    if (uint(index) >= 256u) return uintBitsToFloat(uvec4(0x7FFFFFFFu));\n"
                "    if (!has_bda(push.%s)) return vec4(0.0);\n"
                "    StageDataBuf st = StageDataBuf(push.%s);\n"
                "    if (!has_bda(st.alu_constants) || uint(index) >= st.alu_vector_count) return vec4(0.0);\n"
                "    return uintBitsToFloat(Vec4Span(st.alu_constants).vecs[uint(index)]);\n"
                "}\n"
                "vec4 read_block(uint block, int index) {\n"
                "    if (index < 0 || block >= 32u || !has_bda(push.%s)) return vec4(0.0);\n"
                "    StageDataBuf st = StageDataBuf(push.%s);\n"
                "    if (!has_bda(st.blocks)) return vec4(0.0);\n"
                "    BlockRef bref = BlockRefSpan(st.blocks).refs[block];\n"
                "    if (!has_bda(bref.address) || uint(index) >= bref.vector_count) return vec4(0.0);\n"
                "    return uintBitsToFloat(Vec4Span(bref.address).vecs[uint(index)]);\n"
                "}\n"
                "uvec4 read_loop(uint idx) {\n"
                "    if (idx >= 8u || !has_bda(push.%s)) return uvec4(0u);\n"
                "    StageDataBuf st = StageDataBuf(push.%s);\n"
                "    if (!has_bda(st.loops)) return uvec4(0u);\n"
                "    return Vec4Span(st.loops).vecs[idx];\n"
                "}\n"
                "uint read_bools() {\n"
                "    if (!has_bda(push.%s)) return 0u;\n"
                "    return StageDataBuf(push.%s).bool_mask;\n"
                "}\n"
                "TextureRecord read_tex_record(uint idx) {\n"
                "    if (!has_bda(push.%s)) return TextureRecord(0u, 0xFFFFFFFFu, 0u, 0u, uvec4(0u, 1u, 2u, 3u), vec4(0.0));\n"
                "    StageDataBuf st = StageDataBuf(push.%s);\n"
                "    if (!has_bda(st.textures)) return TextureRecord(0u, 0xFFFFFFFFu, 0u, 0u, uvec4(0u, 1u, 2u, 3u), vec4(0.0));\n"
                "    return TextureRecordSpan(st.textures).recs[idx];\n"
                "}\n",
                stage_field, stage_field, stage_field, stage_field, stage_field,
                stage_field, stage_field, stage_field, stage_field, stage_field);
    s += "uvec4 map_components_bits(uvec4 color_bits, uvec4 selectors, bool integer_view) {\n"
         "    selectors = min(selectors & 7u, uvec4(5u));\n"
         "    uint one_bits = integer_view ? 1u : 0x3F800000u;\n"
         "    uint c[6] = uint[](color_bits.r, color_bits.g, color_bits.b, color_bits.a, 0u, one_bits);\n"
         "    return uvec4(c[selectors.r], c[selectors.g], c[selectors.b], c[selectors.a]);\n"
         "}\n"
         "vec4 cube_address(vec3 d, vec4 p) {\n"
         "    d = mix(d, vec3(0.0), equal(floatBitsToUint(d) & 0x7f800000u, uvec3(0u)));\n"
         "    vec3 a = abs(d);\n"
         "    vec4 n = uintBitsToFloat(floatBitsToUint(p) ^ 0x80000000u);\n"
         "    if (a.z >= a.x && a.z >= a.y) return floatBitsToInt(d.z) >= 0 ? vec4(n.y, p.w, 2.0 * d.z, 4.0) : vec4(n.y, n.w, 2.0 * d.z, 5.0);\n"
         "    if (a.y >= a.x) return floatBitsToInt(d.y) >= 0 ? vec4(p.x, p.w, 2.0 * d.y, 2.0) : vec4(n.x, p.w, 2.0 * d.y, 3.0);\n"
         "    return d.x < 0.0 ? vec4(n.y, p.z, 2.0 * d.x, 1.0) : vec4(n.y, n.z, 2.0 * d.x, 0.0);\n"
         "}\n"
         "vec3 cube_direction(vec3 c) {\n"
         "    float s = (c.x - 1.5) * 2.0, t = (c.y - 1.5) * 2.0;\n"
         // Break face ties without moving interior points across nearest texel boundaries.
         "    if (abs(s) == 1.0) s *= 0.99999994;\n"
         "    if (abs(t) == 1.0) t *= 0.99999994;\n"
         "    int face = int(clamp(c.z + 1.0 / 128.0, 0.0, 5.0));\n"
         "    if (face == 0) return vec3(1.0, -t, -s);\n"
         "    if (face == 1) return vec3(-1.0, -t, s);\n"
         "    if (face == 2) return vec3(s, 1.0, t);\n"
         "    if (face == 3) return vec3(s, -1.0, -t);\n"
         "    if (face == 4) return vec3(s, -t, 1.0);\n"
         "    return vec3(-s, -t, -1.0);\n"
         "}\n";
    if (t.vk_image_array_mask & 63u) {
        s += "int border_index(int i, int size, uint mode) {\n"
             "    if (mode == 0u) return (i % size + size) % size;\n"
             "    if (mode == 1u) { int p = (i % (2 * size) + 2 * size) % (2 * size); return min(p, 2 * size - 1 - p); }\n"
             // Modes 3, 5 and 7 mirror once before they clamp.
             "    if ((mode & 1u) != 0u && i < 0) i = -1 - i;\n"
             "    return mode == 2u || mode == 3u ? clamp(i, 0, size - 1) : i;\n"
             "}\n";
    }
    if (t.vk_image_array_mask & 7u) {
        // A point sample in a half border mode reads the edge texel past the edge, after mode 5 mirrors the
        // texel index once.
        s += "int half_point(int i, int size, uint mode) {\n"
             "    if ((mode | 1u) != 5u) return i;\n"
             "    if (mode == 5u && i < 0) i = -1 - i;\n"
             "    return clamp(i, 0, size - 1);\n"
             "}\n";
        // Integer views take the texel or the border bits of the point sample.
        for (const auto &[bit, name, bits] : {std::tuple{1u, "S", "intBitsToFloat"}, std::tuple{2u, "U", "uintBitsToFloat"}}) {
            if (!(t.vk_image_array_mask & (1u << bit))) continue;
            s += format("vec4 border_point_vk_%s(uint img, vec2 uv, ivec2 offset, uint wrap, vec4 border, int mip) {\n"
                        "    ivec2 size = textureSize(uTex2D%s[img], mip);\n"
                        "    precise vec2 q = uv * vec2(size) + vec2(offset);\n"
                        "    ivec2 i = ivec2(floor(q));\n"
                        "    i = ivec2(half_point(i.x, size.x, wrap & 7u), half_point(i.y, size.y, (wrap >> 3) & 7u));\n"
                        "    i = ivec2(border_index(i.x, size.x, wrap & 7u), border_index(i.y, size.y, (wrap >> 3) & 7u));\n"
                        "    if (any(lessThan(i, ivec2(0))) || any(greaterThanEqual(i, size))) return border;\n"
                        "    return %s(texelFetch(uTex2D%s[img], i, mip));\n"
                        "}\n", name, name, bits, name);
        }
    }
    if (t.vk_uses_shadow_sampler) {
        s += "float compare_vk(float ref, float d, uint func) {\n"
             "    bool pass = func == 7u || (func == 1u && ref < d) || (func == 2u && ref == d) || (func == 3u && ref <= d) ||\n"
             "                (func == 4u && ref > d) || (func == 5u && ref != d) || (func == 6u && ref >= d);\n"
             "    return pass ? 1.0 : 0.0;\n"
             "}\n";
    }
    if (t.vk_image_array_mask & 1u) {
        s += "vec4 border_tap_vk(uint img, ivec2 pos, ivec2 size, uint wrap, vec4 border, int mip) {\n"
             "    pos = ivec2(border_index(pos.x, size.x, wrap & 7u), border_index(pos.y, size.y, (wrap >> 3) & 7u));\n"
             "    if (any(lessThan(pos, ivec2(0))) || any(greaterThanEqual(pos, size))) return border;\n"
             "    return texelFetch(uTex2DF[img], pos, mip);\n"
             "}\n"
             // Half borders (modes 4 and 5) clamp to the outer texel edge, where linear taps take half the border.
             // The texel position rounds uv * size before it adds the offset, unfused.
             "vec2 border_coord(vec2 uv, ivec2 size, ivec2 offset, uint wrap) {\n"
             "    precise vec2 p = uv * vec2(size) + vec2(offset);\n"
             "    uvec2 mode = uvec2(wrap & 7u, (wrap >> 3) & 7u);\n"
             "    p = mix(p, abs(p), equal(mode, uvec2(5u)));\n"
             "    return mix(p, clamp(p, vec2(0.0), vec2(size)), equal(mode | 1u, uvec2(5u)));\n"
             "}\n"
             // GATHER4 taps in the hardware order, each reading view component comp, or their average.
             "vec4 border_gather_vk(uint img, vec2 uv, ivec2 offset, uint wrap, vec4 border, uint comp) {\n"
             "    ivec2 size = textureSize(uTex2DF[img], 0);\n"
             "    vec2 p = border_coord(uv, size, offset, wrap) - 0.5;\n"
             // The filters round the position to 1/64 texel and take their taps from it.
             "    bool filtered = comp == 5u || comp == 6u;\n"
             "    ivec2 q = ivec2(roundEven(p * 64.0));\n"
             "    ivec2 i = filtered ? q >> 6 : ivec2(floor(p));\n"
             "    mat4 taps = mat4(border_tap_vk(img, i + ivec2(1, 0), size, wrap, border, 0), border_tap_vk(img, i + ivec2(0, 1), size, wrap, border, 0),\n"
             "                     border_tap_vk(img, i + ivec2(1, 1), size, wrap, border, 0), border_tap_vk(img, i, size, wrap, border, 0));\n"
             "    if (comp == 4u) return vec4(0.25) * taps;\n"
             "    if (filtered) {\n"
             "        vec2 f = comp == 6u ? vec2(greaterThanEqual(q & 63, ivec2(32))) : vec2(q & 63) / 64.0;\n"
             "        precise vec4 top = taps[3] * (1.0 - f.x) + taps[0] * f.x, bottom = taps[1] * (1.0 - f.x) + taps[2] * f.x;\n"
             "        precise vec4 r = top * (1.0 - f.y) + bottom * f.y;\n"
             "        return r;\n"
             "    }\n"
             "    comp = min(comp, 3u);\n"
             "    return vec4(taps[0][comp], taps[1][comp], taps[2][comp], taps[3][comp]);\n"
             "}\n"
             "vec4 border_level_vk(uint img, vec2 uv, ivec2 offset, uint wrap, vec4 border, int mip) {\n"
             "    ivec2 size = textureSize(uTex2DF[img], mip);\n"
             "    if ((wrap & 64u) == 0u) {\n"
             "        precise vec2 q = uv * vec2(size) + vec2(offset);\n"
             "        ivec2 i = ivec2(floor(q));\n"
             "        i = ivec2(half_point(i.x, size.x, wrap & 7u), half_point(i.y, size.y, (wrap >> 3) & 7u));\n"
             "        return border_tap_vk(img, i, size, wrap, border, mip);\n"
             "    }\n"
             "    vec2 p = border_coord(uv, size, offset, wrap);\n"
             "    p -= 0.5; ivec2 i = ivec2(floor(p)); vec2 f = fract(p);\n"
             "    vec4 a = mix(border_tap_vk(img, i, size, wrap, border, mip), border_tap_vk(img, i + ivec2(1, 0), size, wrap, border, mip), f.x);\n"
             "    vec4 b = mix(border_tap_vk(img, i + ivec2(0, 1), size, wrap, border, mip), border_tap_vk(img, i + ivec2(1, 1), size, wrap, border, mip), f.x);\n"
             "    return mix(a, b, f.y);\n"
             "}\n";
        if (t.body.find("compare_level_vk(") != std::string::npos) {
            // The software compare of one level: ref against the point texel or the four linear taps, which weigh
            // their results at the position rounded to 1/64 texel. func is a VkCompareOp.
            s += "float compare_level_vk(uint img, vec2 uv, ivec2 offset, uint wrap, vec4 border, float ref, uint func, int mip) {\n"
                 "    if ((wrap & 64u) == 0u) return compare_vk(ref, border_level_vk(img, uv, offset, wrap, border, mip).x, func);\n"
                 "    ivec2 size = textureSize(uTex2DF[img], mip);\n"
                 "    ivec2 q = ivec2(roundEven((border_coord(uv, size, offset, wrap) - 0.5) * 64.0));\n"
                 "    ivec2 i = q >> 6; vec2 f = vec2(q & 63) / 64.0;\n"
                 "    float t00 = compare_vk(ref, border_tap_vk(img, i, size, wrap, border, mip).x, func);\n"
                 "    float t10 = compare_vk(ref, border_tap_vk(img, i + ivec2(1, 0), size, wrap, border, mip).x, func);\n"
                 "    float t01 = compare_vk(ref, border_tap_vk(img, i + ivec2(0, 1), size, wrap, border, mip).x, func);\n"
                 "    float t11 = compare_vk(ref, border_tap_vk(img, i + ivec2(1, 1), size, wrap, border, mip).x, func);\n"
                 "    precise float a = t00 * (1.0 - f.x) + t10 * f.x, b = t01 * (1.0 - f.x) + t11 * f.x;\n"
                 "    precise float r = a * (1.0 - f.y) + b * f.y;\n"
                 "    return r;\n"
                 "}\n";
        }
    }
    if ((is_vs || is_compute) && (attribute_count || !t.vertex_fetches.empty())) {
        if (!t.vertex_fetches.empty()) s += format("const uint kVertexFetchBase = %uu;\n", attribute_count);
        s += "const uint kFetchDescs[64] = uint[](";
        for (size_t n = 0; n < abi::kFetchFormatDescs.size(); ++n)
            s += format("%s%uu", n ? ", " : "", abi::kFetchFormatDescs[n]);
        s += ");\n"
             "uint read_guest_byte(WordSpan buf, uint off) {\n"
             "    return (buf.words[off >> 2u] >> ((off & 3u) * 8u)) & 0xFFu;\n"
             "}\n"
             "uint swap_guest_word(uint w, uint xor_mask) {\n"
             "    if ((xor_mask & 1u) != 0u) w = ((w & 0x00FF00FFu) << 8u) | ((w >> 8u) & 0x00FF00FFu);\n"
             "    if ((xor_mask & 2u) != 0u) w = (w << 16u) | (w >> 16u);\n"
             "    return w;\n"
             "}\n"
             // A float with a 5-bit exponent and mbits of mantissa. Bit mbits + 5 is the sign of a half.
             "uint decode_small_float(uint raw, uint mbits) {\n"
             "    uint sign = ((raw >> (mbits + 5u)) & 1u) << 31u;\n"
             "    uint e = (raw >> mbits) & 31u, m = raw & ((1u << mbits) - 1u);\n"
             "    if (e == 31u) return m != 0u ? 0xFFC00000u : sign | 0x7F800000u;\n"
             "    if (e != 0u) return sign | ((e + 112u) << 23u) | (m << (23u - mbits));\n"
             "    if (m == 0u) return sign;\n"
             "    uint msb = uint(findMSB(m));\n"
             "    return sign | ((msb + 113u - mbits) << 23u) | ((m << (23u - msb)) & 0x7FFFFFu);\n"
             "}\n"
             // x / (2^m - 1) correctly rounded, in integers: the console's normalized result for m of 1
             // to 10 and 13 to 16. The reciprocal repeats every m bits, so x times its first w bits holds
             // the quotient with enough bits to round once.
             "uint unorm_bits(uint x, uint m) {\n"
             "    uint w = 32u - 32u % m;\n"
             "    uint y = x * ((0xFFFFFFFFu >> (32u - w)) / ((1u << m) - 1u));\n"
             "    if (y == 0u) return 0u;\n"
             "    uint msb = uint(findMSB(y));\n"
             "    uint g = (y << (31u - msb)) | 1u;\n"
             "    return ((126u - w + msb) << 23u) + (((g >> 7u) + 1u) >> 1u);\n"
             "}\n"
             "uint convert_fetch_lane(uint raw, uint bits, uint num_format, bool is_signed, bool no_zero) {\n"
             "    if (bits == 32u) return raw;\n"
             "    int sv = int(raw << (32u - bits)) >> (32u - bits);\n"
             "    if (num_format == 1u) return is_signed ? uint(sv) : raw;\n"
             "    if (num_format == 2u) return floatBitsToUint(is_signed ? float(sv) : float(raw));\n"
             "    if (is_signed) {\n"
             "        if (no_zero) {\n"
             "            int t = 2 * sv + 1;\n"
             "            return (t < 0 ? 0x80000000u : 0u) | unorm_bits(uint(abs(t)), bits);\n"
             "        }\n"
             "        if (sv == -(1 << (bits - 1u))) return 0xBF800000u;\n"
             "        return (sv < 0 ? 0x80000000u : 0u) | unorm_bits(uint(abs(sv)), bits - 1u);\n"
             "    }\n"
             "    return unorm_bits(raw, bits);\n"
             "}\n"
             "vec4 pull_attribute(FetchRecord rec, int local_vertex, uint local_instance) {\n"
             "    uint data_format = rec.format & 0x3Fu;\n"
             "    uint num_format = (rec.format >> 6u) & 3u;\n"
             "    bool is_signed = (rec.format & 0x100u) != 0u;\n"
             "    bool no_zero = (rec.format & 0x4000u) != 0u;\n"
             "    uint endian_mode = (rec.format >> 9u) & 3u;\n"
             "    bool fetch_endian = (rec.format & 0x800u) != 0u;\n"
             "    uint index_mode = (rec.format >> 12u) & 3u;\n"
             "    uint one_bits = (num_format == 1u) ? 0x00000001u : 0x3F800000u;\n"
             "    if (index_mode == 3u) return uintBitsToFloat(uvec4(0u, 0u, 0u, one_bits));\n"
             // The index wraps at 32 bits. An instance divided by a zero step rate is 0.
             "    uint elem = index_mode == 0u ? uint(local_vertex) :\n"
             "        index_mode == 1u && rec.divisor != 0u ? local_instance / max(rec.divisor, 1u) : 0u;\n"
             "    uint index_offset = (rec.format >> 15u) & 3u;\n"
             "    if (index_offset == 0u) index_offset = index_mode == 0u ? 1u : 2u;\n"
             "    elem += index_offset == 1u ? uint(push.base_vertex) : index_offset == 2u ? push.start_instance : 0u;\n"
             // The element offset wraps at 32 bits, as on the console.
             "    uint byte_off = rec.attribute_offset + elem * rec.stride;\n"
             "    bool bitmap = data_format == 0x25u || data_format == 0x26u;\n"
             "    uint first_bit = bitmap ? ((byte_off & 31u) ^ (data_format == 0x26u ? 7u : 0u)) : 0u;\n"
             "    if (bitmap) byte_off = (byte_off >> 5u) << 2u;\n"
             "    uint desc = kFetchDescs[data_format];\n"
             "    uint elem_bytes = (desc >> 24u) & 31u;\n"
             "    if (elem_bytes == 0u) return vec4(0.0, 0.0, 0.0, 1.0);\n"
             "    uint lanes = ((desc >> 20u) & 3u) + 1u;\n"
             "    uint kind = (desc >> 22u) & 3u;\n"
             "    uint natural_swap = (desc >> 29u) & 3u;\n"
             "    bool mode_swap = fetch_endian || natural_swap == 0u;\n"
             "    uint xor_mask = mode_swap ? (endian_mode == 2u ? 3u : endian_mode != 0u ? 1u : 0u) : natural_swap;\n"
             "    uint vals[6] = uint[](0u, 0u, 0u, 0u, 0u, one_bits);\n"
             // An element that does not end inside the buffer reads zero in every lane.
             "    if (desc != " + std::to_string(abi::kFetchZeroWords) + "u && byte_off <= rec.byte_length && rec.byte_length - byte_off >= elem_bytes) {\n"
             "    WordSpan buf = WordSpan(rec.address);\n"
             "    uint words[4] = uint[](0u, 0u, 0u, 0u);\n"
             // The address rounds down to the element size, or to a word for elements of 4 bytes or more.
             "    uint align = elem_bytes >= 4u ? 4u : elem_bytes == 2u ? 2u : 1u;\n"
             "    uint read_off = byte_off & ~(align - 1u);\n"
             "    if ((read_off & 3u) == 0u && (elem_bytes & 3u) == 0u) {\n"
             "        for (uint j = 0u; j < elem_bytes >> 2u; ++j) words[j] = swap_guest_word(buf.words[(read_off >> 2u) + j], xor_mask);\n"
             "    } else {\n"
             "        for (uint i = 0u; i < elem_bytes; ++i) {\n"
             "            uint off = (read_off + i) ^ xor_mask;\n"
             "            words[i >> 2u] |= read_guest_byte(buf, off) << ((i & 3u) * 8u);\n"
             "        }\n"
             "    }\n"
             "    uint shift = first_bit;\n"
             "    for (uint k = 0u; k < lanes; ++k) {\n"
             "        uint width = ((desc >> (5u * k)) & 31u) + 1u;\n"
             "        uint raw = kind == 3u ? 0u : bitfieldExtract(words[shift >> 5u], int(shift & 31u), int(width));\n"
             "        shift += width;\n"
             "        // Packed lanes narrower than 6 bits always read unsigned.\n"
             "        bool wide = width >= 6u;\n"
             "        if (kind == 1u) vals[k] = decode_small_float(raw, 10u);\n"
             "        else if (kind == 2u && width == 9u) vals[k] = floatBitsToUint(float(raw) * uintBitsToFloat(((words[0] >> 27u) + 103u) << 23u));\n"
             "        else if (kind == 2u) vals[k] = decode_small_float(raw, width - 5u);\n"
             "        else vals[k] = convert_fetch_lane(raw, width, num_format, is_signed && wide, no_zero && wide);\n"
             "    }\n"
             // A lane the format does not store repeats stored component k mod n.
             "    for (uint k = lanes; k < 4u; ++k) vals[k] = vals[k % lanes];\n"
             "    if ((desc & 0x80000000u) != 0u) vals[3] = one_bits;\n"
             "    }\n"
             "    uint s0 = min(rec.selectors & 7u, 5u);\n"
             "    uint s1 = min((rec.selectors >> 3u) & 7u, 5u);\n"
             "    uint s2 = min((rec.selectors >> 6u) & 7u, 5u);\n"
             "    uint s3 = min((rec.selectors >> 9u) & 7u, 5u);\n"
             "    return uintBitsToFloat(uvec4(vals[s0], vals[s1], vals[s2], vals[s3]));\n"
             "}\n";
    }
    return s;
}

std::string replace_all(std::string text, const std::string &from, const std::string &to) {
    size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
    return text;
}

void fill_stage_caps(const Translator &t, abi::StageCapabilities &caps) {
    caps.alu_vector_count = t.use.registers ? t.use.register_count : 0;
    caps.working_registers = t.use.working_registers;
    caps.block_mask = t.use.blocks;
    caps.stream_mask = t.use.streams;
    std::copy_n(t.use.block_entries, abi::kMaxBlocks, caps.block_entries);
    caps.uses_alu_constants = t.use.registers;
    caps.uses_flow_constants = t.use.flow_constants;
    caps.uses_ring_read = t.use.ring_read;
    for (const auto &tx : t.vk_textures) {
        if (tx.non_uniform) caps.uses_non_uniform_indexing = true;
    }
}

const char *interp_qualifier(abi::InterpolationMode mode) {
    switch (mode) {
    case abi::InterpolationMode::Flat: return "flat ";
    case abi::InterpolationMode::Linear: return "noperspective ";
    case abi::InterpolationMode::PerspectiveCentroid: return "centroid ";
    case abi::InterpolationMode::LinearCentroid: return "noperspective centroid ";
    case abi::InterpolationMode::PerspectiveSample: return "sample ";
    case abi::InterpolationMode::LinearSample: return "noperspective sample ";
    default: return "";
    }
}

std::shared_ptr<StageSourceSnapshot> make_vs_snapshot(const VsTranslateInput &input) {
    auto snap = std::make_shared<StageSourceSnapshot>();
    if (input.code && input.size) snap->code.assign(input.code, input.code + input.size);
    snap->reg_count = std::min<uint32_t>(input.reg_count, 52u);
    if (input.regs && snap->reg_count) std::copy_n(input.regs, snap->reg_count, snap->regs.begin());
    if (input.sampler_dims) {
        snap->has_sampler_dims = true;
        std::copy_n(input.sampler_dims, abi::kMaxTextureUnits, snap->sampler_dims.begin());
    }
    if (input.texture_classes) {
        snap->has_texture_classes = true;
        std::copy_n(input.texture_classes, abi::kMaxTextureUnits, snap->texture_classes.begin());
    }
    snap->is_vertex = true;
    snap->register_draw = input.register_draw;
    snap->vertex_id = input.vertex_id;
    snap->rectangle = input.rectangle;
    snap->points = input.points;
    snap->native_points = input.native_points;
    snap->vertex_point_size = input.vertex_point_size;
    snap->clip_exports = input.clip_exports;
    snap->clip_disabled = input.clip_disabled;
    snap->zero_to_one = input.zero_to_one;
    snap->ring_stage = input.ring_stage;
    snap->copy_stride = input.copy_stride;
    return snap;
}

std::shared_ptr<StageSourceSnapshot> make_ps_snapshot(const PsTranslateInput &input) {
    auto snap = std::make_shared<StageSourceSnapshot>();
    if (input.code && input.size) snap->code.assign(input.code, input.code + input.size);
    snap->reg_count = std::min<uint32_t>(input.reg_count, 41u);
    if (input.regs && snap->reg_count) std::copy_n(input.regs, snap->reg_count, snap->regs.begin());
    if (input.sampler_dims) {
        snap->has_sampler_dims = true;
        std::copy_n(input.sampler_dims, abi::kMaxTextureUnits, snap->sampler_dims.begin());
    }
    if (input.texture_classes) {
        snap->has_texture_classes = true;
        std::copy_n(input.texture_classes, abi::kMaxTextureUnits, snap->texture_classes.begin());
    }
    snap->vs_varyings.assign(input.vs_varyings.begin(), input.vs_varyings.end());
    if (input.color_output_classes) {
        snap->has_color_output_classes = true;
        std::copy_n(input.color_output_classes, abi::kMaxColorOutputs, snap->color_output_classes.begin());
    }
    snap->is_vertex = false;
    snap->register_draw = input.register_draw;
    snap->sample_shading = input.sample_shading;
    snap->dual_source_slots = input.dual_source_slots;
    return snap;
}

} // namespace

TranslatedVs translate_vs_glsl(const VsTranslateInput &input, bool emit_glsl) {
    TranslatedVs out;
    if (!input.regs || input.reg_count < 49) {
        out.error = "vertex shader: missing register state";
        return out;
    }
    Translator vs;
    vs.code = input.code;
    vs.size = input.size;
    vs.vertex = true;
    vs.sampler_dims = input.sampler_dims;
    vs.register_draw = input.register_draw;
    vs.ring_stage = input.ring_stage;
    vs.vulkan_abi = true;
    vs.emit_glsl = emit_glsl;
    vs.vertex_point_size = input.vertex_point_size;
    vs.clip_exports = input.clip_exports;
    if (input.clip_exports.count() > std::min(input.clip_distances, abi::kMaxClipDistances)) {
        out.error = "vertex shader: inconsistent clip export mask";
        return out;
    }
    vs.vk_texture_classes = input.texture_classes;
    vs.run();
    if (vs.use.ring_read) {
        if (vs.use.blocks & (1u << 15)) vs.fail("ring fetch and uniform block 15");
        vs.use.blocks |= 1u << 15;
        vs.use.block_entries[15] = 1u << 20;
    }
    out.error = vs.error.empty() ? "" : "vertex shader: " + vs.error;
    for (const auto &feature : vs.approximations) out.unsupported.push_back("VS " + feature);

    uint32_t attribute_count = (input.ring_stage == RingStage::Geometry || input.ring_stage == RingStage::Copy)
        ? 0u : std::min<uint32_t>(input.regs[16], abi::kMaxAttributes);
    vs.use.working_registers = std::max(vs.use.working_registers, attribute_count + 1);
    if (input.ring_stage == RingStage::Geometry) vs.use.working_registers = std::max(vs.use.working_registers, 2u);
    for (uint32_t n = 0; n < attribute_count; ++n)
        out.reflection.attribute_semantics.push_back(input.regs[17 + n] & 0xFFu);

    // Dense varying locations in ascending written PARAM index order.
    uint32_t next_loc = 0;
    for (uint32_t p = 0; p < abi::kMaxParams; ++p) {
        if (!(vs.use.params & (1u << p))) continue;
        uint32_t semantic = (input.regs[4 + p / 4] >> (8 * (p % 4))) & 0xFFu;
        out.reflection.varyings.push_back({p, semantic, next_loc++});
    }
    out.reflection.textures = std::move(vs.vk_textures);
    fill_stage_caps(vs, out.reflection.caps);
    out.reflection.vertex_fetches = vs.vertex_fetches;
    out.reflection.caps.uses_vertex_id = true;
    out.reflection.caps.uses_instance_id = input.vertex_id;
    const uint32_t clips = std::min(input.clip_distances, abi::kMaxClipDistances);
    const uint32_t clip_varyings = input.fragment_clip ? (clips + 3) / 4 : 0;
    out.reflection.caps.declared_varying_components = (next_loc + clip_varyings) * 4;
    out.reflection.caps.built_in_components = 8 + (input.fragment_clip ? 0 : clips) + input.clip_exports.culls(); // gl_Position + gl_PointSize
    out.reflection.caps.uses_clip_distance = clips && !input.fragment_clip;

    if (emit_glsl) {
    std::string body = replace_all(vs.body, "Bools", "read_bools()");
    std::string text = vk_preamble(vs, "vertex_stage", true, false, attribute_count);
    for (const auto &v : out.reflection.varyings) {
        text += format("vec4 param%u = vec4(0.0);\nlayout(location = %u) out vec4 varying%u;\n",
                       v.param, v.location, v.location);
    }
    for (uint32_t i = 0; i < clip_varyings; ++i)
        text += format("layout(location = %u) out vec4 clip_varying%u;\n", next_loc + i, i);
    if ((clips && !input.fragment_clip) || input.clip_exports.cull) {
        text += "out gl_PerVertex { vec4 gl_Position; float gl_PointSize;";
        if (clips && !input.fragment_clip) text += format(" float gl_ClipDistance[%u];", clips);
        if (input.clip_exports.cull) text += format(" float gl_CullDistance[%u];", input.clip_exports.culls());
        text += " };\n";
    }
    for (unsigned bank = 0; bank < 2; ++bank)
        if (input.clip_exports.used(bank))
            text += format("vec4 exported_clip%u = vec4(1.0);\n", bank);
    if (input.vertex_point_size) text += "float point_extent = 0.0;\n";
    text += "invariant gl_Position;\n"
            "vec4 exported_position = vec4(0.0);\n"
            "int current_vertex_index = 0;\n"
            "void fetch_attributes() {\n";
    if (attribute_count > 0) {
        text += "    bool has_records = has_bda(push.fetch_records);\n";
        for (uint32_t n = 0; n < attribute_count; ++n) {
            text += format("    if (has_records && %uu < push.fetch_record_count) {\n"
                           "        R[%u] = pull_attribute(FetchRecordSpan(push.fetch_records).recs[%uu], current_vertex_index, uint(gl_InstanceIndex));\n"
                           "    } else {\n"
                           "        R[%u] = vec4(0.0, 0.0, 0.0, 1.0);\n"
                           "    }\n",
                           n, n + 1, n, n + 1);
        }
    }
    text += "}\nvoid run_vertex(int index) {\n"
            "    current_vertex_index = index;\n";
    text += cube_index_state(vs.cube_index_mask, false);
    text += format("    for (int i = 0; i < %u; i++) R[i] = vec4(0.0);\n", vs.use.working_registers);
    if (input.vertex_id) {
        text += "    uint sr0 = 0u, sr1 = 0u;\n"
                "    if (has_bda(push.vertex_stage)) {\n"
                "        StageDataBuf st = StageDataBuf(push.vertex_stage);\n"
                "        sr0 = st.step_rate0; sr1 = st.step_rate1;\n"
                "    }\n"
                "    uint id = uint(gl_InstanceIndex);\n"
                "    R[0] = uintBitsToFloat(uvec4(uint(index), sr0 == 0u ? 0u : id / sr0, sr1 == 0u ? 0u : id / sr1, id));\n";
    }
    if (input.ring_stage == RingStage::Copy)
        text += format("    R[0].x = uintBitsToFloat(uint(index) * %uu);\n", input.copy_stride);
    if (input.rectangle)
        text += "    AR = ivec4(0); sp = aL = 0; act = true; pred = false; PV = vec4(0); PS = 0.0; loop_steps = 0u;\n";
    text += body + "}\nvoid main() {\n";
    if (input.rectangle && attribute_count) {
        // Each axis uses the first and third coordinates unless those coincide.
        // Corner zero keeps the first flat exports and all others keep the third.
        text += "    int base = gl_VertexIndex >> 2, corner = gl_VertexIndex & 3;\n"
                "    run_vertex(base);\n"
                "    if (corner != 0) {\n"
                "        vec4 p = exported_position; vec2 a = p.xy / p.w;\n"
                "        run_vertex(base + 1); vec2 b = exported_position.xy / exported_position.w;\n"
                "        run_vertex(base + 2); vec2 c = exported_position.xy / exported_position.w;\n"
                "        vec2 u = b - a, v = c - a; precise float det = u.x * v.y - u.y * v.x;\n"
                "        vec2 edge = mix(c, b, equal(a, c));\n"
                "        vec2 xy = mix(a, edge, bvec2(corner != 3, corner != 1));\n"
                "        exported_position = det == 0.0 ? p : vec4(xy * p.w, p.zw);\n"
                "    }\n";
    } else if (input.rectangle) {
        text += "    int base = gl_VertexIndex >> 2, corner = gl_VertexIndex & 3;\n"
                "    if (corner != 3) { run_vertex(base + corner); } else {\n"
                "        run_vertex(base); vec4 pos = exported_position;\n";
        for (const auto &v : out.reflection.varyings)
            text += format("        vec4 p%u = param%u;\n", v.param, v.param);
        text += "        run_vertex(base + 1); pos -= exported_position;\n";
        for (const auto &v : out.reflection.varyings)
            text += format("        p%u -= param%u;\n", v.param, v.param);
        text += "        run_vertex(base + 2); exported_position += pos;\n";
        for (const auto &v : out.reflection.varyings)
            text += format("        param%u += p%u;\n", v.param, v.param);
        text += "    }\n";
    } else if (input.points) {
        text += "    run_vertex(gl_VertexIndex >> 2);\n";
    } else {
        text += "    run_vertex(gl_VertexIndex);\n";
    }
    for (const auto &v : out.reflection.varyings)
        text += format("    varying%u = param%u;\n", v.location, v.param);
    if (input.clip_exports.cull) {
        unsigned dst = 0;
        for (unsigned lane = 0; lane < 8; ++lane)
            if (input.clip_exports.cull & (1u << lane))
                text += format("    gl_CullDistance[%u] = exported_clip%u[%u];\n", dst++, lane / 4, lane % 4);
    }
    if (clips) {
        // Clip distances come from the guest clip-space position, before the viewport and Z remap.
        text += "    vec4 clip_distance[2] = vec4[2](vec4(1.0), vec4(1.0));\n"
                "    if (has_bda(push.vertex_stage) && has_bda(StageDataBuf(push.vertex_stage).clip_planes)) {\n"
                "        Vec4Span planes = Vec4Span(StageDataBuf(push.vertex_stage).clip_planes);\n";
        text += format("        for (int i = 0; i < %u; ++i)\n"
                       "            clip_distance[i >> 2][i & 3] = dot(exported_position, uintBitsToFloat(planes.vecs[i]));\n"
                       "    }\n", clips - input.clip_exports.count());
        unsigned dst = clips - input.clip_exports.count();
        for (unsigned lane = 0; lane < 8; ++lane) {
            if (!(input.clip_exports.mask & (1u << lane))) continue;
            text += format("    clip_distance[%u][%u] = exported_clip%u[%u];\n", dst / 4, dst % 4, lane / 4, lane % 4);
            ++dst;
        }
        for (uint32_t i = 0; i < clip_varyings; ++i) text += format("    clip_varying%u = clip_distance[%u];\n", i, i);
        for (uint32_t i = 0; i < clips && !input.fragment_clip; ++i)
            text += format("    gl_ClipDistance[%u] = clip_distance[%u][%u];\n", i, i / 4, i % 4);
    }
    text += "    vec4 vp = vec4(1.0, 1.0, 0.0, 0.0);\n"
            "    vec4 al = vec4(7.0, 0.0, 0.0, 0.0);\n"
            "    if (has_bda(push.vertex_stage)) {\n"
            "        StageDataBuf st = StageDataBuf(push.vertex_stage);\n"
            "        vp = st.viewport;\n"
            "        al = st.alpha;\n"
            "    }\n"
            "    exported_position.xy = exported_position.xy * vp.xy + exported_position.w * vp.zw;\n";
    if (input.vertex_point_size) text += "    al.zw *= clamp(point_extent, al.x, al.y);\n";
    if (input.points)
        text += "    vec2 corner[4] = vec2[](vec2(-1.0, -1.0), vec2(1.0, -1.0), vec2(1.0, 1.0), vec2(-1.0, 1.0));\n"
                "    exported_position.xy += corner[gl_VertexIndex & 3] * al.zw * exported_position.w;\n";
    text += "    if (kSpecZRemap != 0u) exported_position.z = (exported_position.z + exported_position.w) * 0.5;\n"
            "    if (kSpecZClamp != 0u && exported_position.w > 0.0) exported_position.z = clamp(exported_position.z, 0.0, exported_position.w);\n"
            "    gl_Position = exported_position;\n";
    text += input.native_points ? "    gl_PointSize = al.z;\n" : "    gl_PointSize = 1.0;\n";
    text += "}\n";
    out.glsl = std::move(text);
    }
    if (out.error.empty()) {
        auto snap = make_vs_snapshot(input);
        snap->dispatched = vs.dispatched;
        out.source_snapshot = std::move(snap);
    }
    return out;
}

TranslatedPs translate_ps_glsl(const PsTranslateInput &input, bool emit_glsl) {
    TranslatedPs out;
    if (!input.regs || input.reg_count < 37) {
        out.error = "pixel shader: missing register state";
        return out;
    }
    Translator ps;
    ps.code = input.code;
    ps.size = input.size;
    ps.vertex = false;
    ps.sampler_dims = input.sampler_dims;
    ps.register_draw = input.register_draw;
    ps.vulkan_abi = true;
    ps.emit_glsl = emit_glsl;
    ps.vk_texture_classes = input.texture_classes;
    ps.run();
    out.error = ps.error.empty() ? "" : "pixel shader: " + ps.error;
    for (const auto &feature : ps.approximations) out.unsupported.push_back("PS " + feature);

    uint32_t input_count = std::min<uint32_t>(input.regs[4], abi::kMaxAttributes);
    const bool uses_front_face = ((input.regs[3] >> 8) & 1u) != 0u;
    const uint32_t ff_chan = (input.regs[3] >> 9) & 3u;
    const bool ff_all_bits = ((input.regs[3] >> 11) & 1u) != 0u;
    const uint32_t ff_addr = (input.regs[3] >> 12) & 31u;
    ps.use.working_registers = std::max({ps.use.working_registers, input_count,
                                         ((input.regs[2] >> 10) & 31u) + 1u,
                                         uses_front_face ? (ff_addr + 1u) : 0u});

    std::string input_decls, input_assigns;
    struct DeclaredLoc {
        abi::InterpolationMode interp;
    };
    std::map<uint32_t, DeclaredLoc> declared_locs;
    for (uint32_t n = 0; n < input_count; ++n) {
        uint32_t cntl = input.regs[5 + n];
        uint32_t semantic = cntl & 0xFFu;
        uint32_t location = UINT32_MAX;
        for (const auto &v : input.vs_varyings) {
            if (v.semantic == semantic) {
                location = v.location;
                break;
            }
        }
        if (location == UINT32_MAX) {
            if (emit_glsl) {
                if (!input.register_draw) {
                    input_assigns += format("    R[%u] = vec4(0.0, 0.0, 0.0, 1.0);\n", n);
                } else {
                    static constexpr const char *kDefaultVec[4] = {
                        "vec4(0.0, 0.0, 0.0, 0.0)",
                        "vec4(0.0, 0.0, 0.0, 1.0)",
                        "vec4(1.0, 1.0, 1.0, 0.0)",
                        "vec4(1.0, 1.0, 1.0, 1.0)",
                    };
                    input_assigns += format("    R[%u] = %s;\n", n, kDefaultVec[(cntl >> 8) & 3u]);
                }
            }
            continue;
        }
        if (input.register_draw && (cntl & (0x1Fu << 13)))
            out.unsupported.push_back("PS cylindrical wrap or point sprite input control");
        bool flat = input.register_draw && ((cntl & (1u << 10)) != 0u);
        bool centroid = input.register_draw && ((cntl & (1u << 11)) != 0u);
        bool linear = input.register_draw && ((cntl & (1u << 12)) != 0u);
        abi::InterpolationMode interp = abi::InterpolationMode::Perspective;
        if (flat) {
            interp = abi::InterpolationMode::Flat;
        } else if (input.sample_shading) {
            if (centroid) out.unsupported.push_back("PS centroid input overridden by sample shading");
            interp = linear ? abi::InterpolationMode::LinearSample : abi::InterpolationMode::PerspectiveSample;
        } else if (centroid) {
            interp = linear ? abi::InterpolationMode::LinearCentroid : abi::InterpolationMode::PerspectiveCentroid;
        } else if (linear) {
            interp = abi::InterpolationMode::Linear;
        }
        auto existing = declared_locs.find(location);
        if (existing != declared_locs.end()) {
            if (existing->second.interp != interp) {
                out.error = format("pixel shader: conflicting interpolation at location %u", location);
                return out;
            }
        } else {
            declared_locs.emplace(location, DeclaredLoc{interp});
            if (emit_glsl)
                input_decls += format("layout(location = %u) %sin vec4 in_loc%u;\n",
                                      location, interp_qualifier(interp), location);
            out.reflection.inputs.push_back({semantic, location, abi::NumericClass::Float, interp});
            if (interp == abi::InterpolationMode::PerspectiveSample || interp == abi::InterpolationMode::LinearSample)
                out.reflection.caps.uses_sample_shading = true;
        }
        if (emit_glsl) input_assigns += format("    R[%u] = in_loc%u;\n", n, location);
    }
    bool uses_frag_coord = ((input.regs[2] >> 8) & 1u) != 0u;
    if (uses_frag_coord && emit_glsl) {
        input_assigns += format("    R[%u] = vec4(gl_FragCoord.xy * (has_bda(push.fragment_stage) ? "
                                "StageDataBuf(push.fragment_stage).viewport.xy : vec2(1.0)), gl_FragCoord.z, 1.0 / gl_FragCoord.w);\n",
                                (input.regs[2] >> 10) & 31u);
    }
    if (uses_front_face && emit_glsl) {
        static constexpr char kChan[4] = {'x', 'y', 'z', 'w'};
        input_assigns += format("    R[%u].%c = %s;\n", ff_addr, kChan[ff_chan],
                                ff_all_bits ? "uintBitsToFloat(gl_FrontFacing ? 1u : 0u)"
                                            : "(gl_FrontFacing ? 1.0 : -1.0)");
    }

    out.reflection.textures = std::move(ps.vk_textures);
    out.typed_constant_mask = ps.typed_constant_mask;
    fill_stage_caps(ps, out.reflection.caps);
    out.reflection.caps.uses_frag_coord = uses_frag_coord;
    out.reflection.caps.uses_front_face = uses_front_face;
    const uint32_t clips = std::min(input.clip_distances, abi::kMaxClipDistances);
    const uint32_t clip_varyings = (clips + 3) / 4;
    const auto clip_location = static_cast<uint32_t>(input.vs_varyings.size());
    out.reflection.caps.declared_varying_components = static_cast<uint32_t>(declared_locs.size() + clip_varyings) * 4u;
    out.reflection.caps.built_in_components = (uses_frag_coord ? 4u : 0u) + (uses_front_face ? 1u : 0u);

    bool has_frag_depth = ps.writes_frag_depth;
    out.reflection.caps.uses_frag_depth = has_frag_depth;
    out.reflection.caps.uses_discard = ps.defers_kill || ps.has_discard || (ps.use.colors & 1u) || clips;
    out.reflection.caps.uses_alpha_test = (ps.use.colors & 1u) != 0u;

    for (uint32_t slot = 0; slot < abi::kMaxColorOutputs; ++slot) {
        if (!(ps.use.colors & (1u << slot))) continue;
        uint32_t location = slot;
        uint32_t index = 0;
        abi::NumericClass nc = input.color_output_classes ? input.color_output_classes[slot] : abi::NumericClass::Float;
        if (slot == 1 && (input.dual_source_slots & 1u)) {
            location = 0;
            index = 1;
            nc = input.color_output_classes ? input.color_output_classes[0] : abi::NumericClass::Float;
            out.reflection.caps.uses_dual_source_blend = true;
        }
        out.reflection.outputs.push_back({slot, location, index, nc});
    }

    if (emit_glsl) {
    std::string body = replace_all(ps.body, "Bools", "read_bools()");
    std::string text = vk_preamble(ps, "fragment_stage", false, false, 0);
    if (ps.register_draw && (ps.defers_kill || body.find("!killed") != std::string::npos))
        text += "bool killed = false;\n";
    if (body.find("quad_active(") != std::string::npos)
        text += "bool quad_active(bool activeLane) {\n"
                "    float lane = float(activeLane);\n"
                "    float row = max(lane, abs(dFdxFine(lane)));\n"
                "    return max(row, abs(dFdyFine(row))) != 0.0;\n}\n";
    text += input_decls;
    for (uint32_t i = 0; i < clip_varyings; ++i)
        text += format("layout(location = %u) in vec4 clip_varying%u;\n", clip_location + i, i);

    for (const auto &o : out.reflection.outputs) {
        const char *glsl_type = o.numeric == abi::NumericClass::SInt ? "ivec4"
                              : o.numeric == abi::NumericClass::UInt ? "uvec4" : "vec4";
        text += format("vec4 color%u = vec4(0.0);\nlayout(location = %u, index = %u) out %s outColor%u;\n",
                       o.guest_cb_slot, o.location, o.index, glsl_type, o.guest_cb_slot);
    }
    text += "bool alpha_passes(float a, vec4 al) {\n"
            "    float alpha_ref = al.y;\n"
            "    switch (int(al.x)) {\n"
            "    case 0: return false;\n    case 1: return a < alpha_ref;\n    case 2: return a == alpha_ref;\n"
            "    case 3: return a <= alpha_ref;\n    case 4: return a > alpha_ref;\n"
            "    case 5: return a != alpha_ref;\n    case 6: return a >= alpha_ref;\n    default: return true;\n    }\n}\n";
    text += format("void main() {\n    for (int i = 0; i < %u; i++) R[i] = vec4(0.0);\n", ps.use.working_registers) + input_assigns;
    if (has_frag_depth) text += "    gl_FragDepth = gl_FragCoord.z;\n";
    text += body;
    if (ps.defers_kill) text += "    if (killed) discard;\n";
    for (uint32_t i = 0; i < clip_varyings; ++i)
        text += format("    if (any(lessThan(clip_varying%u, vec4(0.0)))) discard;\n", i);
    if (ps.use.colors & 1u) {
        text += "    if (kSpecAlphaTest != 0u) {\n"
                "        vec4 al = has_bda(push.fragment_stage) ? StageDataBuf(push.fragment_stage).alpha : vec4(7.0, 0.0, 0.0, 0.0);\n"
                "        if ((kSpecAlphaTest & 1u) != 0u && !alpha_passes(color0.a, al)) discard;\n"
                "    }\n"
                // DB_ALPHA_TO_MASK keeps a pixel once alpha plus its 2x2 quad offset / 4 reaches 1.
                "    if ((kSpecAlphaTest & 2u) != 0u) {\n"
                "        vec2 scale = has_bda(push.fragment_stage) ? StageDataBuf(push.fragment_stage).viewport.xy : vec2(1.0);\n"
                "        uvec2 quad = uvec2(gl_FragCoord.xy * scale) & 1u;\n"
                "        uint offset = (kSpecAlphaTest >> (8u + 2u * (quad.x | (quad.y << 1u)))) & 3u;\n"
                "        if (color0.a + float(offset) * 0.25 < 1.0) discard;\n"
                "    }\n";
    }
    for (const auto &o : out.reflection.outputs) {
        if (o.numeric == abi::NumericClass::SInt)
            text += format("    outColor%u = floatBitsToInt(color%u);\n", o.guest_cb_slot, o.guest_cb_slot);
        else if (o.numeric == abi::NumericClass::UInt)
            text += format("    outColor%u = floatBitsToUint(color%u);\n", o.guest_cb_slot, o.guest_cb_slot);
        else
            text += format("    outColor%u = color%u;\n", o.guest_cb_slot, o.guest_cb_slot);
    }
    text += "}\n";
    out.glsl = std::move(text);
    }
    if (out.error.empty()) {
        auto snap = make_ps_snapshot(input);
        snap->dispatched = ps.dispatched;
        out.source_snapshot = std::move(snap);
    }
    return out;
}

StreamCaptureKernel translate_stream_capture_glsl(const VsTranslateInput &input, bool emit_glsl) {
    StreamCaptureKernel out;
    auto &recipe = out.recipe;
    recipe.abi_version = abi::kShaderAbiVersion;
    recipe.kernel_id = abi::KernelId::StreamCapture;
    recipe.record_version = abi::kStreamCaptureJobVersion;
    recipe.record_size = sizeof(abi::StreamCaptureJobRecord);
    recipe.workgroup_size = {64, 1, 1};
    if (!input.regs || input.reg_count < 49) {
        recipe.error = "stream compute shader: missing register state";
        return out;
    }
    Translator cs;
    cs.code = input.code;
    cs.size = input.size;
    cs.vertex = true;
    cs.sampler_dims = input.sampler_dims;
    cs.register_draw = input.register_draw;
    cs.ring_stage = input.ring_stage;
    cs.vulkan_abi = true;
    cs.emit_glsl = emit_glsl;
    cs.vk_texture_classes = input.texture_classes;
    cs.run();
    if (cs.static_exports && !cs.dispatched && cs.ring_stage == RingStage::None) out.exports = cs.exports;
    if (cs.use.ring_read) {
        if (cs.use.blocks & (1u << 15)) cs.fail("ring fetch and uniform block 15");
        cs.use.blocks |= 1u << 15;
        cs.use.block_entries[15] = 1u << 20;
    }
    for (const auto &feature : cs.approximations) out.unsupported.push_back("VS " + feature);
    if (!cs.error.empty()) {
        recipe.error = "stream compute shader: " + cs.error;
        return out;
    }
    bool geometry = input.ring_stage == RingStage::Geometry;
    uint32_t attribute_count = (geometry || input.ring_stage == RingStage::Copy)
        ? 0u : std::min<uint32_t>(input.regs[16], abi::kMaxAttributes);
    cs.use.working_registers = std::max(cs.use.working_registers, attribute_count + 1);
    if (geometry) cs.use.working_registers = std::max(cs.use.working_registers, 2u);
    for (uint32_t n = 0; n < attribute_count; ++n)
        out.attribute_semantics.push_back(input.regs[17 + n] & 0xFFu);
    fill_stage_caps(cs, out.caps);
    out.vertex_fetches = cs.vertex_fetches;
    recipe.uses_bindless_set0 = !cs.vk_textures.empty();
    recipe.active_stream_mask = cs.use.streams;
    recipe.textures = cs.vk_textures;

    if (emit_glsl) {
    std::string body = replace_all(cs.body, "Bools", "read_bools()");
    std::string text = vk_preamble(cs, "compute_stage", false, true, attribute_count);
    text += "#define GX2_CAPTURE\n"
            "layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;\n"
            "layout(buffer_reference, std430, buffer_reference_align = 4) writeonly buffer WordOutSpan {\n"
            "    uint words[];\n"
            "};\n"
            "layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer StreamCaptureJobBuf {\n"
            "    uint kernel_id;\n"
            "    uint version;\n"
            "    uint vertex_count;\n"
            "    uint input_words_per_vertex;\n"
            "    uvec2 inputs;\n"
            "    uvec2 capture;\n"
            "    uvec4 start;\n"
            "    uvec4 stride;\n"
            "    uint active_mask;\n"
            "    uint reserved0;\n"
            "    uint reserved1;\n"
            "    uint reserved2;\n"
            "};\n"
            "uint emitted = 0u;\n"
            "vec4 exported_position = vec4(0.0);\n";
    for (uint32_t p = 0; p < abi::kMaxParams; ++p) {
        if (cs.use.params & (1u << p)) text += format("vec4 param%u = vec4(0.0);\n", p);
    }
    text += "void stream_word(uint slot, uint offset, uint value) {\n"
            "    if (!has_bda(push.job_records) || slot >= 4u) return;\n"
            "    StreamCaptureJobBuf job = StreamCaptureJobBuf(push.job_records);\n"
            "    if ((job.active_mask & (1u << slot)) == 0u) return;\n"
            "    if (!has_bda(job.capture) || gl_GlobalInvocationID.x >= job.vertex_count || offset >= job.stride[slot]) return;\n"
            "    uint index = job.start[slot] + gl_GlobalInvocationID.x * job.stride[slot] + offset;\n"
            "    WordOutSpan(job.capture).words[index] = value;\n"
            "    if (job.reserved0 != 0u) WordOutSpan(job.capture).words[job.reserved0 + index] = 1u;\n"
            "}\n"
            "void fetch_attributes() {\n";
    if (attribute_count > 0) {
        text += "    if (has_bda(push.fetch_records)) {\n"
                "        int local_vertex = int(gl_GlobalInvocationID.x);\n"
                "        uint local_instance = 0u;\n"
                "        if (has_bda(push.job_records)) {\n"
                "            StreamCaptureJobBuf job = StreamCaptureJobBuf(push.job_records);\n"
                "            if (has_bda(job.inputs) && job.input_words_per_vertex >= 4u) {\n"
                "                uint base_vec = gl_GlobalInvocationID.x * (job.input_words_per_vertex / 4u);\n"
                "                uvec4 row0 = Vec4Span(job.inputs).vecs[base_vec];\n"
                "                local_vertex = int(row0.x);\n"
                "                local_instance = row0.w;\n"
                "            }\n"
                "        }\n"
                "        for (uint n = 0u; n < " + std::to_string(attribute_count) + "u; ++n) {\n"
                "            if (n < push.fetch_record_count)\n"
                "                R[n + 1u] = pull_attribute(FetchRecordSpan(push.fetch_records).recs[n], local_vertex, local_instance);\n"
                "            else\n"
                "                R[n + 1u] = vec4(0.0, 0.0, 0.0, 1.0);\n"
                "        }\n"
                "    } else if (has_bda(push.job_records)) {\n"
                "        StreamCaptureJobBuf job = StreamCaptureJobBuf(push.job_records);\n"
                "        uint base_vec = gl_GlobalInvocationID.x * (job.input_words_per_vertex / 4u);\n"
                "        bool has_in = has_bda(job.inputs);\n"
                "        Vec4Span in_vecs = Vec4Span(job.inputs);\n"
                "        for (uint n = 0u; n < " + std::to_string(attribute_count) + "u; ++n) {\n"
                "            if (has_in && job.input_words_per_vertex >= (n + 2u) * 4u)\n"
                "                R[n + 1u] = uintBitsToFloat(in_vecs.vecs[base_vec + 1u + n]);\n"
                "            else\n"
                "                R[n + 1u] = vec4(0.0, 0.0, 0.0, 1.0);\n"
                "        }\n"
                "    } else {\n"
                "        for (uint n = 0u; n < " + std::to_string(attribute_count) + "u; ++n)\n"
                "            R[n + 1u] = vec4(0.0, 0.0, 0.0, 1.0);\n"
                "    }\n";
    }
    text += "}\nvoid main() {\n"
            "    if (!has_bda(push.job_records)) return;\n"
            "    StreamCaptureJobBuf job = StreamCaptureJobBuf(push.job_records);\n"
            "    if (gl_GlobalInvocationID.x >= job.vertex_count) return;\n";
    text += format("    for (int i = 0; i < %u; i++) R[i] = vec4(0.0);\n", cs.use.working_registers);
    text += "    if (has_bda(job.inputs) && job.input_words_per_vertex >= 4u) {\n"
            "        Vec4Span in_vecs = Vec4Span(job.inputs);\n"
            "        uint base_vec = gl_GlobalInvocationID.x * (job.input_words_per_vertex / 4u);\n"
            "        R[0] = uintBitsToFloat(in_vecs.vecs[base_vec]);\n";
    if (geometry) {
        text += "        if (job.input_words_per_vertex >= 8u) R[1] = uintBitsToFloat(in_vecs.vecs[base_vec + 1u]);\n";
    }
    text += "    }";
    if (input.ring_stage == RingStage::Copy) {
        text += format(" else {\n"
                       "        R[0].x = uintBitsToFloat((uint(push.base_vertex) + gl_GlobalInvocationID.x) * %uu);\n"
                       "    }", input.copy_stride);
    } else if (!geometry && input.vertex_id) {
        text += " else {\n"
                "        uint sr0 = 0u, sr1 = 0u;\n"
                "        if (has_bda(push.compute_stage)) {\n"
                "            StageDataBuf st = StageDataBuf(push.compute_stage);\n"
                "            sr0 = st.step_rate0; sr1 = st.step_rate1;\n"
                "        }\n"
                "        uint id = 0u;\n"
                "        R[0] = uintBitsToFloat(uvec4(gl_GlobalInvocationID.x, sr0 == 0u ? 0u : id / sr0, sr1 == 0u ? 0u : id / sr1, id));\n"
                "    }";
    }
    text += "\n" + body + "}\n";
    out.glsl = std::move(text);
    }
    if (out.recipe.error.empty()) {
        auto snap = make_vs_snapshot(input);
        snap->dispatched = cs.dispatched;
        out.source_snapshot = std::move(snap);
    }
    return out;
}

std::string translate_stream_compute_glsl(const VsTranslateInput &input, abi::KernelRecipe &recipe) {
    auto kernel = translate_stream_capture_glsl(input);
    recipe = std::move(kernel.recipe);
    return kernel.glsl;
}

} // namespace gx2
