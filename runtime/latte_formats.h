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

// The channels a base format stores, and the bits of each normalized or integer channel in component order,
// which for the packed formats is also their order from the least significant bit. Float channels have 0 bits.
struct FormatLayout {
    unsigned channels = 4;
    std::array<unsigned, 4> bits{};
    bool packed = false;
};

constexpr FormatLayout format_layout(unsigned base) {
    switch (base) {
    case 0x01:
    case 0x34: return {1, {8}};
    case 0x02: return {2, {4, 4}, true};
    case 0x03: return {3, {2, 3, 3}, true};
    case 0x05: return {1, {16}};
    case 0x06:
    case 0x0e: return {1};
    case 0x07:
    case 0x35: return {2, {8, 8}};
    case 0x08: return {3, {5, 6, 5}, true};
    case 0x09: return {3, {5, 5, 6}, true};
    case 0x0a: return {4, {5, 5, 5, 1}, true};
    case 0x0b: return {4, {4, 4, 4, 4}, true};
    // The red channel is the low bit, as measured.
    case 0x0c: return {4, {1, 5, 5, 5}, true};
    case 0x0d: return {1, {32}};
    case 0x0f: return {2, {16, 16}};
    case 0x10:
    case 0x12:
    case 0x1c:
    case 0x1e: return {2};
    case 0x11: return {2, {24, 8}};
    case 0x13: return {2, {8, 24}};
    case 0x16:
    case 0x2e:
    case 0x30: return {3};
    case 0x19: return {4, {10, 10, 10, 2}};
    case 0x1b: return {4, {2, 10, 10, 10}};
    case 0x1a:
    case 0x31:
    case 0x32:
    case 0x33: return {4, {8, 8, 8, 8}};
    case 0x1d: return {2, {32, 32}};
    case 0x1f: return {4, {16, 16, 16, 16}};
    case 0x22: return {4, {32, 32, 32, 32}};
    case 0x2c: return {3, {8, 8, 8}};
    case 0x2d: return {3, {16, 16, 16}};
    case 0x2f: return {3, {32, 32, 32}};
    default: return {};
    }
}

inline std::array<unsigned, 4> packed_widths(unsigned format) {
    const auto layout = format_layout(format);
    return layout.packed ? layout.bits : std::array<unsigned, 4>{};
}

inline void expand_packed(const std::vector<uint8_t> &data, unsigned format, std::vector<uint8_t> &out) {
    auto widths = packed_widths(format);
    unsigned bytes = (widths[0] + widths[1] + widths[2] + widths[3]) / 8;
    if (!bytes) return out.clear();
    out.resize(data.size() / bytes * 4);
    for (size_t i = 0; i < out.size() / 4; i++) {
        unsigned word = data[i * bytes];
        if (bytes == 2) word |= unsigned(data[i * bytes + 1]) << 8;
        for (unsigned k = 0; k < 4; k++) {
            unsigned mask = (1u << widths[k]) - 1;
            out[4 * i + k] = mask ? ((word & mask) * 255 + mask / 2) / mask : (k == 3 ? 255 : 0);
            word >>= widths[k];
        }
    }
}

inline std::vector<uint8_t> expand_packed(const std::vector<uint8_t> &data, unsigned format) {
    std::vector<uint8_t> out;
    expand_packed(data, format, out);
    return out;
}

// Whether RGBA8 UNORM holds every value of the packed format's channels exactly: 1, 2, 4 and 8 bits.
inline bool packed_exact_in_rgba8(unsigned format) {
    for (unsigned bits : packed_widths(format))
        if (bits && 255 % ((1u << bits) - 1)) return false;
    return true;
}

// Packed texels as RGBA32F of c / (2^bits - 1), with 0 for missing color channels and 1 for missing alpha.
inline void expand_packed_float(const std::vector<uint8_t> &data, unsigned format, std::vector<uint8_t> &out) {
    auto widths = packed_widths(format);
    unsigned bytes = (widths[0] + widths[1] + widths[2] + widths[3]) / 8;
    if (!bytes) return out.clear();
    out.resize(data.size() / bytes * 16);
    for (size_t i = 0; i < out.size() / 16; i++) {
        unsigned word = data[i * bytes];
        if (bytes == 2) word |= unsigned(data[i * bytes + 1]) << 8;
        for (unsigned k = 0; k < 4; k++) {
            unsigned mask = (1u << widths[k]) - 1;
            const float v = mask ? float(word & mask) / float(mask) : (k == 3 ? 1.f : 0.f);
            memcpy(out.data() + 16 * i + 4 * k, &v, 4);
            word >>= widths[k];
        }
    }
}

inline std::vector<uint8_t> expand_packed_float(const std::vector<uint8_t> &data, unsigned format) {
    std::vector<uint8_t> out;
    expand_packed_float(data, format, out);
    return out;
}

inline void expand_rgb(const std::vector<uint8_t> &data, unsigned format, std::vector<uint8_t> &out) {
    unsigned bytes = format == 0x2C ? 1 : format == 0x30 ? 4 : 2;
    uint32_t alpha = format == 0x30 ? 0x3F800000 : format == 0x2E ? 0x3C00 : 0xFFFF;
    out.resize(data.size() / (3 * bytes) * 4 * bytes);
    for (size_t i = 0; i < out.size() / (4 * bytes); i++) {
        auto *to = out.data() + i * 4 * bytes;
        memcpy(to, data.data() + i * 3 * bytes, 3 * bytes);
        for (unsigned j = 0; j < bytes; j++) to[3 * bytes + j] = alpha >> (8 * j);
    }
}

inline std::vector<uint8_t> expand_rgb(const std::vector<uint8_t> &data, unsigned format) {
    std::vector<uint8_t> out;
    expand_rgb(data, format, out);
    return out;
}
}
