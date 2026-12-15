#pragma once
#include "gx2.h"
#include "latte_stats.h"

namespace gx2 {

// One vertex attribute as the fetch shader describes it.
struct Stream {
    uint32_t location = 0, buffer = 0, offset = 0;
    uint32_t components = 0, bits = 0, divisor = 0;
    bool floating = false, is_signed = false, integer = false, scaled = false;
    // 0x19 and 0x1B pack 10-10-10-2 in one word, the 2-bit field last (0x19) or first (0x1B).
    uint32_t data_format = 0;
    bool packed = false;
    bool fetch_endian = false;
    uint32_t byte_swap = 0;
    // Which decoded component, or constant 0 (4) or 1 (5), each shader component takes.
    uint8_t select[4] = {0, 1, 2, 3};

    uint32_t bytes() const {
        uint32_t size = packed ? 4 : bits * components / 8;
        uint32_t unit = byte_swap == 1 ? 2 : byte_swap >= 2 ? 4 : 1;
        return (size + unit - 1) & ~(unit - 1);
    }
};

// Component layout of a GPU data format number. Vertex and surface formats share these numbers.
inline bool set_data_format(Stream &stream, uint32_t format) {
    stream.data_format = format;
    if (format == 0x19 || format == 0x1B) {
        stream.packed = true;
        stream.components = 4;
        stream.bits = 32;
        return true;
    }
    if (format >= 64) return false;
    struct Entry { uint8_t components, bits, floating; };
    static constexpr std::array<Entry, 64> table = [] {
        std::array<Entry, 64> t{};
        t[0x01] = {1, 8, 0};  t[0x07] = {2, 8, 0};  t[0x1A] = {4, 8, 0};  t[0x05] = {1, 16, 0};
        t[0x06] = {1, 16, 1}; t[0x0F] = {2, 16, 0}; t[0x10] = {2, 16, 1}; t[0x1F] = {4, 16, 0};
        t[0x20] = {4, 16, 1}; t[0x0D] = {1, 32, 0}; t[0x0E] = {1, 32, 1}; t[0x1D] = {2, 32, 0};
        t[0x1E] = {2, 32, 1}; t[0x2F] = {3, 32, 0}; t[0x30] = {3, 32, 1}; t[0x22] = {4, 32, 0};
        t[0x23] = {4, 32, 1}; t[0x2C] = {3, 8, 0};  t[0x2D] = {3, 16, 0}; t[0x2E] = {3, 16, 1};
        return t;
    }();
    const auto entry = table[format];
    if (!entry.components) return false;
    stream.components = entry.components;
    stream.bits = entry.bits;
    stream.floating = entry.floating != 0;
    return true;
}

// Streams of a fetch shader made by GX2InitFetchShaderEx: 0x20-byte descriptions.
inline void read_own_streams(uint32_t shader, std::vector<Stream> &streams) {
    // GX2 attribute format type (low byte) to GPU data format.
    static const uint8_t formats[0x14] = {0x01, 0, 0x05, 0x06, 0x07, 0x0D, 0x0E, 0x0F, 0x10, 0, 0x1A, 0x1B, 0x1D, 0x1E, 0x1F, 0x20, 0x2F, 0x30, 0x22, 0x23};
    uint32_t count = ld32(shader + 0x10), base = ld32(shader + 0x0C);
    streams.reserve(streams.size() + count);
    for (uint32_t n = 0; n < count; n++) {
        uint32_t entry = base + n * 0x20, format = ld32(entry + 0x0C), select = ld32(entry + 0x18);
        Stream stream;
        stream.location = ld32(entry);
        stream.buffer = ld32(entry + 4);
        stream.offset = ld32(entry + 8);
        if (ld32(entry + 0x10) == 1) stream.divisor = std::max(ld32(entry + 0x14), 1u);
        if ((format & 0xFF) >= 0x14 || !set_data_format(stream, formats[format & 0xFF])) continue;
        stream.integer = format & 0x100;
        stream.is_signed = format & 0x200;
        stream.scaled = format & 0x800;
        for (int k = 0; k < 4; k++) stream.select[k] = (uint8_t)std::min<uint32_t>((select >> (24 - 8 * k)) & 0xFF, 5);
        streams.push_back(stream);
    }
}

// Streams of a fetch shader the program assembled itself: vertex-fetch instructions.
inline void read_fetch_program(uint32_t program, uint32_t size, std::vector<Stream> &streams,
                        const ShaderRegisters *regs, bool &unsupported_fetch) {
    const uint8_t *base = MEM(program);
    const uint32_t words = size / 4;
    auto word = [&](uint64_t index) -> uint32_t {
        if (index >= words) return 0;
        uint32_t v;
        std::memcpy(&v, base + index * 4, 4);
        return v;
    };
    for (uint32_t pc = 0; pc < size / 8; pc++) {
        uint32_t w0 = word(pc * 2), w1 = word(pc * 2 + 1), op = (w1 >> 23) & 0x7F;
        if (op == 2 || op == 3) {
            uint32_t count = (((w1 >> 10) & 7) | (regs ? (w1 >> 16) & 8 : 0)) + 1;
            for (uint32_t n = 0; n < count; n++) {
                uint64_t first = uint64_t(w0) * 2 + n * 4;
                if (regs && first + 4 > size / 4) {
                    latte::count_feature("fetch clause range", op);
                    unsupported_fetch = true;
                    break;
                }
                uint32_t v0 = word(first), v1 = word(first + 1), v2 = word(first + 2);
                if (regs && (v0 & 31) > 1) {
                    latte::count_feature("fetch opcode", v0 & 31);
                    unsupported_fetch = true;
                    continue;
                }
                Stream stream;
                stream.location = v1 & 0xFF;
                // Vertex buffers are GPU resources 160 and up.
                stream.buffer = ((v0 >> 8) & 0xFF) - 160;
                stream.offset = v2 & 0xFFFF;
                if (stream.buffer >= 16 || !set_data_format(stream, (v1 >> 22) & 0x3F)) {
                    if (regs) {
                        latte::count_feature(stream.buffer >= 16 ? "vertex resource" : "vertex format",
                                             stream.buffer >= 16 ? (v0 >> 8) & 255 : (v1 >> 22) & 63);
                        unsupported_fetch = true;
                    }
                    continue;
                }
                if (regs) {
                    uint32_t type = (v0 >> 5) & 3, component = (v0 >> 24) & 3;
                    if (((v0 >> 16) & 255) || (type == 0 && component) || (type == 1 && !component) || type > 1) {
                        latte::count_feature("vertex fetch indexing", v0);
                        unsupported_fetch = true;
                        continue;
                    }
                    if (type == 1) {
                        stream.divisor = component == 3 ? 1 : regs->step_rates[component - 1];
                        if (!stream.divisor) {
                            latte::count_feature("zero instance step", component);
                            unsupported_fetch = true;
                            // Unknown zero-rate behavior. Keep the start instance for the whole draw.
                            stream.divisor = UINT32_MAX;
                        }
                    }
                }
                uint32_t number_format = (v1 >> 28) & 3;
                stream.integer = number_format == 1;
                stream.scaled = number_format == 2;
                stream.is_signed = (v1 >> 30) & 1;
                stream.fetch_endian = regs;
                if (regs || stream.bits == 8) stream.byte_swap = (v2 >> 16) & 3;
                for (int k = 0; k < 4; k++) stream.select[k] = (uint8_t)std::min<uint32_t>((v1 >> (9 + 3 * k)) & 7, 5);
                streams.push_back(stream);
            }
        } else if (regs && op != 0 && op != 0x14) {
            latte::count_feature("fetch control flow", op);
            unsupported_fetch = true;
        }
        if (op == 0x14 || ((w1 >> 21) & 1)) break;
    }
}

inline std::vector<Stream> read_streams(const State &state, bool &unsupported_fetch) {
    std::vector<Stream> streams;
    uint32_t shader = state.fetch_shader;
    if (state.shader_regs) read_fetch_program(shader, state.shader_regs->fs_size, streams, state.shader_regs, unsupported_fetch);
    else if (ld32(shader + 0x04) == kOwnFetchShader) read_own_streams(shader, streams);
    else read_fetch_program(ld32(shader + 0x0C), ld32(shader + 0x08), streams, nullptr, unsupported_fetch);
    return streams;
}

} // namespace gx2
