// gx2::read_level and write_level over tiled and linear surfaces large enough to split across host
// workers. Prints a digest of every level read; check-surface compares the digests with and without
// workers. Writing a level and reading it back must give the same bytes.
#include "gx2.h"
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

} // namespace

int main() {
    void *map = mmap(nullptr, size_t{1} << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (map == MAP_FAILED) return 1;
    ppc_mem = static_cast<uint8_t *>(map);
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
