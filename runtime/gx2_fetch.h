#pragma once
#include "gx2.h"
#include "gx2_shader_abi.h"
#include "latte_stats.h"

namespace gx2 {

// One vertex attribute as the fetch shader describes it.
struct Stream {
    uint32_t location = 0, buffer = 0, offset = 0;
    uint32_t divisor = 0;
    abi::FetchIndexOffset index_offset = abi::FetchIndexOffset::Natural;
    bool is_signed = false, integer = false, scaled = false;
    uint32_t data_format = 0;
    bool fetch_endian = false;
    bool srf_no_zero = false;
    uint32_t byte_swap = 0;
    // Which decoded component, or constant 0 (4) or 1 (5), each shader component takes.
    uint8_t select[4] = {0, 1, 2, 3};
    bool direct_gpr = false;
    bool resource_format = false;

    uint32_t bytes() const {
        uint32_t size = abi::fetch_format_desc(data_format).bytes;
        uint32_t unit = byte_swap == 1 ? 2 : byte_swap >= 2 ? 4 : 1;
        return (size + unit - 1) & ~(unit - 1);
    }
};

// Vertex and surface formats share these numbers.
inline bool set_data_format(Stream &stream, uint32_t format) {
    stream.data_format = format;
    return format < 64 && abi::fetch_format_desc(format).bytes;
}

// Streams of a fetch shader made by GX2InitFetchShaderEx: 0x20-byte descriptions.
inline void read_own_streams(uint32_t shader, std::vector<Stream> &streams) {
    // GX2 attribute format type (low byte) to GPU data format.
    static const uint8_t formats[0x14] = {0x01, 0x02, 0x05, 0x06, 0x07, 0x0D, 0x0E, 0x0F, 0x10, 0x16, 0x1A, 0x1B, 0x1D, 0x1E, 0x1F, 0x20, 0x2F, 0x30, 0x22, 0x23};
    uint32_t count = ld32(shader + 0x10), base = ld32(shader + 0x0C);
    if (count > abi::kMaxAttributes) return;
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
    // The most the command processor takes for a program, and inside guest memory.
    if (size > 0x80000 || uint64_t(program) + size > (1ull << 32)) return;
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
                stream.direct_gpr = (v0 & 31) == 0;
                // Vertex buffers are GPU resources 160 and up.
                stream.buffer = ((v0 >> 8) & 0xFF) - 160;
                stream.offset = v2 & 0xFFFF;
                // USE_CONST_FIELDS takes DATA_FORMAT through SRF_MODE and the swap from resource word 2.
                if (regs && stream.buffer < 16 && (v1 & (1u << 21))) {
                    stream.resource_format = true;
                    const uint32_t fields = regs->attrib_formats[stream.buffer];
                    v1 = (v1 & 0x3fffffu) | (fields << 22);
                    v2 = (v2 & ~(3u << 16)) | ((fields >> 10) << 16);
                }
                const uint32_t format = (v1 >> 22) & 0x3F;
                const bool paired = format == 0x27 || format == 0x28;
                const uint32_t number_format = (v1 >> 28) & 3;
                // X24_8_32_FLOAT reads the first word, or its low byte for integer fetches.
                const bool low_byte = format == 0x1C && number_format == 1;
                const auto decoded = paired || low_byte ? 0x1A : format == 0x1C ? 0x0E : format;
                if (stream.buffer >= 16 || !set_data_format(stream, decoded)) {
                    if (regs) {
                        latte::count_feature(stream.buffer >= 16 ? "vertex resource" : "vertex format",
                                             stream.buffer >= 16 ? (v0 >> 8) & 255 : format);
                        unsupported_fetch = true;
                    }
                    continue;
                }
                if (regs) {
                    uint32_t type = (v0 >> 5) & 3, component = (v0 >> 24) & 3;
                    if (((v0 >> 16) & 255) || type > 2) {
                        latte::count_feature("vertex fetch indexing", v0);
                        unsupported_fetch = true;
                        continue;
                    }
                    // The index is R0 = (vertex, instance / step rate 0, instance / step rate 1, instance)[SRC_SEL_X],
                    // plus the base vertex (type 0), the start instance (type 1) or nothing (type 2). An
                    // instance divided by a zero step rate is 0.
                    if (component) {
                        stream.divisor = component == 3 ? 1 : regs->step_rates[component - 1];
                        if (!stream.divisor) stream.divisor = UINT32_MAX;
                    }
                    if (type != (component ? 1u : 0u))
                        stream.index_offset = type == 0 ? abi::FetchIndexOffset::BaseVertex :
                            type == 1 ? abi::FetchIndexOffset::StartInstance : abi::FetchIndexOffset::None;
                }
                stream.integer = number_format == 1;
                stream.scaled = number_format == 2;
                stream.is_signed = (v1 >> 30) & 1;
                // SRF_MODE_ALL only changes signed data; leave it out of unsigned layouts.
                stream.srf_no_zero = stream.is_signed && v1 >> 31;
                stream.fetch_endian = regs;
                // The console swaps 8IN64 (3) in 2-byte units like 8IN16 (1).
                if (regs || !abi::fetch_format_desc(stream.data_format).swap) stream.byte_swap = (v2 >> 16) & 3;
                if (stream.byte_swap == 3) stream.byte_swap = 1;
                for (int k = 0; k < 4; k++) stream.select[k] = (uint8_t)std::min<uint32_t>((v1 >> (9 + 3 * k)) & 7, 5);
                // Paired color fetches take three bytes of the word and supply zero for W.
                if (low_byte) {
                    for (auto &sel : stream.select) if (sel < 4) sel = 0;
                } else if (paired) {
                    for (auto &sel : stream.select) {
                        if (sel == 3) sel = 4;
                        else if (sel < 3 && format == 0x28) sel ^= 1;
                    }
                }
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
