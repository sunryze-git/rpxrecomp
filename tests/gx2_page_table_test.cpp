#include "gx2_flat_map.h"
#include "gx2_frame_arena.h"
#include "gx2_page_table.h"
#include <cassert>
#include <cstdlib>
#include <new>
#include <random>
#include <unordered_map>

static size_t allocations;

void *operator new(size_t size) {
    ++allocations;
    if (void *ptr = std::malloc(size ? size : 1)) return ptr;
    throw std::bad_alloc();
}
[[gnu::noinline]] void operator delete(void *ptr) noexcept { std::free(ptr); }
[[gnu::noinline]] void operator delete(void *ptr, size_t) noexcept { std::free(ptr); }

namespace {
using namespace gx2;
struct Collision {
    size_t operator()(int) const { return 127; }
};

void frame_storage() {
    struct alignas(128) Wide {
        uint32_t value;
    };
    FrameArena arena(64);
    auto *first = arena.alloc<uint32_t>();
    *first = 123;
    auto wide = arena.span<Wide>(23);
    assert(!(uintptr_t(wide.data()) % alignof(Wide)) && wide.back().value == 0);
    wide.back().value = 42;
    assert(*first == 123 && !arena.alloc<int>(0));
    auto before = allocations;
    for (int i = 0; i < 100; ++i) {
        arena.reset();
        auto *word = arena.alloc<uint32_t>();
        auto next = arena.span<Wide>(23);
        assert(word == first && !*word && next.data() == wide.data() && !next.back().value);
        next.back().value = 42;
    }
    SmallVector<std::pair<uint32_t, uint64_t>, 8> ranges;
    for (unsigned i = 0; i < 8; ++i) ranges.emplace_back(i, i + 1);
    auto copy = ranges;
    copy.erase(copy.begin() + 2, copy.begin() + 5);
    copy.insert(copy.begin() + 2, {3, 4});
    assert(copy.size() == 6 && copy[2].first == 3 && copy[3].first == 5 && ranges[2].first == 2);
    assert(allocations == before);
    ranges.insert(ranges.begin() + 4, {42, 43});
    assert(ranges.size() == 9 && ranges[4].first == 42 && ranges.back().first == 7);
    before = allocations;
    ranges.clear();
    for (unsigned i = 0; i < 10; ++i) ranges.emplace_back(i, i + 1);
    assert(allocations == before && ranges.size() == 10 && ranges.back().first == 9);
    ranges.erase(ranges.begin(), ranges.end());
    assert(ranges.empty());
}

void flat_tables() {
    FlatMap<int, std::unique_ptr<int>, Collision> map;
    map.reserve(64);
    for (int i = 0; i < 100; ++i) assert(map.try_emplace(i, std::make_unique<int>(i)).second);
    for (int i = 0; i < 100; i += 2) assert(map.erase(i));
    for (int i = 1; i < 100; i += 2) {
        auto [it, added] = map.try_emplace(i, nullptr);
        assert(!added && *it->second == i);
    }
    for (int i = 0; i < 100; i += 2) map[i] = std::make_unique<int>(i);
    map.reserve(1024);
    int sum = 0;
    for (const auto &[key, value] : std::as_const(map)) {
        assert(*value == key);
        sum += key;
    }
    assert(sum == 4950);
    assert(map.erase_if([](const auto &item) { return item.first < 75; }) == 75);
    map.clear();
    assert(map.empty() && map.begin() == map.end());

    FlatSet<int, Collision> set;
    for (int i = 0; i < 300; ++i) {
        assert(set.insert(i).second && !set.insert(i).second);
        if (i >= 10) assert(set.erase(i - 10) && !set.contains(i - 10));
    }
    assert(set.size() == 10 && *set.find(299) == 299);
    for (int i : set) assert(i >= 290 && i < 300);
    for (auto it = set.begin(); it != set.end();) it = set.erase(it);
    assert(set.empty());
    set.insert(42);
    set.clear();
    assert(set.empty());

    std::mt19937 rng(7);
    FlatMap<int, int> actual;
    std::unordered_map<int, int> expected;
    for (int n = 0; n < 50000; ++n) {
        const int k = rng() % 512;
        if (rng() & 1) assert(actual.erase(k) == expected.erase(k));
        else assert(actual.try_emplace(k, n).second == expected.try_emplace(k, n).second);
        assert(actual.size() == expected.size());
        auto it = actual.find(k);
        assert((it != actual.end()) == expected.contains(k));
        if (it != actual.end()) assert(it->second == expected.at(k));
    }
}

struct Object {
    static inline unsigned live{};
    int value;
    explicit Object(int v) : value(v) { ++live; }
    ~Object() { --live; }
    Object(const Object &) = delete;
};

void slab_reuse() {
    {
        SlabMap<int, Object> stable;
        auto *saved = stable.try_emplace(1, 7).first;
        for (int i = 2; i < 4096; ++i) stable.try_emplace(i, i);
        assert(stable.get(1) == saved && saved->value == 7);
        stable.erase(1);
        assert(stable.try_emplace(1, 9).first == saved && saved->value == 9);
        stable.clear();
        assert(!Object::live);
    }
    SlabPool<Object> pool;
    FlatMap<int, Object *> map;
    Object *first = pool.create(0);
    map[0] = first;
    for (int n = 1; n < 4096; ++n) map[n] = pool.create(n);
    map.reserve(16384);
    assert(map.find(0)->second == first && first->value == 0);
    for (auto &[key, ptr] : map) {
        assert(ptr->value == key);
        pool.destroy(ptr);
    }
    assert(!Object::live);
    map.clear();
    const auto before = allocations;
    for (int n = 0; n < 4096; ++n) map[n] = pool.create(n);
    assert(allocations == before && Object::live == 4096);
}

void guest_pages() {
    GuestPageTable pages;
    constexpr uint32_t page = 4096, group = 64 * page, block = 1024 * page;
    constexpr uint64_t all = uint64_t{1} << 32;
    assert(!pages.range_has_flag(0, all, PageKind::Texture));
    assert(!pages.range_max_dirty_epoch(0, all) && !pages.allocated_blocks());
    pages.add_flag_range(17, 0, PageKind::Texture);
    assert(!pages.allocated_blocks());
    for (uint32_t k = 0; k < GuestPageTable::kKindCount; ++k) {
        const auto kind = PageKind(k);
        pages.add_flag_range(block - 1, 2, kind);
        assert(pages.allocated_blocks() == 2);
        assert(pages.range_has_flag(block - page, 1, kind) && pages.range_has_flag(block + page - 1, 1, kind));
        assert(!pages.range_has_flag(0, block - page, kind) && !pages.range_has_flag(block + page, block, kind));
        assert(!pages.range_has_flag(block - 1, 0, kind));
        pages.add_flag_range(block, 1, kind);
        pages.remove_flag_range(block - 1, 2, kind);
        assert(!pages.range_has_flag(block - 1, 1, kind) && pages.range_has_flag(block, 1, kind));
        pages.remove_flag_range(block, 1, kind);
        assert(!pages.range_has_flag(0, all, kind));
    }
    pages.add_flag_range(UINT32_MAX, 16, PageKind::DisplayList);
    assert(pages.allocated_blocks() == 3 && pages.range_has_flag(UINT32_MAX, 1, PageKind::DisplayList));
    assert(!pages.range_has_flag(0, page, PageKind::DisplayList));
    pages.mark_dirty_pages(63, 66, 7);
    pages.mark_dirty_pages(65, 66, 11);
    pages.mark_dirty_pages(63, 66, 5);
    assert(pages.page_dirty_epoch(group - 1) == 7 && pages.page_dirty_epoch(group + page) == 11);
    assert(pages.range_max_dirty_epoch(group - 1, 2) == 7);
    assert(pages.range_max_dirty_epoch(group, group) == 11);
    assert(pages.range_max_dirty_epoch(group + 2 * page, group) == 0);
    pages.mark_dirty_pages(1023, 1025, 13);
    assert(pages.range_max_dirty_epoch(block - 1, 2) == 13);
    pages.mark_dirty_pages((1u << 20) - 1, 1u << 20, 17);
    assert(pages.range_max_dirty_epoch(UINT32_MAX, 1) == 17 && pages.range_max_dirty_epoch(0, all) == 17);

    pages.add_flag_range(block, group, PageKind::StaticGeom);
    pages.add_flag_range(block - group, group, PageKind::StaticGeom);
    pages.add_flag_range(UINT32_MAX, 1, PageKind::StaticGeom);
    auto runs = pages.tracked_static_ranges();
    assert(runs.size() == 2 && runs[0].first == block - group && runs[0].second == block + group);
    assert(runs[1].second == all);
    pages.remove_flag_range(block, 1, PageKind::StaticGeom);
    assert(pages.tracked_static_ranges().size() == 3);
    pages.add_flag_range(block, page * 2, PageKind::DisplayList);
    assert(pages.tracked_static_ranges().size() == 2);
    pages.remove_flag_range(block, 1, PageKind::DisplayList);
    assert(pages.tracked_static_ranges().size() == 3);
    pages.clear_display_lists();
    assert(pages.tracked_static_ranges().size() == 3 && !pages.range_has_flag(0, all, PageKind::DisplayList));
    // Hot-disarmed StaticGeom and disarmed DisplayList stay logically flagged while leaving armed ranges.
    pages.set_page_hot_disarmed(block / page, true);
    assert(pages.range_has_flag(block + page, page, PageKind::StaticGeom));
    assert(pages.range_has_armed_static(block + page, page));
    pages.set_page_hot_disarmed(block / page + 1, true);
    assert(!pages.range_has_armed_static(block + page, page));
    assert(pages.range_has_flag(block + page, page, PageKind::StaticGeom));
    pages.set_page_hot_disarmed(block / page, false);
    pages.set_page_hot_disarmed(block / page + 1, false);
    pages.add_display_list_logical(2 * block, page);
    assert(pages.range_has_flag(2 * block, page, PageKind::DisplayList));
    assert(!pages.range_has_armed_static(2 * block, page));
    const uint64_t ep0 = pages.display_list_epoch();
    const uint64_t gp0 = pages.static_geom_epoch();
    pages.mark_dirty_pages(2 * block / page, 2 * block / page + 1, 99, false);
    assert(pages.display_list_epoch() == ep0);
    assert(pages.static_geom_epoch() == gp0);
    pages.mark_dirty_pages(2 * block / page, 2 * block / page + 1, 100, true);
    assert(pages.display_list_epoch() == ep0 + 1);
    assert(pages.static_geom_epoch() == gp0);
    // Marking a StaticGeom page dirty or hot-disarmed bumps static_geom_epoch.
    pages.mark_dirty_pages(block / page + 1, block / page + 2, 102, false);
    assert(pages.static_geom_epoch() == gp0 + 1);
    pages.set_page_hot_disarmed(block / page + 1, true);
    assert(pages.static_geom_epoch() == gp0 + 2);
    pages.set_page_hot_disarmed(block / page + 1, false);
    assert(pages.static_geom_epoch() == gp0 + 2);
    pages.add_armed_dl_page(2 * block / page);
    assert(pages.range_has_armed_static(2 * block, page));
    pages.mark_dirty_pages(2 * block / page, 2 * block / page + 1, 101, false);
    assert(pages.display_list_epoch() == ep0 + 2);
    pages.remove_armed_dl_page(2 * block / page);
    pages.remove_display_list_logical(2 * block, page);
    assert(!pages.range_has_flag(2 * block, page, PageKind::DisplayList));
    const uint64_t dm0 = pages.dynamic_mark_epoch();
    const uint64_t dr0 = pages.dynamic_reset_epoch();
    assert(!pages.note_write(block - 2, 4, 1) && !pages.note_write(block - 2, 4, 1));
    assert(pages.dynamic_mark_epoch() == dm0 && pages.dynamic_reset_epoch() == dr0);
    assert(pages.note_write(block - 2, 4, 2));
    assert(pages.is_dynamic(block - 1) && pages.is_dynamic(block));
    assert(pages.dynamic_mark_epoch() == dm0 + 1 && pages.dynamic_reset_epoch() == dr0);
    pages.mark_dynamic(block - 2, 4);
    assert(pages.dynamic_mark_epoch() == dm0 + 1);
    pages.reset_dynamic(block - 2, 4);
    assert(!pages.is_dynamic(block) && !pages.note_write(block - 2, 4, 3));
    assert(pages.dynamic_reset_epoch() == dr0 + 1);
    pages.reset_dynamic(block - 2, 4);
    assert(pages.dynamic_reset_epoch() == dr0 + 1);
    pages.clear();
    assert(pages.dynamic_mark_epoch() > dm0 + 1 && pages.dynamic_reset_epoch() > dr0 + 1);
    assert(!pages.allocated_blocks() && pages.tracked_static_ranges().empty() && !pages.range_max_dirty_epoch(0, all));
}
}

int main() {
    frame_storage();
    flat_tables();
    slab_reuse();
    assert(!Object::live);
    guest_pages();
}
