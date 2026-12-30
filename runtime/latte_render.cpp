// Translate the register file at the draw boundary into GX2 renderer state.
#include "latte_render.h"
#include "avm.h"
#include "gx2.h"
#include "gx2_fetch.h"
#include "gx2_flat_map.h"
#include "gx2_vk_debug.h"
#include "kernel.h"
#include "latte_cp.h"
#include "latte_stats.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <optional>
#include <set>
#include <utility>

namespace latte {
namespace {

struct Surfaces {
    struct Descriptor {
        std::array<uint32_t, 7> words{};
        gx2::Texture texture{};
    };
    // Two ways per set; a miss replaces the ways in turn.
    Descriptor tex_cache[512][2];
    uint8_t tex_cache_rr{};
    gx2::FlatMap<uint32_t, gx2::Surface> targets;
    gx2::FlatSet<uint32_t> multisample_depth;
    std::set<std::pair<std::string, uint32_t>> unsupported;
    uint64_t flips[2]{};
    uint64_t examined_flips[2]{};
    bool rendered = false;
    uint64_t last_batch_id = 0;
    uint64_t last_submission = 0;
    uint64_t last_cp_id = 0;
    bool logged_depth_clear = false;
    gx2::State draw_state{};
    gx2::ShaderRegisters draw_shaders{};
    std::vector<gx2::Stream> direct_streams;
    gx2::Geometry gs_storage{};
    gx2::StreamOut stream{};
    uint64_t generation = 0, fetch_batch = 0, border_gen[2]{};
    std::vector<uint8_t> fetch_bytes;
    uint32_t last_primitive = 0, index_offset = 0;
    uint8_t active_slots = 0;
    bool cb_blend_bypass[8]{};
    uint32_t cb_address[8]{};
    bool gs_mode = false, stream_enabled = false;
    struct ProgMemo {
        uint32_t address = 0, qwords = 0, result = 0;
    };
    ProgMemo last_prog[3]{};
    uint32_t cached_target_mask = 0;
    uint32_t cached_exports = 0;
    uint32_t cached_aa = ~0u;
    bool cached_cb_active = false;
    bool cached_degamma = false;
    uint32_t cached_cb_width = 0, cached_cb_height = 0;
    uint32_t cached_db_width = 0, cached_db_height = 0;
    bool depth_overridden = false;
    bool last_has_fetch = false;
    bool direct_fetch = false;
    uint16_t active_attrib_mask = 0;
    std::array<std::array<uint32_t, 7>, 16> state_tex_words[2]{};
    bool state_tex_valid[2][16]{};
    // A committed MEM2 range found by effective_address. Mappings only grow, so it stays valid.
    uint64_t mem2_lo{UINT64_MAX}, mem2_hi{};
};
ProcessLocal<Surfaces> surfaces;
bool saved_bucket{};
const bool g_latte_log = std::getenv("RECOMP_LATTE_LOG") != nullptr;

inline bool same_7_words(const uint32_t *a, const uint32_t *b) noexcept {
    uint64_t a0, a1, a2, b0, b1, b2;
    std::memcpy(&a0, a, 8);
    std::memcpy(&b0, b, 8);
    if (a0 != b0) return false;
    std::memcpy(&a1, a + 2, 8);
    std::memcpy(&b1, b + 2, 8);
    if (a1 != b1) return false;
    std::memcpy(&a2, a + 4, 8);
    std::memcpy(&b2, b + 4, 8);
    return a2 == b2 && a[6] == b[6];
}

void unsupported(const char *name, uint32_t value) {
    count_feature(name, value);
    if (surfaces->unsupported.emplace(name, value).second) log_line("Latte unsupported %s=%X", name, value);
}

// The hash behind texture_cache_slot, keeping one more bit of it.
inline uint32_t texture_cache_set(const uint32_t *words) noexcept {
    uint32_t hash = (words[0] * 0x9E3779B1u) ^ (words[1] * 0x85EBCA6Bu) ^ (words[2] * 0xC2B2AE35u) ^ words[3] ^
                    (words[4] * 0x27D4EB2Fu) ^ (words[5] * 0x165667B1u) ^ (words[6] * 0xD3A2646Du);
    hash ^= hash >> 16;
    hash *= 0x85EBCA6Bu;
    return (hash ^ (hash >> 13)) & 511u;
}

inline uint32_t effective_address_sf(Surfaces &sf, uint32_t address, uint32_t size) {
    // Nearly every address is in MEM2. A range committed there stays committed, so it needs no lookup.
    if (address >= sf.mem2_lo && uint64_t(address) + size <= sf.mem2_hi) return address;
    // MEM1 is visible to Latte at zero and to Espresso at 0xF4000000.
    if (uint64_t(address) + size <= 0x02000000 && mapped_memory(0xF4000000 + address, size))
        return 0xF4000000 + address;
    if (!address || !mapped_memory(address, size)) return 0;
    if (address >= 0x02000000) {
        const auto range = mapped_largest_range();
        if (range.begin >= 0x02000000 && address >= range.begin && uint64_t(address) + size <= range.end) {
            sf.mem2_lo = range.begin;
            sf.mem2_hi = range.end;
        }
    }
    return address;
}

uint32_t effective_address(uint32_t address, uint32_t size) { return effective_address_sf(*surfaces, address, size); }

bool surface(gx2::Surface &s, uint32_t addr, uint32_t width, uint32_t height, uint32_t pitch, uint32_t mode,
             uint32_t format, uint32_t dim = 1, uint32_t depth = 1, uint32_t aa = 0) {
    if (!addr || !width || !height || width > 8192 || height > 8192 || mode > 7 || !depth || depth > 2048) return false;
    s.dim = dim;
    s.width = width;
    s.height = height;
    s.depth = depth;
    s.mip_levels = 1;
    s.format = format;
    s.aa = aa;
    s.tile_mode = mode ? mode : 16; // The descriptor's zero is explicit linear layout.
    s.swizzle = mode >= 4 ? addr & 0x700 : 0;
    auto info = gx2::surface_level_info(s, 0);
    const uint32_t min_pitch = info.element_bpp < info.bpp ? 3 * width : width;
    if (mode == 1 && !gx2::is_block_compressed(format)) {
        // A linear descriptor supplies its row pitch even when GX2CalcSurface would choose another.
        if (pitch < min_pitch) return false;
        info.pitch = pitch;
    } else if (pitch != ((info.pitch + 7) & ~7u)) return false;
    uint64_t bytes = uint64_t(info.pitch) * info.height * info.depth * (info.element_bpp / 8);
    if (!bytes || bytes > UINT32_MAX) return false;
    info.size = uint32_t(bytes);
    s.image = effective_address(addr ^ uint32_t(s.swizzle), info.size);
    if (!s.image) return false;
    s.pitch = info.pitch;
    s.image_size = info.size;
    return true;
}

inline uint32_t program_sf(Surfaces &sf, unsigned slot, uint32_t address, uint32_t qwords, uint32_t &size) {
    if (!address || !qwords || qwords > 0x10000) return 0;
    size = qwords * 8;
    auto &memo = sf.last_prog[slot];
    if (memo.result && memo.address == address && memo.qwords == qwords) return memo.result;
    const uint32_t res = effective_address_sf(sf, address, size);
    if (res && (address >= 0x02000000u || res != address)) memo = {address, qwords, res};
    return res;
}

uint32_t program(uint32_t address, uint32_t qwords, uint32_t &size) {
    if (!address || !qwords || qwords > 0x10000) return 0;
    size = qwords * 8;
    return effective_address(address, size);
}

bool texture(const Processor &cp, uint32_t base, gx2::Texture &t) {
    uint32_t w0 = cp.reg(base), w1 = cp.reg(base + 4);
    uint32_t w4 = cp.reg(base + 16);
    uint32_t w5 = cp.reg(base + 20), format = w1 >> 26, dim = w0 & 7;
    uint32_t first_slice = (w5 >> 4) & 0x1FFF, last_slice = (w5 >> 17) & 0x1FFF;
    bool multisample = dim == 6 || dim == 7;
    if (multisample) {
        uint32_t image = cp.reg(base + 8) << 8;
        if ((w5 & 15) > 3 ||
            (!surfaces->targets.contains(image) && !(format == 0x0E && surfaces->multisample_depth.contains(image))))
            return false;
    }
    const uint32_t base_level = w4 >> 28;
    if ((dim != 1 && dim != 2 && dim != 3 && dim != 5 && !multisample) || (multisample && base_level) ||
        (first_slice && dim != 5 && dim != 7))
        return false;
    const uint32_t count = ((w1 >> 13) & 0x1FFF) + 1;
    uint32_t depth = dim == 3 ? 6 * count : (dim == 2 || dim == 5 || dim == 7) ? count : 1;
    if (last_slice < first_slice || last_slice >= depth) return false;
    if (dim == 3 && depth > 6 && (last_slice + 1) % 6) return false;
    switch (format) {
    case 1:
    case 5:
    case 6:
    case 7:
    case 8:
    case 0x0E:
    case 0x0F:
    case 0x10:
    case 0x11:
    case 0x12:
    case 0x16:
    case 0x19:
    case 0x1A:
    case 0x1B:
    case 0x1C:
    case 0x1E:
    case 0x1F:
    case 0x20:
    case 0x23:
    case 0x31:
    case 0x32:
    case 0x33:
    case 0x34:
    case 0x35: break;
    case 0x2C:
    case 0x2D:
    case 0x2E:
    case 0x30:
        // AddrLib tiles three-component images as expanded single components.
        if (((w0 >> 3) & 15) != 0) return false;
        [[fallthrough]];
    case 2:
    case 3:
    case 9:
    case 10:
    case 11:
    case 12:
    case 0x13:
        if (w4 & 0x3FF) return false;
        break;
    default: return false;
    }
    if ((format == 0x11 || format == 0x1B || format == 0x1C) && (w4 & 0xBFF) == 0x100) format |= 0x100;
    if (format == 0x19 && (w4 & 0xBFF) == 0x100) format = 0x119;
    if (format == 0x19 && (w4 & 0xBFF) == 0x055) format = 0x219;
    if (format == 0x19 && (w4 & 0xBFF) == 0x155) format = 0x319;
    if (w4 & (1 << 11)) format |= 0x400;
    unsigned channels = format == 1 || format == 5 || format == 0x34      ? 1
                        : format == 7 || format == 0x0F || format == 0x35 ? 2
                        : format == 0x1A || format == 0x1F                ? 4
                                                                          : 0;
    if (channels && (w4 & 3) == 1) {
        unsigned mask = (1u << (2 * channels)) - 1;
        if ((w4 & mask) != (0x55u & mask) && format != 0x35) return false;
        format |= 0x200;
    }
    uint32_t width = (w0 >> 19) + 1, height = (w1 & 0x1FFF) + 1;
    uint32_t pitch = (((w0 >> 8) & 0x7FF) + 1) * 8;
    if (gx2::is_block_compressed(format)) pitch = ((pitch / 4 + 7) & ~7u);
    if (!surface(t.surface, cp.reg(base + 8) << 8, width, height, pitch, (w0 >> 3) & 15, format, dim, depth,
                 multisample ? (w5 & 15) : 0u))
        return false;
    // TILE_TYPE: the texels are in depth buffer element order.
    t.surface.use = w0 & (1u << 7) ? 5 : 1;
    t.view_first_slice = first_slice;
    t.view_num_slices = last_slice - first_slice + 1;
    t.view_num_mips = 1;
    uint32_t mip = cp.reg(base + 12) << 8;
    if (!multisample && (w5 & 15) && mip && mip != (cp.reg(base + 8) << 8)) {
        t.surface.mip_levels = std::min<unsigned>((w5 & 15) + 1, std::bit_width(std::max(width, height)));
        auto layout = t.surface;
        gx2::calc_surface(layout);
        t.surface.swizzle = layout.swizzle;
        t.surface.mipmap_size = layout.mipmap_size;
        std::copy_n(layout.mip_offsets, std::size(layout.mip_offsets), t.surface.mip_offsets);
        // GX2 encodes the same bank/pipe swizzle in WORD2 and WORD3 only while mip 1 is macrotiled.
        if (((layout.swizzle >> 16) & 255) > 1) mip &= ~0x700u;
        t.surface.mipmaps = effective_address(mip, t.surface.mipmap_size);
        if (!t.surface.mipmaps) return false;
        t.view_num_mips = t.surface.mip_levels;
    }
    if (base_level) {
        // A base level past the last one samples the last level.
        t.view_first_mip = std::min<uint32_t>(base_level, t.surface.mip_levels - 1);
        t.view_num_mips = t.surface.mip_levels - t.view_first_mip;
    }
    uint32_t swizzle = 0;
    for (unsigned c = 0; c < 4; ++c) swizzle = (swizzle << 8) | ((w4 >> (16 + 3 * c)) & 7);
    t.component_map = swizzle;
    return true;
}

void resolve_surface_saves(Processor &cp, const gx2::Surface &surface) {
    const auto saves = cp.stream_save_range();
    if (saves.overlaps(surface.image, surface.image_size)) cp.resolve_stream_save(surface.image, surface.image_size);
    if (saves.overlaps(surface.mipmaps, surface.mipmap_size))
        cp.resolve_stream_save(surface.mipmaps, surface.mipmap_size);
}

void resolve_box(Processor &cp) {
    // SPECIAL_RESOLVE_BOX reads CB0 and writes CB1 even with only target mask 0 set.
    auto src = cp.color_target(0), dst = cp.color_target(1);
    auto found = surfaces->targets.find(src.address);
    if (found == surfaces->targets.end() || src.format != dst.format || src.number_type != dst.number_type ||
        src.component_swap != dst.component_swap || src.write_mask != 15 || cp.read(0x28080) || cp.read(0x28084) ||
        cp.last_draw.primitive != 0x11 || cp.last_draw.fetch || cp.last_draw.indexed() || cp.last_draw.count != 4)
        return unsupported("box resolve attachments", dst.format);
    gx2::Surface source = found->second, dest{};
    if (!surface(dest, dst.address, dst.pitch, dst.height, dst.pitch, dst.array_mode, source.format))
        return unsupported("box resolve layout", dst.format);
    auto corner = [&](unsigned n, unsigned axis) { return std::bit_cast<float>(cp.read(0x31000 + n * 16 + axis * 4)); };
    float w = corner(1, 0), h = corner(2, 1);
    uint32_t tl = cp.read(0x28240), br = cp.read(0x28244);
    if (!(w > 0 && w <= std::min(src.pitch, dst.pitch) && h > 0 && h <= std::min(src.height, dst.height)) ||
        w != std::trunc(w) || h != std::trunc(h) || (tl & 0x3FFF3FFF) || (br & 0x3FFF) < w ||
        ((br >> 16) & 0x3FFF) < h || corner(0, 0) || corner(0, 1) || corner(1, 1) || corner(2, 0) != w ||
        corner(3, 0) || corner(3, 1) != h)
        return unsupported("box resolve rectangle", dst.format);
    resolve_surface_saves(cp, source);
    resolve_surface_saves(cp, dest);
    if (!gx2::renderer().resolve_color(source, dest, uint32_t(w), uint32_t(h)))
        return unsupported("box resolve source", src.format);
    surfaces->targets[dst.address] = dest;
}
}

void prepare_renderer() { gx2::renderer().prepare_startup(); }
void bind_display_lists(Processor &cp) { cp.set_display_list_tracker(gx2::renderer().display_list_tracker()); }

// Never zero: zero tells the renderer to fall back on regs_gen.
static uint64_t hash_words(std::span<const uint32_t> head, uint32_t count, std::span<const uint32_t> tail) {
    uint64_t h = 0x9E3779B97F4A7C15ull ^ count;
    for (const auto words : {head, tail})
        for (const uint32_t w : words) h = (h ^ w) * 0x100000001B3ull + (h >> 29);
    return h | 1ull;
}

void render_draw(Processor &cp) {
    Surfaces &sf = *surfaces;
    sf.rendered = true;
    if (sf.last_batch_id != cp.batch_id() || sf.last_cp_id != cp.instance_id()) {
        sf.last_batch_id = cp.batch_id();
        gx2::renderer().begin_batch(cp.static_pages_synced());
    }
    if (sf.last_submission != latte::current_submission()) {
        sf.last_submission = latte::current_submission();
        gx2::renderer().submission_draw();
    }
    gx2::State &s = sf.draw_state;
    if (sf.last_cp_id != cp.instance_id()) {
        sf.last_cp_id = cp.instance_id();
        s = {};
        sf.draw_shaders = {};
        sf.cached_target_mask = 0;
        sf.cached_aa = ~0u;
        sf.cached_cb_active = false;
        sf.cached_degamma = false;
        sf.cached_cb_width = sf.cached_cb_height = 0;
        sf.cached_db_width = sf.cached_db_height = 0;
        sf.depth_overridden = false;
        sf.last_has_fetch = false;
        sf.direct_fetch = false;
        sf.active_attrib_mask = 0;
        std::memset(sf.state_tex_valid, 0, sizeof(sf.state_tex_valid));
        cp.mark_all_dirty();
    }
    const Draw &d = cp.last_draw;
    auto &dirty = cp.dirty;
    const uint64_t gen = ++sf.generation;
    if (d.primitive != sf.last_primitive) {
        dirty.raster = true;
        sf.last_primitive = d.primitive;
    }
    uint32_t ctl = cp.reg(0x28808), target_width = 0, target_height = 0;
    auto reg_float = [&](uint32_t addr) { return std::bit_cast<float>(cp.reg(addr)); };
    uint32_t aa = cp.reg(0x28C04) & 3, special = (ctl >> 4) & 7;
    if (special == 4 || special == 6 || (special == 7 && !d.primitive)) return;
    if (special == 7) return resolve_box(cp);
    uint32_t db_render = cp.reg(0x28D0C);
    if ((db_render & 0x60) == 0x60 && !(cp.reg(0x28800) & 3) && !(cp.reg(0x28238))) return;
    if (db_render & 0x0C) {
        auto color = cp.color_target(0);
        uint32_t db_format = cp.reg(0x28010) & 7;
        constexpr uint32_t formats[] = {0, 5, 0x11, 0x11, 0x12, 0x12, 0x0E, 0x1C};
        if (!db_format || color.format != formats[db_format] || ((db_render >> 8) & 7) ||
            ((cp.reg(0x280A0) >> 18) & 3) == 2)
            return unsupported("depth copy format or sample", (db_format << 16) | color.format);
        const uint32_t src_view = cp.reg(0x28004), dst_view = cp.reg(0x28080);
        const uint32_t src_slice = src_view & 2047, dst_slice = dst_view & 2047;
        uint32_t size = cp.reg(0x28000), pitch = ((size & 1023) + 1) * 8;
        uint32_t height = (((size >> 10) & 0xFFFFF) + 1) * 64 / pitch;
        gx2::Surface src{}, dst{};
        if (((src_view >> 13) & 2047) != src_slice || ((dst_view >> 13) & 2047) != dst_slice ||
            !surface(src, cp.reg(0x2800C) << 8, pitch, height, pitch, (cp.reg(0x28010) >> 15) & 15, color.format,
                     src_slice ? 5 : 1, src_slice + 1) ||
            !surface(dst, color.address, color.pitch, color.height, color.pitch, color.array_mode, color.format,
                     dst_slice ? 5 : 1, dst_slice + 1))
            return unsupported("depth copy layout", color.format);
        uint32_t tl = cp.reg(0x28240), br = cp.reg(0x28244);
        std::array<uint32_t, 4> rect{tl & 0x3FFF, (tl >> 16) & 0x3FFF, br & 0x3FFF, (br >> 16) & 0x3FFF};
        resolve_surface_saves(cp, src);
        resolve_surface_saves(cp, dst);
        if (!gx2::renderer().copy_depth(src, src_slice, dst, dst_slice, db_render & 12, rect))
            unsupported("unavailable depth copy source", db_format);
        return;
    }
    if (special == 2 || special == 3 || special == 5) unsupported("color special operation", special);
    uint32_t target_mask = sf.cached_target_mask, exports = sf.cached_exports;
    uint8_t active_slots = sf.active_slots;
    if (dirty.blend_common) {
        const uint32_t shader_targets = cp.reg(0x287A0) & 0xFFu;
        uint32_t shader_nibble_mask = 0;
        if (shader_targets == 0xFFu) shader_nibble_mask = 0xFFFFFFFFu;
        else if (shader_targets == 1u) shader_nibble_mask = 0xFu;
        else {
            for (uint32_t st = shader_targets; st; st &= st - 1)
                shader_nibble_mask |= 15u << (4u * std::countr_zero(st));
        }
        // Pixel exports count nonempty CB_SHADER_MASK nibbles. Disabling writes
        // with CB_TARGET_MASK leaves the other exports in their original order.
        const uint32_t shader_mask = cp.reg(0x2823C);
        exports = (shader_mask | (shader_mask >> 1) | (shader_mask >> 2) | (shader_mask >> 3)) & 0x11111111u;
        target_mask = cp.reg(0x28238) & shader_mask & shader_nibble_mask;
        active_slots = 0;
        if (special != 1 && target_mask) {
            if (target_mask == 0xFu) active_slots = 1u;
            else if (target_mask == 0xFFFu) active_slots = 7u;
            else {
                for (unsigned i = 0; i < 8; ++i)
                    if ((target_mask >> (4 * i)) & 15u) active_slots |= uint8_t(1u << i);
            }
        }
    }
    auto export_index = [&](unsigned slot) { return std::popcount(exports & ((1u << (4 * slot)) - 1)); };
    const bool aa_changed = aa != sf.cached_aa;
    const bool degamma = (ctl & 8u) != 0;
    const bool degamma_changed = degamma != sf.cached_degamma;
    const bool cb_active = active_slots != 0;
    const bool reroute = exports != sf.cached_exports;
    if ((dirty.cb & active_slots) || target_mask != sf.cached_target_mask || cb_active != sf.cached_cb_active ||
        aa_changed || degamma_changed || reroute) {
        s.targets_gen = s.draw_state_gen = s.program_gen = gen;
        dirty.blend_common = dirty.viewport = true;
        if (!cb_active) {
            std::memset(s.color_set, 0, sizeof(s.color_set));
            for (auto &m : s.channel_masks) m = 15;
            sf.cached_cb_width = sf.cached_cb_height = 0;
            sf.cached_cb_active = false;
        } else {
            const bool multi_rt = (active_slots & (active_slots - 1)) != 0;
            const uint32_t mask_diff = target_mask ^ sf.cached_target_mask;
            uint8_t changed = dirty.cb & active_slots;
            if (reroute || aa_changed || degamma_changed || active_slots != sf.active_slots) changed = active_slots;
            // Aliased views share a layer count. Refresh peers at both the old and new address.
            if (multi_rt && changed != active_slots) {
                for (unsigned bits = changed; bits; bits &= bits - 1) {
                    const unsigned i = std::countr_zero(bits);
                    const auto address = cp.reg(0x28040 + 4 * i);
                    for (unsigned peers = active_slots & ~changed; peers; peers &= peers - 1) {
                        const unsigned j = std::countr_zero(peers);
                        if (sf.cb_address[j] == sf.cb_address[i] || sf.cb_address[j] == address) changed |= 1u << j;
                    }
                }
            }
            // A rejected layout must retry all affected aliases, including earlier slots.
            dirty.cb |= changed;
            uint8_t keep_cb_dirty = 0;
            uint32_t cb_w = 0, cb_h = 0;
            if (reroute) std::fill_n(s.color_set, 8, false);
            for (unsigned i = 0; i < 8; ++i) {
                if (!(exports & (1u << (4 * i)))) continue;
                const auto output = export_index(i);
                const uint32_t write_mask = (target_mask >> (4 * i)) & 15;
                if (!write_mask) {
                    s.color_set[output] = false;
                    s.channel_masks[output] = 15;
                    continue;
                }
                if (!(changed & (1u << i)) && s.color_set[output]) {
                    if ((mask_diff >> (4 * i)) & 15u) s.channel_masks[output] = write_mask;
                    cb_w = s.color_buffers[output].surface.pitch;
                    cb_h = s.color_buffers[output].surface.height;
                    continue;
                }
                sf.cb_address[i] = cp.reg(0x28040 + 4 * i);
                sf.cb_blend_bypass[i] = cp.reg(0x280A0 + 4 * i) & (1u << 22);
                ColorTarget t = cp.color_target(i);
                t.write_mask = write_mask;
                if (!t.address || !t.format) {
                    s.color_set[output] = false;
                    s.channel_masks[output] = 15;
                    continue;
                }
                const bool snorm = t.number_type == 1 && t.format == 0x1A;
                if (!snorm && t.number_type != 0 && t.number_type != 4 && t.number_type != 6 && t.number_type != 7)
                    unsupported("color number type", t.number_type);
                const bool a2_low = t.format == 0x1B && t.number_type == 0 && t.component_swap == 2;
                if (t.component_swap && !a2_low) unsupported("color component swap", t.component_swap);
                const bool srgb = t.number_type == 6 || (degamma && t.number_type == 0 && t.format == 0x1A);
                uint32_t format = t.format | (srgb                 ? 0x400
                                              : t.number_type == 7 ? 0x800
                                              : t.number_type == 4 ? 0x100
                                              : snorm              ? 0x200
                                                                   : 0);
                if (!a2_low && format != 0x1A && format != 0x41A && format != 0x19 && format != 0x816 &&
                    format != 0x823 && format != 0x806 && format != 0x80E && format != 0x81E && format != 0x81F &&
                    format != 0x820 && format != 0x810 && format != 0x21A && format != 0x1F && format != 0x11F &&
                    format != 0x122 && format != 1 && format != 7) {
                    dirty.cb |= uint8_t(1u << i);
                    return unsupported("color format", format);
                }
                auto &color = s.color_buffers[output];
                color = {};
                uint32_t view = cp.reg(0x28080 + 4 * i);
                uint32_t first = view & 0x7FF, last = (view >> 13) & 0x7FF;
                uint32_t layers = last + 1;
                // Several MRT slots may select different faces of the same image.
                if (multi_rt) {
                    for (unsigned j = 0; j < 8; ++j) {
                        if (j == i || !(target_mask & (15u << (j * 4))) || cp.reg(0x28040 + 4 * j) != t.address >> 8)
                            continue;
                        if (cp.reg(0x28060 + 4 * j) != cp.reg(0x28060 + 4 * i) ||
                            cp.reg(0x280A0 + 4 * j) != cp.reg(0x280A0 + 4 * i)) {
                            dirty.cb |= uint8_t(1u << i);
                            return unsupported("incompatible MRT alias", format);
                        }
                        layers = std::max(layers, ((cp.reg(0x28080 + 4 * j) >> 13) & 0x7FF) + 1);
                    }
                }
                const uint32_t cb_aa = (((cp.reg(0x280A0 + 4 * i) >> 18) & 3) == 2) ? aa : 0u;
                if (first != last || !surface(color.surface, t.address, t.pitch, t.height, t.pitch, t.array_mode,
                                              format, layers > 1 ? 5 : 1, layers, cb_aa)) {
                    dirty.cb |= uint8_t(1u << i);
                    return unsupported("color layout", cp.reg(0x280A0 + 4 * i));
                }
                sf.targets[t.address] = color.surface;
                if (t.address < 0x02000000u && color.surface.image == (t.address ^ uint32_t(color.surface.swizzle)))
                    keep_cb_dirty |= uint8_t(1u << i);
                color.view_first_slice = first;
                color.view_num_slices = 1;
                s.color_set[output] = true;
                s.channel_masks[output] = t.write_mask;
                cb_w = t.pitch;
                cb_h = t.height;
                uint32_t blend = cp.reg(0x28780 + 4 * i);
                s.blend[output] = {blend & 31,         (blend >> 8) & 31, (blend >> 5) & 7,        (blend >> 16) & 31,
                                   (blend >> 24) & 31, (blend >> 21) & 7, bool(blend & (1u << 29))};
                dirty.blend &= uint8_t(~(1u << i));
            }
            // Keep dirty any disabled slots that were modified so they re-decode when later enabled.
            dirty.cb = uint8_t((dirty.cb & ~active_slots) | keep_cb_dirty);
            sf.cached_cb_width = cb_w;
            sf.cached_cb_height = cb_h;
            sf.cached_cb_active = true;
        }
        sf.cached_degamma = degamma;
        sf.cached_target_mask = target_mask;
        sf.active_slots = active_slots;
        sf.cached_exports = exports;
    }
    if (cb_active && (dirty.blend & active_slots)) {
        s.draw_state_gen = s.program_gen = gen;
        uint8_t bm = uint8_t(dirty.blend & active_slots);
        for (; bm; bm &= uint8_t(bm - 1)) {
            const unsigned i = std::countr_zero(bm);
            const auto output = export_index(i);
            if (!s.color_set[output]) continue;
            const uint32_t blend = cp.reg(0x28780 + 4 * i);
            s.blend[output] = {blend & 31,         (blend >> 8) & 31, (blend >> 5) & 7,        (blend >> 16) & 31,
                               (blend >> 24) & 31, (blend >> 21) & 7, bool(blend & (1u << 29))};
        }
        dirty.blend &= uint8_t(~active_slots);
    }
    target_width = sf.cached_cb_width;
    target_height = sf.cached_cb_height;

    uint32_t db = cp.reg(0x28800), info = cp.reg(0x28010);
    const bool depth_enabled = (db & 3) && (info & 7);
    if (dirty.db || aa_changed || depth_enabled != s.depth_set) {
        s.targets_gen = s.draw_state_gen = gen;
        dirty.depth_state = dirty.viewport = true;
        if ((db & 3) && (info & 7)) {
            uint32_t size = cp.reg(0x28000), pitch = ((size & 1023) + 1) * 8;
            uint32_t height = (((size >> 10) & 0xFFFFF) + 1) * 64 / pitch;
            constexpr uint32_t formats[] = {0, 5, 0x11, 0x11, 0x12, 0x12, 0x80E, 0x81C};
            uint32_t view = cp.reg(0x28004), slice = view & 2047;
            uint32_t raw_db_addr = cp.reg(0x2800C) << 8;
            s.depth_buffer = {};
            if (((view >> 13) & 2047) != slice ||
                !surface(s.depth_buffer.surface, raw_db_addr, pitch, height, pitch, (info >> 15) & 15,
                         formats[info & 7], slice ? 5 : 1, slice + 1, aa)) {
                dirty.db = true;
                return unsupported("depth layout", info);
            }
            s.depth_buffer.view_first_slice = slice;
            s.depth_set = true;
            if (aa) sf.multisample_depth.insert(raw_db_addr);
            sf.cached_db_width = pitch;
            sf.cached_db_height = height;
            dirty.db = (raw_db_addr < 0x02000000u &&
                        s.depth_buffer.surface.image == (raw_db_addr ^ uint32_t(s.depth_buffer.surface.swizzle)));
        } else {
            s.depth_set = false;
            sf.cached_db_width = sf.cached_db_height = 0;
            dirty.db = false;
        }
    }
    if (dirty.depth_state || sf.depth_overridden) {
        s.draw_state_gen = gen;
        if (s.depth_set) {
            s.depth_test = db & 2;
            s.depth_write = db & 4;
            s.depth_func = (db >> 4) & 7;
            s.stencil_test = db & 1;
            s.back_stencil = db & 128;
            for (unsigned face = 0; face < 2; face++) {
                auto *ops = face ? s.stencil_back : s.stencil_front;
                auto *masks = face ? s.stencil_back_mask : s.stencil_front_mask;
                uint32_t bits = db >> (8 + 12 * face), mask = cp.reg(0x28430 + 4 * face);
                ops[0] = bits & 7;
                ops[1] = (bits >> 6) & 7;
                ops[2] = (bits >> 9) & 7;
                ops[3] = (bits >> 3) & 7;
                masks[0] = (mask >> 8) & 255;
                masks[1] = (mask >> 16) & 255;
                masks[2] = mask & 255;
            }
        } else {
            s.depth_test = false;
            s.depth_write = false;
            s.depth_func = 1;
            s.stencil_test = false;
            s.back_stencil = false;
        }
        if (sf.depth_overridden) {
            s.targets_gen = gen;
            dirty.viewport = true;
        }
        dirty.depth_state = sf.depth_overridden = false;
    }
    sf.cached_aa = aa;
    if (!target_width && s.depth_set) {
        target_width = sf.cached_db_width;
        target_height = sf.cached_db_height;
    }
    if (dirty.gs_rings || dirty.gs_prog) {
        const bool mode = cp.reg(0x28A40) & 3;
        if (sf.gs_mode != mode) dirty.raster = dirty.clip = true;
        sf.gs_mode = mode;
    }
    const bool gs_mode = sf.gs_mode;
    auto *gs = gs_mode ? &sf.gs_storage : nullptr;
    if (gs && (dirty.gs_prog || dirty.gs_rings)) {
        s.program_gen = gen;
        auto &geometry = *gs;
        bool retry = false;
        auto ring = [&](unsigned base, unsigned stride, gx2::Binding &b) {
            uint64_t addr = uint64_t(cp.reg(base)) << 8, size = uint64_t(cp.reg(base + 4)) << 8;
            if (!size || addr + size > (1ull << 32) || size > UINT32_MAX) return false;
            b = {effective_address_sf(sf, addr, size), uint32_t(size), cp.reg(stride) & 0x7FFF};
            retry |= b.addr == addr && addr < 0x02000000u;
            return b.addr && b.stride;
        };
        if ((cp.reg(0x28880) | cp.reg(0x2886C)) >> 24) return unsupported("geometry program address", 0);
        geometry.es = program(cp.reg(0x28880) << 8, cp.reg(0x28884), geometry.es_size);
        geometry.gs = program(cp.reg(0x2886C) << 8, cp.reg(0x28870), geometry.gs_size);
        geometry.vertex_stride = cp.reg(0x288C8) & 0x7FFF;
        geometry.primitive = cp.reg(0x28A6C) & 0x3F;
        geometry.borders = cp.border_colors(2);
        if (!geometry.es || !geometry.gs || !geometry.vertex_stride || geometry.primitive > 2 ||
            !ring(0x8C40, 0x288A8, geometry.input) || !ring(0x8C48, 0x288AC, geometry.output) ||
            geometry.output.stride < geometry.vertex_stride || (cp.reg(0x28A40) & 4))
            return unsupported("geometry stage or ring configuration", cp.reg(0x28A40));
        dirty.gs_prog = (geometry.es < 0x02000000u || geometry.gs < 0x02000000u);
        dirty.gs_rings = retry;
    } else if (!gs) {
        dirty.gs_rings = dirty.gs_prog = false;
    }
    // Primitive assembly updates filled sizes even when no stream buffer accepts writes.
    auto &stream = sf.stream;
    if (dirty.stream_out) {
        sf.stream_enabled = cp.reg(0x28AB0) & 1;
        stream = {};
    }
    const bool enabled = sf.stream_enabled;
    if (enabled || gs_mode) {
        stream.primitives_needed = stream.primitives_written = 0;
        std::fill_n(stream.written, 4, 0);
    }
    stream.rasterize = target_width && !(cp.reg(0x28810) & (1u << 22));
    if (!target_width && !enabled && !gs_mode) {
        if (!(db & 3) && !(db_render & (1u << 15))) {
            bool color_enabled = false;
            for (unsigned i = 0; i < 8; ++i) {
                if ((target_mask & (15u << (4 * i))) && (cp.reg(0x280A0 + 4 * i) & 0xFC)) color_enabled = true;
            }
            if (!color_enabled) return;
        }
        if (g_latte_log)
            log_line("Latte draw without attachments: mask=%08X CB0=%08X info=%08X color=%08X DB=%08X depth=%08X",
                     target_mask, cp.reg(0x28040), cp.reg(0x280A0), ctl, cp.reg(0x2800C), db);
        return unsupported("no attachment", cp.reg(0x280A0));
    }
    if (!stream.rasterize && !enabled && !gs_mode) return;
    if (dirty.stream_out && enabled) {
        bool retry = false;
        const uint32_t buffers = cp.reg(0x28B20) & 15;
        for (unsigned i = 0; i < 4; i++) {
            if (!(buffers & (1u << i))) continue;
            unsigned reg = 0x28AD0 + i * 16;
            uint32_t size = cp.reg(reg), offset = cp.reg(reg + 12);
            uint64_t base = uint64_t(cp.reg(reg + 8)) << 8;
            if (base + uint64_t(size) * 4 > (1ull << 32) || cp.reg(0x28B44 + i * 4))
                return unsupported("stream buffer range", i);
            auto &b = stream.buffers[i];
            b.stride = cp.reg(reg + 4);
            if (offset >= size) continue;
            b.size = (size - offset) * 4;
            b.addr = effective_address_sf(sf, base + uint64_t(offset) * 4, b.size);
            if (!b.addr) return unsupported("stream buffer mapping", i);
            retry |= b.addr < 0x02000000u;
        }
        dirty.stream_out = retry;
    } else if (!enabled) dirty.stream_out = false;
    bool adjacency = gs_mode && d.primitive >= 10 && d.primitive <= 13;
    if (!adjacency && (d.primitive < 1 || (d.primitive > 6 && (d.primitive < 0x11 || d.primitive > 0x15))))
        return unsupported("primitive", d.primitive);
    if (d.primitive == 0x11 && d.indexed() && (stream.rasterize || !enabled))
        return unsupported("indexed RECTLIST", d.primitive);
    if (!d.count || d.count > 0x100000) return unsupported("draw count", d.count);
    if (d.instances > 0x10000 || uint64_t(d.instances) * d.count > 0x10000000)
        return unsupported("instance count", d.instances);
    // Both 32-bit modes consume the literal PM4 word, regardless of DMA byte swapping.
    if (!d.immediate.empty() && d.index_type != 1 && d.index_type != 4 && d.index_type != 9)
        return unsupported("immediate index type", d.index_type);
    uint32_t index_width = (d.index_type & 1) ? 4 : 2;
    uint32_t indices = d.address ? effective_address_sf(sf, d.address & ~1u, index_width * d.count) : 0;
    if (d.address && !indices) return unsupported("index range", d.index_type);
    if (d.address && (d.index_type & ~13u)) unsupported("index type", d.index_type);

    gx2::ShaderRegisters &shaders = sf.draw_shaders;
    shaders.stream_out = enabled || gs_mode ? &stream : nullptr;
    shaders.geometry = gs;
    shaders.sample_log2 = aa;
    if (dirty.draw_params) {
        sf.index_offset = cp.reg(0x28408);
        shaders.ps_bools = cp.reg(0x3E380);
        shaders.vs_bools = cp.reg(0x3E384);
        dirty.draw_params = false;
        shaders.base_vertex = cp.reg(0x3CFF0);
        shaders.start_instance = cp.reg(0x3CFF4);
        shaders.step_rates[0] = cp.reg(0x28AA0);
        shaders.step_rates[1] = cp.reg(0x28AA4);
        s.primitive_restart_enable = cp.reg(0x28A94) & 1;
        s.primitive_restart = cp.reg(0x2840C);
    }
    const auto old_fetch = s.fetch_shader;
    const auto old_size = shaders.fs_size;
    auto update_program = [&](bool &changed, unsigned slot, uint32_t address, uint32_t size_reg, uint32_t &shader,
                              uint32_t &size) {
        if (!changed && (!address || shader >= 0x02000000u)) return;
        const auto old_shader = shader;
        size = 0;
        shader = program_sf(sf, slot, address, cp.reg(size_reg), size);
        if (changed || old_shader != shader) s.program_gen = gen;
        changed = false;
    };
    update_program(dirty.vs_prog, 0, d.vertex, 0x2885C, s.vertex_shader, shaders.vs_size);
    update_program(dirty.ps_prog, 1, d.pixel, 0x28844, s.pixel_shader, shaders.ps_size);
    if (dirty.fs_prog) dirty.vs_regs = true;
    update_program(dirty.fs_prog, 2, d.fetch, 0x28898, s.fetch_shader, shaders.fs_size);
    if (old_fetch != s.fetch_shader || old_size != shaders.fs_size) dirty.vs_regs = true;
    if (!s.vertex_shader || (!s.pixel_shader && (d.pixel || (!enabled && !gs_mode) || stream.rasterize)) ||
        (d.fetch && !s.fetch_shader))
        return unsupported("shader range", d.primitive);
    const auto saves = cp.stream_save_range();
    auto resolve_save = [&](uint32_t address, uint32_t bytes) {
        if (saves.overlaps(address, bytes)) cp.resolve_stream_save(address, bytes);
    };
    if (saves.last) {
        resolve_save(s.fetch_shader, shaders.fs_size);
        resolve_save(s.vertex_shader, shaders.vs_size);
        resolve_save(s.pixel_shader, shaders.ps_size);
        if (indices) resolve_save(indices, index_width * d.count);
    }
    if (dirty.raster) {
        s.draw_state_gen = s.program_gen = gen;
        dirty.clip = dirty.viewport = true;
        shaders.sample_mask = cp.reg(0x28C48);
        shaders.rectangle = d.primitive == 0x11;
        shaders.point_size = cp.reg(0x28A00);
        const uint32_t vs_out = cp.reg(0x2881C);
        shaders.vertex_point_size = d.primitive == 1 && !gs && (vs_out & (1u << 16));
        shaders.points = d.primitive == 1 && (shaders.vertex_point_size || shaders.point_size != 0x00080008);
        // Without the miscellaneous vector the point has no extent.
        shaders.point_limits = shaders.vertex_point_size && (vs_out & (1u << 21)) ? cp.reg(0x28A04) : 0;
        uint32_t cull = cp.reg(0x28814);
        shaders.provoking_last = (cull >> 19) & 1;
        s.cull_front = cull & 1;
        s.cull_back = cull & 2;
        s.front_face_cw = cull & 4;
        s.polygon_offset_front = cull & (1u << 11);
        s.polygon_offset_back = cull & (1u << 12);
        if (s.polygon_offset_front || s.polygon_offset_back) {
            const uint32_t fmt = cp.reg(0x28DF8);
            s.polygon_offset_float = fmt & 0x100;
            s.polygon_offset_exponent = int8_t(fmt);
            // PA_SU stores the slope factors in sixteenths.
            s.polygon_offset[0] = reg_float(0x28E00) / 16.f;
            s.polygon_offset[1] = reg_float(0x28E04);
            s.polygon_offset[2] = reg_float(0x28E08) / 16.f;
            s.polygon_offset[3] = reg_float(0x28E0C);
            s.polygon_offset[4] = reg_float(0x28DFC);
        }
        if (d.primitive == 1) s.cull_front = s.cull_back = false;
        dirty.raster = false;
    }
    if (dirty.clip || dirty.ucp_mask) {
        const uint32_t vs_out = cp.reg(0x2881C);
        s.draw_state_gen = gen;
        if (dirty.clip) {
            s.program_gen = gen;
            dirty.viewport = true;
        }
        const uint32_t clip = cp.reg(0x28810);
        const bool clip_off = clip & (1u << 16);
        shaders.depth_unclipped = clip_off ? 3 : (clip >> 26) & 3;
        shaders.zero_to_one = clip & (1u << 19);
        shaders.clip_planes = 0;
        shaders.clip_exports = {};
        if (!gs && (vs_out & (3u << 22)) && !(vs_out & (15u << 17))) {
            const unsigned vectors = (vs_out >> 21) & 7;
            const unsigned available = ((vectors & 2) ? 15 : 0) | ((vectors & 4) ? 240 : 0);
            shaders.clip_exports.vectors = vectors;
            const unsigned active = clip_off ? 0 : available & ~(clip & 63u);
            shaders.clip_exports.mask = vs_out & active;
            shaders.clip_exports.cull = (vs_out >> 8) & active & ~vs_out;
        }
        // A plane whose CLIP_DIST_ENA_i or CULL_DIST_ENA_i is set takes the shader's distance instead.
        for (unsigned i = 0; i < 6 && !clip_off; ++i) {
            if (!(clip & (1u << i)) || (vs_out & ((1u << i) | (1u << (i + 8))))) continue;
            if (dirty.clip || (dirty.ucp_mask & (1u << i)))
                for (unsigned c = 0; c < 4; ++c)
                    shaders.ucp[shaders.clip_planes][c] = reg_float(0x28E20 + 16 * i + 4 * c);
            ++shaders.clip_planes;
        }
        dirty.clip = false;
        dirty.ucp_mask = 0;
    }
    if (dirty.viewport) {
        s.draw_state_gen = gen;
        uint32_t vte = cp.reg(0x28818);
        // A disabled VPORT_*_SCALE_ENA scales by 1 and a disabled VPORT_*_OFFSET_ENA adds 0.
        const auto vport = [&](uint32_t bit, uint32_t reg, float unset) { return vte & bit ? reg_float(reg) : unset; };
        shaders.window_xy = !(vte & 15) && (vte & 0x100);
        shaders.window_map = (vte & 15) != 15;
        if (shaders.window_map) {
            shaders.window[0] = vport(1, 0x2843C, 1);
            shaders.window[1] = vport(4, 0x28444, 1);
            shaders.window[2] = vport(2, 0x28440, 0);
            shaders.window[3] = vport(8, 0x28448, 0);
        }
        if (vte & 0x30) {
            const float scale = vport(0x10, 0x2844C, 1), offset = vport(0x20, 0x28450, 0);
            s.viewport[4] = shaders.zero_to_one ? offset : offset - scale;
            s.viewport[5] = offset + scale;
        } else {
            s.viewport[4] = 0;
            s.viewport[5] = 1;
        }
        if (shaders.window_map) {
            s.viewport[0] = 0;
            s.viewport[1] = 0;
            s.viewport[2] = target_width;
            s.viewport[3] = target_height;
        } else {
            const float xs = reg_float(0x2843C), ys = reg_float(0x28444);
            if (stream.rasterize && (!(std::abs(xs) > 0 && std::abs(ys) > 0) || !std::isfinite(xs + ys)))
                return unsupported("viewport", vte);
            // PIX_CENTER 0 samples pixel i at window coordinate i, where Vulkan samples i + 0.5.
            const float center = (cp.reg(0x28C08) & 1) ? 0.f : 0.5f;
            s.viewport[0] = reg_float(0x28440) - xs + center;
            s.viewport[1] = reg_float(0x28448) + ys + center;
            s.viewport[2] = 2 * xs;
            s.viewport[3] = -2 * ys;
        }
        dirty.viewport = false;
    }
    if (dirty.scissor) {
        s.draw_state_gen = gen;
        uint32_t tl = cp.reg(0x28240), br = cp.reg(0x28244);
        s.scissor[0] = tl & 0x3FFF;
        s.scissor[1] = (tl >> 16) & 0x3FFF;
        s.scissor[2] = std::max(br & 0x3FFF, s.scissor[0]) - s.scissor[0];
        s.scissor[3] = std::max((br >> 16) & 0x3FFF, s.scissor[1]) - s.scissor[1];
        dirty.scissor = false;
    }
    s.shader_regs = &shaders;
    const bool has_fetch = d.fetch != 0;
    if (!s.vbs_gen || has_fetch != sf.last_has_fetch) s.vbs_gen = gen;
    bool formats_changed = false;
    // Direct fetch decoding can use the format fields of the bound attribute buffer.
    if (!has_fetch) {
        for (uint16_t m = sf.active_attrib_mask; m; m &= uint16_t(m - 1)) s.attrib_buffers[std::countr_zero(m)] = {};
        sf.active_attrib_mask = 0;
    } else {
        uint16_t amask = uint16_t(dirty.attrib | (!sf.last_has_fetch ? 0xFFFFu : 0u));
        uint16_t keep_attrib = 0;
        if (amask) s.vbs_gen = gen;
        for (; amask; amask &= uint16_t(amask - 1)) {
            const unsigned i = std::countr_zero(amask);
            const uint32_t at = 0x38000u + 28u * (320u + i);
            const auto word2 = cp.reg(at + 8);
            formats_changed |= shaders.attrib_formats[i] != word2 >> 20;
            shaders.attrib_formats[i] = word2 >> 20;
            if (cp.reg(at + 24) >> 30 == 3) {
                auto &b = s.attrib_buffers[i];
                const uint32_t raw_addr = cp.reg(at);
                b = {raw_addr, cp.reg(at + 4) + 1, (word2 >> 8) & 0x7FF};
                b.addr = b.size ? effective_address_sf(sf, raw_addr, b.size) : 0;
                sf.active_attrib_mask |= uint16_t(1u << i);
                if (b.size && (!b.addr || (raw_addr < 0x02000000u && b.addr == raw_addr)))
                    keep_attrib |= uint16_t(1u << i);
            } else {
                s.attrib_buffers[i] = {};
                sf.active_attrib_mask &= uint16_t(~(1u << i));
            }
        }
        dirty.attrib = keep_attrib;
    }
    // A cache sync can replace fetch bytecode without changing the program registers.
    bool decode = dirty.vs_regs || has_fetch != sf.last_has_fetch || (sf.direct_fetch && formats_changed);
    if (!decode && sf.direct_fetch && sf.fetch_batch != sf.last_batch_id) {
        sf.fetch_batch = sf.last_batch_id;
        decode = sf.fetch_bytes.size() != shaders.fs_size ||
                 std::memcmp(sf.fetch_bytes.data(), MEM(s.fetch_shader), shaders.fs_size) != 0;
    }
    if (decode) {
        s.program_gen = s.vbs_gen = gen;
        for (unsigned i = 0; i < 8; i++) shaders.vs[4 + i] = cp.reg(0x28614 + 4 * i);
        uint32_t prev_cnt = shaders.vs[16];
        shaders.vs[16] = 0;
        for (unsigned i = 0; i < 32; i++) {
            shaders.vs[17 + i] = cp.reg(0x28380 + 4 * i) & 255;
            if (has_fetch && shaders.vs[17 + i] != 255) shaders.vs[16] = i + 1;
        }
        // A direct VTX_FETCH names R1..Rn without a semantic table. In this
        // case the fetch program, which can change independently, sets the count.
        const bool direct = has_fetch && !shaders.vs[16];
        if (direct) {
            sf.fetch_batch = sf.last_batch_id;
            const auto *bytes = MEM(s.fetch_shader);
            sf.fetch_bytes.assign(bytes, bytes + shaders.fs_size);
            auto &streams = sf.direct_streams;
            streams.clear();
            bool unsupported_fetch = false;
            gx2::read_fetch_program(s.fetch_shader, shaders.fs_size, streams, &shaders, unsupported_fetch);
            uint32_t mask = 0;
            for (const auto &stream : streams) {
                if (!stream.direct_gpr || stream.location == 0 || stream.location > 32) {
                    unsupported_fetch = true;
                    break;
                }
                mask |= 1u << (stream.location - 1);
            }
            if (!unsupported_fetch && !(mask & (mask + 1)) && std::popcount(mask) == int(streams.size())) {
                shaders.vs[16] = std::popcount(mask);
                for (unsigned i = 0; i < shaders.vs[16]; ++i) shaders.vs[17 + i] = i + 1;
            }
        }
        if (shaders.vs[16] != prev_cnt || direct != sf.direct_fetch) ++dirty.shader_regs_gen;
        sf.direct_fetch = direct;
        shaders.vs_regs_hash = hash_words(std::span(shaders.vs + 4, 8), shaders.vs[16],
                                          std::span(shaders.vs + 17, std::min(shaders.vs[16], 32u)));
        dirty.vs_regs = false;
    }
    sf.last_has_fetch = has_fetch;
    if (dirty.ps_regs) {
        s.program_gen = gen;
        for (unsigned i = 0; i < 32; i++) shaders.ps[5 + i] = cp.reg(0x28644 + 4 * i);
        shaders.ps[2] = cp.reg(0x286CC);
        shaders.ps[3] = cp.reg(0x286D0);
        shaders.ps[4] = shaders.ps[2] & 63;
        shaders.ps_regs_hash =
            hash_words(std::span(shaders.ps + 2, 3), 0, std::span(shaders.ps + 5, std::min(shaders.ps[4], 32u)));
        dirty.ps_regs = false;
    }
    if (shaders.rectangle && has_fetch && (stream.rasterize || !enabled)) {
        // The fetched rectangle path reconstructs coverage and flat parameters only.
        if (gs_mode || !shaders.vs[16] || s.depth_set || shaders.clip_planes || shaders.clip_exports.key() ||
            (cp.reg(0x28814) & 3) || (shaders.ps[2] & (1u << 8)) || shaders.ps[4] > 32)
            return unsupported("fetched RECTLIST state", d.primitive);
        for (unsigned i = 0; i < shaders.ps[4]; ++i)
            if (!(shaders.ps[5 + i] & (1u << 10))) return unsupported("interpolated RECTLIST", d.primitive);
    }
    shaders.regs_gen = dirty.shader_regs_gen;
    shaders.vs_alu_gen = dirty.alu_gen[0];
    shaders.ps_alu_gen = dirty.alu_gen[1];
    if ((db_render & 3) && shaders.rectangle && shaders.window_xy && special == 1 && !target_mask && s.depth_set) {
        const auto &depth = s.depth_buffer.surface;
        const bool full_rect =
            !d.indexed() && (d.count == 3 || d.count == 4) && d.instances == 1 && !enabled && !gs_mode && !has_fetch &&
            !shaders.clip_planes && !shaders.clip_exports.key() &&
            (!depth.aa || (shaders.sample_mask & ((1u << (1u << std::min(uint32_t(depth.aa), 3u))) - 1u)) ==
                              ((1u << (1u << std::min(uint32_t(depth.aa), 3u))) - 1u)) &&
            !(cp.reg(0x28410) & 8) && !cp.reg(0x28D44) && depth.width == target_width &&
            depth.height == target_height && !s.scissor[0] && !s.scissor[1] && s.scissor[2] >= target_width &&
            s.scissor[3] >= target_height && reg_float(0x31000) == 0.f && reg_float(0x31004) == 0.f &&
            reg_float(0x31010) == float(target_width) && reg_float(0x31014) == 0.f &&
            (d.count == 3 ? (reg_float(0x31020) == 0.f && reg_float(0x31024) == float(target_height))
                          : (reg_float(0x31020) == float(target_width) && reg_float(0x31024) == float(target_height) &&
                             reg_float(0x31030) == 0.f && reg_float(0x31034) == float(target_height)));
        const float clear_z = reg_float(0x2802C);
        if (full_rect && (!(db_render & 1) || (std::isfinite(clear_z) && clear_z >= 0.f && clear_z <= 1.f))) {
            resolve_surface_saves(cp, depth);
            if (gx2::renderer().clear_depth_surface(depth, s.depth_buffer.view_first_slice, clear_z,
                                                    cp.reg(0x28028) & 255, db_render & 3))
                return;
        }
        // Keep the draw's coverage. The DRC blit clears 854 pixels in a target with pitch 864.
        sf.depth_overridden = true;
        s.draw_state_gen = s.targets_gen = gen;
        s.depth_test = s.depth_write = db_render & 1;
        s.depth_func = 7;
        if (s.depth_write) s.viewport[4] = s.viewport[5] = reg_float(0x2802C);
        s.stencil_test = db_render & 2;
        s.back_stencil = false;
        s.stencil_front[0] = 7;
        s.stencil_front[1] = 2;
        s.stencil_front_mask[1] = 255;
        s.stencil_front_mask[2] = cp.reg(0x28028) & 255;
    }
    if (shaders.rectangle && shaders.window_xy && !d.indexed() && d.count == 4 && db == 0x76 && (info & 7) == 6 &&
        !(info & (1 << 25)) && !cp.reg(0x280A0) && ((ctl >> 4) & 7) == 1 && !(cp.reg(0x28D0C) & 1) &&
        !(cp.reg(0x2880C) & 1)) {
        const auto &depth = s.depth_buffer.surface;
        if (uint64_t(target_width) * target_height * 4 * depth.depth != depth.image_size)
            return unsupported("padded depth clear", info);
        uint32_t word = cp.reg(0x31008), flags = cp.reg(0x28D10);
        bool full = true;
        for (unsigned i = 0; i < 4; ++i) {
            if (cp.reg(0x31008 + 16 * i) != word) return unsupported("varying depth clear", info);
            if (reg_float(0x31000 + 16 * i) != (i == 1 || i == 2 ? float(target_width) : 0.f) ||
                reg_float(0x31004 + 16 * i) != (i >= 2 ? float(target_height) : 0.f))
                full = false;
        }
        const bool scissored =
            s.scissor[0] || s.scissor[1] || s.scissor[2] < target_width || s.scissor[3] < target_height;
        float clamped_z = std::bit_cast<float>(word);
        if (!(flags & (1 << 16))) {
            float lo = reg_float(0x282D0), hi = reg_float(0x282D4);
            if (!(lo <= hi)) return unsupported("depth clear range", flags);
            clamped_z = std::clamp(clamped_z, lo, hi);
            word = std::bit_cast<uint32_t>(clamped_z);
        }
        if (full && !scissored) {
            if (!sf.logged_depth_clear && g_latte_log) {
                log_line("Latte depth clear %08X word=%08X override=%08X zmin=%08X zmax=%08X", uint32_t(depth.image),
                         word, flags, cp.reg(0x282D0), cp.reg(0x282D4));
                sf.logged_depth_clear = true;
            }
            resolve_surface_saves(cp, depth);
            gx2::renderer().clear_depth_words(depth, word, s.depth_buffer.view_first_slice);
            return;
        }
        if (!(std::isfinite(clamped_z) && clamped_z >= 0.f && clamped_z <= 1.f))
            return unsupported(full ? "scissored depth clear" : "partial depth clear", info);
        // Sub-rectangle or scissored normal-range depth clear: rasterize the rectangle on the GPU.
        dirty.viewport = true;
        s.draw_state_gen = gen;
        s.viewport[4] = s.viewport[5] = clamped_z;
    }
    if (dirty.blend_common) {
        s.program_gen = s.draw_state_gen = gen;
        s.logic_op = (ctl >> 16) & 255;
        s.blend_enable_mask = 0;
        for (uint32_t bits = (ctl >> 8) & active_slots; bits; bits &= bits - 1) {
            const unsigned slot = std::countr_zero(bits);
            if (!sf.cb_blend_bypass[slot]) s.blend_enable_mask |= 1u << export_index(slot);
        }
        for (unsigned i = 0; i < 4; i++) s.blend_constant[i] = reg_float(0x28414 + 4 * i);
        dirty.blend_common = false;
    }
    if (dirty.alpha) {
        s.draw_state_gen = gen;
        uint32_t alpha = cp.reg(0x28410);
        s.alpha_test = alpha & 8;
        s.alpha_func = alpha & 7;
        s.alpha_ref = reg_float(0x28438);
        s.alpha_to_mask = cp.reg(0x28D44);
        dirty.alpha = false;
    }

    constexpr unsigned first_tex_res[] = {0, 160, 336};
    constexpr unsigned first_ubo_res[] = {128, 288, 464};
    constexpr uint32_t kcache_bases[] = {0x28940u, 0x28980u, 0x289C0u};
    constexpr uint32_t kcache_sizes[] = {0x28140u, 0x28180u, 0x281C0u};

    auto update_tex_slot = [&](unsigned stage, unsigned i, gx2::Texture &t, bool &set) -> bool {
        const uint32_t base = 0x38000u + 28u * (i + first_tex_res[stage]);
        const uint32_t *words = cp.resource(i + first_tex_res[stage]);
        if (words[6] >> 30 != 2) {
            set = false;
            if (stage < 2) sf.state_tex_valid[stage][i] = false;
            return false;
        }
        if (stage < 2 && sf.state_tex_valid[stage][i] && same_7_words(sf.state_tex_words[stage][i].data(), words)) {
            set = true;
            return false;
        }
        auto &ways = sf.tex_cache[texture_cache_set(words)];
        Surfaces::Descriptor *found = same_7_words(ways[0].words.data(), words)   ? &ways[0]
                                      : same_7_words(ways[1].words.data(), words) ? &ways[1]
                                                                                  : nullptr;
        auto &cached = found ? *found : ways[sf.tex_cache_rr & 1];
        bool keep_dirty = false;
        if (found) {
            if (!cached.texture.surface.mipmap_size.raw && !t.surface.mipmap_size.raw) {
                std::memcpy(&t.surface, &cached.texture.surface, 16 * sizeof(be32));
                t.view_first_mip = cached.texture.view_first_mip;
                t.view_num_mips = cached.texture.view_num_mips;
                t.view_first_slice = cached.texture.view_first_slice;
                t.view_num_slices = cached.texture.view_num_slices;
                t.component_map = cached.texture.component_map;
            } else {
                t = cached.texture;
            }
            set = true;
            if (stage < 2) {
                sf.state_tex_words[stage][i] = cached.words;
                sf.state_tex_valid[stage][i] = true;
            }
        } else {
            t = {};
            if ((set = texture(cp, base, t))) {
                if (t.surface.image >= 0x02000000 && (!t.surface.mipmaps || t.surface.mipmaps >= 0x02000000)) {
                    std::copy_n(words, cached.words.size(), cached.words.begin());
                    cached.texture = t;
                    ++sf.tex_cache_rr;
                    if (stage < 2) {
                        sf.state_tex_words[stage][i] = cached.words;
                        sf.state_tex_valid[stage][i] = true;
                    }
                } else {
                    if (stage < 2) sf.state_tex_valid[stage][i] = false;
                    keep_dirty = true;
                }
            } else {
                if (stage < 2) sf.state_tex_valid[stage][i] = false;
                keep_dirty = true;
            }
        }
        if (!set) {
            uint32_t format = cp.reg(base + 4) >> 26;
            if (!sf.unsupported.contains({"texture descriptor", format}))
                log_line("Latte resource %X: %08X %08X %08X %08X %08X %08X %08X", base, cp.reg(base), cp.reg(base + 4),
                         cp.reg(base + 8), cp.reg(base + 12), cp.reg(base + 16), cp.reg(base + 20), cp.reg(base + 24));
            unsupported("texture descriptor", format);
        }
        return keep_dirty;
    };

    for (unsigned stage = 0; stage < (gs ? 3u : 2u); ++stage) {
        // CP banks are PS, VS, GS. Renderer generations are indexed by VS, PS.
        const unsigned st = stage ^ 1;
        if (stage < 2 && (dirty.sampler[stage] || sf.border_gen[st] != dirty.border_gen[st])) {
            s.samplers_gen[st] = gen;
            if (sf.border_gen[st] != dirty.border_gen[st]) std::ranges::fill(s.sampler_slot_gen[st], gen);
            sf.border_gen[st] = dirty.border_gen[st];
        }
        if (uint16_t sm = dirty.sampler[stage]) {
            auto *samplers = stage == 2 ? gs->samplers : stage ? s.vertex_samplers : s.pixel_samplers;
            for (; sm; sm &= uint16_t(sm - 1)) {
                const unsigned i = std::countr_zero(sm);
                std::copy_n(cp.sampler(i + stage * 18u), 3, samplers[i]);
                if (stage < 2) {
                    s.sampler_slot_gen[st][i] = gen;
                    const uint16_t bit = uint16_t(1u << i);
                    const uint32_t w0 = samplers[i][0];
                    auto assign = [&](uint16_t &mask, bool on) {
                        mask = on ? uint16_t(mask | bit) : uint16_t(mask & ~bit);
                    };
                    assign(shaders.sampler_border_mask[st], (w0 & 7u) >= 3u || ((w0 >> 3) & 7u) >= 3u);
                    assign(shaders.sampler_minor_mask[st], w0 & (1u << 31));
                    shaders.sampler_masks_valid = true;
                }
            }
            dirty.sampler[stage] = 0;
        }
        if (uint16_t tm = dirty.tex[stage]) {
            if (stage < 2) s.textures_gen[st] = gen;
            auto *texs = stage == 2 ? gs->textures : stage ? s.vertex_textures : s.pixel_textures;
            auto *sets = stage == 2 ? gs->texture_set : stage ? s.vertex_texture_set : s.pixel_texture_set;
            uint16_t keep_tex = 0;
            for (; tm; tm &= uint16_t(tm - 1)) {
                const unsigned i = std::countr_zero(tm);
                if (stage < 2) s.texture_slot_gen[st][i] = gen;
                if (update_tex_slot(stage, i, texs[i], sets[i])) keep_tex |= uint16_t(1u << i);
            }
            dirty.tex[stage] = keep_tex;
        }
        if (uint32_t um = dirty.ubo[stage]) {
            auto *blocks = stage == 2 ? gs->blocks : stage ? s.vertex_blocks : s.pixel_blocks;
            uint32_t keep_ubo = 0;
            for (uint32_t km = um & 0xFFFFu; km; km &= km - 1) {
                const unsigned i = std::countr_zero(km);
                const uint32_t size = (cp.reg(kcache_sizes[stage] + 4 * i) & 0x1FF) << 8;
                if (!size) {
                    blocks[i] = {};
                } else {
                    const uint32_t raw_addr = cp.reg(kcache_bases[stage] + 4 * i) << 8;
                    const uint32_t eff = effective_address_sf(sf, raw_addr, size);
                    blocks[i] = {eff, size, 0};
                    if (!eff || (raw_addr < 0x02000000u && eff == raw_addr)) keep_ubo |= (1u << i);
                }
            }
            for (uint32_t rm = um >> 16; rm; rm &= rm - 1) {
                const unsigned i = std::countr_zero(rm);
                const uint32_t *words = cp.resource(first_ubo_res[stage] + i);
                auto &resource = blocks[16 + i];
                if (words[6] >> 30 != 3) {
                    resource = {};
                    continue;
                }
                const uint32_t size = words[1] + 1;
                if (words[2] == 0x06201000 && words[3] == 1 && size) {
                    const uint32_t raw_addr = words[0];
                    const uint32_t eff = effective_address_sf(sf, raw_addr, size);
                    resource = {eff, size, 16};
                    if (!eff || (raw_addr < 0x02000000u && eff == raw_addr)) keep_ubo |= (1u << (16 + i));
                } else {
                    resource = {};
                    resource.stride = words[2] ? words[2] : UINT32_MAX;
                }
            }
            dirty.ubo[stage] = keep_ubo;
        }
    }
    shaders.vs_constants = cp.alu_constants(true);
    shaders.ps_constants = cp.alu_constants(false);
    shaders.vs_loops = cp.loop_constants(true);
    shaders.ps_loops = cp.loop_constants(false);
    shaders.vs_borders = cp.border_colors(true);
    shaders.ps_borders = cp.border_colors(false);
    if (saves.last) {
        auto buffers = [&](const auto &bindings) {
            for (const auto &b : bindings) resolve_save(b.addr, b.size);
        };
        auto textures = [&](const auto &textures, const auto &set) {
            for (size_t i = 0; i < std::size(textures); ++i)
                if (set[i]) resolve_surface_saves(cp, textures[i].surface);
        };
        for (unsigned i = 0; i < 8; ++i)
            if (s.color_set[i]) resolve_surface_saves(cp, s.color_buffers[i].surface);
        if (s.depth_set) resolve_surface_saves(cp, s.depth_buffer.surface);
        buffers(s.attrib_buffers);
        buffers(s.vertex_blocks);
        buffers(s.pixel_blocks);
        textures(s.vertex_textures, s.vertex_texture_set);
        textures(s.pixel_textures, s.pixel_texture_set);
        if (enabled) buffers(stream.buffers);
        if (gs) {
            resolve_save(gs->es, gs->es_size);
            resolve_save(gs->gs, gs->gs_size);
            resolve_save(gs->input.addr, gs->input.size);
            resolve_save(gs->output.addr, gs->output.size);
            buffers(gs->blocks);
            textures(gs->textures, gs->texture_set);
        }
    }
    uint32_t index_type = (d.index_type & 1) | (((d.index_type >> 2) & 3) << 2);
    gx2::renderer().draw(s, d.primitive, d.count, index_type, indices, sf.index_offset, d.instances, d.immediate);
    if (enabled || gs_mode) {
        cp.stream_needed += stream.primitives_needed;
        cp.stream_written += stream.primitives_written;
        // A draw that assembles a primitive sets every filled size, disabled buffers included, to its
        // offset plus what the draw wrote. One that assembles none leaves them.
        const bool assembled = enabled && stream.primitives_needed;
        for (unsigned i = 0; i < 4; i++) {
            if (!stream.written[i] && !assembled) continue;
            uint32_t reg = 0x28ADC + i * 16, filled = cp.reg(reg) + stream.written[i];
            cp.write(reg, filled);
            cp.write(0x8960 + i * 4, filled);
        }
    }
}

void present_osscreen(uint32_t page) {
    bool active = false;
    for (unsigned i = 0; i < 2; i++) {
        uint32_t pipe = page + i * 0x800;
        if (!(ld32(pipe + 0x100) & 1) || (ld32(pipe + 0x84) & 0x100)) continue;
        uint32_t control = ld32(pipe + 0x104), pitch = ld32(pipe + 0x120);
        uint32_t width = ld32(pipe + 0x134), height = ld32(pipe + 0x138);
        uint32_t address = ld32(pipe + 0x110) & ~255u;
        gx2::Surface s{};
        if ((control & 0xF00703) != 0x100002 || !width || width > pitch || pitch > 2048 || height > 1080 ||
            !surface(s, address, pitch, height, pitch, 0, 0x1A))
            continue;
        gx2::renderer().scan_surface(s, static_cast<display::Output>(i), width, height, true);
        active = true;
    }
    if (active) gx2::renderer().swap();
}

bool present_scans(Processor &cp) {
    avm::ScanBuffer scans[2];
    return avm::scan_buffers(scans) && present_scans(cp, scans);
}

bool present_scans(Processor &cp, const avm::ScanBuffer (&scans)[2]) {
    bool changed = false;
    for (unsigned i = 0; i < 2; ++i) {
        const auto &scan = scans[i];
        if (!scan.flips || scan.flips == surfaces->flips[i]) continue;
        bool first = surfaces->examined_flips[i] != scan.flips;
        surfaces->examined_flips[i] = scan.flips;
        auto it = surfaces->targets.find(scan.addr);
        if (it == surfaces->targets.end()) {
            if (first) unsupported("scan address", scan.addr);
            continue;
        }
        const auto &s = it->second;
        if (!scan.width || !scan.height || scan.width > s.width || scan.height > s.height ||
            scan.pitch != s.pitch * 4 || scan.format_class != 0) {
            if (first) {
                if (!surfaces->unsupported.contains({"scan layout", scan.addr}))
                    log_line("Latte scan %08X %ux%u byte pitch %u class %u, target %ux%u pixel pitch %u", scan.addr,
                             scan.width, scan.height, scan.pitch, scan.format_class, uint32_t(s.width),
                             uint32_t(s.height), uint32_t(s.pitch));
                unsupported("scan layout", scan.addr);
            }
            continue;
        }
        resolve_surface_saves(cp, s);
        gx2::renderer().scan_surface(s, static_cast<display::Output>(i), scan.width, scan.height);
        surfaces->flips[i] = scan.flips;
        changed = true;
    }
    return changed;
}

void swap_frame() { gx2::renderer().swap(); }

void present(Processor &cp) {
    if (present_scans(cp)) swap_frame();
}

void invalidate_textures(uint32_t address, uint32_t size) {
    if (surfaces->targets.empty()) return;
    if (size && uint64_t(address) + size <= 0x02000000 && mapped_memory(0xF4000000 + address, size))
        address += 0xF4000000;
    gx2::renderer().invalidate(gx2::kInvalidateTexture, address, size);
}

void invalidate_host_range(uint32_t address, uint32_t size) {
    if (surfaces->targets.empty()) return;
    if (size && uint64_t(address) + size <= 0x02000000 && mapped_memory(0xF4000000 + address, size))
        address += 0xF4000000;
    gx2::renderer().invalidate_host_range(address, size);
}

void invalidate_texture_cache() {
    if (!surfaces->targets.empty()) gx2::renderer().invalidate_texture_cache();
}

uint64_t submit_work(bool wait) { return surfaces->rendered ? gx2::renderer().submit_work(wait) : 0; }
uint64_t completed_work() { return gx2::renderer().completed_work(); }
uint64_t submitted_work() { return gx2::renderer().submitted_work(); }
std::unique_ptr<WorkWait> make_work_wait() { return gx2::renderer().make_work_wait(); }
void request_stream_publish() {
    if (surfaces->rendered) gx2::renderer().request_stream_publish();
}
bool has_pending_stream_publishes() { return surfaces->rendered && gx2::renderer().has_pending_stream_publishes(); }
void publish_completed_stream_outputs(uint64_t done) {
    if (surfaces->rendered) gx2::renderer().publish_completed_stream_outputs(done);
}
StreamCallbacks stream_callbacks() {
    return {request_stream_publish, publish_completed_stream_outputs,
            [](uint32_t address, uint32_t size) {
                if (surfaces->rendered) gx2::renderer().invalidate(gx2::kInvalidateCpu, address, size);
            },
            invalidate_host_range};
}
void wait_work() { submit_work(true); }
bool speculative_retirement() { return gx2::vk::speculative_retirement(); }
bool keep_awake() { return gx2::vk::keep_awake(); }
std::optional<uint64_t> sample_occlusion(bool begin) {
    surfaces->rendered = true;
    return gx2::renderer().sample_occlusion(begin);
}
std::optional<OcclusionSample> queue_occlusion(bool begin) {
    surfaces->rendered = true;
    auto sample = gx2::renderer().queue_occlusion(begin);
    if (!sample) return {};
    return OcclusionSample{sample->work, sample->samples, std::move(sample->state), sample->resolve};
}
void reset_occlusion() {
    if (surfaces->rendered) gx2::renderer().reset_occlusion();
}
std::vector<SavedTarget> store_targets() {
    std::vector<SavedTarget> saved;
    if (!surfaces->rendered) return saved;
    if (const unsigned failed = gx2::renderer().store_targets(saved))
        log_line("Latte capture: %u render targets have no guest memory form and are missing", failed);
    for (const auto &[address, s] : surfaces->targets)
        if (mapped_memory(s.image, s.image_size) && (!s.mipmap_size || mapped_memory(s.mipmaps, s.mipmap_size)))
            saved.push_back({SavedTarget::Described, address, std::bit_cast<std::array<uint32_t, 29>>(s), {}});
    for (auto address : surfaces->multisample_depth) saved.push_back({SavedTarget::MultisampleDepth, address, {}, {}});
    return saved;
}
void load_targets(std::span<const SavedTarget> saved) {
    surfaces->targets.clear();
    surfaces->multisample_depth.clear();
    std::vector<SavedTarget> images;
    for (const auto &from : saved) {
        if (from.kind == SavedTarget::Described)
            surfaces->targets[from.address] = std::bit_cast<gx2::Surface>(from.surface);
        else if (from.kind == SavedTarget::MultisampleDepth) surfaces->multisample_depth.insert(from.address);
        else images.push_back(from);
    }
    surfaces->rendered |= !images.empty();
    if (const unsigned failed = gx2::renderer().load_targets(images))
        log_line("Latte replay: %u render targets could not be loaded and start cleared", failed);
    for (unsigned i = 0; i < 2; ++i) surfaces->flips[i] = surfaces->examined_flips[i] = 0;
}
void set_work_publisher(void (*publish)()) { gx2::renderer().set_work_publisher(publish); }

namespace {
std::atomic<void (*)()> g_cp_lock{nullptr};
std::atomic<void (*)()> g_cp_unlock{nullptr};
struct ScopedCpPause {
    void (*unlock)(){};
    ScopedCpPause() {
        auto lock = g_cp_lock.load(std::memory_order_acquire);
        unlock = g_cp_unlock.load(std::memory_order_acquire);
        if (lock && unlock) lock();
        else unlock = nullptr;
    }
    ~ScopedCpPause() {
        if (unlock) unlock();
    }
};
} // namespace

void set_cp_lock(void (*lock)(), void (*unlock)()) {
    g_cp_unlock.store(unlock, std::memory_order_release);
    g_cp_lock.store(lock, std::memory_order_release);
}

void release_bucket() {
    ScopedCpPause pause;
    saved_bucket = surfaces->rendered;
    if (saved_bucket)
        gx2::renderer().store_surfaces(kernel::kBucketBase + kernel::kBucketFreeAreaSize,
                                       kernel::kBucketSize - kernel::kBucketFreeAreaSize);
}

void acquire_bucket() {
    ScopedCpPause pause;
    if (!std::exchange(saved_bucket, false) && !surfaces->rendered) return;
    uint32_t start = kernel::kBucketBase + kernel::kBucketFreeAreaSize;
    gx2::renderer().discard_surfaces(kernel::kBucketBase, kernel::kBucketFreeAreaSize);
    auto imported = gx2::renderer().acquire_surfaces(start, kernel::kBucketSize - kernel::kBucketFreeAreaSize);
    surfaces->targets.erase_if([=](const auto &entry) {
        return entry.first >= kernel::kBucketBase && entry.first < kernel::kBucketBase + kernel::kBucketSize;
    });
    auto &depth = surfaces->multisample_depth;
    for (auto it = depth.begin(); it != depth.end();) {
        if (*it >= kernel::kBucketBase && *it < kernel::kBucketBase + kernel::kBucketSize) it = depth.erase(it);
        else ++it;
    }
    for (const auto &s : imported) {
        if (s.use & 4) surfaces->multisample_depth.insert(s.image);
        else surfaces->targets[s.image] = s;
    }
    surfaces->rendered |= !imported.empty();
}
}
