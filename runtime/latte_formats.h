#pragma once
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace latte {

// AddrLib ADDR_U4FLOATC: unsigned 20-bit fraction, exponent bias 15.
// Match the reference converter's truncation when reducing the mantissa.
inline uint32_t pack_depth24_float(float z) {
    if (!(z > 0)) return 0;
    if (z >= 1) return 0xF00000;
    if (z < 0x1p-14f) return uint32_t(z * 0x1p34f);
    return (std::bit_cast<uint32_t>(z) - (112u << 23)) >> 3;
}

inline float unpack_depth24_float(uint32_t word) {
    unsigned exponent = (word >> 20) & 15, fraction = word & 0xFFFFF;
    if (!exponent) return float(fraction) * 0x1p-34f;
    return std::bit_cast<float>(((exponent + 112) << 23) | (fraction << 3));
}

inline std::array<unsigned, 4> packed_widths(unsigned format) {
    switch (format) {
    case 2: return {4, 4, 0, 0};
    case 3: return {2, 3, 3, 0};
    case 8: return {5, 6, 5, 0};
    case 9: return {5, 5, 6, 0};
    case 10: return {5, 5, 5, 1};
    case 11: return {4, 4, 4, 4};
    case 12: return {1, 5, 5, 5};
    default: return {};
    }
}

inline std::vector<uint8_t> expand_packed(const std::vector<uint8_t> &data, unsigned format) {
    auto widths = packed_widths(format);
    unsigned bytes = (widths[0] + widths[1] + widths[2] + widths[3]) / 8;
    if (!bytes) return {};
    std::vector<uint8_t> out(data.size() / bytes * 4);
    for (size_t i = 0; i < out.size() / 4; i++) {
        unsigned word = data[i * bytes];
        if (bytes == 2) word |= unsigned(data[i * bytes + 1]) << 8;
        for (unsigned k = 0; k < 4; k++) {
            unsigned mask = (1u << widths[k]) - 1;
            out[4*i+k] = mask ? ((word & mask) * 255 + mask / 2) / mask : (k == 3 ? 255 : 0);
            word >>= widths[k];
        }
    }
    return out;
}

inline std::vector<uint8_t> expand_rgb(const std::vector<uint8_t> &data, unsigned format) {
    unsigned bytes = format == 0x2C ? 1 : format == 0x30 ? 4 : 2;
    uint32_t alpha = format == 0x30 ? 0x3F800000 : format == 0x2E ? 0x3C00 : 0xFFFF;
    std::vector<uint8_t> out(data.size() / (3 * bytes) * 4 * bytes);
    for (size_t i = 0; i < out.size() / (4 * bytes); i++) {
        auto *to = out.data() + i * 4 * bytes;
        memcpy(to, data.data() + i * 3 * bytes, 3 * bytes);
        for (unsigned j = 0; j < bytes; j++) to[3*bytes+j] = alpha >> (8*j);
    }
    return out;
}
}
