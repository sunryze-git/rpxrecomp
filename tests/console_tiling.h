// What a Wii U read from tiled volumes on 2026-12-25, with the tex_tiling suite of tests/conformance/gen_tex.py.
// Every element of a volume held its own byte offset from the start of the image, so the values show where the
// console looks for each texel. A digest stands for all texels of one level, in x, y, z order.
#pragma once
#include "gx2.h"
#include <cstring>
#include <span>
#include <vector>

struct ConsoleTiling {
    uint32_t format, tile_mode, width, height, depth, mips;
    uint32_t shift; // An 8-bit element holds its offset shifted right by this.
    uint32_t swizzle, level;
    uint64_t digest;
};

inline constexpr ConsoleTiling kConsoleTiling[] = {
    {0x101, 2, 64, 32, 8, 1, 0, 0x000, 0, 0x728f7dd4d6b5e325},
    {0x101, 2, 64, 32, 8, 1, 8, 0x000, 0, 0x6b1beb768fbb4325},
    {0x10d, 2, 64, 32, 16, 3, 0, 0x000, 0, 0xe3fa32938b3e5725},
    {0x10d, 2, 64, 32, 16, 3, 0, 0x000, 1, 0xaf8718aec85add25},
    {0x10d, 2, 64, 32, 16, 3, 0, 0x000, 2, 0x407a4cb18a4e7c25},
    {0x122, 2, 64, 32, 8, 1, 0, 0x000, 0, 0x43a62985e690df25},
    {0x101, 3, 64, 32, 8, 1, 0, 0x000, 0, 0x757c0ef1d8941325},
    {0x101, 3, 64, 32, 8, 1, 8, 0x000, 0, 0xb59c1c0a0727c325},
    {0x10d, 3, 64, 32, 16, 3, 0, 0x000, 0, 0x4e0adfc77101e325},
    {0x10d, 3, 64, 32, 16, 3, 0, 0x000, 1, 0xecf144a493044125},
    {0x10d, 3, 64, 32, 16, 3, 0, 0x000, 2, 0x32359a8151050625},
    {0x122, 3, 64, 32, 8, 1, 0, 0x000, 0, 0x6fee091f2ce80b25},
    {0x101, 4, 64, 32, 8, 1, 0, 0x000, 0, 0x84fa2d6074e6a325},
    {0x101, 4, 64, 32, 8, 1, 8, 0x000, 0, 0xccbd138af53bc325},
    {0x10d, 4, 64, 32, 16, 3, 0, 0x000, 0, 0xb6057b6b6f3c1f25},
    {0x10d, 4, 64, 32, 16, 3, 0, 0x000, 1, 0x452fdd96ee3d8b25},
    {0x10d, 4, 64, 32, 16, 3, 0, 0x000, 2, 0x407a4cb18a4e7c25},
    {0x122, 4, 64, 32, 8, 1, 0, 0x000, 0, 0xf82345f02a216325},
    {0x101, 7, 64, 32, 8, 1, 0, 0x000, 0, 0x757c0ef1d8941325},
    {0x101, 7, 64, 32, 8, 1, 8, 0x000, 0, 0xe1f3ea16dffd2325},
    {0x10d, 7, 64, 32, 16, 3, 0, 0x000, 0, 0x95c367f2adb1e325},
    {0x10d, 7, 64, 32, 16, 3, 0, 0x000, 1, 0x08a9481ba1943125},
    {0x10d, 7, 64, 32, 16, 3, 0, 0x000, 2, 0x32359a8151050625},
    {0x122, 7, 64, 32, 8, 1, 0, 0x000, 0, 0x982c78214f8db325},
    {0x10d, 4, 64, 32, 8, 1, 0, 0x100, 0, 0x73532adba98def25},
    {0x10d, 4, 64, 32, 8, 1, 0, 0x200, 0, 0xc3ddc31d63c66b25},
    {0x10d, 4, 64, 32, 8, 1, 0, 0x500, 0, 0x9516883616e27f25},
    {0x10d, 7, 64, 32, 8, 1, 0, 0x100, 0, 0x4648b4a8f5e48f25},
    {0x10d, 7, 64, 32, 8, 1, 0, 0x200, 0, 0x2b738d14f9c19725},
    {0x10d, 7, 64, 32, 8, 1, 0, 0x500, 0, 0x1b0d78d742ba3b25},
};

inline uint64_t fnv1a(std::span<const uint8_t> bytes) {
    uint64_t hash = 0xCBF29CE484222325ull;
    for (uint8_t byte : bytes) hash = (hash ^ byte) * 0x100000001B3ull;
    return hash;
}

// Lays a case out at address and fills it with offsets, base level and mips.
inline gx2::Surface console_volume(const ConsoleTiling &c, uint8_t *memory, uint32_t address) {
    gx2::Surface s{};
    s.dim = 2;
    s.width = c.width;
    s.height = c.height;
    s.depth = c.depth;
    s.mip_levels = c.mips;
    s.format = c.format;
    s.tile_mode = c.tile_mode;
    s.swizzle = c.swizzle;
    gx2::calc_surface(s);
    s.image = address;
    s.mipmaps = c.mips > 1 ? address + uint32_t(s.mip_offsets[0]) : 0;
    const uint32_t total = c.mips > 1 ? uint32_t(s.mip_offsets[0]) + uint32_t(s.mipmap_size) : uint32_t(s.image_size);
    if (gx2::format_bits(c.format) == 8)
        for (uint32_t i = 0; i < total; i++) memory[address + i] = uint8_t(i >> c.shift);
    else
        for (uint32_t i = 0; i < total; i += 4) std::memcpy(memory + address + i, &i, 4);
    return s;
}
