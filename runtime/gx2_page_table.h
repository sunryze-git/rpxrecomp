#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace gx2 {

enum class PageKind { ColorTarget, DepthTarget, Texture, StreamOut, DisplayList, Dynamic, StaticGeom, Count };

class GuestPageTable {
public:
    using Kind = PageKind;
    static constexpr uint32_t kKindCount = uint32_t(Kind::Count);
    static constexpr uint32_t page_size = 4096, block_pages = 1024, group_pages = 64;
    static constexpr uint32_t page_count = 1u << 20;
    using PageRange = std::pair<uint32_t, uint64_t>; // Half-open guest byte range.
private:
    struct PageBlock {
        uint64_t dirty_epoch[block_pages]{};
        uint64_t group_dirty_epoch[block_pages / group_pages]{};
        uint64_t flag_bits[kKindCount][block_pages / group_pages]{};
        uint16_t refs[kKindCount][block_pages]{};
        uint64_t armed_dl_bits[block_pages / group_pages]{};
        uint16_t armed_dl_refs[block_pages]{};
        uint64_t hot_disarmed_bits[block_pages / group_pages]{};
        uint64_t last_write_frame[block_pages]{};
        uint8_t write_streak[block_pages]{};
    };
    std::array<std::unique_ptr<PageBlock>, page_count / block_pages> blocks;
    std::vector<uint16_t> allocated;
    std::vector<PageRange> static_ranges;
    bool ranges_changed{};
    std::atomic<uint64_t> list_epoch{};
    std::atomic<uint64_t> geom_epoch{1};
    std::atomic<uint64_t> dyn_mark_epoch{1};
    std::atomic<uint64_t> dyn_reset_epoch{1};

    PageBlock &ensure(uint32_t page) {
        const uint16_t i = page / block_pages;
        if (!blocks[i]) {
            auto block = std::make_unique<PageBlock>();
            allocated.insert(std::lower_bound(allocated.begin(), allocated.end(), i), i);
            blocks[i] = std::move(block);
        }
        return *blocks[i];
    }

    static uint32_t end_page(uint32_t addr, uint64_t size) {
        if (!size) return addr / page_size;
        const uint64_t end = uint64_t(addr) + std::min(size, (uint64_t{1} << 32) - addr);
        return uint32_t((end + page_size - 1) / page_size);
    }
    static uint64_t mask(uint32_t first, uint32_t end) {
        return (~uint64_t{} << (first % 64)) & (~uint64_t{} >> (63 - (end - 1) % 64));
    }
    void change_flags(uint32_t addr, uint64_t size, Kind kind, bool add, bool arm_dl = true) {
        const auto k = uint32_t(kind);
        const auto end = end_page(addr, size);
        for (uint32_t p = addr / page_size; p < end;) {
            auto *block = add ? &ensure(p) : blocks[p / block_pages].get();
            const auto limit = std::min(end, (p / block_pages + 1) * block_pages);
            if (!block) {
                p = limit;
                continue;
            }
            for (; p < limit; ++p) {
                const auto i = p % block_pages;
                auto &refs = block->refs[k][i];
                auto &bits = block->flag_bits[k][i / group_pages];
                const uint64_t bit = uint64_t{1} << (i % group_pages);
                if (kind == Kind::DisplayList && arm_dl) {
                    auto &dl_refs = block->armed_dl_refs[i];
                    auto &dl_bits = block->armed_dl_bits[i / group_pages];
                    if (add) {
                        if (dl_refs != UINT16_MAX && ++dl_refs == 1) {
                            dl_bits |= bit;
                            ranges_changed = true;
                        }
                    } else if (dl_refs && dl_refs != UINT16_MAX && --dl_refs == 0) {
                        dl_bits &= ~bit;
                        ranges_changed = true;
                    }
                }
                if (add) {
                    // Saturation must never turn a presence check into a false negative.
                    if (refs == UINT16_MAX) continue;
                    if (++refs != 1) continue;
                    bits |= bit;
                } else {
                    if (!refs || refs == UINT16_MAX || --refs) continue;
                    bits &= ~bit;
                }
                if (kind == Kind::StaticGeom) ranges_changed = true;
            }
        }
    }

public:
    size_t allocated_blocks() const { return allocated.size(); }
    void clear() {
        for (auto i : allocated) blocks[i].reset();
        allocated.clear();
        static_ranges.clear();
        ranges_changed = false;
        list_epoch.fetch_add(1, std::memory_order_release);
        geom_epoch.fetch_add(1, std::memory_order_release);
        dyn_mark_epoch.fetch_add(1, std::memory_order_release);
        dyn_reset_epoch.fetch_add(1, std::memory_order_release);
    }
    bool range_has_flag(uint32_t addr, uint64_t size, Kind kind) const {
        const auto end = end_page(addr, size);
        for (uint32_t p = addr / page_size; p < end;) {
            const auto &block = blocks[p / block_pages];
            if (!block) {
                p = (p / block_pages + 1) * block_pages;
                continue;
            }
            const auto limit = std::min(end, (p / group_pages + 1) * group_pages);
            if (block->flag_bits[uint32_t(kind)][p % block_pages / group_pages] & mask(p, limit)) return true;
            p = limit;
        }
        return false;
    }
    // Whether this kind is the only owner of the page.
    bool page_has_only(uint32_t page, Kind kind) const {
        if (page >= page_count || !blocks[page / block_pages]) return false;
        const auto &flags = blocks[page / block_pages]->flag_bits;
        const auto g = page % block_pages / group_pages;
        for (uint32_t k = 0; k < kKindCount; ++k)
            if (bool(flags[k][g] >> (page % group_pages) & 1) != (k == uint32_t(kind))) return false;
        return true;
    }
    void add_flag_range(uint32_t addr, uint64_t size, Kind kind) { change_flags(addr, size, kind, true); }
    void remove_flag_range(uint32_t addr, uint64_t size, Kind kind) { change_flags(addr, size, kind, false); }
    void add_display_list_logical(uint32_t addr, uint64_t size) {
        change_flags(addr, size, Kind::DisplayList, true, false);
    }
    void remove_display_list_logical(uint32_t addr, uint64_t size) {
        change_flags(addr, size, Kind::DisplayList, false, false);
    }
    void add_armed_dl_page(uint32_t page) {
        if (page >= page_count) return;
        auto &block = ensure(page);
        const auto i = page % block_pages;
        auto &refs = block.armed_dl_refs[i];
        if (refs != UINT16_MAX && ++refs == 1) {
            block.armed_dl_bits[i / group_pages] |= uint64_t{1} << (i % group_pages);
            ranges_changed = true;
        }
    }
    void remove_armed_dl_page(uint32_t page) {
        if (page >= page_count) return;
        auto *block = blocks[page / block_pages].get();
        if (!block) return;
        const auto i = page % block_pages;
        auto &refs = block->armed_dl_refs[i];
        if (refs && refs != UINT16_MAX && --refs == 0) {
            block->armed_dl_bits[i / group_pages] &= ~(uint64_t{1} << (i % group_pages));
            ranges_changed = true;
        }
    }
    void set_page_hot_disarmed(uint32_t page, bool disarmed) {
        if (page >= page_count) return;
        auto *block = disarmed ? &ensure(page) : blocks[page / block_pages].get();
        if (!block) return;
        const auto i = page % block_pages;
        const auto g = i / group_pages;
        const uint64_t bit = uint64_t{1} << (i % group_pages);
        const bool had = (block->hot_disarmed_bits[g] & bit) != 0;
        if (had == disarmed) return;
        if (disarmed) block->hot_disarmed_bits[g] |= bit;
        else block->hot_disarmed_bits[g] &= ~bit;
        if (block->flag_bits[uint32_t(Kind::StaticGeom)][g] & bit) {
            ranges_changed = true;
            if (disarmed) geom_epoch.fetch_add(1, std::memory_order_release);
        }
    }
    bool range_has_armed_static(uint32_t addr, uint64_t size) const {
        const auto end = end_page(addr, size);
        for (uint32_t p = addr / page_size; p < end;) {
            const auto &block = blocks[p / block_pages];
            if (!block) {
                p = (p / block_pages + 1) * block_pages;
                continue;
            }
            const auto limit = std::min(end, (p / group_pages + 1) * group_pages);
            const auto g = p % block_pages / group_pages;
            const uint64_t bits = (block->flag_bits[uint32_t(Kind::StaticGeom)][g] & ~block->hot_disarmed_bits[g]) |
                                  block->armed_dl_bits[g];
            if (bits & mask(p, limit)) return true;
            p = limit;
        }
        return false;
    }
    void clear_display_lists() {
        for (auto i : allocated) {
            auto &block = *blocks[i];
            std::ranges::fill(block.flag_bits[uint32_t(Kind::DisplayList)], 0);
            std::ranges::fill(block.refs[uint32_t(Kind::DisplayList)], 0);
            std::ranges::fill(block.armed_dl_bits, 0);
            std::ranges::fill(block.armed_dl_refs, 0);
        }
        ranges_changed = true;
        list_epoch.fetch_add(1, std::memory_order_release);
    }

    // Page numbers are half-open, as in PAGEMAP_SCAN.
    void mark_dirty_pages(uint32_t first, uint32_t last, uint64_t epoch, bool logical_dl = false) {
        last = std::min(last, page_count);
        bool changed_list = false, changed_geom = false;
        while (first < last) {
            auto &block = ensure(first);
            const auto limit = std::min(last, (first / group_pages + 1) * group_pages);
            const auto g = first % block_pages / group_pages;
            const auto m = mask(first, limit);
            const auto flags = logical_dl ? block.flag_bits[uint32_t(Kind::DisplayList)][g] : block.armed_dl_bits[g];
            changed_list |= (flags & m) != 0;
            changed_geom |= (block.flag_bits[uint32_t(Kind::StaticGeom)][g] & m) != 0;
            auto &group = block.group_dirty_epoch[g];
            group = std::max(group, epoch);
            for (; first < limit; ++first) {
                auto &page = block.dirty_epoch[first % block_pages];
                page = std::max(page, epoch);
            }
        }
        if (changed_list) list_epoch.fetch_add(1, std::memory_order_release);
        if (changed_geom) geom_epoch.fetch_add(1, std::memory_order_release);
    }
    uint64_t display_list_epoch() const { return list_epoch.load(std::memory_order_acquire); }
    uint64_t static_geom_epoch() const { return geom_epoch.load(std::memory_order_acquire); }
    uint64_t dynamic_mark_epoch() const { return dyn_mark_epoch.load(std::memory_order_acquire); }
    uint64_t dynamic_reset_epoch() const { return dyn_reset_epoch.load(std::memory_order_acquire); }
    void bump_static_geom_epoch() { geom_epoch.fetch_add(1, std::memory_order_release); }
    uint64_t page_dirty_epoch(uint32_t addr) const {
        const auto p = addr / page_size;
        const auto &block = blocks[p / block_pages];
        return block ? block->dirty_epoch[p % block_pages] : 0;
    }
    uint64_t range_max_dirty_epoch(uint32_t addr, uint64_t size) const {
        uint64_t result = 0;
        const auto end = end_page(addr, size);
        for (uint32_t p = addr / page_size; p < end;) {
            const auto &block = blocks[p / block_pages];
            if (!block) {
                p = (p / block_pages + 1) * block_pages;
                continue;
            }
            const auto limit = std::min(end, (p / group_pages + 1) * group_pages);
            const auto group = block->group_dirty_epoch[p % block_pages / group_pages];
            if (group > result) {
                if (limit - p == group_pages) result = group;
                else {
                    const auto *begin = block->dirty_epoch + p % block_pages;
                    result = std::max(result, *std::max_element(begin, begin + (limit - p)));
                }
            }
            p = limit;
        }
        return result;
    }

    bool is_dynamic(uint32_t addr) const { return range_has_flag(addr, 1, Kind::Dynamic); }
    void mark_dynamic(uint32_t addr, uint64_t size) {
        if (range_has_flag(addr, size, Kind::StaticGeom)) geom_epoch.fetch_add(1, std::memory_order_release);
        bool marked = false;
        const auto end = end_page(addr, size);
        for (uint32_t p = addr / page_size; p < end; ++p) {
            if (!is_dynamic(p * page_size)) {
                add_flag_range(p * page_size, 1, Kind::Dynamic);
                marked = true;
            }
        }
        if (marked) dyn_mark_epoch.fetch_add(1, std::memory_order_release);
    }
    // Count verified content changes only. Writes to a neighbor on the same page don't qualify.
    bool note_write(uint32_t addr, uint64_t size, uint64_t frame) {
        bool dynamic = false;
        const auto end = end_page(addr, size);
        for (uint32_t p = addr / page_size; p < end; ++p) {
            auto &block = ensure(p);
            const auto i = p % block_pages;
            auto &last = block.last_write_frame[i];
            auto &streak = block.write_streak[i];
            if (!streak || last != frame) {
                last = frame;
                if (streak < 2) ++streak;
            }
            if (streak == 2) dynamic = true;
        }
        if (dynamic) mark_dynamic(addr, size);
        return dynamic;
    }
    void reset_dynamic(uint32_t addr, uint64_t size) {
        bool cleared = false;
        const auto end = end_page(addr, size);
        for (uint32_t p = addr / page_size; p < end; ++p) {
            if (auto &block = blocks[p / block_pages]) {
                block->write_streak[p % block_pages] = 0;
                block->last_write_frame[p % block_pages] = 0;
                if (is_dynamic(p * page_size)) {
                    remove_flag_range(p * page_size, 1, Kind::Dynamic);
                    cleared = true;
                }
            }
        }
        if (cleared) dyn_reset_epoch.fetch_add(1, std::memory_order_release);
    }

    // Build runs only when a page gains its first static watch or loses its last one.
    std::span<const PageRange> tracked_static_ranges() {
        if (!ranges_changed) return static_ranges;
        static_ranges.clear();
        for (auto i : allocated) {
            const auto &block = *blocks[i];
            const auto &groups = block.flag_bits;
            for (uint32_t g = 0; g < block_pages / group_pages; ++g) {
                uint64_t bits =
                    (groups[uint32_t(Kind::StaticGeom)][g] & ~block.hot_disarmed_bits[g]) | block.armed_dl_bits[g];
                while (bits) {
                    const uint32_t first = std::countr_zero(bits);
                    const uint32_t count = std::countr_one(bits >> first);
                    const uint32_t addr = (i * block_pages + g * group_pages + first) * page_size;
                    const uint64_t end = uint64_t(addr) + count * page_size;
                    if (!static_ranges.empty() && static_ranges.back().second == addr)
                        static_ranges.back().second = end;
                    else static_ranges.emplace_back(addr, end);
                    bits &= ~mask(first, first + count);
                }
            }
        }
        ranges_changed = false;
        return static_ranges;
    }
};

}
