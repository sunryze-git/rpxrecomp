// gx2::read_level and write_level over tiled and linear surfaces large enough to split across host
// workers. Prints a digest of every level read; check-surface compares the digests with and without
// workers. Writing a level and reading it back must give the same bytes.
#include "console_tiling.h"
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

void check_expanded_formats() {
    struct Sample {
        uint32_t format, mode, x, bytes, offsets[3];
    };
    for (auto c : {Sample{0x2c, 2, 3, 1, {65, 66, 67}}, Sample{0x2d, 4, 3, 2, {770, 772, 774}},
                   Sample{0x2e, 4, 3, 2, {770, 772, 774}}, Sample{0x2f, 4, 2, 4, {40, 44, 768}},
                   Sample{0x30, 4, 2, 4, {40, 44, 768}}}) {
        auto s = make_surface({c.format, c.mode, 50, 40, 1, 1, 2, false}, 0x100000);
        s.swizzle = 0;
        auto linear = make_surface({c.format, 16, 50, 40, 1, 1, 2, false}, 0x200000);
        for (uint32_t level : {0u, 1u}) {
            uint32_t w, h;
            std::vector<uint8_t> src((50 >> level) * (40 >> level) * 3 * c.bytes);
            for (size_t i = 0; i < src.size(); ++i) src[i] = uint8_t(i * 37 + 1);
            gx2::write_level(linear, level, 0, src);
            gx2::write_level(s, level, 0, gx2::read_level(linear, level, 0, w, h));
            if (!level) {
                for (unsigned i = 0; i < 3; ++i)
                    assert(
                        !std::memcmp(ppc_mem + s.image + c.offsets[i], src.data() + (3 * c.x + i) * c.bytes, c.bytes));
            }
            assert(gx2::read_level(s, level, 0, w, h) == src);
            assert(w == (50u >> level) && h == (40u >> level));
        }
    }
}

void check_bank_rotation() {
    // Single-sample AddrLib offsets at (173, 45, 5), swizzle 0x300, pitch 256.
    constexpr uint32_t offsets[] = {372660, 382900, 371636, 437172, 370868, 437428, 371380, 436916};
    for (uint32_t mode = 8; mode <= 15; ++mode) {
        auto s = make_surface({0x1a, mode, 256, 64, 8, 2, 1, false}, 0x100000);
        std::memset(ppc_mem + s.image, 0, s.image_size);
        ppc_mem[s.image + offsets[mode - 8]] = 0x5a;
        uint32_t w, h;
        auto data = gx2::read_level(s, 0, 5, w, h);
        assert(data[(45 * 256 + 173) * 4] == 0x5a);
    }
}

void check_layout() {
    auto s = make_surface({0x30, 4, 100, 50, 1, 1, 1, false}, 0);
    assert(s.pitch == 320 && s.image_size == 81920 && s.alignment == 2048);
    s.tile_mode = 1;
    gx2::calc_surface(s);
    assert(s.pitch == 384);
    s = make_surface({0x2c, 1, 2, 1, 1, 1, 1, false}, 0);
    assert(s.image_size == 768);
    s = make_surface({0x1a, 0, 256, 1, 1, 0, 0, false}, 0);
    assert(s.tile_mode == 1 && s.image_size == 1024 && s.alignment == 256 && s.mip_levels == 1);
    s = make_surface({0x1a, 0, 16, 16, 1, 1, 9, false}, 0);
    assert(s.mip_levels == 5);
    s = make_surface({0x31, 0, 32, 32, 1, 1, 1, false}, 0);
    assert(s.tile_mode == 4 && s.image_size == 4096);
    s.tile_mode = 0x20;
    gx2::calc_surface(s);
    assert(s.tile_mode == 2 && s.image_size == 512);
    for (uint32_t format : {0x22u, 0x32u, 0x33u, 0x35u}) {
        s = make_surface({format, 0, 64, 64, 8, 2, 1, false}, 0);
        assert(s.tile_mode == 4 && s.alignment == 8192);
    }
    s = make_surface({0x22, 7, 64, 64, 6, 5, 1, false}, 0);
    assert(s.tile_mode == 7 && s.image_size == 393216 && s.alignment == 8192);
    for (uint32_t mode : {3u, 7u}) {
        s = make_surface({0x1a, mode, 64, 64, 6, 5, 1, false}, 0);
        s.use = 4;
        gx2::calc_surface(s);
        assert(s.tile_mode == mode && s.image_size == 98304);
        assert(gx2::surface_level_info(s, 0).tile_mode == (mode == 3 ? 2u : 4u));
    }
    s.dim = 2;
    s.tile_mode = 0;
    s.use = 2;
    gx2::calc_surface(s);
    assert(s.tile_mode == 4 && s.alignment == 2048);
    s = make_surface({0x1a, 4, 1280, 720, 1, 6, 1, false}, 0);
    s.aa = 2;
    gx2::calc_surface(s);
    assert(s.image_size == 14745600 && s.alignment == 8192);
    s = make_surface({0x81, 1, 1280, 720, 1, 1, 1, false}, 0);
    assert(s.image_size == 1382400 && s.mip_offsets[0] == 921600);
    // MSAA pitch alignment matches between guest allocation and single-sample renderer lookup.
    for (uint32_t fmt : {0x07u, 0x05u}) {
        s = make_surface({fmt, 4, 854, 480, 1, 1, 1, false}, 0);
        s.aa = 1;
        gx2::calc_surface(s);
        const auto info = gx2::surface_level_info(s, 0);
        assert(s.pitch == 864 && info.pitch == 864);
    }
    // 24/48/96 bpp level info reports texel bpp for format checks and component element_bpp for byte sizes.
    s = make_surface({0x2c, 16, 100, 50, 1, 1, 1, false}, 0);
    {
        const auto info = gx2::surface_level_info(s, 0);
        assert(info.bpp == 24 && info.element_bpp == 8 && info.pitch == 300 && info.size == 15000);
    }
    // Bank-swapped modes pad pitch to at least swap width; 128-bit thick modes 11, 13, 15 lower to thin.
    s = make_surface({0x1a, 9, 193, 64, 1, 1, 1, false}, 0);
    assert(s.pitch == 256);
    for (uint32_t mode : {11u, 13u, 15u}) {
        s = make_surface({0x33, mode, 512, 512, 1, 2, 1, false}, 0);
        assert(s.image_size == 262144);
    }
}

void check_dirty_rows() {
    for (uint32_t mode : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 16u})
        for (uint32_t format : {0x01u, 0x1au, 0x31u, 0x33u, 0x05u, 0x11u})
            for (uint32_t swizzle = 0; swizzle < 0x800; swizzle += 0x100) {
                const bool depth = format == 5 || format == 0x11;
                const bool volume = swizzle & 0x100;
                auto s = make_surface({format, mode ? mode : 16, 131, 97, 8, volume ? 2u : 5u, 3, depth}, 0x100000);
                s.swizzle = swizzle;
                gx2::calc_surface(s);
                s.tile_mode = mode;
                s.mipmaps = 0x200000;
                for (uint32_t mip = 0; mip < s.mip_levels; ++mip) {
                    const auto info = gx2::surface_level_info(s, mip);
                    const uint32_t base =
                        !mip ? uint32_t(s.image) : s.mipmaps + (mip == 1 ? 0u : uint32_t(s.mip_offsets[mip - 1]));
                    const uint32_t slices = volume ? 8 >> mip : 8;
                    for (uint32_t slice = 0; slice < slices; ++slice) {
                        uint32_t width, height;
                        auto old = gx2::read_level(s, mip, slice, width, height, depth);
                        const uint32_t offset = (swizzle / 256 * 4093 + slice * (info.size / info.depth)) % info.size;
                        const uint32_t bytes = std::min(info.size - offset, swizzle & 0x200 ? 8201u : 1u);
                        for (uint32_t i = 0; i < bytes; ++i) ppc_mem[base + offset + i] ^= 0x5a;
                        const auto band = gx2::level_rows(s, mip, slice, offset, bytes);
                        const auto patch = gx2::read_level(s, mip, slice, width, height, depth, band);
                        if (!patch.empty())
                            std::copy(patch.begin(), patch.end(),
                                      old.begin() + size_t(band.first) * width * (info.bpp / 8));
                        assert(old == gx2::read_level(s, mip, slice, width, height, depth));
                    }
                }
            }
}

void check_console_tiling() {
    bool ok = true;
    for (const auto &c : kConsoleTiling) {
        const auto s = console_volume(c, ppc_mem, 0x100000);
        std::vector<uint8_t> texels;
        for (uint32_t slice = 0; slice < c.depth >> c.level; ++slice) {
            uint32_t width, height;
            const auto rows = gx2::read_level(s, c.level, slice, width, height);
            texels.insert(texels.end(), rows.begin(), rows.end());
        }
        if (fnv1a(texels) == c.digest) continue;
        std::fprintf(stderr,
                     "surface_test: format %#x mode %u shift %u swizzle %#x level %u differs from the console\n",
                     c.format, c.tile_mode, c.shift, c.swizzle, c.level);
        ok = false;
    }
    assert(ok);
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

// A guest's descriptor can name any size, level and address.
void check_limits() {
    uint32_t width, height;
    auto largest = make_surface({0x1a, 4, 64, 64, 1, 1, 1, false}, 0x100000);
    largest.width = largest.height = 8192;
    largest.depth = 2048;
    largest.pitch = 16384;
    largest.mip_levels = 14;
    assert(gx2::in_limits(largest));
    for (auto field : {&gx2::Surface::width, &gx2::Surface::height, &gx2::Surface::depth, &gx2::Surface::pitch,
                       &gx2::Surface::mip_levels}) {
        auto past = largest;
        past.*field = uint32_t(past.*field) + 1;
        assert(!gx2::in_limits(past));
    }
    // width * height * 16 bytes wraps to 32.
    for (uint32_t mode : {2u, 16u}) {
        auto s = make_surface({0x22, mode, 16, 16, 1, 1, 1, false}, 0x100000);
        s.width = 0x6CC31C19;
        s.height = 0x25A90052;
        assert(gx2::read_level(s, 0, 0, width, height).empty() && !width && !height);
        gx2::write_level(s, 0, 0, std::vector<uint8_t>(32, 1));
        assert(!ppc_mem[0x100000]);
    }
    // A level past the mip offsets.
    auto small = make_surface({0x1a, 4, 64, 64, 1, 1, 1, false}, 0x100000);
    assert(gx2::read_level(small, 14, 0, width, height).empty());
    // A level that runs past the end of guest memory is left alone and reads as zeros.
    const std::vector<uint8_t> data(64 * 64 * 4, 1);
    for (uint32_t mode : {1u, 2u, 4u}) {
        auto s = make_surface({0x1a, mode, 64, 64, 1, 1, 1, false}, 0);
        s.image = 0u - uint32_t(s.image_size) / 2 - 2;
        gx2::write_level(s, 0, 0, data);
        assert(gx2::read_level(s, 0, 0, width, height) == std::vector<uint8_t>(data.size()));
        assert(!ppc_mem[0] && !ppc_mem[uint32_t(s.image)]);
        // One that ends at the last byte is whole.
        s.image = 0u - uint32_t(s.image_size);
        gx2::write_level(s, 0, 0, data);
        assert(gx2::read_level(s, 0, 0, width, height) == data);
        std::memset(ppc_mem + uint32_t(s.image), 0, s.image_size);
    }
    // A three-component row ending inside a tile still fits at the end of the window.
    for (uint32_t past = 0; past < 192; past++) {
        auto s = make_surface({0x2c, 2, 20, 8, 1, 1, 1, false}, 0);
        s.image = 0u - uint32_t(s.image_size) - past;
        gx2::write_level(s, 0, 0, data);
        gx2::read_level(s, 0, 0, width, height);
    }
    std::memset(ppc_mem + 0xFFFFF000u, 0, 0x1000);
}

} // namespace

int main() {
    // The guard past the window turns a host access beyond guest memory into a crash.
    constexpr size_t window = size_t{1} << 32, guard = 1 << 20;
    void *map = mmap(nullptr, window + guard, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (map == MAP_FAILED || mprotect(map, window, PROT_READ | PROT_WRITE)) return 1;
    ppc_mem = static_cast<uint8_t *>(map);
    check_limits();
    check_expanded_formats();
    check_layout();
    check_bank_rotation();
    check_console_tiling();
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
        {0x1a, 3, 512, 512, 8, 5, 2, false},   {0x1a, 7, 512, 512, 8, 5, 2, true},
        {0x31, 7, 1024, 1024, 8, 5, 2, false}, {0x23, 7, 256, 256, 4, 5, 1, false},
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
                std::printf("%x %u %ux%u level %u slice %u: %016llx\n", c.format, c.tile_mode, c.width, c.height, level,
                            slice, (unsigned long long)fnv1a(bytes));
                std::vector<uint8_t> written(bytes.size());
                for (auto &byte : written) byte = uint8_t(rng());
                gx2::write_level(s, level, slice, written, c.depth_order);
                assert(gx2::read_level(s, level, slice, width, height, c.depth_order) == written);
            }
        }
        address = (address + total + 0xFFFFu) & ~0xFFFFu;
    }
    std::fprintf(stderr, "surface_test: ok\n");
    munmap(map, window + guard);
}
