// gx2::read_level and write_level over tiled and linear surfaces large enough to split across host
// workers. Prints a digest of every level read; check-surface compares the digests with and without
// workers. Writing a level and reading it back must give the same bytes.
#include "gx2.h"
#include <bit>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <sys/mman.h>
#include <vector>

__thread uint8_t *ppc_mem;
void ppc_no_process(const char *) { abort(); }

namespace {

struct Case {
    uint32_t format, tile_mode, width, height, depth, dim, mips;
    bool depth_order;
};

uint64_t digest(const std::vector<uint8_t> &bytes) {
    uint64_t hash = 0xCBF29CE484222325ull;
    for (uint8_t byte : bytes) hash = (hash ^ byte) * 0x100000001B3ull;
    return hash;
}

gx2::Surface make_surface(const Case &c, uint32_t address) {
    gx2::Surface s{};
    s.dim = c.dim;
    s.width = c.width;
    s.height = c.height;
    s.depth = c.depth;
    s.mip_levels = c.mips;
    s.format = c.format;
    s.tile_mode = c.tile_mode;
    s.swizzle = 0x300;
    gx2::calc_surface(s);
    s.image = address;
    s.mipmaps = (address + uint32_t(s.image_size) + 0xFFFu) & ~0xFFFu;
    return s;
}

void check_dirty_rows() {
    for (uint32_t mode : {0u,1u,2u,3u,4u,5u,6u,7u,16u})
    for (uint32_t format : {0x1au,0x31u,0x33u,0x05u,0x11u})
    for (uint32_t swizzle = 0; swizzle < 0x800; swizzle += 0x100) {
        const bool depth = format == 5 || format == 0x11;
        const bool volume = swizzle & 0x100;
        auto s = make_surface({format,mode ? mode : 16,131,97,4,volume ? 2u : 5u,3,depth},0x100000);
        s.swizzle = swizzle;
        gx2::calc_surface(s);
        s.tile_mode = mode;
        s.mipmaps = 0x200000;
        for (uint32_t mip = 0; mip < s.mip_levels; ++mip) {
            const auto info = gx2::surface_level_info(s,mip);
            const uint32_t base = !mip ? uint32_t(s.image) : s.mipmaps + (mip == 1 ? 0u : uint32_t(s.mip_offsets[mip-1]));
            const uint32_t slices = volume ? 4 >> mip : 4;
            for (uint32_t slice = 0; slice < slices; ++slice) {
                uint32_t width, height;
                auto old = gx2::read_level(s,mip,slice,width,height,depth);
                const uint32_t offset = (swizzle / 256 * 4093 + slice * (info.size / info.depth)) % info.size;
                const uint32_t bytes = std::min(info.size-offset,swizzle & 0x200 ? 8201u : 1u);
                for (uint32_t i = 0; i < bytes; ++i) ppc_mem[base+offset+i] ^= 0x5a;
                const auto band = gx2::level_rows(s,mip,slice,offset,bytes);
                const auto patch = gx2::read_level(s,mip,slice,width,height,depth,band);
                if (!patch.empty())
                    std::copy(patch.begin(),patch.end(),old.begin()+size_t(band.first)*width*(info.bpp/8));
                assert(old == gx2::read_level(s,mip,slice,width,height,depth));
            }
        }
    }
}

void check_cube_mips() {
    // Cubemaps and cube arrays use their exact slice count on mip 0 and round
    // depth up to the next power of two for mip levels > 0 (6 -> 8, 12 -> 16).
    struct CubeCase {
        uint32_t format, tile_mode, size, depth, mips, expected_mip0_size;
    };
    const CubeCase cases[] = {
        {0x33u, 4u, 256u, 12u, 6u, 0xC0000u}, // 256x256x12 BC3_UNORM cube array
        {0x1fu, 4u, 64u, 6u, 4u, 0x30000u},   // 64x64x6 RGBA16F cubemap
    };
    std::mt19937_64 rng(29);
    uint32_t address = 0x30000000u;
    for (const auto &c : cases) {
        auto s = make_surface({c.format, c.tile_mode, c.size, c.size, c.depth, 3u, c.mips, false}, address);
        const auto l0 = gx2::surface_level_info(s, 0);
        assert(l0.depth == c.depth);
        assert(l0.size == c.expected_mip0_size);
        const uint32_t pow2_depth = 1u << (32u - std::countl_zero(c.depth - 1u));
        for (uint32_t mip = 1; mip < c.mips; ++mip) {
            const auto li = gx2::surface_level_info(s, mip);
            assert(li.depth == pow2_depth);
        }
        std::vector<std::vector<uint8_t>> expected(size_t(c.mips) * c.depth);
        for (uint32_t mip = 0; mip < c.mips; ++mip) {
            for (uint32_t slice = 0; slice < c.depth; ++slice) {
                uint32_t w = 0, h = 0;
                auto buf = gx2::read_level(s, mip, slice, w, h, false);
                assert(!buf.empty());
                for (size_t i = 0; i < buf.size(); ++i)
                    buf[i] = uint8_t((mip * 37u + slice * 13u + i + (rng() & 0xFFu)) & 0xFFu);
                gx2::write_level(s, mip, slice, buf, false);
                expected[size_t(mip) * c.depth + slice] = std::move(buf);
            }
        }
        for (uint32_t mip = 0; mip < c.mips; ++mip) {
            for (uint32_t slice = 0; slice < c.depth; ++slice) {
                uint32_t w = 0, h = 0;
                assert(gx2::read_level(s, mip, slice, w, h, false) == expected[size_t(mip) * c.depth + slice]);
            }
        }
        const uint32_t total = ((s.mipmaps + uint32_t(s.mipmap_size)) - address + 0xFFFFu) & ~0xFFFFu;
        address += total;
    }
}

} // namespace

int main() {
    void *map = mmap(nullptr, size_t{1} << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (map == MAP_FAILED) return 1;
    ppc_mem = static_cast<uint8_t *>(map);
    check_dirty_rows();
    check_cube_mips();
    std::mt19937_64 rng(11);
    const Case cases[] = {
        {0x1a, 1, 1280, 720, 1, 1, 1, false},  {0x1a, 2, 1280, 720, 1, 1, 1, false},
        {0x1a, 4, 1280, 720, 1, 1, 1, false},  {0x1a, 4, 1280, 720, 1, 1, 1, true},
        {0x1a, 5, 1024, 1024, 1, 1, 3, false}, {0x1a, 6, 1024, 1024, 1, 1, 1, false},
        {0x01, 4, 2048, 1024, 1, 1, 2, false}, {0x05, 4, 1920, 1080, 1, 1, 1, false},
        {0x1f, 4, 1024, 512, 1, 1, 2, false},  {0x23, 2, 512, 512, 1, 1, 1, false},
        {0x31, 4, 2048, 2048, 1, 1, 3, false}, {0x33, 4, 1024, 1024, 1, 1, 1, false},
        {0x1a, 4, 1024, 512, 3, 5, 1, false},  {0x11, 4, 1280, 720, 1, 1, 1, true},
    };
    uint32_t address = 0x10000000;
    for (const auto &c : cases) {
        auto s = make_surface(c, address);
        const uint32_t total = ((s.mipmaps + uint32_t(s.mipmap_size)) - address + 0xFFFu) & ~0xFFFu;
        for (uint32_t n = 0; n < total; n += 8) {
            const uint64_t word = rng();
            std::memcpy(ppc_mem + address + n, &word, 8);
        }
        for (uint32_t level = 0; level < c.mips; ++level) {
            const uint32_t slices = c.dim == 5 ? c.depth : 1;
            for (uint32_t slice = 0; slice < slices; ++slice) {
                uint32_t width, height;
                const auto bytes = gx2::read_level(s, level, slice, width, height, c.depth_order);
                std::printf("%x %u %ux%u level %u slice %u: %016llx\n", c.format, c.tile_mode, c.width, c.height,
                            level, slice, (unsigned long long)digest(bytes));
                std::vector<uint8_t> written(bytes.size());
                for (auto &byte : written) byte = uint8_t(rng());
                gx2::write_level(s, level, slice, written, c.depth_order);
                assert(gx2::read_level(s, level, slice, width, height, c.depth_order) == written);
            }
        }
        address = (address + total + 0xFFFFu) & ~0xFFFFu;
    }
    std::fprintf(stderr, "surface_test: ok\n");
    munmap(map, size_t{1} << 32);
}
