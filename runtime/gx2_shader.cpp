// Finds out what the console GPU's shader bytecode uses. gx2_shader_spv.h translates it to SPIR-V.
//
// A program is a list of control-flow instructions. Each either changes the execution state or
// runs a clause: a block of arithmetic (ALU) instructions or of texture fetches.
#include "gx2_shader.h"
#include <bit>
#include <cstdarg>
#include <cstring>
#include <set>

namespace gx2 {
bool detail::shader_needs_dispatch(std::span<const uint8_t> code) {
    auto word = [&](uint32_t index) {
        uint32_t value;
        memcpy(&value, code.data() + index * 4, 4);
        return value;
    };
    uint32_t count = code.size() / 8;
    for (uint32_t pc = 0; pc < count; ++pc) {
        uint32_t hi = word(pc * 2 + 1);
        if (hi & (1u << 29)) continue;
        uint32_t op = (hi >> 23) & 127;
        // The structured path restores POP masks directly and fetches attributes unconditionally.
        if (op == 0x0B || op == 0x0C || (op >= 0x0F && op <= 0x12) || op == 0x14 || op == 0x18 ||
            (op == 0x0E && (hi & ((1u << 30) | (1u << 22) | (3u << 8)))) || (op == 0x13 && (pc || (hi & (3u << 8)))))
            return true;
        if (hi & (1u << 21)) {
            count = pc + 1;
            break;
        }
    }

    // The structured path resolves the mask stack during translation. It has 16 entries, and both paths to a join
    // must arrive with the same depth.
    constexpr uint32_t unset = ~0u;
    std::vector<uint32_t> incoming(count, unset);
    struct Loop {
        uint32_t first, end, depth;
    };
    std::vector<Loop> loops;
    uint32_t depth = 0;
    // A loop body can pop the entry that the loop pushed, because each iteration pushes it again, but no outer one.
    const auto available = [&] { return loops.empty() ? depth : depth - loops.back().depth; };
    for (uint32_t pc = 0; pc < count; ++pc) {
        if (incoming[pc] != unset && incoming[pc] != depth) return true;
        uint32_t hi = word(pc * 2 + 1);
        if (hi & (1u << 29)) {
            uint32_t a = (hi >> 26) & 15;
            if (a == 9 && ++depth > 16) return true;
            if (a == 15 && !depth) return true;
            if (a == 10 || a == 11) {
                if (available() < a - 9) return true;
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
            if (target <= pc || target >= count || pop > available() || (op == 0x0D && !depth)) return true;
            auto &joined = incoming[target];
            if (joined != unset && joined != depth - pop) return true;
            joined = depth - pop;
        } else if (op == 0x0E) {
            if (pop > available()) return true;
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
        if (((hi >> 23) & 127) != 0x0E || (hi & ((1u << 30) | (1u << 22) | (1u << 21) | (3u << 8))) || !n || n > left)
            return;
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

bool tex_supported(uint32_t op) {
    return op == 0x03 || detail::tex_size_query(op) || op == 0x06 || (op >= 0x0F && op <= 0x1F);
}

const char *tex_view_error(uint32_t op, const abi::ViewClass &vc) {
    if (op == 0x03 && vc.is_cube()) return "texel fetch from a cube texture";
    if (op == 0x0F && (vc.dim == abi::ViewDim::D3 || vc.msaa)) return "texture gather on 3D or multisample texture";
    if (detail::tex_gradients(op) && (vc.is_cube() || vc.msaa)) return "gradients for cube or multisample texture";
    if (op >= 0x18 && op <= 0x1F) {
        if (vc.dim == abi::ViewDim::D3 || (detail::tex_compare_level(op) && vc.dim != abi::ViewDim::D2))
            return "shadow sampler dimension or stage";
    }
    return nullptr;
}

struct ShaderUse {
    uint32_t blocks = 0, params = 0, colors = 0, streams = 0;
    uint32_t block_entries[abi::kMaxBlocks]{};
    bool ring_read = false, flow_constants = false, registers = false;
    // How many uniform registers and working registers the shader can touch.
    uint32_t register_count = 0, working_registers = 1;
};

// What one pass over the bytecode finds.
struct Facts {
    ShaderUse use{};
    std::string error{};
    std::vector<std::string> approximations{};
    std::vector<abi::TextureUseDesc> textures{};
    std::vector<abi::VertexFetch> vertex_fetches{};
    std::array<StreamCaptureKernel::StaticExports, 4> exports{};
    uint16_t typed_constant_mask = 0;
    bool static_exports = true, writes_frag_depth = false, discards = false, unstructured = false;
};

// Reads the control flow and its clauses to learn what a shader uses. gx2_shader_spv.h translates them.
struct Scanner {
    const uint8_t *code = nullptr;
    uint32_t size = 0;
    bool vertex = false, register_draw = false, vertex_point_size = false;
    RingStage ring_stage = RingStage::None;
    ClipExports clip_exports{};
    const uint32_t *sampler_dims = nullptr;
    const abi::ViewClass *texture_classes = nullptr;
    bool dispatched = false;
    Facts facts{};

    // Constant buffers selected by the clause.
    uint32_t kcache_bank[2] = {}, kcache_addr[2] = {}, kcache_mode[2] = {};
    uint32_t index_mode = 0;

    uint32_t word(uint32_t index) const {
        if (index * 4 + 4 > size) return 0;
        uint32_t value;
        memcpy(&value, code + index * 4, 4);
        return value;
    }

    void approximate(const std::string &name) {
        auto &list = facts.approximations;
        if (register_draw && std::ranges::find(list, name) == list.end()) list.push_back(name);
    }
    void fail(const std::string &why) {
        if (facts.error.empty()) facts.error = why;
        approximate(why);
    }
    // Control flow that only the dispatch loop can run.
    void unstructured(const std::string &why) {
        facts.unstructured |= facts.error.empty();
        fail(why);
    }

    // Notes a working register as used. Relative addressing can reach any of them.
    void touch(uint32_t reg, bool relative = false) {
        auto &count = facts.use.working_registers;
        count = relative ? 128 : std::max(count, std::min<uint32_t>(reg + 1, 128));
    }
    void relative_index() {
        if (register_draw && index_mode > 4) fail(format("ALU index mode %u", index_mode));
    }
    void use_block(uint32_t block, uint32_t entries) {
        facts.use.blocks |= 1u << block;
        facts.use.block_entries[block] = std::max(facts.use.block_entries[block], entries);
    }

    abi::ViewClass view_class(uint32_t unit, bool compare) const {
        abi::ViewClass vc;
        if (texture_classes) vc = texture_classes[unit];
        else {
            const uint32_t dim = sampler_dims ? sampler_dims[unit] : kSampler2D;
            switch (dim) {
            case kSampler2DArray:
            case kSampler2DArrayMSAA: vc.dim = abi::ViewDim::D2Array; break;
            case kSamplerCube: vc.dim = abi::ViewDim::Cube; break;
            case kSamplerCubeArray: vc.dim = abi::ViewDim::CubeArray; break;
            case kSampler3D: vc.dim = abi::ViewDim::D3; break;
            default: break;
            }
            vc.msaa = dim == kSampler2DMSAA || dim == kSampler2DMSAARead || dim == kSampler2DArrayMSAA;
        }
        if (compare) {
            vc.aspect = abi::ViewAspect::Depth;
            vc.numeric = abi::NumericClass::Float;
        }
        return vc;
    }

    abi::TextureUseDesc &texture_use(uint32_t unit, uint32_t sampler, const abi::ViewClass &vc, uint32_t op,
                                     uint32_t w1) {
        abi::TextureUseDesc use{uint32_t(facts.textures.size()), unit, sampler, vc, op >= 0x18, false};
        use.gather = op == 0x0F;
        use.texel_axes = detail::texel_axes(vc, op, w1);
        use.explicit_volume_lod = detail::explicit_volume_lod(vc, op);
        const auto same = [&](const abi::TextureUseDesc &other) {
            return other.texture_unit == unit && other.sampler_unit == sampler && other.view_class == vc &&
                   other.comparison == use.comparison && other.gather == use.gather &&
                   other.texel_axes == use.texel_axes && other.explicit_volume_lod == use.explicit_volume_lod;
        };
        auto found = std::ranges::find_if(facts.textures, same);
        if (found == facts.textures.end()) found = facts.textures.insert(found, use);
        found->implicit_lod_2d |= register_draw && !vertex && detail::implicit_lod_2d(vc, op);
        return *found;
    }

    void source(uint32_t select, bool relative) {
        if (select < 128) {
            touch(select, relative);
            if (relative) relative_index();
        } else if (select < 192) {
            // Each of the two constant caches covers 32 consecutive entries.
            const uint32_t set = (select - 128) / 32, entry = (select - 128) % 32, mode = kcache_mode[set];
            if (register_draw && (mode == 0 || (mode == 1 && entry >= 16))) approximate("unlocked constant cache line");
            const bool indexed = register_draw && relative;
            // Only reachable code counts, which the dispatch loop's reading tells apart.
            if (indexed && index_mode != 4) unstructured("constant cache requires loop index");
            const bool whole = indexed || (register_draw && mode == 3);
            use_block(kcache_bank[set], whole ? 4096u : kcache_addr[set] * 16 + entry + 1);
        } else if (select >= 256) {
            facts.use.registers = true;
            facts.use.register_count = relative ? 256 : std::max(facts.use.register_count, select - 256 + 1);
            if (relative) relative_index();
        } else if (select < 248) fail(format("source select %u", select));
    }

    void operands(uint32_t w0, bool second = true) {
        index_mode = (w0 >> 26) & 7;
        source(w0 & 0x1FF, (w0 >> 9) & 1);
        if (second) source((w0 >> 13) & 0x1FF, (w0 >> 22) & 1);
    }

    static bool op2_supported(uint32_t op) {
        return op <= 0x16 ? op != 0x07 && op != 0x17
                          : (op >= 0x18 && op <= 0x1A) || (op >= 0x1E && op <= 0x23) || (op >= 0x30 && op <= 0x3F) ||
                                (op >= 0x42 && op <= 0x45) || (op >= 0x50 && op <= 0x53) || (op >= 0x60 && op <= 0x79);
    }
    static bool op3_supported(uint32_t op) { return op >= 0x0C && op <= 0x1E && op != 0x1B; }

    // One group of instructions that execute together.
    void alu_group(uint32_t first, uint32_t count) {
        for (uint32_t n = 0; n < count; n++) {
            const uint32_t w0 = word(first + 2 * n), w1 = word(first + 2 * n + 1);
            const bool three = (w1 >> 15) & 7;
            if (!three && (w1 & 4u)) facts.static_exports = false;
            operands(w0);
            if (register_draw && ((w0 >> 29) & 3) == 1) fail("reserved ALU predicate selector");
            const auto destination = [&](uint32_t w) { touch((w >> 21) & 0x7F, (w >> 28) & 1); };
            const auto write = [&](uint32_t w) {
                if (((w >> 28) & 1) && (three || (w & 16u))) relative_index();
            };
            destination(w1);
            bool reduction = false;
            if (three) {
                source(w1 & 0x1FF, (w1 >> 9) & 1);
                const uint32_t op = (w1 >> 13) & 31;
                if (!op3_supported(op)) fail(format("three-operand opcode %02X", op));
            } else {
                const uint32_t op = (w1 >> 7) & 0x7FF;
                const bool cube = op == 0x52;
                reduction = op >= 0x50 && op <= 0x52;
                if (reduction && n + 4 > count) {
                    fail(cube ? "short cube instruction" : "short dot product");
                    reduction = false;
                } else if (detail::alu_kill(op)) {
                    if (vertex) fail("kill in a vertex shader");
                    facts.discards = true;
                } else if (!detail::predicate_stack(op) && !op2_supported(op)) fail(format("opcode %02X", op));
            }
            write(w1);
            if (!reduction) continue;
            for (uint32_t k = 1; k < 4; k++) {
                const uint32_t v1 = word(first + 2 * (n + k) + 1);
                operands(word(first + 2 * (n + k)), k != 2 || ((w1 >> 7) & 0x7FF) != 0x52);
                destination(v1);
                write(v1);
            }
            n += 3;
        }
    }

    void alu_clause(uint32_t w0, uint32_t w1) {
        const uint32_t addr = w0 & 0x3FFFFF, count = ((w1 >> 18) & 0x7F) + 1;
        if ((uint64_t(addr) + count) * 8 > size) return fail("ALU clause range");
        kcache_bank[0] = (w0 >> 22) & 15;
        kcache_bank[1] = (w0 >> 26) & 15;
        kcache_mode[0] = w0 >> 30;
        kcache_mode[1] = w1 & 3;
        kcache_addr[0] = (w1 >> 2) & 0xFF;
        kcache_addr[1] = (w1 >> 10) & 0xFF;
        for (uint32_t slot = 0; slot < count;) {
            // A group runs to the instruction marked last. Its literal values follow it.
            uint32_t length = 0, literals = 0;
            for (bool last = false; !last; length++) {
                if (slot + length >= count) return fail("unterminated group");
                const uint32_t v0 = word((addr + slot + length) * 2), v1 = word((addr + slot + length) * 2 + 1);
                const auto note = [&](uint32_t select, uint32_t channel) {
                    if (select == 253) literals = std::max(literals, channel + 1);
                };
                note(v0 & 0x1FF, (v0 >> 10) & 3);
                note((v0 >> 13) & 0x1FF, (v0 >> 23) & 3);
                if ((v1 >> 15) & 7) note(v1 & 0x1FF, (v1 >> 10) & 3);
                last = v0 >> 31;
            }
            alu_group((addr + slot) * 2, length);
            slot += length + (literals + 1) / 2;
        }
    }

    void vertex_clause(uint32_t addr, uint32_t count) {
        if (ring_stage == RingStage::Geometry || ring_stage == RingStage::Copy) return tex_clause(addr, count);
        if (!vertex || !register_draw || uint64_t(addr) * 8 + uint64_t(count) * 16 > size)
            return fail("unsupported vertex fetch clause");
        for (uint32_t n = 0; n < count; ++n) {
            const auto pos = (addr + n * 2) * 2;
            const auto w0 = word(pos), w1 = word(pos + 1);
            const auto fetch = detail::vertex_fetch(w0, w1, word(pos + 2));
            if (fetch.buffer >= 16 || !fetch.format) {
                fail("vertex fetch descriptor");
                continue;
            }
            auto &fetches = facts.vertex_fetches;
            if (std::ranges::find(fetches, fetch) == fetches.end()) fetches.push_back(fetch);
            touch((w0 >> 16) & 127u);
            touch(w1 & 127u);
        }
    }

    void tex_clause(uint32_t addr, uint32_t count) {
        if (uint64_t(addr) * 8 + uint64_t(count) * 16 > size) return fail("TEX clause range");
        for (uint32_t n = 0; n < count; n++) {
            const uint32_t pos = (addr + n * 2) * 2;
            tex(word(pos), word(pos + 1), word(pos + 2));
        }
    }

    void tex(uint32_t w0, uint32_t w1, uint32_t w2) {
        const uint32_t op = w0 & 31, src = (w0 >> 16) & 0x7F, dst = w1 & 0x7F;
        uint32_t unit = (w0 >> 8) & 0xFF;
        const bool untyped = ((w0 >> 5) & 3) == 2;
        const bool relative = (w0 & (1u << 23)) || (w1 & (1u << 7));
        if (op == 0 && unit == 159 && (ring_stage == RingStage::Copy || ring_stage == RingStage::Geometry)) {
            if (!untyped || (w2 & 0x30003) || (((w1 >> 22) & 63) != 0x23 && !(w1 & (1 << 21))) || relative)
                return fail("ring fetch descriptor");
            facts.use.ring_read = true;
            touch(src);
            return touch(dst);
        }
        // VTX_FETCH from a uniform block (buffer 128..143) for dynamically indexed arrays such as bone matrices.
        if (op == 0 && untyped && unit >= 128 && unit < 144) {
            use_block(unit - 128 + (register_draw ? 16 : 0), 4096);
            touch(src);
            return touch(dst);
        }
        if (vertex && unit >= 160 && unit < 176) unit -= 160;
        const bool zero = register_draw && !vertex && detail::tex_zero_result(op, w0, w1);
        if (op == 0x0E) {
            if (unit >= 16) return fail(format("texture unit %u out of range", unit));
            if (((w2 >> 20) & 7) < 4) touch(src);
            if (w0 & (1u << 23)) approximate("TEX relative register");
            if (!zero) return;
        }
        if (zero) {
            if (unit < abi::kMaxTextureUnits && detail::tex_typed_one(op, w1)) facts.typed_constant_mask |= 1u << unit;
            return touch(dst);
        }
        const bool get_gradient = op == 7 || op == 8, set_gradient = op == 11 || op == 12;
        const bool gradient = register_draw && (get_gradient || set_gradient);
        if (!gradient && unit >= 16) return fail(format("texture unit %u out of range", unit));
        touch(src);
        touch(dst);
        const bool load = op == 0x03, query = detail::tex_size_query(op), filtered = !load && !query;
        const bool compare = op >= 0x18;
        const bool lod_query = op == 0x06 && !vertex && view_class(unit, false).gradient_lod();
        // GATHER4 ignores the instruction bias for both signs.
        if (((w1 >> 21) & 0x7F) && op != 0x0F && !lod_query && !detail::tex_measured_bias(op))
            approximate("TEX instruction LOD bias");
        if (relative) approximate("TEX relative register");
        uint32_t sampler = abi::kSamplerlessSlot;
        if (!gradient && filtered) {
            sampler = register_draw ? (w2 >> 15) & 31 : unit;
            if (sampler >= 16) return fail(format("resource %u requires sampler %u", unit, sampler));
        }
        if (gradient) {
            if (get_gradient && vertex) fail("gradient query in vertex stage");
            return;
        }
        abi::ViewClass vc = view_class(unit, compare).instruction_view(op);
        if (!vc.is_valid()) return fail(format("invalid view class on texture unit %u", unit));
        if (vc.msaa && filtered) {
            if (vc.dim == abi::ViewDim::D2Array) return fail("filtered multisample array");
            if (vc.dim == abi::ViewDim::D2 && vc.aspect != abi::ViewAspect::Color)
                return fail("filtered multisample depth/stencil");
            // Filtered reads of 2D multisample color use a single-sample view.
            if (vc.dim == abi::ViewDim::D2) vc.msaa = false;
        }
        if (const char *error = tex_view_error(op, vc)) return fail(error);
        const bool volume = vc.dim == abi::ViewDim::D3, base_level = op == 0x13 || op == 0x17;
        const bool offset = register_draw && (w2 & 0x7FFF);
        if (offset && !query && vc.is_cube()) approximate("cube TEX offset");
        auto &use = texture_use(unit, sampler, vc, op, w1);
        use.native_texels |=
            !filtered || op == 0x0F || ((w1 >> 28) & 3u) != 3u || offset || (volume && !(w1 & (1u << 30)));
        use.level_zero_only &= base_level && detail::tex_lod_bias(op, w1) == 0;
        // Odd half texels cannot be a constant offset, so they shift the coordinates.
        use.half_offset |=
            offset && filtered && !vc.is_cube() && ((w2 & (volume ? 0x421u : 0x21u)) || (volume && base_level));
        use.size_query |= query && !vc.msaa && vc.dim == abi::ViewDim::D2;
        use.lod_query |= lod_query;
        if (!tex_supported(op)) fail(format("texture instruction %02X", op));
        else if (detail::tex_gradients(op) && !((w1 >> 28) & 1)) approximate("unnormalized user gradients");
    }

    void export_values(uint32_t w0, uint32_t w1) {
        const uint32_t base = w0 & 0x1FFF, type = (w0 >> 13) & 3, reg = (w0 >> 15) & 0x7F;
        const uint32_t burst = ((w1 >> 17) & 15) + 1;
        if (w0 & (1 << 22)) approximate("relative export register");
        if (reg + burst > 128) return fail("export register out of range");
        touch(reg + burst - 1);
        for (uint32_t index = base; index < base + burst; index++) {
            const bool position = index == 60 || (index == 61 && vertex_point_size) || clip_exports.handles(index);
            if (vertex && type == 1 && position) continue;
            if (vertex && type == 2 && index < 32) facts.use.params |= 1u << index;
            else if (!vertex && type == 0 && index < 8) facts.use.colors |= 1u << index;
            else if (!vertex && type == 0 && index == 61) facts.writes_frag_depth = true;
            else approximate("export destination");
        }
    }

    void memory_export(unsigned op, uint32_t w0, uint32_t w1) {
        const unsigned base = w0 & 8191, type = (w0 >> 13) & 3, reg = (w0 >> 15) & 127, elem = (w0 >> 30) + 1;
        const unsigned lanes_written = (w1 >> 12) & 15, burst = ((w1 >> 17) & 15) + 1;
        const bool relative = w0 & (1u << 22);
        if (register_draw && (op == 0x24 || op == 0x25))
            return approximate(op == 0x24 ? "scratch ring unavailable" : "reduction ring unavailable");
        // ELEM_SIZE 2 is valid for direct, single-register stream writes.
        if (!register_draw || !vertex || type >= 2 || (elem == 3 && (op >= 0x24 || type || burst != 1)))
            return fail(format("memory instruction %02X type %u element %u", op, type, elem));
        const bool ring = op == 0x26,
                   ring_writer = ring_stage == RingStage::Export || ring_stage == RingStage::Geometry;
        if (ring && !ring_writer) return fail("MEM_RING outside export or geometry stage");
        if (!ring && ring_writer) return fail("stream export outside vertex or copy stage");
        const unsigned slot = ring ? 0 : op - 0x20;
        facts.use.streams |= 1u << slot;
        if (ring || type || relative || burst != 1 || base > 60 || slot >= facts.exports.size()) {
            facts.static_exports = false;
        } else {
            auto &layout = facts.exports[slot];
            const unsigned size = (w1 & 4095) + 1, lanes = lanes_written & ((1u << std::min(4u, size * elem)) - 1);
            if (lanes && base + std::countr_zero(lanes) < unsigned(std::bit_width(layout.words)))
                facts.static_exports = false;
            layout.words |= uint64_t(lanes) << base;
            layout.export_ends |= uint64_t(std::bit_floor(lanes)) << base;
        }
        touch(reg + burst - 1, relative);
        if (type & 1) touch((w0 >> 23) & 127);
    }

    void export_cf(unsigned op, uint32_t w0, uint32_t w1) {
        if (op == 0x27 || op == 0x28) export_values(w0, w1);
        else if (op <= 0x26) memory_export(op, w0, w1);
        else fail(format("export instruction %02X", op));
    }

    void emit_vertex() {
        if (ring_stage != RingStage::Geometry) return fail("emit outside geometry stage");
        facts.use.streams |= 2;
    }

    void condition(uint32_t w1) {
        if (((w1 >> 8) & 3) >= 2) facts.use.flow_constants = true;
    }

    void texture_cf(uint32_t w0, uint32_t w1, uint32_t count) {
        if (register_draw && !vertex && (w1 & ((1u << 30) | (1u << 22)))) condition(w1);
        tex_clause(w0, count);
    }

    // Scan reachable CF words only. Shader data and subroutine bodies can both follow EOP.
    void dispatch() {
        dispatched = true;
        std::set<unsigned> todo{0}, visited;
        while (!todo.empty()) {
            const unsigned pc = *todo.begin();
            todo.erase(todo.begin());
            if (!visited.insert(pc).second) continue;
            if (pc >= size / 8) return fail("control-flow target outside shader");
            const uint32_t lo = word(pc * 2), hi = word(pc * 2 + 1);
            const bool alu = hi & (1u << 29), end = !alu && (hi & (1u << 21));
            const unsigned op = (hi >> 23) & 127, count = (((hi >> 10) & 7) | ((hi >> 16) & 8)) + 1;
            if (register_draw && !vertex && (hi & (1u << 30))) approximate("whole-quad divergent dispatcher");
            if (!end && (alu || op != 0x14)) todo.insert(pc + 1);
            if (alu) {
                if (((hi >> 26) & 15) == 12) fail("ALU extended clause");
                alu_clause(lo, hi);
                continue;
            }
            if (op >= 0x20) {
                export_cf(op, lo, hi);
                continue;
            }
            condition(hi);
            switch (op) {
            case 0x00:
            case 0x0E:
            case 0x14: break;
            case 0x01: texture_cf(lo, hi, count); break;
            case 0x02:
            case 0x03: vertex_clause(lo, count); break;
            case 0x04:
            case 0x06:
            case 0x07:
                if (!lo || lo > size / 8) {
                    fail("loop exit outside shader");
                    break;
                }
                if (op != 6) facts.use.flow_constants = true;
                todo.insert(lo);
                break;
            case 0x05:
            case 0x08:
            case 0x09:
            case 0x0A:
            case 0x0B:
            case 0x0C:
            case 0x0D:
            case 0x0F:
            case 0x10:
            case 0x11:
            case 0x12: todo.insert(lo); break;
            case 0x13:
                if (!vertex) fail("pixel CALL_FS");
                break;
            case 0x18:
                if (vertex) fail("kill in a vertex shader");
                else facts.discards = true;
                break;
            case 0x15:
            case 0x16:
            case 0x17: emit_vertex(); break;
            default: fail(format("control-flow instruction %02X", op));
            }
        }
    }

    // GX2's forward JUMPs enclose structured blocks and its loops nest. Anything else needs the dispatch loop.
    void straight_line() {
        struct Loop {
            uint32_t first, end;
            bool explicit_break;
        };
        std::vector<Loop> loops;
        std::vector<uint32_t> jumps;
        const auto encloses = [&](uint32_t target) {
            return (jumps.empty() || target <= jumps.back()) && (loops.empty() || target <= loops.back().end);
        };
        for (uint32_t pc = 0; pc * 8 < size; pc++) {
            while (!jumps.empty() && jumps.back() == pc) jumps.pop_back();
            uint32_t w0 = word(pc * 2), w1 = word(pc * 2 + 1);
            if ((w1 >> 29) & 1) {
                const uint32_t op = (w1 >> 26) & 15;
                const bool leaves_loop = register_draw && !loops.empty() && (op == 13 || op == 14);
                if (op != 8) facts.static_exports = false;
                if (leaves_loop) loops.back().explicit_break |= op == 14;
                else if (op == 12 || op == 13 || op == 14 || op < 8) fail(format("ALU clause type %X", op));
                alu_clause(w0, w1);
                continue;
            }
            const uint32_t op = (w1 >> 23) & 0x7F;
            const uint32_t count = (((w1 >> 10) & 7) | (register_draw ? (w1 >> 16) & 8 : 0)) + 1;
            if (op < 0x20 && op != 0 && op != 0x13) facts.static_exports = false;
            if (op >= 0x20) export_cf(op, w0, w1);
            else switch (op) {
                case 0x00:
                case 0x0B:
                case 0x0E:
                case 0x13:
                case 0x14: break;
                case 0x01: texture_cf(w0, w1, count); break;
                case 0x02:
                case 0x03: vertex_clause(w0, count); break;
                case 0x15:
                case 0x16:
                case 0x17: emit_vertex(); break;
                case 0x04:
                case 0x06:
                case 0x07:
                    if (!register_draw || w0 <= pc + 1 || w0 > size / 8 || ((word(2 * w0 - 1) >> 23) & 127) != 5 ||
                        word(2 * w0 - 2) != pc + 1 || !encloses(w0)) {
                        unstructured(format("unstructured loop start %02X", op));
                        break;
                    }
                    loops.push_back({pc + 1, w0 - 1, op != 6});
                    if (w1 & 7) approximate("conditional loop entry stack pop");
                    condition(w1);
                    if (op != 6) facts.use.flow_constants = true;
                    break;
                case 0x05:
                    if (loops.empty() || loops.back().end != pc || loops.back().first != w0) {
                        unstructured("unstructured loop end");
                        break;
                    }
                    condition(w1);
                    if (!((w1 >> 8) & 3) && !loops.back().explicit_break) unstructured("DX10 loop without exit");
                    loops.pop_back();
                    break;
                case 0x08:
                case 0x09:
                    if (loops.empty() || w0 != loops.back().end) {
                        unstructured(format("unstructured loop branch %02X", op));
                        break;
                    }
                    loops.back().explicit_break |= op == 9;
                    condition(w1);
                    break;
                case 0x0A:
                case 0x0D: {
                    if (!register_draw) break;
                    uint32_t pop = w1 & 7;
                    if (!jumps.empty()) detail::share_branch_pops({code, size}, jumps.back(), w0, pop);
                    if (w0 > pc && w0 < size / 8 && encloses(w0)) {
                        condition(w1);
                        jumps.push_back(w0);
                    } else if (op == 0x0D) unstructured("unstructured ELSE");
                    else {
                        approximate("unstructured or boolean JUMP");
                        facts.unstructured = true;
                    }
                    break;
                }
                default: fail(format("control-flow instruction %02X", op));
                }
            if (!((w1 >> 21) & 1)) continue;
            if (!jumps.empty()) unstructured("JUMP outside control-flow program");
            if (!loops.empty()) unstructured("loop outside control-flow program");
            return;
        }
    }

    void run() {
        if (!register_draw || !detail::shader_needs_dispatch({code, size})) {
            straight_line();
            if (!register_draw || !facts.unstructured) return;
            facts = {};
        }
        dispatch();
    }
};

// The parts of the reflection that every stage fills alike.
Facts scan(Scanner scanner, uint32_t min_registers, bool &dispatched) {
    scanner.run();
    auto &facts = scanner.facts;
    if (facts.use.ring_read) {
        if (facts.use.blocks & (1u << 15)) scanner.fail("ring fetch and uniform block 15");
        scanner.use_block(15, 1u << 20);
    }
    facts.use.working_registers = std::max(facts.use.working_registers, min_registers);
    dispatched = scanner.dispatched;
    return std::move(facts);
}

abi::StageCapabilities stage_caps(const ShaderUse &use) {
    abi::StageCapabilities caps;
    caps.alu_vector_count = use.registers ? use.register_count : 0;
    caps.working_registers = use.working_registers;
    caps.block_mask = use.blocks;
    caps.stream_mask = use.streams;
    std::ranges::copy(use.block_entries, caps.block_entries);
    caps.uses_alu_constants = use.registers;
    caps.uses_flow_constants = use.flow_constants;
    caps.uses_ring_read = use.ring_read;
    return caps;
}

// Vertex attributes land in the registers after the vertex index.
uint32_t attribute_count(const VsTranslateInput &input) {
    const bool rings = input.ring_stage == RingStage::Geometry || input.ring_stage == RingStage::Copy;
    return rings ? 0u : std::min<uint32_t>(input.regs[16], abi::kMaxAttributes);
}
uint32_t vertex_registers(const VsTranslateInput &input) {
    return std::max(attribute_count(input) + 1, input.ring_stage == RingStage::Geometry ? 2u : 1u);
}
std::vector<uint32_t> attribute_semantics(const VsTranslateInput &input) {
    std::vector<uint32_t> semantics(attribute_count(input));
    for (size_t n = 0; n < semantics.size(); ++n) semantics[n] = input.regs[17 + n] & 0xFFu;
    return semantics;
}
Scanner vertex_scanner(const VsTranslateInput &input) {
    return {.code = input.code,
            .size = input.size,
            .vertex = true,
            .register_draw = input.register_draw,
            .ring_stage = input.ring_stage,
            .sampler_dims = input.sampler_dims,
            .texture_classes = input.texture_classes};
}

std::shared_ptr<StageSourceSnapshot> make_vs_snapshot(const VsTranslateInput &input, bool dispatched) {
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
    snap->rectangle_params = input.rectangle_params;
    snap->points = input.points;
    snap->native_points = input.native_points;
    snap->vertex_point_size = input.vertex_point_size;
    snap->clip_exports = input.clip_exports;
    snap->clip_disabled = input.clip_disabled;
    snap->zero_to_one = input.zero_to_one;
    snap->ring_stage = input.ring_stage;
    snap->copy_stride = input.copy_stride;
    snap->dispatched = dispatched;
    return snap;
}

std::shared_ptr<StageSourceSnapshot> make_ps_snapshot(const PsTranslateInput &input, bool dispatched) {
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
    snap->dispatched = dispatched;
    return snap;
}

} // namespace

TranslatedVs analyze_vs(const VsTranslateInput &input) {
    TranslatedVs out;
    if (!input.regs || input.reg_count < 49) {
        out.error = "vertex shader: missing register state";
        return out;
    }
    if (input.clip_exports.count() > std::min(input.clip_distances, abi::kMaxClipDistances)) {
        out.error = "vertex shader: inconsistent clip export mask";
        return out;
    }
    auto scanner = vertex_scanner(input);
    scanner.vertex_point_size = input.vertex_point_size;
    scanner.clip_exports = input.clip_exports;
    bool dispatched = false;
    auto facts = scan(scanner, vertex_registers(input), dispatched);
    if (!facts.error.empty()) out.error = "vertex shader: " + facts.error;
    for (const auto &feature : facts.approximations) out.unsupported.push_back("VS " + feature);

    auto &reflection = out.reflection;
    reflection.attribute_semantics = attribute_semantics(input);
    // Dense varying locations in ascending written PARAM index order.
    for (uint32_t p = 0; p < abi::kMaxParams; ++p) {
        if (!(facts.use.params & (1u << p))) continue;
        const uint32_t semantic = (input.regs[4 + p / 4] >> (8 * (p % 4))) & 0xFFu;
        reflection.varyings.push_back({p, semantic, uint32_t(reflection.varyings.size())});
    }
    reflection.textures = std::move(facts.textures);
    reflection.vertex_fetches = std::move(facts.vertex_fetches);
    const uint32_t clips = std::min(input.clip_distances, abi::kMaxClipDistances);
    const uint32_t clip_varyings = input.fragment_clip ? (clips + 3) / 4 : 0;
    auto &caps = reflection.caps = stage_caps(facts.use);
    caps.uses_vertex_id = true;
    caps.uses_instance_id = input.vertex_id;
    caps.uses_clip_distance = clips && !input.fragment_clip;
    caps.declared_varying_components = uint32_t(reflection.varyings.size() + clip_varyings) * 4;
    // gl_Position and gl_PointSize take eight components.
    caps.built_in_components = 8 + (input.fragment_clip ? 0 : clips) + input.clip_exports.culls();
    if (out.error.empty()) out.source_snapshot = make_vs_snapshot(input, dispatched);
    return out;
}

TranslatedPs analyze_ps(const PsTranslateInput &input) {
    TranslatedPs out;
    if (!input.regs || input.reg_count < 37) {
        out.error = "pixel shader: missing register state";
        return out;
    }
    const uint32_t control = input.regs[2], face = input.regs[3];
    const uint32_t input_count = std::min<uint32_t>(input.regs[4], abi::kMaxAttributes);
    const bool uses_front_face = (face >> 8) & 1u, uses_frag_coord = (control >> 8) & 1u;
    const uint32_t registers =
        std::max({input_count, ((control >> 10) & 31u) + 1u, uses_front_face ? ((face >> 12) & 31u) + 1u : 0u});
    bool dispatched = false;
    auto facts = scan({.code = input.code,
                       .size = input.size,
                       .register_draw = input.register_draw,
                       .sampler_dims = input.sampler_dims,
                       .texture_classes = input.texture_classes},
                      registers, dispatched);
    if (!facts.error.empty()) out.error = "pixel shader: " + facts.error;
    for (const auto &feature : facts.approximations) out.unsupported.push_back("PS " + feature);

    auto &reflection = out.reflection;
    for (uint32_t n = 0; n < input_count; ++n) {
        const uint32_t cntl = input.regs[5 + n], semantic = cntl & 0xFFu;
        const auto varying = std::ranges::find(input.vs_varyings, semantic, &abi::VaryingDesc::semantic);
        if (varying == input.vs_varyings.end()) continue;
        if (input.register_draw && (cntl & (0x1Fu << 13)))
            out.unsupported.push_back("PS cylindrical wrap or point sprite input control");
        const bool flat = input.register_draw && (cntl & (1u << 10));
        const bool centroid = input.register_draw && (cntl & (1u << 11));
        const bool linear = input.register_draw && (cntl & (1u << 12));
        using Mode = abi::InterpolationMode;
        Mode interp = linear ? Mode::Linear : Mode::Perspective;
        if (flat) interp = Mode::Flat;
        else if (input.sample_shading) {
            if (centroid) out.unsupported.push_back("PS centroid input overridden by sample shading");
            interp = linear ? Mode::LinearSample : Mode::PerspectiveSample;
        } else if (centroid) interp = linear ? Mode::LinearCentroid : Mode::PerspectiveCentroid;
        const auto existing = std::ranges::find(reflection.inputs, varying->location, &abi::PsInputDesc::location);
        if (existing == reflection.inputs.end()) {
            reflection.inputs.push_back({semantic, varying->location, abi::NumericClass::Float, interp});
        } else if (existing->interpolation != interp) {
            out.error = format("pixel shader: conflicting interpolation at location %u", varying->location);
            return out;
        }
    }

    reflection.textures = std::move(facts.textures);
    out.typed_constant_mask = facts.typed_constant_mask;
    const uint32_t clips = std::min(input.clip_distances, abi::kMaxClipDistances);
    const bool color0 = facts.use.colors & 1u;
    auto &caps = reflection.caps = stage_caps(facts.use);
    caps.uses_frag_coord = uses_frag_coord;
    caps.uses_front_face = uses_front_face;
    caps.uses_frag_depth = facts.writes_frag_depth;
    caps.uses_discard = facts.discards || color0 || clips;
    caps.uses_alpha_test = color0;
    caps.uses_sample_shading = std::ranges::any_of(reflection.inputs, [](const auto &in) {
        return in.interpolation == abi::InterpolationMode::PerspectiveSample ||
               in.interpolation == abi::InterpolationMode::LinearSample;
    });
    caps.declared_varying_components = uint32_t(reflection.inputs.size() + (clips + 3) / 4) * 4u;
    caps.built_in_components = (uses_frag_coord ? 4u : 0u) + (uses_front_face ? 1u : 0u);

    for (uint32_t slot = 0; slot < abi::kMaxColorOutputs; ++slot) {
        if (!(facts.use.colors & (1u << slot))) continue;
        const bool dual = slot == 1 && (input.dual_source_slots & 1u);
        const uint32_t location = dual ? 0 : slot;
        const auto *classes = input.color_output_classes;
        reflection.outputs.push_back({slot, location, dual, classes ? classes[location] : abi::NumericClass::Float});
        caps.uses_dual_source_blend |= dual;
    }
    if (out.error.empty()) out.source_snapshot = make_ps_snapshot(input, dispatched);
    return out;
}

StreamCaptureKernel analyze_capture(const VsTranslateInput &input) {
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
    bool dispatched = false;
    auto facts = scan(vertex_scanner(input), vertex_registers(input), dispatched);
    if (facts.static_exports && !dispatched && input.ring_stage == RingStage::None) out.exports = facts.exports;
    for (const auto &feature : facts.approximations) out.unsupported.push_back("VS " + feature);
    if (!facts.error.empty()) {
        recipe.error = "stream compute shader: " + facts.error;
        return out;
    }
    out.attribute_semantics = attribute_semantics(input);
    out.caps = stage_caps(facts.use);
    out.vertex_fetches = std::move(facts.vertex_fetches);
    recipe.uses_bindless_set0 = !facts.textures.empty();
    recipe.active_stream_mask = facts.use.streams;
    recipe.textures = std::move(facts.textures);
    out.source_snapshot = make_vs_snapshot(input, dispatched);
    return out;
}

} // namespace gx2
