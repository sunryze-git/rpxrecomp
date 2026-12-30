// Surface layout: how the console's GPU sizes and aligns each mip level of a surface.
#include "gx2.h"
#include "host_workers.h"
#include <algorithm>
#include <bit>
#include <cstring>
#include <type_traits>

namespace gx2 {
namespace {

enum TileMode : uint32_t {
    kLinearGeneral = 0,
    kLinearAligned = 1,
    kMicroThin = 2,
    kMicroThick = 3,
    kMacroThin1 = 4,
    kMacroThin2 = 5,
    kMacroThin4 = 6,
    kMacroThick = 7,
    kLinearSpecial = 16,
};

constexpr uint32_t kPipeInterleaveBytes = 256, kSplitSize = 2048;
constexpr uint32_t kMicroTile = 8, kMacroTileWidth = 32, kMacroTileHeight = 16;

uint32_t next_pow2(uint32_t value) { return std::bit_ceil(std::min(value, 1u << 31)); }

uint32_t align_up(uint32_t value, uint32_t alignment) { return (value + alignment - 1) / alignment * alignment; }

bool is_macro(uint32_t mode) { return mode >= kMacroThin1 && mode != kLinearSpecial; }
uint32_t thickness(uint32_t mode) {
    return mode == kMicroThick || mode == kMacroThick || mode == 11 || mode == 13 || mode == 15 ? 4 : 1;
}
uint32_t thin_mode(uint32_t mode) {
    if (mode == kMicroThick) return kMicroThin;
    if (mode == kMacroThick || mode == 11) return mode - 3;
    return thickness(mode) == 4 ? mode - 1 : mode;
}
bool expanded(uint32_t bpp) { return bpp == 24 || bpp == 48 || bpp == 96; }
uint32_t aspect_ratio(uint32_t mode) {
    if (mode == kMacroThin2 || mode == 9) return 2;
    if (mode == kMacroThin4 || mode == 10) return 4;
    return 1;
}

// Single-sample AddrLib bank swap width for two pipes, four banks and 2 KiB rows.
uint32_t bank_swap_width_for(uint32_t mode, uint32_t bpp, uint32_t span) {
    if (!(mode >= 8 && mode <= 11) && mode != 14 && mode != 15) return 0;
    uint32_t width = std::min(4096u, 8192u / aspect_ratio(mode) / thickness(mode)) / bpp;
    while (width >= 2 * span && width > 1) width >>= 1;
    return width;
}

uint32_t bank_swap_width(const LevelInfo &info) {
    return bank_swap_width_for(info.tile_mode, info.element_bpp, info.pitch);
}

struct Alignments {
    uint32_t base, pitch, height;
};

Alignments alignments(uint32_t mode, uint32_t bpp, uint32_t samples) {
    if (mode == kLinearGeneral) return {1, 1, 1};
    if (mode == kLinearAligned) return {kPipeInterleaveBytes, std::max(64u, 8 * kPipeInterleaveBytes / bpp), 1};
    uint32_t thick = thickness(mode);
    if (!is_macro(mode))
        return {kPipeInterleaveBytes, std::max(kMicroTile, kPipeInterleaveBytes / bpp / samples / thick), kMicroTile};

    uint32_t ratio = aspect_ratio(mode);
    uint32_t tile_width = kMacroTileWidth / ratio, tile_height = kMacroTileHeight * ratio;
    uint32_t pitch = std::max(tile_width, tile_width * (kPipeInterleaveBytes / bpp / (8 * thick * samples)));
    uint32_t base = pitch * tile_height * bpp * thick * samples / 8;
    uint32_t micro_bytes = thick * bpp * samples * 64 / 8;
    if (micro_bytes >= kSplitSize) base /= micro_bytes / kSplitSize;
    return {base, pitch, tile_height};
}

// The tile mode a mip level uses: small levels fall back from macro tiles to micro tiles.
uint32_t level_tile_mode(uint32_t mode, uint32_t bpp, uint32_t level, uint32_t width, uint32_t height, uint32_t depth) {
    if (mode == kLinearSpecial) return kLinearGeneral;
    if (level == 0) return mode;
    if (thickness(mode) > 1 && next_pow2(depth) < 4) mode = thin_mode(mode);
    if (!is_macro(mode)) return mode;
    uint32_t micro_bytes = (bpp * thickness(mode) * 64 + 7) / 8;
    uint32_t width_factor = micro_bytes < kPipeInterleaveBytes ? std::max(1u, kPipeInterleaveBytes / micro_bytes) : 1;
    uint32_t ratio = aspect_ratio(mode);
    if (next_pow2(width) < width_factor * (kMacroTileWidth / ratio) || next_pow2(height) < kMacroTileHeight * ratio)
        return thickness(mode) > 1 ? kMicroThick : kMicroThin;
    return mode;
}

struct Extent {
    uint32_t width, height;
};

// A level's size in elements: texels, RGB components or 4x4 compressed blocks.
Extent level_extent(const Surface &surface, uint32_t level) {
    uint32_t width = std::max<uint32_t>(surface.width >> level, 1);
    uint32_t height = std::max<uint32_t>(surface.height >> level, 1);
    if (expanded(format_bits(surface.format))) return {3 * width, height};
    if (!is_block_compressed(surface.format)) return {width, height};
    return {(width + 3) / 4, (height + 3) / 4};
}

LevelInfo level_info(const Surface &surface, uint32_t base_mode, uint32_t level, bool allocation) {
    uint32_t bpp = format_bits(surface.format);
    const bool triple = expanded(bpp);
    if (triple) bpp /= 3;
    // Always align pitch/height with the guest MSAA sample count so renderer layout checks match GX2.
    // The renderer uses single-sample storage, so only guest allocations scale byte size by samples.
    const uint32_t samples = 1u << std::min<uint32_t>(surface.aa, 3);
    if ((surface.use & 4) || surface.aa) base_mode = thin_mode(base_mode);
    // An explicit mode 7 descriptor still selects split tiles when sampled on hardware.
    if (allocation && is_macro(base_mode) && thickness(base_mode) > 1 && bpp == 128) base_mode = thin_mode(base_mode);
    auto [width, height] = level_extent(surface, level);
    bool cube = surface.dim == 3;
    bool volume = surface.dim == 2;
    uint32_t depth = cube ? std::max<uint32_t>(surface.depth, 6)
                          : std::max<uint32_t>(volume ? surface.depth >> level : surface.depth, 1);
    if (level > 0) {
        width = next_pow2(width);
        height = next_pow2(height);
        depth = next_pow2(depth);
    }

    uint32_t mode = level_tile_mode(base_mode, bpp, level, width, height, depth);
    Alignments align = alignments(mode, bpp, samples);
    if (const uint32_t swap = bank_swap_width_for(mode, bpp, width); swap > align.pitch) align.pitch = swap;
    LevelInfo info{};
    info.tile_mode = mode;
    info.bpp = bpp;
    info.element_bpp = bpp;
    info.pitch = triple && !level && mode == kLinearAligned ? 3 * align_up(next_pow2(width / 3), align.pitch)
                                                            : align_up(width, align.pitch);
    info.height = align_up(height, align.height);
    info.depth = align_up(depth, thickness(mode));
    const uint32_t size_samples = allocation ? samples : 1u;
    info.size = (uint32_t)(((uint64_t)info.pitch * info.height * info.depth * bpp * size_samples + 7) / 8);
    info.base_align = align.base;
    info.pitch_align = align.pitch;
    info.height_align = align.height;
    return info;
}

uint32_t level_address(const Surface &surface, uint32_t level) {
    return level == 0 ? (uint32_t)surface.image
                      : surface.mipmaps + (level == 1 ? 0 : (uint32_t)surface.mip_offsets[level - 1]);
}

// Macro tiles interleave pipes and banks over 2 KiB groups.
bool slice_in_window(uint32_t base, const LevelInfo &info, uint32_t slice) {
    const uint32_t bytes = info.bpp / 8;
    const auto group = slice_group(info.tile_mode, info.bpp, slice);
    uint64_t end = (uint64_t(group.first) + group.count) * info.pitch * info.height * bytes;
    if (is_macro(info.tile_mode)) {
        constexpr uint64_t mask = 8 * kPipeInterleaveBytes - 1;
        end = (end + mask) & ~mask;
    }
    return base + end <= uint64_t(1) << 32;
}

} // namespace

bool is_block_compressed(uint32_t format) { return (format & 0x3F) >= 0x31 && (format & 0x3F) <= 0x35; }

// Bits per pixel, or per 4x4 block for the block-compressed formats.
uint32_t format_bits(uint32_t format) {
    switch (format & 0x3F) {
    case 0x01:
    case 0x02:
    case 0x03: return 8;
    case 0x05:
    case 0x06:
    case 0x07:
    case 0x08:
    case 0x09:
    case 0x0A:
    case 0x0B:
    case 0x0C: return 16;
    case 0x2C: return 24;
    case 0x2D:
    case 0x2E: return 48;
    case 0x2F:
    case 0x30: return 96;
    case 0x1C:
    case 0x1D:
    case 0x1E:
    case 0x1F:
    case 0x20: return 64;
    case 0x22:
    case 0x23: return 128;
    case 0x31:
    case 0x34: return 64;
    case 0x32:
    case 0x33:
    case 0x35: return 128;
    default: return 32;
    }
}

LevelInfo surface_level_info(const Surface &surface, uint32_t level) {
    auto info = level_info(surface, surface.tile_mode, level, false);
    // Renderer format checks need the full texel width, even for component-addressed RGB.
    info.bpp = format_bits(surface.format);
    return info;
}

// A macro tiled micro tile above 2 KiB is split. The second half lies where the next four slices have their first
// half, so at 128 bits per element slices 2 and 3 share bytes with slices 4 and 5. A Wii U reads them this way.
SliceGroup slice_group(uint32_t tile_mode, uint32_t bpp, uint32_t slice) {
    const uint32_t thick = thickness(tile_mode), tile_bytes = thick * bpp * 64 / 8;
    const uint32_t splits = tile_mode == kMacroThick ? std::max(1u, tile_bytes / kSplitSize) : 1;
    const uint32_t count = thick / splits;
    return {(slice / thick + slice % thick / count) * count, count};
}

namespace {

// Position of a pixel inside its 8x8 micro tile. The bit interleaving depends on the element size.
uint32_t micro_tile_index(uint32_t x, uint32_t y, uint32_t bpp, bool depth_order) {
    uint32_t x0 = x & 1, x1 = (x >> 1) & 1, x2 = (x >> 2) & 1;
    uint32_t y0 = y & 1, y1 = (y >> 1) & 1, y2 = (y >> 2) & 1;
    // ADDR_DEPTH_SAMPLE_ORDER uses Morton order at every element width.
    if (depth_order) return x0 | y0 << 1 | x1 << 2 | y1 << 3 | x2 << 4 | y2 << 5;
    uint32_t bits[6];
    switch (bpp) {
    case 8: bits[0] = x0, bits[1] = x1, bits[2] = x2, bits[3] = y1, bits[4] = y0, bits[5] = y2; break;
    case 16: bits[0] = x0, bits[1] = x1, bits[2] = x2, bits[3] = y0, bits[4] = y1, bits[5] = y2; break;
    case 64: bits[0] = x0, bits[1] = y0, bits[2] = x1, bits[3] = x2, bits[4] = y1, bits[5] = y2; break;
    case 128: bits[0] = y0, bits[1] = x0, bits[2] = x1, bits[3] = x2, bits[4] = y1, bits[5] = y2; break;
    default: bits[0] = x0, bits[1] = x1, bits[2] = y0, bits[3] = x2, bits[4] = y1, bits[5] = y2; break;
    }
    return bits[0] | bits[1] << 1 | bits[2] << 2 | bits[3] << 3 | bits[4] << 4 | bits[5] << 5;
}

} // namespace

namespace {

// Visit spans of the first count elements in raster order, in rows first_row to end_row, passing the
// first element index, guest address and byte count for each contiguous copy.
template<uint32_t Bytes, typename Visit>
void for_each_element(const Surface &surface, uint32_t level, uint32_t slice, const LevelInfo &info, bool depth_order,
                      size_t count, uint32_t first_row, uint32_t end_row, Visit visit) {
    auto [width, height] = level_extent(surface, level);
    const uint32_t base = level_address(surface, level);
    const auto [group_first, group_slices] = slice_group(info.tile_mode, info.bpp, slice);
    const uint64_t slice_offset = group_first * (uint64_t)info.pitch * info.height * Bytes;
    // A thick micro tile holds its slices one after the other.
    const uint32_t micro_slice = slice % group_slices * 64 * Bytes;
    uint16_t micro[64];
    for (uint32_t i = 0; i < 64; i++) micro[i] = micro_tile_index(i & 7, i >> 3, info.bpp, depth_order) * Bytes;
    height = std::min(height, end_row);
    if (!is_macro(info.tile_mode)) {
        const uint64_t pitch_tiles = info.pitch / 8, micro_bytes = uint64_t(64 * Bytes) * group_slices;
        for (uint32_t y = first_row; y < height && y * (size_t)width < count; y++) {
            const size_t row_first = (size_t)y * width;
            const uint32_t row_width = (uint32_t)std::min<size_t>(width, count - row_first);
            const uint64_t y_tile = (uint64_t)(y >> 3) * pitch_tiles;
            const uint16_t *row_micro = micro + ((y & 7) << 3);
            uint32_t tile = base + (uint32_t)(slice_offset + micro_slice + micro_bytes * y_tile);
            for (uint32_t x_run = 0; x_run < row_width; x_run += 8, tile += (uint32_t)micro_bytes) {
                const uint32_t run_width = std::min<uint32_t>(8, row_width - x_run);
                for (uint32_t i = 0; i < run_width; i++) visit(row_first + x_run + i, tile + row_micro[i], Bytes);
            }
        }
        return;
    }
    constexpr uint32_t pipes = 2, banks = 4, group_bits = 8, pipe_bits = 1, bank_bits = 2;
    constexpr uint64_t group_mask = (1u << group_bits) - 1;
    const uint32_t pipe_swizzle = (surface.swizzle >> 8) & 1, bank_swizzle = (surface.swizzle >> 9) & 3;
    const uint32_t rotation = info.tile_mode >= 12 ? 1 : pipes * ((banks >> 1) - 1);
    const uint32_t swap_width = bank_swap_width(info);
    const uint32_t thick_slice = slice / thickness(info.tile_mode), split = group_first / group_slices - thick_slice;
    const uint32_t swizzle_xor =
        (pipe_swizzle + pipes * bank_swizzle + thick_slice * rotation) ^ pipes * split * ((banks >> 1) + 1);
    const uint32_t ratio = aspect_ratio(info.tile_mode);
    const uint32_t tile_width = kMacroTileWidth / ratio, tile_height = kMacroTileHeight * ratio;
    const uint32_t tile_width_shift = std::countr_zero(tile_width), tile_height_shift = std::countr_zero(tile_height);
    const uint64_t tile_bytes = (uint64_t)tile_width * tile_height * Bytes * group_slices;
    // Offsets within one pipe and bank. Slices and macro tiles are multiples of all eight.
    const uint64_t bank_slice_offset = (slice_offset >> (bank_bits + pipe_bits)) + micro_slice;
    const uint64_t bank_tile_bytes = tile_bytes >> (bank_bits + pipe_bits);
    const uint64_t pitch_tiles = info.pitch / tile_width;
    for (uint32_t y = first_row; y < height && y * (size_t)width < count; y++) {
        const size_t row_first = (size_t)y * width;
        const uint32_t row_width = (uint32_t)std::min<size_t>(width, count - row_first);
        const uint32_t y3 = y >> 3, y4 = y >> 4, y5 = y >> 5;
        const uint64_t row_total = (y >> tile_height_shift) * pitch_tiles * bank_tile_bytes + bank_slice_offset;
        const uint16_t *row_micro = micro + ((y & 7) << 3);
        // The pipe, bank and macro tile are the same for each run of 8 pixels.
        for (uint32_t x_run = 0; x_run < row_width; x_run += 8) {
            const uint32_t x3 = x_run >> 3, x4 = x_run >> 4;
            uint32_t pipe = (y3 ^ x3) & 1;
            uint32_t bank = ((y5 ^ x3) & 1) | (((y4 ^ x4) & 1) << 1);
            uint32_t bank_pipe = ((pipe + pipes * bank) ^ swizzle_xor) & 7u;
            pipe = bank_pipe & 1u;
            bank = bank_pipe >> 1;
            if (swap_width) {
                constexpr uint32_t swap[] = {0, 1, 3, 2};
                bank ^= swap[((x_run & ~(tile_width - 1)) / swap_width) & 3];
            }
            const uint64_t run_total = row_total + (x_run >> tile_width_shift) * bank_tile_bytes;
            const uint64_t run_bits = (uint64_t)bank << (pipe_bits + group_bits) | (uint64_t)pipe << group_bits;
            const uint32_t run_width = std::min<uint32_t>(8, row_width - x_run);
            // A 32-bit micro tile fits in one 256-byte pipe group. Color rows
            // contain two contiguous quartets, depth rows four contiguous pairs.
            if constexpr (Bytes == 4) {
                if (run_width == 8 && !(run_total & group_mask)) {
                    const uint32_t addr = base + uint32_t(run_bits | (run_total << (bank_bits + pipe_bits)));
                    const auto start = row_first + x_run;
                    if (depth_order) {
                        for (unsigned i = 0; i < 8; i += 2) visit(start + i, addr + row_micro[i], 8);
                    } else {
                        visit(start, addr + row_micro[0], 16);
                        visit(start + 4, addr + row_micro[4], 16);
                    }
                    continue;
                }
            }
            for (uint32_t i = 0; i < run_width; i++) {
                const uint64_t total = row_micro[i] + run_total;
                const uint64_t off = run_bits | (total & group_mask) | (total & ~group_mask) << (bank_bits + pipe_bits);
                visit(row_first + x_run + i, base + (uint32_t)off, Bytes);
            }
        }
    }
}

template<typename Run>
void with_element_bytes(uint32_t bytes, Run run) {
    switch (bytes) {
    case 1: run(std::integral_constant<uint32_t, 1>()); break;
    case 2: run(std::integral_constant<uint32_t, 2>()); break;
    case 4: run(std::integral_constant<uint32_t, 4>()); break;
    case 8: run(std::integral_constant<uint32_t, 8>()); break;
    case 16: run(std::integral_constant<uint32_t, 16>()); break;
    }
}

// Runs rows(first, end) over a level's rows, split across host workers when the level is large.
template<typename Rows>
void for_rows(uint32_t height, size_t row_bytes, Rows rows) {
    constexpr size_t kMinBytes = 256 << 10, kChunkBytes = 64 << 10;
    if (height < 16 || height * row_bytes < kMinBytes) return rows(0u, height);
    const size_t grain = std::max<size_t>(8, (kChunkBytes / row_bytes + 7) & ~size_t(7));
    host_workers::shared().parallel_for(height, grain,
                                        [&](size_t first, size_t end) { rows(uint32_t(first), uint32_t(end)); });
}

} // namespace

std::vector<uint8_t> read_level(const Surface &surface, uint32_t level, uint32_t slice, uint32_t &width,
                                uint32_t &height) {
    return read_level(surface, level, slice, width, height, false);
}

static LevelInfo read_layout(const Surface &surface, uint32_t level) {
    LevelInfo info = level_info(surface, surface.tile_mode, level, false);
    const uint32_t width = level_extent(surface, level).width;
    if (!level && info.tile_mode == kLinearAligned && surface.pitch >= width &&
        uint64_t(surface.pitch) * info.height * info.depth * (info.bpp / 8) <= surface.image_size)
        info.pitch = surface.pitch;
    return info;
}

LevelRows level_rows(const Surface &surface, uint32_t level, uint32_t slice, uint32_t offset, uint32_t size) {
    const auto info = read_layout(surface, level);
    const uint32_t bytes = info.bpp / 8;
    const auto group = slice_group(info.tile_mode, info.bpp, slice);
    const uint64_t stride = uint64_t(info.pitch) * bytes * group.count;
    const uint64_t start = uint64_t(group.first) * info.pitch * bytes * info.height;
    uint64_t first = offset, end = first + size;
    uint32_t rows = 1;
    if (is_macro(info.tile_mode)) {
        // for_each_element inserts pipe and bank at bits 8..10. Above them the
        // address follows the unswizzled macro tiles, even across slice boundaries.
        constexpr uint64_t mask = 8 * kPipeInterleaveBytes - 1;
        first &= ~mask;
        end = (end + mask) & ~mask;
        rows = kMacroTileHeight * aspect_ratio(info.tile_mode);
    } else if (info.tile_mode >= kMicroThin) {
        rows = kMicroTile;
    }
    end = std::min(end, start + stride * info.height);
    if (first >= end || end <= start) return {0, 0};
    const uint64_t band = stride * rows;
    return {uint32_t((std::max(first, start) - start) / band * rows), uint32_t(((end - start - 1) / band + 1) * rows)};
}

std::vector<uint8_t> read_level(const Surface &surface, uint32_t level, uint32_t slice, uint32_t &width,
                                uint32_t &height, bool depth_order, LevelRows rows) {
    std::vector<uint8_t> out;
    read_level_into(out, surface, level, slice, width, height, depth_order, rows);
    return out;
}

void read_level_into(std::vector<uint8_t> &out, const Surface &surface, uint32_t level, uint32_t slice, uint32_t &width,
                     uint32_t &height, bool depth_order, LevelRows rows) {
    if (!in_limits(surface) || level >= kMaxMipLevels) {
        out.clear();
        width = height = 0;
        return;
    }
    const LevelInfo info = read_layout(surface, level);
    const Extent extent = level_extent(surface, level);
    width = expanded(format_bits(surface.format)) ? extent.width / 3 : extent.width;
    const uint32_t end_row = std::min(extent.height, rows.end);
    height = end_row - std::min(rows.first, end_row);
    uint32_t bytes = info.bpp / 8;
    out.resize((size_t)extent.width * height * bytes);
    if (out.empty()) return;
    const uint32_t base = level_address(surface, level);
    if (!slice_in_window(base, info, slice)) {
        std::fill(out.begin(), out.end(), 0);
        return;
    }
    if (info.tile_mode == kLinearGeneral || info.tile_mode == kLinearAligned) {
        const uint64_t slice_offset = (uint64_t(slice) * info.height + rows.first) * info.pitch * bytes;
        const uint64_t row_stride = (uint64_t)info.pitch * bytes;
        const size_t row_bytes = (size_t)extent.width * bytes;
        const uint8_t *mem = MEM(0);
        for_rows(height, row_bytes, [&](uint32_t first, uint32_t end) {
            for (uint32_t y = first; y < end; y++)
                memcpy(out.data() + (size_t)y * row_bytes,
                       mem + (uint32_t)(base + slice_offset + (uint64_t)y * row_stride), row_bytes);
        });
        return;
    }
    const uint8_t *mem = MEM(0);
    with_element_bytes(bytes, [&](auto element_bytes) {
        constexpr uint32_t b = element_bytes();
        for_rows(height, (size_t)extent.width * b, [&](uint32_t first, uint32_t end) {
            for_each_element<b>(surface, level, slice, info, depth_order, size_t(end_row) * extent.width,
                                first + rows.first, end + rows.first, [&](size_t index, uint32_t addr, uint32_t size) {
                                    memcpy(out.data() + (index - size_t(rows.first) * extent.width) * b, mem + addr,
                                           size);
                                });
        });
    });
}

void write_level(const Surface &surface, uint32_t level, uint32_t slice, const std::vector<uint8_t> &data) {
    write_level(surface, level, slice, data, false);
}

void write_level(const Surface &surface, uint32_t level, uint32_t slice, const std::vector<uint8_t> &data,
                 bool depth_order) {
    if (!in_limits(surface) || level >= kMaxMipLevels) return;
    const LevelInfo info = read_layout(surface, level);
    auto [width, height] = level_extent(surface, level);
    const uint32_t bytes = info.bpp / 8;
    const uint32_t base = level_address(surface, level);
    if (!slice_in_window(base, info, slice)) return;
    if (info.tile_mode == kLinearGeneral || info.tile_mode == kLinearAligned) {
        const uint64_t slice_offset = (uint64_t)slice * info.pitch * info.height * bytes;
        const uint64_t row_stride = (uint64_t)info.pitch * bytes;
        const size_t row_bytes = (size_t)width * bytes;
        uint8_t *mem = MEM(0);
        for (uint32_t y = 0; y < height; y++) {
            const size_t src_off = (size_t)y * row_bytes;
            if (src_off + row_bytes <= data.size()) {
                memcpy(mem + (uint32_t)(base + slice_offset + (uint64_t)y * row_stride), data.data() + src_off,
                       row_bytes);
            } else if (src_off < data.size()) {
                const size_t avail = ((data.size() - src_off) / bytes) * bytes;
                if (avail)
                    memcpy(mem + (uint32_t)(base + slice_offset + (uint64_t)y * row_stride), data.data() + src_off,
                           avail);
            }
        }
        return;
    }
    uint8_t *mem = MEM(0);
    with_element_bytes(bytes, [&](auto element_bytes) {
        constexpr uint32_t b = element_bytes();
        for_rows(height, (size_t)width * b, [&](uint32_t first, uint32_t end) {
            for_each_element<b>(
                surface, level, slice, info, depth_order, data.size() / b, first, end,
                [&](size_t index, uint32_t addr, uint32_t size) { memcpy(mem + addr, data.data() + index * b, size); });
        });
    });
}

void calc_surface(Surface &surface) {
    uint32_t longest = std::max<uint32_t>(surface.width, surface.height);
    if (surface.dim == 2) longest = std::max<uint32_t>(longest, surface.depth);
    const uint32_t levels = std::bit_width(std::max(1u, longest));
    surface.mip_levels = std::clamp<uint32_t>(surface.mip_levels, 1, std::min(kMaxMipLevels, levels));
    if (surface.tile_mode == 0 || surface.tile_mode == 0x20) {
        uint32_t mode = surface.dim == 2 && !(surface.use & 2) ? kMacroThick : kMacroThin1;
        if (!surface.dim && !(surface.use & 4) && !surface.aa) mode = kLinearAligned;
        const auto info = level_info(surface, mode, 0, true);
        mode = info.tile_mode;
        // Only the alternate default compares BC dimensions in blocks.
        const uint32_t scale = surface.tile_mode == 0x20 && is_block_compressed(surface.format) ? 4 : 1;
        if (is_macro(mode) && surface.width < scale * info.pitch_align && surface.height < scale * info.height_align)
            mode = mode == kMacroThick ? kMicroThick : kMicroThin;
        surface.tile_mode = mode;
    }

    LevelInfo base = level_info(surface, surface.tile_mode, 0, true);
    surface.image_size = base.size;
    surface.alignment = base.base_align;
    surface.pitch = base.pitch;

    uint32_t first_micro = is_macro(base.tile_mode) ? 13 : 0;
    uint32_t previous_mode = base.tile_mode;
    uint32_t offset = 0, previous_size = base.size;
    for (uint32_t level = 1; level < surface.mip_levels && level < 14; level++) {
        LevelInfo info = level_info(surface, surface.tile_mode, level, true);
        offset = level == 1 ? 0 : align_up(offset + previous_size, info.base_align);
        if (is_macro(previous_mode) && !is_macro(info.tile_mode)) {
            first_micro = level;
            // WORD3's pipe/bank bits become a byte offset in the microtiled tail.
            if (level > 1) offset += surface.swizzle & 0xFFFF;
        }
        // The first entry is where the mip chain starts when it follows the base image.
        surface.mip_offsets[level - 1] = level == 1 ? align_up(base.size, info.base_align) : offset;
        previous_size = info.size;
        previous_mode = info.tile_mode;
    }
    surface.swizzle = (surface.swizzle & ~0xFF0000u) | (first_micro << 16);
    surface.mipmap_size = surface.mip_levels > 1 ? offset + previous_size : 0;
    if (surface.format == 0x81) {
        // NV12 stores a half-size interleaved UV plane after Y.
        surface.mip_offsets[0] = base.size;
        surface.image_size = base.size + base.size / 2;
    }
}

} // namespace gx2
