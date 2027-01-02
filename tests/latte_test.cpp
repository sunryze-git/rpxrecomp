// Big-endian guest packet streams, including a CPU-owned fence inside a display list.
#include "gx2_frame_stats.h"
#include "gx2_texture_tracker.h"
#include "latte_cp.h"
#include "latte_indices.h"
#include "latte_stats.h"
#include "platform.h"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <numeric>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

using latte::Result;
__thread uint8_t *ppc_mem;
void ppc_no_process(const char *) { std::abort(); }
namespace {
void automatic_quads() {
    latte::IndexScratch scratch;
    std::vector<uint32_t> generated;
    for (bool strip : {false, true})
        for (bool last : {false, true}) {
            for (uint32_t offset : {0u, 7u, UINT32_MAX - 3})
                for (uint32_t count = 1; count <= 13; ++count) {
                    std::vector<uint32_t> input(count);
                    std::iota(input.begin(), input.end(), offset);
                    const auto largest = *std::max_element(input.begin(), input.end());
                    latte::assemble_indices(input, strip ? 0x14 : 0x13, last, scratch);
                    assert(latte::assemble_auto_quads(generated, count, offset, strip, last) == largest);
                    assert(generated == input);
                }
        }
}

void performance_overlay() {
    gx2::vk::FrameStats stats;
    CafeUiPerformance sample;
    auto flip = [&](uint64_t interval) {
        stats.record(interval, 42, 1000000, 2000000, 3000000, 4000000, 5, 9, 6, 7, 8, 1024, 512, 2, 500000);
    };
    stats.poll(true, sample);
    flip(1000000000);
    flip(10000000);
    flip(30000000);
    stats.poll(true, sample);
    assert(sample.frames == 2 && sample.elapsed == 40000000 && sample.longest == 30000000);
    assert(sample.draws == 84 && sample.draw_cpu == 2000000 && sample.draw_time == 4000000);
    assert(sample.waits == 6000000 && sample.readback == 8000000 && sample.submits == 10);
    assert(sample.flushes == 18);
    assert(sample.stages == 12 && sample.pipelines == 14 && sample.deferred == 16);
    assert(sample.uploaded == 2048 && sample.downloaded == 1024 && sample.cached == 4);
    assert(sample.gpu_time == 1000000);
    stats.poll(true, sample);
    assert(!sample.frames && sample.count == 2 && sample.intervals[1] == 30000000);
    for (unsigned i = 1; i <= sample.capacity + 3; ++i) flip(i);
    stats.poll(true, sample);
    assert(sample.count == sample.capacity && sample.frames == sample.capacity + 3);
    for (unsigned i = 0; i < sample.count; ++i) assert(sample.intervals[i] == i + 4);
    assert(sample.percentile(99) == 122 && sample.percentile(1) == 5);
    // 1 to 100 ms intervals in shuffled order: nearest rank, so the 99th of 100 is 99 ms.
    stats.poll(false, sample);
    stats.poll(true, sample);
    flip(1);
    for (unsigned i = 0; i < 100; ++i) flip((i * 37 % 100 + 1) * 1000000ull);
    stats.poll(true, sample);
    assert(sample.count == 100);
    assert(sample.percentile(99) == 99000000 && sample.percentile(50) == 50000000);
    assert(sample.percentile(100) == 100000000 && sample.percentile(1) == 1000000);
    assert(sample.percentile(0) == 1000000);
    stats.poll(false, sample);
    assert(CafeUiPerformance{}.percentile(99) == 0);
    stats.poll(true, sample);
    flip(1);
    flip(1);
    flip(7);
    stats.poll(true, sample);
    assert(sample.count == 2 && sample.percentile(99) == 7 && sample.percentile(1) == 1);
    flip(10000000);
    stats.poll(false, sample);
    assert(!stats.enabled && !sample.count);
    stats.poll(true, sample);
    flip(10000000);
    stats.poll(true, sample);
    assert(!sample.frames && !sample.count);
}

alignas(4096) uint8_t ram[0x20000];
unsigned map_calls;
uint8_t *map(uint32_t address, uint32_t bytes) {
    ++map_calls;
    return uint64_t(address) + bytes <= 4096 ? ram + address : nullptr;
}
uint8_t *list_map(uint32_t address, uint32_t bytes) {
    return uint64_t(address) + bytes <= sizeof ram ? ram + address : nullptr;
}
uint64_t clock_value() { return 0x1122334455667788ull; }
uint32_t load(uint32_t addr) {
    uint32_t v;
    memcpy(&v, ram + addr, 4);
    return __builtin_bswap32(v);
}
uint32_t put(uint32_t addr, std::initializer_list<uint32_t> words) {
    for (uint32_t v : words) {
        v = __builtin_bswap32(v);
        memcpy(ram + addr, &v, 4);
        addr += 4;
    }
    return words.size();
}
void submit(latte::Processor &cp, std::initializer_list<uint32_t> words) {
    uint64_t stamp;
    const auto count = put(0, words);
    assert(cp.submit({ram, count * 4}, 0x20200000, stamp));
}

struct ListFixture {
    gx2::GuestPageTable pages;
    gx2::WriteTracker writes{ram, &pages};
    gx2::RenderLock lock;
    std::shared_ptr<gx2::DisplayListTracker> tracker = std::make_shared<gx2::DisplayListTracker>(pages, writes, lock);
    bool watched(uint32_t addr) const { return pages.range_has_flag(addr, 1, gx2::PageKind::DisplayList); }
};

// What the CPU wrote before a page was watched is not a new write, whatever the system remembers of it.
void writes_before_watching() {
    using Writes = gx2::WriteTracker;
    constexpr uint32_t page = gx2::kBlockBytes;
    // The tracker on Windows only sees writes to memory from reserve_fixed. ASan uses lower addresses.
    uint8_t *memory = platform::reserve_fixed(0x300000000000, 4 * page);
    assert(memory && platform::commit(memory, 4 * page));
    {
        gx2::GuestPageTable pages;
        Writes writes{memory, &pages};
        uint64_t seen;
        memset(memory, 1, 4 * page);
        if (!writes.is_available()) {
            puts("latte_test: write tracking unavailable");
        } else {
            assert(writes.track({page, page}, &seen, Writes::WatchKind::Target));
            assert(!writes.page_epoch(page) && !pages.page_dirty_epoch(page));
            // A watch that grows over old writes keeps the new write on the page already watched.
            memory[page] = 2;
            assert(writes.track({0, 3 * page}, &seen, Writes::WatchKind::Target));
            assert(writes.page_epoch(page) && pages.page_dirty_epoch(page));
            for (uint32_t addr : {0u, 2 * page}) assert(!writes.page_epoch(addr) && !pages.page_dirty_epoch(addr));
            assert(writes.written({0, 3 * page}, &seen) == Writes::Dirty::Clean);
            memory[2 * page] = 2;
            assert(writes.written({0, 3 * page}, &seen) == Writes::Dirty::Image);
            // A page that is watched again starts over.
            const auto before = writes.page_epoch(2 * page);
            writes.untrack({0, 3 * page}, Writes::WatchKind::Target);
            memory[2 * page] = 3;
            assert(writes.track({0, 3 * page}, &seen, Writes::WatchKind::Target));
            assert(before && writes.page_epoch(2 * page) == before);
            memory[2 * page] = 4;
            assert(writes.written({0, 3 * page}, &seen) == Writes::Dirty::Image);
        }
    }
    platform::unmap(memory, 4 * page);
}

struct DrawSnapshot {
    std::array<uint32_t, 9> args;
    std::vector<uint8_t> indices;
    latte::Processor::DirtyState dirty;
    bool operator==(const DrawSnapshot &) const = default;
};
std::vector<DrawSnapshot> draw_stream;
void record_draw(latte::Processor &cp) {
    const auto &d = cp.last_draw;
    draw_stream.push_back(
        {{d.opcode, d.primitive, d.count, d.instances, d.index_type, d.address, d.fetch, d.vertex, d.pixel},
         {d.immediate.begin(), d.immediate.end()},
         cp.dirty});
    cp.dirty.attrib = cp.dirty.tex[0] = cp.dirty.sampler[0] = cp.dirty.ubo[0] = 0;
    cp.dirty.cb = cp.dirty.blend = cp.dirty.ucp_mask = 0;
    cp.dirty.vs_regs = cp.dirty.fs_prog = cp.dirty.viewport = cp.dirty.db = false;
}

void nested_lists(ListFixture &f) {
    latte::Processor ref(list_map, clock_value, record_draw), cp(list_map, clock_value, record_draw);
    cp.set_display_list_tracker(f.tracker);
    auto n = put(0x7000, {
                             0x80000000,
                             0xC0001000,
                             0,
                             0x8958 / 4,
                             4,
                             0xC0017400,
                             0x238,
                             1,
                             0xC0002A00,
                             0,
                             0xC0002F00,
                             3,
                             0xC0032E00,
                             3,
                             2,
                             0x00010002,
                             0x00030000,
                             0xC0026800,
                             (0xA400 - 0x8000) / 4,
                             3,
                             5,
                             0xC0036900,
                             16,
                             1,
                             2,
                             3,
                             0xC0046A00,
                             1022,
                             1,
                             2,
                             3,
                             4,
                             0xC0016B00,
                             0,
                             17,
                             0xC0026C00,
                             31,
                             1,
                             2,
                             0xC0046D00,
                             5,
                             1,
                             2,
                             3,
                             4,
                             0xC0026E00,
                             2,
                             5,
                             6,
                             0xC0026F00,
                             0,
                             7,
                             8,
                             0x10000 + 0x28380 / 4,
                             9,
                             10,
                             0xC0016900,
                             0x238,
                             1,
                             0xC0016900,
                             0x10F,
                             77,
                             // Full resource and sampler descriptors. Only their last words differ across the draw.
                             0xC0076D00,
                             14,
                             1,
                             2,
                             3,
                             4,
                             5,
                             6,
                             7,
                             0xC0036E00,
                             6,
                             8,
                             9,
                             10,
                             0xC0042700,
                             12,
                             0x800,
                             0,
                             9,
                             0,
                             0xC0076D00,
                             14,
                             1,
                             2,
                             3,
                             4,
                             5,
                             6,
                             77,
                             0xC0036E00,
                             6,
                             8,
                             9,
                             100,
                             0xC0032B00,
                             0x400,
                             0,
                             6,
                             0,
                             0x28B28 / 4,
                             4,
                             0x28B2C / 4,
                             28,
                             0x28B30 / 4,
                             2,
                             0xC0012D00,
                             0,
                             64,
                         });
    for (uint32_t i = 6; i; --i)
        n = put(i * 4096, {0xC0012D00, i, 2, 0xC0023200, (i + 1) * 4096, 0, n, 0xC0012D00, 20 + i, 2});
    auto run = [&](latte::Processor &p, unsigned budget) {
        draw_stream.clear();
        submit(p, {0xC0023200, 0x1000, 0, n});
        unsigned steps = 1;
        while (p.run(budget) == Result::Busy) ++steps;
        assert(!p.error && p.retired == p.submitted && p.last_draw.immediate.empty());
        return std::pair{steps, draw_stream};
    };
    auto shadow = [](latte::Processor &p, uint32_t address) {
        submit(p, {0xC0012800, 0x80000002, 0x80000002, 0xC0036100, address, 0, 0, 0});
        assert(p.run(10) == Result::Idle);
    };
    const auto scans = f.writes.scan_count();
    for (unsigned pass = 0; pass < 5; ++pass) {
        if (pass == 3) {
            shadow(ref, 0x10000);
            shadow(cp, 0x11000);
        }
        const unsigned budget = pass == 4 ? 1 : 1000;
        const auto reference = run(ref, budget);
        assert(reference == run(cp, budget) && reference.second.size() == 16);
        assert(reference.second[6].indices.size() == 8 && reference.second[9].args[2] == 12);
        assert(ref.dirty == cp.dirty && ref.draws == cp.draws);
        for (uint32_t reg = 0; reg < 0x40000; reg += 4) assert(ref.reg(reg) == cp.reg(reg));
        assert(!memcmp(ram + 0x10000, ram + 0x11000, 4096));
        assert(load(0x11040) == (pass >= 3 ? 1u : 0u));
        assert(cp.display_list_compiles() == (pass ? 7u : 0u));
        if (!pass) assert(!f.watched(0x1000) && f.writes.scan_count() == scans);
        if (pass == 2) assert(cp.display_list_hits() == 7);
    }
    assert(cp.display_list_hits() == 21 && !cp.display_list_invalidations());
    std::printf("latte_test: nested lists, %llu hits, %llu compiles, %llu invalidations\n",
                (unsigned long long)cp.display_list_hits(), (unsigned long long)cp.display_list_compiles(),
                (unsigned long long)cp.display_list_invalidations());
    // An active shadow over the leaf must force interpretation even on a warm hit.
    shadow(cp, 0x7000);
    run(cp, 1000);
    assert(cp.display_list_hits() == 27);
    cp.reset();
    assert(f.pages.tracked_static_ranges().empty());
}

void patched_lists(ListFixture &f) {
    latte::Processor cp(list_map, clock_value);
    cp.set_display_list_tracker(f.tracker);
    const auto n = put(0x8FF8, {0x8958 / 4, 4, 0xC0012D00, 3, 2});
    auto run = [&] {
        submit(cp, {0xC0023200, 0x8FF8, 0, n});
        assert(cp.run(10) == Result::Idle);
    };
    run();
    run();
    assert(cp.display_list_compiles() == 1 && f.watched(0x8000) && f.watched(0x9000));
    put(0x9100, {7});
    run();
    assert(!cp.display_list_invalidations() && cp.display_list_hits() == 1);
    put(0x9004, {13});
    run();
    assert(cp.last_draw.count == 13 && cp.display_list_invalidations() == 1 && cp.display_list_compiles() == 2);
    run();
    put(0x8FFC, {5});
    run();
    assert(cp.last_draw.primitive == 5 && cp.display_list_invalidations() == 2);
    assert(!f.watched(0x8000) && !f.watched(0x9000) && f.pages.is_dynamic(0x9000));
    const auto scans = f.writes.scan_count();
    for (uint32_t i = 0; i < 20; ++i) {
        put(0x9004, {i});
        run();
        assert(cp.last_draw.count == i);
    }
    assert(f.writes.scan_count() == scans && cp.display_list_compiles() == 2);
    std::printf("latte_test: patched list, %llu hits, %llu compiles, %llu invalidations\n",
                (unsigned long long)cp.display_list_hits(), (unsigned long long)cp.display_list_compiles(),
                (unsigned long long)cp.display_list_invalidations());
    f.pages.reset_dynamic(0x8000, 8192);
    // A list that changes on every call must never arm a watch in the first place.
    for (uint32_t i = 0; i < 10; ++i) {
        put(0x9004, {i});
        run();
        assert(!f.watched(0x9000) && cp.last_draw.count == i);
    }
}

void suspended_lists(ListFixture &f) {
    static uint64_t submitted, completed;
    latte::Processor cp(
        list_map, clock_value, nullptr, nullptr, nullptr, nullptr, [](bool) { return ++submitted; },
        [] { return completed; });
    cp.set_display_list_tracker(f.tracker);
    const auto leaf = put(0xB000, {0xC0012D00, 2, 2});
    const auto n = put(0xA000, {0xC0012D00, 1, 2, 0xC0023200, 0xB000, 0, leaf, 0xC0012D00, 3, 2});
    for (unsigned i = 0; i < 3; ++i) {
        submit(cp, {0xC0023200, 0xA000, 0, n});
        assert(cp.run(20) == Result::Idle);
    }
    assert(cp.draws == 9 && cp.display_list_hits() == 2);
    submit(cp, {0xC0033D00, 0xB006, 0x40000, 17, 0, 0xC0023200, 0xA000, 0, n});
    assert(cp.run(20) == Result::Waiting && cp.draws == 10 && cp.last_draw.count == 1);
    assert(cp.run(20) == Result::Waiting && cp.draws == 10);
    assert(cp.wait_reason == latte::Processor::Wait::Writeback && cp.blocked_work == submitted);
    completed = submitted;
    assert(cp.run(2) == Result::Busy && cp.draws == 11 && cp.last_draw.count == 17);
    assert(cp.run(20) == Result::Idle && cp.draws == 12 && cp.last_draw.count == 3);
    put(0xA020, {33});
    submit(cp, {0xC0023200, 0xA000, 0, n});
    assert(cp.run(20) == Result::Idle && cp.last_draw.count == 33 && cp.display_list_invalidations() == 2);
}

void published_lists(ListFixture &f) {
    static gx2::WriteTracker *publisher;
    latte::Processor cp(list_map, clock_value, [](latte::Processor &p) {
        if (publisher && p.last_draw.count == 1) {
            put(0xD010, {19});
            publisher->publish({0xD010, 4});
        }
    });
    cp.set_display_list_tracker(f.tracker);
    const auto n = put(0xD000, {0xC0012D00, 1, 2, 0xC0012D00, 2, 2});
    auto run = [&] {
        submit(cp, {0xC0023200, 0xD000, 0, n});
        assert(cp.run(20) == Result::Idle);
    };
    run();
    run();
    publisher = &f.writes;
    run();
    publisher = nullptr;
    assert(cp.draws == 6 && cp.last_draw.count == 19 && cp.display_list_hits() == 1);
    run();
    assert(cp.display_list_invalidations() == 1 && cp.last_draw.count == 19);
    // A synchronous CP write can also patch a later call within the same sweep.
    submit(cp, {0xC0033D00, 0xD012, 0x40000, 23, 0, 0xC0023200, 0xD000, 0, n});
    assert(cp.run(20) == Result::Idle && cp.last_draw.count == 23 && cp.display_list_invalidations() == 2);
    assert(!f.watched(0xD000));
}

void list_bypasses(ListFixture &f) {
    latte::Processor cp(list_map, clock_value);
    cp.set_display_list_tracker(f.tracker);
    const auto n = put(0xF000, {0xC0012D00, 7, 2});
    auto run = [&] {
        submit(cp, {0xC0023200, 0xF000, 0, n});
        assert(cp.run(20) == Result::Idle && cp.last_draw.count == 7);
    };
    run();
    run();
    assert(cp.display_list_compiles() == 1);
    latte::track_registers.store(true);
    run();
    latte::track_registers.store(false);
    submit(cp, {0xC0012000, 0, 0x10100});
    assert(cp.run(20) == Result::Idle);
    run();
    // The compiled list still hits under a predicate, which only gates its draws.
    assert(cp.display_list_hits() == 1 && cp.draws == 4);
    submit(cp, {0xC0012000, 0, 0});
    assert(cp.run(20) == Result::Idle);
    run();
    assert(cp.display_list_hits() == 2);
    put(0xF000, {0xC0026900, 0, 1});
    submit(cp, {0xC0023200, 0xF000, 0, n});
    assert(cp.run(20) == Result::Fault && cp.fault_address == 0xF000 && !f.watched(0xF000));
}

void volatile_lists(ListFixture &f) {
    latte::Processor cp(list_map, clock_value);
    cp.set_display_list_tracker(f.tracker);
    const auto wait = put(0xC000, {0xC0012D00, 3, 2, 0xC0053C00, 0x13, 0xE002, 0, 1, 1, 1, 0xC0012D00, 5, 2});
    const auto sync = put(0xC100, {0xC0034300, 0, 1, 1, 1});
    const auto event = put(0xC200, {0xC0004600, 0x16});
    const auto pred = put(0xC300, {0xC0012000, 0, 0});
    for (unsigned i = 0; i < 4; ++i) {
        put(0xE000, {0});
        submit(cp, {0xC0023200, 0xC000, 0, wait, 0xC0023200, 0xC100, 0, sync, 0xC0023200, 0xC200, 0, event, 0xC0023200,
                    0xC300, 0, pred});
        assert(cp.run(100) == Result::Waiting && cp.draws == 2 * i + 1);
        assert(cp.wait_reason == latte::Processor::Wait::Memory);
        put(0xE000, {1});
        assert(cp.run(100) == Result::Idle && cp.draws == 2 * i + 2 && cp.syncs == i + 1 && cp.events == i + 1);
    }
    assert(!cp.display_list_compiles() && !f.watched(0xC000));
    assert(cp.write(0x8958, 0));
    submit(cp, {0xC0053C00, 3, 0x8958 / 4, 0, 1, 1, 1});
    assert(cp.run(20) == Result::Waiting && cp.wait_reason == latte::Processor::Wait::Register);
    assert(cp.write(0x8958, 1) && cp.run(20) == Result::Idle);
}

void list_sync_boundaries(ListFixture &f) {
    latte::Processor cp(list_map, clock_value);
    cp.set_display_list_tracker(f.tracker);
    const auto n = put(0x12000, {0xC0012D00, 3, 2});
    for (int i = 0; i < 2; ++i) {
        submit(cp, {0xC0023200, 0x12000, 0, n});
        assert(cp.run(20) == Result::Idle);
    }
    assert(f.watched(0x12000));
    submit(cp, {0xC0034300, 0x08800000, 0xFFFFFF, 0,       0,          0xC0034300, 0x08800000, 1, 0x170,
                0,          0xC0033D00, 0x17002,  0x40000, 7,          0,          0xC0053C00, 0, 0,
                0,          0,          0,        1,       0xC0023200, 0x12000,    0,          n});
    assert(cp.run(1) == Result::Busy && cp.static_pages_synced());
    auto scans = f.writes.scan_count();
    while (cp.run(1) == Result::Busy) assert(cp.static_pages_synced());
    assert(!cp.error && cp.static_pages_synced() && f.writes.scan_count() == scans);
    assert(cp.display_list_hits() == 1 && cp.last_draw.count == 3);
    // A bounded flush still checks its own range for writes made after the submission.
    submit(cp, {0xC0001000, 0, 0xC0034300, 0x08800000, 1, 0x120, 0, 0xC0023200, 0x12000, 0, n});
    assert(cp.run(1) == Result::Busy);
    scans = f.writes.scan_count();
    put(0x12004, {8});
    assert(cp.run(20) == Result::Idle && cp.last_draw.count == 8);
    assert(f.writes.scan_count() == scans + (f.writes.is_sync_mode() ? 0u : 1u) &&
           cp.display_list_invalidations() == 1);
}

struct GeometryProbe {
    static inline ListFixture *fixture;
    static inline uint64_t validated;
    explicit GeometryProbe(ListFixture &f) {
        fixture = &f;
        assert(f.writes.track({0x15000, 4}, &validated));
        f.pages.add_flag_range(0x15000, 4, gx2::PageKind::StaticGeom);
    }
    ~GeometryProbe() {
        fixture->pages.remove_flag_range(0x15000, 4, gx2::PageKind::StaticGeom);
        fixture->writes.untrack({0x15000, 4});
    }
};

std::vector<std::pair<uint32_t, uint32_t>> noted_invalidations, noted_host_ranges;
void note_invalidation(uint32_t address, uint32_t size) { noted_invalidations.emplace_back(address, size); }
void note_host_range(uint32_t address, uint32_t size) { noted_host_ranges.emplace_back(address, size); }
bool noted(uint32_t address, uint32_t size) {
    return std::ranges::find(noted_invalidations, std::pair{address, size}) != noted_invalidations.end();
}

// The batch only advances where the CPU can have changed guest memory the renderer caches.
void batch_boundaries(ListFixture &f) {
    GeometryProbe geometry(f);
    using Range = std::pair<uint32_t, uint32_t>;
    noted_invalidations.clear();
    noted_host_ranges.clear();
    latte::Processor cp(list_map, clock_value, nullptr, note_invalidation, nullptr, nullptr, nullptr, nullptr, nullptr,
                        nullptr, latte::StreamCallbacks{nullptr, nullptr, nullptr, note_host_range});
    cp.set_display_list_tracker(f.tracker);
    const auto nop = [&] {
        submit(cp, {0xC0001000, 0});
        assert(cp.run(20) == Result::Idle);
    };
    nop();
    // Slices of one submission, queued submissions, and quiet commands share a batch.
    assert(cp.write(0x8958, 1));
    put(0x1A000, {0});
    const std::initializer_list<uint32_t> quiet{
        0xC0053C00, 3,          0x8958 / 4, 0,        1, 1, 1,          0xC0034300, 0x80800000, 0xFFFFFF, 0,
        0,          0xC0034300, 0x88100000, 0xFFFFFF, 0, 0, 0xC0033D00, 0x1A002,    0x40000,    7,        0};
    auto before = cp.batch_id();
    submit(cp, quiet);
    submit(cp, quiet);
    assert(cp.run(1) == Result::Busy && cp.batch_id() == before + 1);
    const auto shared = cp.batch_id();
    unsigned slices = 0;
    while (cp.run(1) == Result::Busy) ++slices;
    assert(slices > 4 && !cp.error && cp.batch_id() == shared);
    assert(load(0x1A000) == 7 && noted(0x1A000, 4));
    assert(noted_host_ranges.empty());
    // A submission starts a batch, and a memory wait, a blocked register wait and a uniform flush start another.
    before = cp.batch_id();
    nop();
    assert(cp.batch_id() == before + 1);
    put(0x1B000, {1});
    submit(cp, {0xC0053C00, 0x13, 0x1B002, 0, 1, 1, 1});
    assert(cp.run(20) == Result::Idle && cp.batch_id() == before + 3);
    assert(cp.write(0x8958, 0));
    before = cp.batch_id();
    submit(cp, {0xC0053C00, 3, 0x8958 / 4, 0, 1, 1, 1});
    assert(cp.run(20) == Result::Waiting && cp.run(20) == Result::Waiting && cp.batch_id() == before + 1);
    assert(cp.write(0x8958, 1) && cp.run(20) == Result::Idle && cp.batch_id() == before + 2);
    before = cp.batch_id();
    submit(cp, {0xC0034300, 0x08800000, 0xFFFFFF, 0, 0});
    assert(cp.run(20) == Result::Idle && cp.batch_id() == before + 2);
    // A bounded flush starts a batch only for static pages the CPU wrote, and reports its range.
    noted_host_ranges.clear();
    const std::initializer_list<uint32_t> bounded{0xC0001000, 0, 0xC0034300, 0x88100000, 1, 0x150, 0};
    submit(cp, bounded);
    assert(cp.run(1) == Result::Busy);
    before = cp.batch_id();
    assert(cp.run(20) == Result::Idle && cp.batch_id() == before);
    assert((noted_host_ranges == std::vector<Range>{{0x15000, 0x100}}));
    submit(cp, bounded);
    assert(cp.run(1) == Result::Busy);
    before = cp.batch_id();
    put(0x15000, {4});
    assert(cp.run(20) == Result::Idle && cp.batch_id() == before + 1);
    // A texture cache flush already reports its own range.
    noted_host_ranges.clear();
    submit(cp, {0xC0034300, 0x88800000, 1, 0x150, 0});
    assert(cp.run(20) == Result::Idle && noted_host_ranges.empty() && noted(0x15000, 0x100));
    // Without a range callback a write-back cannot say what it changed.
    latte::Processor plain(list_map, clock_value);
    submit(plain, {0xC0033D00, 0x1A002, 0x40000, 7, 0});
    before = plain.batch_id();
    assert(plain.run(20) == Result::Idle && plain.batch_id() == before + 2);
}

uint64_t occlusion_end;
std::optional<uint64_t> occlusion_sample(bool begin) { return begin ? 0 : occlusion_end; }

// A list first seen while a predicate is active stays interpreted and is never watched. A list compiled before
// the predicate started still replays under it, with the interpreter's draws and register writes.
void predicated_lists(ListFixture &f) {
    for (const uint64_t samples : {0ull, 5ull}) {
        occlusion_end = samples;
        latte::Processor ref(list_map, clock_value, nullptr, nullptr, nullptr, occlusion_sample);
        latte::Processor cp(list_map, clock_value, nullptr, nullptr, nullptr, occlusion_sample);
        cp.set_display_list_tracker(f.tracker);
        const auto n = put(0x1D000, {0xC0016900, 0x91, 0x777, 0xC0012D00, 7, 2, 0xC0012D00, 9, 2});
        for (auto *p : {&ref, &cp}) {
            submit(*p, {0xC0024600, 0x115, 0x1D800, 0, 0xC0024600, 0x115, 0x1D808, 0, 0xC0012000, 0x1D800, 0x10100});
            assert(p->run(20) == Result::Idle);
        }
        for (unsigned pass = 0; pass < 4; ++pass) {
            for (auto *p : {&ref, &cp}) {
                assert(p->write(0x28244, 0));
                submit(*p, {0xC0023200, 0x1D000, 0, n});
                assert(p->run(20) == Result::Idle && p->reg(0x28244) == 0x777);
            }
            assert(ref.draws == cp.draws && cp.draws == (samples ? 2 * (pass + 1) : 0));
            assert(ref.dirty == cp.dirty);
            for (uint32_t reg = 0; reg < 0x40000; reg += 4) assert(ref.reg(reg) == cp.reg(reg));
        }
        assert(!cp.display_list_compiles() && !cp.display_list_hits() && !f.watched(0x1D000));
        // The same list compiled without a predicate keeps hitting once one is active.
        latte::Processor ref2(list_map, clock_value, nullptr, nullptr, nullptr, occlusion_sample);
        latte::Processor cp2(list_map, clock_value, nullptr, nullptr, nullptr, occlusion_sample);
        cp2.set_display_list_tracker(f.tracker);
        const auto m = put(0x1D400, {0xC0016900, 0x91, 0x555, 0xC0012D00, 7, 2, 0xC0012D00, 9, 2});
        for (unsigned pass = 0; pass < 3; ++pass)
            for (auto *p : {&ref2, &cp2}) {
                submit(*p, {0xC0023200, 0x1D400, 0, m});
                assert(p->run(20) == Result::Idle && p->reg(0x28244) == 0x555);
            }
        assert(cp2.display_list_compiles() == 1 && cp2.display_list_hits() == 1 && f.watched(0x1D400));
        for (auto *p : {&ref2, &cp2}) {
            submit(*p, {0xC0024600, 0x115, 0x1D800, 0, 0xC0024600, 0x115, 0x1D808, 0, 0xC0012000, 0x1D800, 0x10100});
            assert(p->run(20) == Result::Idle);
        }
        for (unsigned pass = 0; pass < 4; ++pass) {
            const auto hits = cp2.display_list_hits();
            for (auto *p : {&ref2, &cp2}) {
                assert(p->write(0x28244, 0));
                submit(*p, {0xC0023200, 0x1D400, 0, m});
                assert(p->run(20) == Result::Idle && p->reg(0x28244) == 0x555);
            }
            assert(cp2.display_list_hits() == hits + 1 && cp2.display_list_compiles() == 1);
            assert(ref2.draws == cp2.draws && ref2.dirty == cp2.dirty);
            for (uint32_t reg = 0; reg < 0x40000; reg += 4) assert(ref2.reg(reg) == cp2.reg(reg));
        }
    }
}

// A write of an unchanged 0x288E0 still resets the vertex semantics.
void noop_semantic_clear() {
    latte::Processor cp(map, clock_value);
    auto &d = cp.dirty;
    cp.write(0x288E0, 5);
    for (auto words : {std::initializer_list<uint32_t>{0xC0016900, 0x238, 5},
                       {0xC0026900, 0x237, 0x1234, 5},
                       {0xC0017400, 0x238, 5},
                       {0x288E0 / 4, 5}}) {
        cp.write(0x28380, 7);
        d.vs_regs = false;
        const auto gen = d.shader_regs_gen;
        const auto n = put(0x100, words);
        uint64_t stamp;
        assert(cp.submit({ram + 0x100, n * 4}, 0, stamp) && cp.pump(10) == Result::Idle);
        assert(cp.read(0x28380) == 0xFF && d.vs_regs && d.shader_regs_gen != gen && cp.read(0x288E0) == 5);
    }
}
void noop_semantic_clear_lists(ListFixture &f) {
    latte::Processor cp(list_map, clock_value);
    cp.set_display_list_tracker(f.tracker);
    const auto n = put(0x1D100, {0xC0016900, 0x238, 5});
    for (unsigned pass = 0; pass < 4; ++pass) {
        cp.write(0x28380, 7);
        cp.dirty.vs_regs = false;
        const auto gen = cp.dirty.shader_regs_gen;
        submit(cp, {0xC0023200, 0x1D100, 0, n});
        assert(cp.run(20) == Result::Idle);
        assert(cp.read(0x28380) == 0xFF && cp.dirty.vs_regs && cp.dirty.shader_regs_gen != gen);
    }
    assert(cp.display_list_hits() == 2);
}

// Shadow stores land whether or not they change bytes.
void shadow_stores() {
    latte::Processor cp(list_map, clock_value);
    put(0x1A000, {0x11, 0x22, 0x33});
    submit(cp, {0xC0012800, 0x80000010, 0x80000010, 0xC0036400, 0x1A000, 0, 0, 3});
    assert(cp.run(20) == Result::Idle && cp.read(0x3E208) == 0x33);
    submit(cp, {0xC0016C00, 0, 0x11, 0xC0036C00, 0, 0x11, 0x22, 0x33});
    assert(cp.run(20) == Result::Idle);
    assert(load(0x1A000) == 0x11 && load(0x1A004) == 0x22 && load(0x1A008) == 0x33);
    submit(cp, {0xC0036C00, 0, 0x11, 0x44, 0x33});
    assert(cp.run(20) == Result::Idle);
    assert(load(0x1A000) == 0x11 && load(0x1A004) == 0x44 && load(0x1A008) == 0x33 && cp.read(0x3E204) == 0x44);
}
// A compiled list stores into the shadow the same bytes the interpreter does.
void shadow_lists(ListFixture &f) {
    latte::Processor ref(list_map, clock_value), cp(list_map, clock_value);
    cp.set_display_list_tracker(f.tracker);
    const std::pair<latte::Processor *, uint32_t> procs[]{{&ref, 0x1A000}, {&cp, 0x1A400}};
    for (const auto &[p, base] : procs) {
        put(base, {0x11, 0x22, 0x33});
        submit(*p, {0xC0012800, 0x80000010, 0x80000010, 0xC0036400, base, 0, 0, 3});
        assert(p->run(20) == Result::Idle);
    }
    const auto first = put(0x1B000, {0xC0016C00, 0, 0x11, 0xC0036C00, 0, 0x11, 0x22, 0x33});
    const auto second = put(0x1B100, {0xC0036C00, 0, 0x55, 0x22, 0x66});
    for (unsigned pass = 0; pass < 4; ++pass)
        for (const auto &[address, words] : {std::pair{0x1B000u, first}, {0x1B100u, second}}) {
            for (const auto &[p, base] : procs) {
                submit(*p, {0xC0023200, address, 0, words});
                assert(p->run(20) == Result::Idle);
            }
            for (uint32_t i = 0; i < 3; ++i) assert(load(0x1A000 + 4 * i) == load(0x1A400 + 4 * i));
            assert(ref.read(0x3E208) == cp.read(0x3E208) && ref.read(0x3E200) == cp.read(0x3E200));
        }
    assert(cp.display_list_hits() >= 2);
    assert(load(0x1A400) == 0x55 && load(0x1A404) == 0x22 && load(0x1A408) == 0x66 && cp.read(0x3E208) == 0x66);
}

// Lists that hash alike must both compile, and a few hundred lists must not evict each other.
void recent_lists(ListFixture &f) {
    auto old_slot = [](uint32_t address) { return ((address ^ 3u) * 0x9E3779B1u) >> 22; };
    uint32_t other = 0x1C010;
    while (old_slot(other) != old_slot(0x1C000)) other += 16;
    assert(other < 0x1F000);
    {
        latte::Processor cp(list_map, clock_value);
        cp.set_display_list_tracker(f.tracker);
        const auto n = put(0x1C000, {0xC0012D00, 1, 2});
        put(other, {0xC0012D00, 2, 2});
        for (unsigned i = 0; i < 2; ++i)
            for (uint32_t address : {0x1C000u, other}) {
                submit(cp, {0xC0023200, address, 0, n});
                assert(cp.run(20) == Result::Idle);
            }
        assert(cp.display_list_compiles() == 2);
    }
    latte::Processor cp(list_map, clock_value);
    cp.set_display_list_tracker(f.tracker);
    constexpr uint32_t lists = 600;
    for (uint32_t i = 0; i < lists; ++i) put(0x1C000 + 16 * i, {0xC0012D00, i, 2});
    for (unsigned pass = 0; pass < 3; ++pass)
        for (uint32_t i = 0; i < lists; ++i) {
            submit(cp, {0xC0023200, 0x1C000 + 16 * i, 0, 3});
            assert(cp.run(20) == Result::Idle && cp.last_draw.count == i);
        }
    std::printf("latte_test: %u lists, %llu compiles, %llu hits\n", lists,
                (unsigned long long)cp.display_list_compiles(), (unsigned long long)cp.display_list_hits());
    assert(cp.display_list_compiles() >= lists * 95 / 100 && cp.display_list_hits() >= lists * 95 / 100);
}

void expect_same(latte::Processor &ref, latte::Processor &cp) {
    assert(ref.draws == cp.draws && ref.last_draw.count == cp.last_draw.count && ref.dirty == cp.dirty);
    for (uint32_t reg = 0; reg < 0x40000; reg += 4) assert(ref.reg(reg) == cp.reg(reg));
}

// Compiled lists strip NOPs and charge them to the next op. Every budget boundary, including one
// inside a run of NOPs, must still match the interpreter.
void compiled_nops() {
    ListFixture f;
    put(0x1E000, {0x80000000, 0x80000000, 0xC0001000, 0xDEAD, 0xC0016900, 0x10F,      77,         0x80000000,
                  0xC0006900, 0x10,       0xC0012D00, 7,      2,          0xC0026900, 0x100,      1,
                  2,          0xC0012D00, 8,          2,      0x80000000, 0x80000000, 0xC0001000, 0});
    for (const unsigned budget : {1u, 2u, 3u, 4u, 5u, 7u, 100u}) {
        latte::Processor ref(list_map, clock_value), cp(list_map, clock_value);
        cp.set_display_list_tracker(f.tracker);
        for (unsigned pass = 0; pass < 5; ++pass) {
            for (auto *p : {&ref, &cp}) {
                p->write(0x2843C, 0);
                p->write(0x28400, 0);
                submit(*p, {0xC0023200, 0x1E000, 0, 24, 0xC0012D00, 9, 2});
            }
            unsigned slices = 0;
            for (;;) {
                const auto result = ref.run(budget);
                assert(result == cp.run(budget) && !ref.error && !cp.error);
                expect_same(ref, cp);
                ++slices;
                if (result == Result::Idle) break;
            }
            assert(ref.retired == cp.retired && ref.reg(0x2843C) == 77 && ref.reg(0x28400) == 1);
            assert(budget != 1 || slices > 12);
        }
        assert(cp.display_list_hits() == 3 && cp.display_list_compiles() == 1);
    }
}

// One-word SET packets take the single-register path. Shadow bytes, registers, dirty state and the
// semantic clear must match the interpreter on every pass, including when the shadow is only partly mapped.
void compiled_singles() {
    ListFixture f;
    latte::Processor ref(list_map, clock_value), cp(list_map, clock_value);
    cp.set_display_list_tracker(f.tracker);
    const std::pair<latte::Processor *, uint32_t> procs[]{{&ref, 0x10000}, {&cp, 0x11000}};
    for (const auto &[p, base] : procs) {
        submit(*p, {0xC0012800, 0x80000002, 0x80000002, 0xC0036100, base, 0, 0, 0});
        assert(p->run(10) == Result::Idle);
    }
    const auto first = put(0x1E000, {0xC0016900, 0x10F, 77, 0xC0016900, 0x10F, 77, 0xC0016900, 0x238, 5, 0xC0017400,
                                     0x111, 9, 0x288E0 / 4, 5, 0xC0016900, 0x200, 0x1234});
    const auto second = put(0x1E100, {0xC0016900, 0x10F, 78, 0xC0016900, 0x10F, 78, 0xC0016900, 0x238, 5, 0xC0017400,
                                      0x111, 9, 0xC0016900, 0x200, 0x1234, 0xC0016900, 0x3FF, 3});
    for (unsigned pass = 0; pass < 6; ++pass)
        for (const auto &[address, words] : {std::pair{0x1E000u, first}, {0x1E100u, second}}) {
            for (const auto &[p, base] : procs) {
                p->write(0x28380, 7);
                submit(*p, {0xC0023200, address, 0, words});
                assert(p->run(20) == Result::Idle && p->reg(0x28380) == 0xFF && !p->error);
            }
            expect_same(ref, cp);
            assert(!memcmp(ram + 0x10000, ram + 0x11000, 0x1000));
            assert(load(0x1143C) == (address == 0x1E000u ? 77u : 78u) && load(0x11800) == 0x1234);
            assert(load(0x11444) == 0 && (address != 0x1E100u || load(0x11000 + 4 * 0x3FF) == 3));
        }
    assert(cp.display_list_hits() >= 8);
    // A shadow whose end is unmapped must report the same bytes the interpreter writes.
    latte::Processor part(list_map, clock_value);
    part.set_display_list_tracker(f.tracker);
    submit(part, {0xC0012800, 0x80000002, 0x80000002, 0xC0036100, 0x1F800, 0, 0, 0});
    assert(part.run(10) == Result::Idle);
    const auto low = put(0x1E200, {0xC0016900, 0x10F, 81, 0xC0016900, 0x1FF, 82, 0xC0026900, 0x100, 1, 2});
    for (unsigned pass = 0; pass < 5; ++pass) {
        put(0x1FC3C, {0});
        submit(part, {0xC0023200, 0x1E200, 0, low});
        assert(part.run(20) == Result::Idle && !part.error);
        assert(load(0x1FC3C) == 81 && load(0x1FFFC) == 82 && load(0x1F800 + 4 * 0x100) == 1);
        assert(part.reg(0x2843C) == 81 && part.reg(0x28400) == 1 && part.reg(0x28404) == 2);
    }
    assert(part.display_list_hits() >= 2);
}

// A callee that is patched or evicted must not be reached through its caller's cached target.
void cached_calls() {
    ListFixture f;
    static std::vector<uint32_t> counts;
    latte::Processor cp(list_map, clock_value, [](latte::Processor &p) { counts.push_back(p.last_draw.count); });
    cp.set_display_list_tracker(f.tracker);
    const auto leaf = put(0x1C400, {0xC0012D00, 1, 2});
    const auto parent = put(0x1E500, {0xC0012D00, 10, 2, 0xC0023200, 0x1C400, 0, leaf, 0xC0012D00, 11, 2});
    auto run = [&](uint32_t expected) {
        counts.clear();
        submit(cp, {0xC0023200, 0x1E500, 0, parent});
        assert(cp.run(20) == Result::Idle);
        assert((counts == std::vector<uint32_t>{10, expected, 11}));
    };
    for (unsigned i = 0; i < 8; ++i) run(1);
    // Both lists compile on their second sighting and hit on each call after.
    assert(cp.display_list_compiles() == 2 && cp.display_list_hits() == 12);
    put(0x1C404, {5});
    for (unsigned i = 0; i < 5; ++i) run(5);
    assert(cp.display_list_invalidations() == 1 && cp.display_list_compiles() == 3);
    const auto hits = cp.display_list_hits();
    run(5);
    assert(cp.display_list_hits() == hits + 2);
    // A second patch makes the leaf volatile: it is evicted and stays interpreted.
    put(0x1C404, {6});
    for (unsigned i = 0; i < 5; ++i) run(6);
    assert(cp.display_list_invalidations() == 2 && cp.display_list_compiles() == 3);
    assert(cp.display_list_hits() == hits + 2 + 5);
    put(0x1C404, {7});
    run(7);
    cp.reset();
    assert(f.pages.tracked_static_ranges().empty());
}

// The shadow bounds follow the base and enable state, so a list is compiled exactly when it sits
// outside every enabled bank.
void shadow_bounds() {
    ListFixture f;
    latte::Processor cp(list_map, clock_value);
    cp.set_display_list_tracker(f.tracker);
    for (const uint32_t address : {0x10800u, 0x1E600u, 0x12800u}) put(address, {0xC0012D00, address >> 8, 2});
    auto call = [&](uint32_t address) {
        for (unsigned i = 0; i < 4; ++i) {
            submit(cp, {0xC0023200, address, 0, 3});
            assert(cp.run(20) == Result::Idle && cp.last_draw.count == address >> 8);
        }
    };
    auto shadow = [&](uint32_t base) {
        submit(cp, {0xC0012800, 0x80000002, 0x80000002, 0xC0036100, base, 0, 0, 0});
        assert(cp.run(10) == Result::Idle);
    };
    shadow(0x10000);
    call(0x1E600);
    call(0x10800);
    assert(cp.display_list_compiles() == 1 && cp.display_list_hits() == 2);
    shadow(0x12000);
    call(0x10800);
    call(0x12800);
    assert(cp.display_list_compiles() == 2 && cp.display_list_hits() == 4);
    submit(cp, {0xC0012800, 0, 0x80000000});
    assert(cp.run(10) == Result::Idle);
    call(0x12800);
    assert(cp.display_list_compiles() == 3 && cp.display_list_hits() == 6);
    // A base loaded while the bank is off takes effect when CONTEXT_CONTROL enables it.
    put(0x14800, {0xC0012D00, 0x148, 2});
    submit(cp, {0xC0036100, 0x14000, 0, 0, 0});
    assert(cp.run(10) == Result::Idle);
    call(0x14800);
    assert(cp.display_list_compiles() == 4 && cp.display_list_hits() == 8);
    submit(cp, {0xC0012800, 0, 0x80000002});
    assert(cp.run(10) == Result::Idle);
    call(0x14800);
    assert(cp.display_list_compiles() == 4 && cp.display_list_hits() == 8);
}

// A shadow store from a compiled list waits for a stream-out save that overlaps it, and leaves one
// that does not overlap pending.
void shadow_stream_saves() {
    static uint64_t submissions, completed;
    ListFixture f;
    auto make = [] {
        return std::make_unique<latte::Processor>(
            list_map, clock_value, nullptr, nullptr, [] { completed = submissions; }, nullptr,
            [](bool) { return ++submissions; }, [] { return completed; });
    };
    const auto n = put(0x1E800, {0xC0016C00, 0, 0xBEEF, 0xC0036C00, 4, 0x11, 0x22, 0x33});
    for (const uint32_t address : {0x400u, 0x414u, 0x440u}) {
        auto ref = make(), cp = make();
        cp->set_display_list_tracker(f.tracker);
        const std::pair<latte::Processor *, std::array<uint32_t, 32>> procs[]{{ref.get(), {}}, {cp.get(), {}}};
        for (const auto &[p, snapshot] : procs) {
            put(0x400, {0x1111});
            submit(*p, {0xC0012800, 0x80000010, 0x80000010, 0xC0036400, 0x400, 0, 0, 1});
            assert(p->pump(20) == Result::Idle);
        }
        for (unsigned pass = 0; pass < 5; ++pass) {
            std::array<uint32_t, 32> memory[2];
            bool pending[2];
            for (unsigned i = 0; i < 2; ++i) {
                auto &p = *procs[i].first;
                for (uint32_t w = 0; w < 32; ++w) put(0x400 + 4 * w, {0x7000 + w});
                p.write(0x8960, 19 + pass);
                submit(p, {0xC0043400, 7, address | 2, 0, 0, 0, 0xC0023200, 0x1E800, 0, n});
                assert(p.pump(20) == Result::Idle && !p.error);
                pending[i] = p.has_pending_writes();
                p.publish_completed_writes(submissions);
                assert(!p.has_pending_writes());
                for (uint32_t w = 0; w < 32; ++w) memory[i][w] = load(0x400 + 4 * w);
            }
            assert(pending[0] == pending[1] && pending[0] == (address == 0x440u) && memory[0] == memory[1]);
            assert(memory[1][0] == 0xBEEF && memory[1][5] == 0x22 && (address != 0x440u || memory[1][16] != 0x7010));
        }
        assert(cp->display_list_hits() == 3 && ref->reg(0x3E200) == cp->reg(0x3E200));
    }
    // Later tests expect the low words untouched.
    memset(ram + 0x400, 0, 0x80);
}

// A needs_verify compiled list whose shadow WriteSingle/WriteRange resolves a pending stream-out
// save that patches a later op in the same list must drop out of replay and execute the patched op.
void hot_list_stream_save() {
    static uint64_t submissions, completed;
    static uint32_t patch_addr = 0, patch_val = 0;
    ListFixture f;
    latte::Processor cp(
        list_map, clock_value, nullptr, nullptr,
        [] {
            completed = submissions;
            if (patch_addr) {
                put(patch_addr, {patch_val});
                patch_addr = 0;
            }
        },
        nullptr, [](bool) { return ++submissions; }, [] { return completed; });
    cp.set_display_list_tracker(f.tracker);
    // Enable loop-constant shadow bank 4 at 0x400.
    submit(cp, {0xC0012800, 0x80000010, 0x80000010, 0xC0036400, 0x400, 0, 0, 1});
    assert(cp.pump(20) == Result::Idle);
    // List on page 0x1D000: WriteSingle (bank 4, reg 0), WriteRange (bank 4, reg 4..6), Draw(count=10).
    constexpr uint32_t list_addr = 0x1D000;
    const auto n = put(list_addr, {
                                      0xC0016C00,
                                      0,
                                      0xBEEF,
                                      0xC0036C00,
                                      4,
                                      0x11,
                                      0x22,
                                      0x33,
                                      0xC0012D00,
                                      10,
                                      2,
                                  });
    for (int i = 0; i < 2; ++i) {
        submit(cp, {0xC0023200, list_addr, 0, n});
        assert(cp.pump(30) == Result::Idle && cp.last_draw.count == 10);
    }
    // Two distinct frames of neighbor writes make page 0x1D000 hot -> needs_verify.
    for (uint64_t fr = 2; fr <= 3; ++fr) {
        f.writes.set_frame(fr);
        put(list_addr + 0xF00, {uint32_t(fr)});
        submit(cp, {0xC0023200, list_addr, 0, n});
        assert(cp.pump(30) == Result::Idle && cp.last_draw.count == 10);
    }
    // Case 1: WriteSingle resolves a stream save at 0x400 that patches the trailing Draw count to 55.
    const uint64_t hits1 = cp.display_list_hits();
    cp.write(0x8960, 1);
    patch_addr = list_addr + 9 * 4;
    patch_val = 55;
    submit(cp, {0xC0043400, 7, 0x400 | 2, 0, 0, 0, 0xC0023200, list_addr, 0, n});
    assert(cp.pump(30) == Result::Idle && !cp.error && cp.last_draw.count == 55);
    assert(cp.display_list_hits() == hits1 + 1);
    // Case 2: fresh needs_verify list on 0x1C000 where WriteRange resolves a stream save at 0x414 -> 66.
    constexpr uint32_t list2_addr = 0x1C000;
    const auto n2 = put(list2_addr, {
                                        0xC0016C00,
                                        0,
                                        0xBEEF,
                                        0xC0036C00,
                                        4,
                                        0x11,
                                        0x22,
                                        0x33,
                                        0xC0012D00,
                                        10,
                                        2,
                                    });
    for (int i = 0; i < 2; ++i) {
        submit(cp, {0xC0023200, list2_addr, 0, n2});
        assert(cp.pump(30) == Result::Idle && cp.last_draw.count == 10);
    }
    for (uint64_t fr = 4; fr <= 5; ++fr) {
        f.writes.set_frame(fr);
        put(list2_addr + 0xF00, {uint32_t(fr)});
        submit(cp, {0xC0023200, list2_addr, 0, n2});
        assert(cp.pump(30) == Result::Idle && cp.last_draw.count == 10);
    }
    const uint64_t hits2 = cp.display_list_hits();
    cp.write(0x8960, 2);
    patch_addr = list2_addr + 9 * 4;
    patch_val = 66;
    submit(cp, {0xC0043400, 7, 0x414 | 2, 0, 0, 0, 0xC0023200, list2_addr, 0, n2});
    assert(cp.pump(30) == Result::Idle && !cp.error && cp.last_draw.count == 66);
    assert(cp.display_list_hits() == hits2 + 1);
    memset(ram + 0x400, 0, 0x80);
}

// Stream-out made visible by a draw can patch the next draw, a later one,
// or a NOP that the compiled list would otherwise skip.
void hot_list_draw_edits() {
    constexpr uint32_t base = 0x18000;
    static unsigned after, index;
    static uint32_t value;
    ListFixture f;
    latte::Processor cp(list_map, clock_value, [](latte::Processor &p) {
        record_draw(p);
        if (p.last_draw.count == after) put(base + 4 * index, {value});
    });
    cp.set_display_list_tracker(f.tracker);
    const auto child = put(0x19000, {0xC0012D00, 4, 2});
    const auto n = put(base, {0xC0012D00, 1,          2,       0xC0001000, 5,     0xC0012D00, 2, 2, 0xC0012D00, 3,
                              2,          0xC0023200, 0x19000, 0,          child, 0xC0012D00, 5, 2, 0xC0001000, 7});
    auto run = [&] {
        draw_stream.clear();
        submit(cp, {0xC0023200, base, 0, n});
        assert(cp.run(30) == Result::Idle && draw_stream.size() == 5);
    };
    run();
    run();
    for (unsigned frame : {2, 3}) {
        f.writes.set_frame(frame);
        put(base + 0xF00, {frame});
        run();
    }
    assert(!f.pages.range_has_armed_static(base, n * 4));
    auto patch = [&](unsigned draw, unsigned word, uint32_t replacement) {
        after = draw;
        index = word;
        value = replacement;
        const auto hits = cp.display_list_hits();
        run();
        assert(cp.display_list_hits() == hits + 2);
    };
    patch(1, 6, 22);
    assert(draw_stream[1].args[2] == 22);
    put(base + 4 * 6, {2});
    patch(1, 9, 33);
    assert(draw_stream[2].args[2] == 33);
    put(base + 4 * 9, {3});
    patch(1, 3, 0x8958 / 4);
    assert(draw_stream[1].args[1] == 5);
    put(base + 4 * 3, {0xC0001000});
    // The child edits the suspended parent's next draw.
    patch(4, 16, 55);
    assert(cp.last_draw.count == 55);
    put(base + 4 * 16, {5});
    patch(5, 18, 0x8958 / 4);
    assert(cp.reg(0x8958) == 7);
    put(base + 4 * 18, {0xC0001000});
    // Editing an executed command takes effect on the next call.
    patch(2, 1, 11);
    assert(draw_stream[0].args[2] == 1);
    after = 0;
    run();
    assert(draw_stream[0].args[2] == 11 && cp.display_list_invalidations() == 1);
}

// Hot-disarmed (needs_verify) display lists, nested CallIB targets on hot pages, and Dynamic-page
// display lists must resolve on the CP fast path without taking tracker->lock, while still
// noticing byte patches, late mark_dynamic(), and reset_dynamic().
void hot_list_lockfree_and_cached_call() {
    ListFixture f;
    latte::Processor cp(list_map, clock_value);
    cp.set_display_list_tracker(f.tracker);
    // Child list on hot page 0x1E000, parent list on cold page 0x1B000 calling child,
    // and dynamic list on page 0x1F000.
    constexpr uint32_t child_addr = 0x1E000;
    constexpr uint32_t parent_addr = 0x1B000;
    constexpr uint32_t dyn_addr = 0x1F000;
    const auto child_n = put(child_addr, {
                                             0xC0066900,
                                             (0x2843C - 0x28000) / 4,
                                             1,
                                             2,
                                             3,
                                             4,
                                             5,
                                             6,
                                             0xC0012D00,
                                             17,
                                             2,
                                         });
    const auto parent_n = put(parent_addr, {
                                               0xC0023200,
                                               child_addr,
                                               0,
                                               child_n,
                                           });
    const auto dyn_n = put(dyn_addr, {
                                         0xC0012D00,
                                         9,
                                         2,
                                     });
    // Compile child and parent.
    for (int i = 0; i < 2; ++i) {
        submit(cp, {0xC0023200, parent_addr, 0, parent_n});
        assert(cp.run(50) == Result::Idle && cp.last_draw.count == 17);
    }
    assert(cp.display_list_compiles() == 2);
    // Make child page hot -> needs_verify, and mark dyn_addr page Dynamic.
    for (uint64_t fr = 2; fr <= 3; ++fr) {
        f.writes.set_frame(fr);
        put(child_addr + 0xF00, {uint32_t(fr)});
        submit(cp, {0xC0023200, parent_addr, 0, parent_n});
        assert(cp.run(50) == Result::Idle && cp.last_draw.count == 17);
    }
    f.pages.mark_dynamic(dyn_addr, dyn_n * 4);
    // Warm up once so child's checked_dl_epoch matches dynamic_mark_epoch and dyn_addr is remembered.
    submit(cp, {0xC0023200, parent_addr, 0, parent_n, 0xC0023200, dyn_addr, 0, dyn_n});
    assert(cp.run(50) == Result::Idle && cp.last_draw.count == 9);
    // Submit a leading NOP + direct hot child CallIB + dynamic CallIB + nested parent->hot child CallIB.
    // Spend 1 budget to consume the NOP and complete sync_display_lists(), leaving lists_synced == true.
    submit(cp, {
                   0x80000000u,
                   0xC0023200,
                   child_addr,
                   0,
                   child_n,
                   0xC0023200,
                   dyn_addr,
                   0,
                   dyn_n,
                   0xC0023200,
                   parent_addr,
                   0,
                   parent_n,
               });
    assert(cp.run(1) == Result::Busy);
    const uint64_t hits_before = cp.display_list_hits();
    // Hold f.lock on this thread while a worker runs cp.run(50): none of the three CallIBs may block on it.
    std::mutex done_mu;
    std::condition_variable done_cv;
    bool finished = false;
    Result run_res = Result::Fault;
    std::unique_lock tracker_lk(f.lock);
    std::thread worker([&] {
        run_res = cp.run(50);
        {
            std::lock_guard g(done_mu);
            finished = true;
        }
        done_cv.notify_one();
    });
    bool completed_without_lock = false;
    {
        std::unique_lock g(done_mu);
        completed_without_lock = done_cv.wait_for(g, std::chrono::milliseconds(200), [&] { return finished; });
    }
    tracker_lk.unlock();
    worker.join();
    assert(completed_without_lock && run_res == Result::Idle && cp.last_draw.count == 17);
    // Expect 3 hits: direct hot child + parent + cached nested hot child.
    assert(cp.display_list_hits() == hits_before + 3);
    // Patching the hot child's draw count must still be observed through the cached parent CallIB.
    put(child_addr + 9 * 4, {29});
    submit(cp, {0xC0023200, parent_addr, 0, parent_n});
    assert(cp.run(50) == Result::Idle && cp.last_draw.count == 29);
    // Marking the hot child's page Dynamic later must evict it on the next call.
    f.pages.mark_dynamic(child_addr, child_n * 4);
    const uint64_t hits_dyn = cp.display_list_hits();
    submit(cp, {0xC0023200, parent_addr, 0, parent_n});
    assert(cp.run(50) == Result::Idle && cp.last_draw.count == 29);
    // Only parent hits; child was evicted because its page became Dynamic.
    assert(cp.display_list_hits() == hits_dyn + 1);
    // Resetting Dynamic on dyn_addr must let it compile and hit again after two sightings.
    f.pages.reset_dynamic(dyn_addr, dyn_n * 4);
    const uint64_t compiles_before = cp.display_list_compiles();
    for (int i = 0; i < 3; ++i) {
        submit(cp, {0xC0023200, dyn_addr, 0, dyn_n});
        assert(cp.run(50) == Result::Idle && cp.last_draw.count == 9);
    }
    assert(cp.display_list_compiles() == compiles_before + 1);
}

void display_list_cache() {
    ListFixture f;
    f.writes.publish({4095, 2});
    assert(f.pages.page_dirty_epoch(0) && f.pages.page_dirty_epoch(4096) == f.writes.current_epoch());
    if (!latte::feature_stats_enabled() && !std::getenv("RECOMP_LATTE_PACKETS") && f.writes.track({0x1000, 4})) {
        f.writes.untrack({0x1000, 4});
        nested_lists(f);
        patched_lists(f);
        suspended_lists(f);
        assert(f.pages.tracked_static_ranges().empty());
        published_lists(f);
        list_sync_boundaries(f);
        batch_boundaries(f);
        list_bypasses(f);
        volatile_lists(f);
        predicated_lists(f);
        noop_semantic_clear_lists(f);
        shadow_lists(f);
        recent_lists(f);
        compiled_nops();
        compiled_singles();
        cached_calls();
        shadow_bounds();
        shadow_stream_saves();
        hot_list_stream_save();
        hot_list_draw_edits();
        hot_list_lockfree_and_cached_call();
    }
    f.writes.close();
    latte::Processor cp(list_map, clock_value);
    cp.set_display_list_tracker(f.tracker);
    for (unsigned i : {1, 1, 1, 5}) {
        put(0xD000, {0xC0012D00, i, 2});
        submit(cp, {0xC0023200, 0xD000, 0, 3});
        assert(cp.run(20) == Result::Idle && cp.last_draw.count == i && !cp.display_list_compiles());
    }
    const auto epoch = f.writes.current_epoch();
    f.writes.publish({0xD000, 4});
    assert(f.pages.page_dirty_epoch(0xD000) > epoch);
}

void register_side_effects() {
    latte::Processor cp(map, clock_value);
    cp.write(0x288E0, 1);
    cp.write(0x28380, 7);
    cp.dirty.vs_regs = false;
    const auto gen = cp.dirty.shader_regs_gen;
    cp.write(0x288E0, 1);
    assert(cp.read(0x28380) == 0xFF && cp.dirty.vs_regs && cp.dirty.shader_regs_gen != gen);

    uint64_t stamp;
    cp.dirty.sampler[0] = 0;
    const uint32_t n = put(0x100, {0x10000u + 0x3BFFCu / 4, 0, 7});
    assert(cp.submit({ram + 0x100, n * 4}, 0, stamp));
    assert(cp.pump(10) == Result::Idle);
    assert(cp.read(0x3C000) == 7 && (cp.dirty.sampler[0] & 1));
}
void dirty_registers() {
    using Dirty = latte::Processor::DirtyState;
    latte::Processor cp(map, clock_value);
    auto &d = cp.dirty;
    const struct {
        unsigned address;
        bool Dirty::*flag;
    } groups[] = {
        {0x28858, &Dirty::vs_prog},      {0x28844, &Dirty::ps_prog},     {0x28898, &Dirty::fs_prog},
        {0x288E0, &Dirty::fs_prog},      {0x28880, &Dirty::gs_prog},     {0x28870, &Dirty::gs_prog},
        {0x28450, &Dirty::viewport},     {0x28C08, &Dirty::viewport},    {0x28244, &Dirty::scissor},
        {0x28810, &Dirty::clip},         {0x28E0C, &Dirty::raster},      {0x28C48, &Dirty::raster},
        {0x28434, &Dirty::depth_state},  {0x2802C, &Dirty::depth_state}, {0x28808, &Dirty::blend_common},
        {0x2823C, &Dirty::blend_common}, {0x28D44, &Dirty::alpha},       {0x28B0C, &Dirty::stream_out},
        {0x28B50, &Dirty::stream_out},   {0x896C, &Dirty::stream_out},   {0x3CFF4, &Dirty::draw_params},
        {0x3E384, &Dirty::draw_params},  {0x28A94, &Dirty::draw_params}, {0x8C4C, &Dirty::gs_rings},
        {0x288C8, &Dirty::gs_rings},     {0x28A40, &Dirty::gs_rings},    {0x28A6C, &Dirty::gs_rings},
    };
    for (const auto &[address, flag] : groups) {
        const auto value = cp.reg(address) ^ 1;
        d.*flag = false;
        assert(cp.write(address, value) && d.*flag);
        d.*flag = false;
        assert(cp.write(address, value) && !(d.*flag));
    }
    auto run = [&](std::initializer_list<uint32_t> words) {
        uint64_t stamp;
        auto n = put(0, words);
        assert(cp.submit({ram, n * 4}, 0, stamp) && cp.pump(100) == Result::Idle);
    };
    d.ucp_mask = d.cb = d.tex[2] = d.sampler[2] = d.ubo[2] = 0;
    run({0x28E7C / 4,
         1,
         0xC0017400,
         (0x28E20 - 0x28000) / 4,
         1,
         0xC0036900,
         0x10,
         0,
         7,
         0,
         0xC0026D00,
         336 * 7 + 6,
         1,
         0,
         0xC0026E00,
         36 * 3 + 2,
         0,
         1,
         0x289FC / 4,
         3,
         (0x38000 + 28 * 464) / 4,
         1});
    assert(d.ucp_mask == 0x21 && d.cb == 2 && d.tex[2] == 1 && d.sampler[2] == 2 && d.ubo[2] == 0x18000);
    d.cb = d.tex[2] = d.sampler[2] = 0;
    run({0xC0036900, 0x10, 0, 7, 0, 0xC0026D00, 336 * 7 + 6, 1, 0, 0xC0026E00, 36 * 3 + 2, 0, 1});
    assert(!d.cb && !d.tex[2] && !d.sampler[2]);
    auto all_dirty = [&] {
        for (const auto &group : groups) assert(d.*group.flag);
        assert(d.cb == 255 && d.blend == 255 && d.db && d.attrib == 65535 && d.ucp_mask == 63);
        for (unsigned i = 0; i < 3; ++i) assert(d.tex[i] == 65535 && d.sampler[i] == 65535 && d.ubo[i] == UINT32_MAX);
        for (const auto &group : groups) d.*group.flag = false;
        d.cb = d.ucp_mask = d.attrib = d.tex[2] = 0;
    };
    auto clean = [&] {
        d.attrib = 0;
        for (unsigned i = 0; i < 3; ++i) d.tex[i] = d.sampler[i] = 0, d.ubo[i] = 0;
        d.cb = d.blend = d.ucp_mask = 0;
        d.db = d.vs_regs = d.ps_regs = false;
        for (const auto &group : groups) d.*group.flag = false;
    };
    // Neither CONTEXT_CONTROL nor a LOAD that changes nothing may dirty anything.
    clean();
    const auto before = d;
    run({0xC0012800, 0x80000002, 0});
    assert(d == before);
    put(0xA44, {cp.reg(0x28244)});
    run({0xC0036100, 0x800, 0, 0x91, 1});
    assert(d == before);
    // A LOAD that changes one register dirties only that register's group.
    put(0xA44, {cp.reg(0x28244) ^ 1});
    run({0xC0036100, 0x800, 0, 0x91, 1});
    assert(d.scissor);
    d.scissor = false;
    assert(d == before);
    cp.reset();
    all_dirty();
}
void nested_fence() {
    latte::Processor cp(map, clock_value);
    uint32_t size = put(0x200, {
                                   0xC0026900, 2,     0xAA,  0xBB,       0xC0053C00, 0x13,       0x802, 0,
                                   5,          0xFF,  10,    0x0000304A, 0x40000000, 0xC0012D00, 9,     2,
                                   0xC0044700, 0x528, 0x812, 0x42000000, 0x12345678, 0xABCDEF01,
                               });
    uint32_t outer = put(0x100, {
                                    0xC0023200,
                                    0x200,
                                    0,
                                    size,
                                    0xC0033D00,
                                    0x822,
                                    0x40000,
                                    0x10014080,
                                    0,
                                });
    uint32_t first = put(0x40, {0xC0023200, 0x100, 0, outer});
    uint64_t stamp = 0;
    assert(cp.submit({ram + 0x40, first * 4}, 0x20200000, stamp) && stamp == 1);
    // The submitting function may reuse its local array after TCLSubmitToRing returns.
    uint32_t second = put(0x40, {0xC0044700, 0x528, 0x832, 0x60000000, 0, 0, 0x80000000});
    assert(cp.submit({ram + 0x40, second * 4}, 0x20000000, stamp) && stamp == 2);
    assert(cp.read(0xC114) == first + second + 12 && cp.read(0x8700) == 0);
    assert(cp.pump(100) == Result::Waiting);
    assert(cp.read(0x28008) == 0xAA && cp.read(0x2800C) == 0xBB);
    assert(cp.retired == 0 && !cp.take_interrupt() && load(0x820) == 0);
    put(0x800, {0x105});
    // An IB is read as executed. Change the draw count while the processor is parked on WAIT.
    put(0x200 + 14 * 4, {13});
    assert(cp.pump(100) == Result::Idle);
    assert(cp.draws == 1 && cp.last_draw.count == 13);
    assert(cp.read(0x8700) == cp.read(0xC114));
    assert(cp.retired == 2 && load(0x820) == 0x10014080);
    assert(load(0x810) == 0x12345678 && load(0x814) == 0xABCDEF01);
    assert(load(0x830) == 0x55667788 && load(0x834) == 0x11223344);
    assert(cp.take_interrupt() == 177 && cp.take_interrupt() == 181 && cp.take_interrupt() == 181);
    assert(!cp.take_interrupt());
}
void command_buffer_read_pointer() {
    static unsigned waits;
    latte::Processor cp(map, clock_value, nullptr, nullptr, [] { ++waits; }, nullptr);
    const auto list_words = put(0x200, {0xC0012D00, 3, 2});
    const uint32_t end = 0x200 + 4 * list_words;
    auto send = [&](uint32_t value) {
        const auto size = put(0x100, {0xC0023200, 0x200, 0, list_words, 0xC0033D00, 0x822, 0x40000, value, 0});
        uint64_t stamp;
        assert(cp.submit({ram + 0x100, size * 4}, 0x20000000, stamp));
        assert(cp.pump(100) == Result::Idle);
        assert(load(0x820) == value);
    };
    send(end);
    assert(cp.draws == 1 && waits == 0);
    send(end + 4);
    assert(cp.draws == 2 && waits == 1);
}
void registers_and_draws() {
    static unsigned invalidations;
    latte::Processor cp(map, clock_value, nullptr, [](uint32_t addr, uint32_t size) {
        constexpr std::pair<uint32_t, uint32_t> writes[]{{0x10000, 8192}, {0x840, 8}, {0x848, 8}};
        assert(invalidations < std::size(writes) && writes[invalidations] == std::make_pair(addr, size));
        ++invalidations;
    });
    auto n = put(0, {
                        0xC0001000,
                        0,
                        0xC0006900,
                        0x1B2,
                        0xC0002300,
                        0x02000003,
                        0xC0017400,
                        0x202,
                        0xFF,
                        0xC0002300,
                        0x01000003,
                        0xC0017400,
                        0x1B2,
                        0x16,
                        0xC0016800,
                        (0x8958 - 0x8000) / 4,
                        4,
                        0xC0016900,
                        0x10,
                        0x12345,
                        0xC0016900,
                        0x18,
                        (1279u << 10) | 39,
                        0xC0016900,
                        0x28,
                        0x2468,
                        0xC0016900,
                        0x8E,
                        7,
                        0xC0002A00,
                        1,
                        0xC0002F00,
                        3,
                        0xC0012000,
                        0,
                        0,
                        0xC0042701,
                        100,
                        0x420,
                        0,
                        6,
                        0,
                        0xC0034300,
                        0x80800000,
                        32,
                        0x100,
                        4,
                        0xC0053C00,
                        3,
                        0x217F,
                        0,
                        0,
                        0x80000000,
                        4,
                        0xC0004600,
                        0x16,
                        0xC0033D00,
                        0x842,
                        0x10000,
                        0,
                        0,
                        0xC0033D00,
                        0x84B,
                        0x10000,
                        0,
                        0,
                    });
    uint64_t stamp;
    assert(cp.submit({ram, n * 4}, 0, stamp));
    assert(cp.pump(1) == Result::Busy);
    assert(cp.pump(100) == Result::Idle);
    assert(cp.read(0x286C8) == 0x16 && cp.read(0x28808) == 0);
    auto &draw = cp.last_draw;
    assert(draw.color.address == 0x1234500 && draw.color.pitch == 320 && draw.color.height == 256);
    assert(draw.color.format == 0x1A && draw.color.array_mode == 4 && draw.color.write_mask == 7);
    assert(draw.address == 0x420 && draw.primitive == 4 && draw.instances == 3 && draw.count == 6);
    assert(cp.syncs == 1 && invalidations == 3 && cp.events == 1 && cp.read(0x28A90) == 0x16 && !cp.retired);
    assert(load(0x840) == 0x55667788 && load(0x844) == 0x11223344);
    assert(load(0x848) == 0x11223344 && load(0x84C) == 0x55667788);
    n = put(0, {0xC0002F00, 0, 0xC0012D00, 3, 2});
    assert(cp.submit({ram, n * 4}, 0, stamp));
    assert(cp.pump(10) == Result::Idle && cp.last_draw.instances == 1);
}
void stream_offsets() {
    latte::Processor cp(map, clock_value);
    uint64_t stamp;
    cp.write(0x8968, 19);
    put(0x910, {0x01020304});
    auto n = put(0, {0xC0043400, 0x200, 0, 0, 11,    0, 0xC0043400, 0x207, 0x902, 0, 0, 0,
                     0xC0043400, 0x104, 0, 0, 0x912, 0, 0xC0043400, 0x002, 0,     0, 0, 0});
    assert(cp.submit({ram, n * 4}, 0, stamp) && cp.pump(10) == Result::Idle);
    assert(cp.read(0x28AFC) == 11 && load(0x900) == 19);
    assert(cp.read(0x28AEC) == 0x01020304 && cp.read(0x28ADC) == 0);
    n = put(0, {0xC0043400, 0x202, 0, 0, 0, 0});
    assert(cp.submit({ram, n * 4}, 0, stamp) && cp.pump(10) == Result::Idle);
    assert(cp.read(0x28AFC) == 19);
    n = put(0, {0xC0043400, 0x205, 0x912, 0, 0x1002, 0});
    assert(cp.submit({ram, n * 4}, 0, stamp) && cp.pump(10) == Result::Fault);
    assert(load(0x910) == 0x01020304 && cp.read(0x28AFC) == 19);
}
void stream_forwarding() {
    static uint64_t submissions, completed;
    static unsigned requests;
    latte::Processor cp(
        map, clock_value, nullptr, nullptr, [] { assert(false); }, nullptr, [](bool) { return ++submissions; },
        [] { return completed; }, nullptr,
        [](bool) -> std::optional<latte::OcclusionSample> { return latte::OcclusionSample{latte::kNextSubmission, 7}; },
        {[] { ++requests; }});
    const uint32_t expected[3][3] = {{0x11223344, 0x22114433, 0x44332211},
                                     {0x22114433, 0x11223344, 0x33441122},
                                     {0x44332211, 0x33441122, 0x11223344}};
    for (unsigned dst = 0; dst < 3; ++dst) {
        for (unsigned src = 0; src < 3; ++src) {
            cp.write(0x8960, 0x11223344);
            put(0x900, {0xDEADBEEF});
            submit(cp, {0xC0033D00, 0x902,      0x40000, 0xBAD,       0, 0xC0043400,  7, 0x900 | dst,
                        0,          0,          0,       0xC0043400,  4, 0,           0, 0x900 | src,
                        0,          0xC0043B00, 1,       0x900 | src, 0, 0x28B2C / 4, 0});
            assert(cp.run(20) == Result::Idle && !submissions && cp.has_pending_writes());
            assert(cp.read(0x28ADC) == expected[dst][src] && cp.read(0x28B2C) == expected[dst][src]);
            assert(load(0x900) == 0xDEADBEEF);
            cp.assign_unsubmitted(++completed);
            cp.publish_completed_writes(completed);
            assert(load(0x900) == expected[dst][2]);
        }
    }
    assert(requests == 9);
    // A newer overlapping 64-bit write, clock or query must block forwarding an older word.
    for (auto control : {0u, 0x50000u}) {
        completed = submissions;
        submit(cp, {0xC0033D00, 0x906, 0x40000, 0xBAD, 0, 0xC0033D00, 0x902, control, 7, 42, 0xC0043B00, 1,
                    control ? 0x902u : 0x906u, 0, 0x28B2C / 4, 0});
        assert(cp.run(20) == Result::Waiting);
        completed = submissions;
        assert(cp.run(20) == Result::Idle && cp.read(0x28B2C) == (control ? 0x55667788u : 42u));
    }
    submit(cp, {0xC0024600, 0x115, 0x942, 0, 0xC0043400, 4, 0, 0, 0x952, 0});
    assert(cp.run(20) == Result::Waiting);
    completed = submissions;
    assert(cp.run(20) == Result::Idle && !cp.read(0x28ADC));

    latte::Processor shadow(
        map, clock_value, nullptr, nullptr, [] { completed = submissions; }, nullptr,
        [](bool) { return ++submissions; }, [] { return completed; });
    shadow.write(0x8960, 19);
    submit(shadow,
           {0xC0012800, 0x80000010, 0x80000010, 0xC0036400, 0x400,      0, 0,     1, 0xC0043400,  7, 0x402, 0, 0,
            0,          0xC0016C00, 0,          0xBEEF,     0xC0043B00, 1, 0x402, 0, 0x28B2C / 4, 0});
    assert(shadow.pump(20) == Result::Idle);
    shadow.publish_completed_writes(submissions);
    assert(shadow.read(0x28B2C) == 0xBEEF && load(0x400) == 0xBEEF);
}

void ring_wrap() {
    latte::Processor cp(map, clock_value);
    std::vector<uint8_t> padding(65530 * 4);
    for (size_t i = 0; i < padding.size(); i += 4) padding[i] = 0x80;
    uint64_t stamp = 0;
    assert(cp.submit(padding, 0, stamp));
    assert(!cp.submit(padding, 0, stamp));
    assert(cp.pump(65536) == Result::Idle);
    put(0, {0x80000000});
    assert(cp.submit({ram, 4}, 0x20200000, stamp) && stamp == 1);
    assert(cp.read(0xC114) == 1 && cp.read(0x8700) == 65530);
    assert(cp.pump(10) == Result::Idle && cp.read(0x8700) == 1);
}
void context_shadow() {
    latte::Processor cp(map, clock_value);
    uint64_t stamp;
    put(0x310, {0x12345678, 0});
    auto n = put(0, {0xC0012800, 0x80000002, 0x80000002, 0xC0036000, 0x200, 0x80000000, 0, 0, 0xC0036100, 0x300, 0, 4,
                     1, 0xC0016900, 5, 0x87654321});
    assert(cp.submit({ram, n * 4}, 0, stamp));
    assert(cp.pump(100) == Result::Idle);
    assert(cp.read(0x28010) == 0x12345678 && load(0x314) == 0x87654321);
}
// A bank whose shadow area is fully mapped is written without mapping it again for each SET.
void shadow_cache() {
    latte::Processor cp(map, clock_value);
    uint64_t stamp;
    auto run = [&](std::initializer_list<uint32_t> words) {
        const uint32_t n = put(0, words);
        assert(cp.submit({ram, n * 4}, 0, stamp) && cp.pump(100) == Result::Idle);
    };
    // The loop constant bank is 0x180 bytes. SET_LOOP_CONST offsets and data are in words.
    put(0x400, {0x11});
    run({0xC0012800, 0x80000010, 0x80000010, 0xC0036400, 0x400, 0, 0, 1});
    assert(cp.read(0x3E200) == 0x11);
    const unsigned before = map_calls;
    for (uint32_t i = 0; i < 20; i++) run({0xC0016C00, i % 4, 0x100 + i});
    assert(map_calls == before);
    for (uint32_t k = 0; k < 4; k++) assert(load(0x400 + 4 * k) == 0x110 + k && cp.read(0x3E200 + 4 * k) == 0x110 + k);
    for (uint32_t n : {1u, 3u, 4u, 6u, 7u}) {
        const uint32_t words = put(0x600, {0xC0006C00u | (n << 16), 19, 1, 2, 3, 4, 5, 6, 7, 8, 9});
        run({0xC0023200, 0x600, 0, n + 2});
        for (uint32_t i = 0; i < n; ++i) assert(cp.read(0x3E24C + 4 * i) == i + 1 && load(0x44C + 4 * i) == i + 1);
        // Check the copy itself when the SET payload starts one word before its shadow.
        std::memcpy(ram + 0x440, ram + 0x600, words * 4);
        run({0xC0023200, 0x440, 0, n + 2});
        for (uint32_t i = 0; i < n; ++i) assert(load(0x44C + 4 * i) == i + 1);
        assert(load(0x44C + 4 * n) == n + 2);
    }
    // LOAD moves the shadow area between SETs.
    put(0x800, {0x22});
    run({0xC0036400, 0x800, 0, 0, 1, 0xC0016C00, 1, 0xBEEF});
    assert(load(0x804) == 0xBEEF && load(0x404) == 0x111 && cp.read(0x3E204) == 0xBEEF);
    // A shadow area that runs past mapped memory falls back to mapping each SET.
    run({0xC0036400, 0xF00, 0, 0, 1, 0xC0016C00, 0, 7, 0xC0016C00, 0x3F, 9});
    assert(load(0xF00) == 7 && load(0xFFC) == 9 && map_calls > before);
    uint32_t n = put(0, {0xC0016C00, 0x40, 1});
    assert(cp.submit({ram, n * 4}, 0, stamp) && cp.pump(100) == Result::Fault);
}
// SET_* and LOAD_* store whole register runs with write()'s statistics and its 0x288E0 reset.
void register_runs() {
    auto &stats = latte::feature_stats();
    latte::Processor cp(map, clock_value);
    uint64_t stamp;
    constexpr uint32_t first = 0x28380, last = 0x288E4, words = (last - first) / 4 + 1;
    std::vector<uint32_t> context{0xC0006900 | words << 16, (first - 0x28000) / 4};
    context.resize(2 + words);
    auto at = [&](uint32_t reg) -> uint32_t & { return context[2 + (reg - first) / 4]; };
    for (uint32_t i = 0; i < 4; i++) at(0x28380 + 4 * i) = 0x11 * (i + 1);
    at(0x28814) = (1u << 19) | (1u << 20);
    at(0x288BC) = 0x1234;
    at(0x288E0) = 0x5;
    for (uint32_t i = 0; i < context.size(); i++) put(i * 4, {context[i]});
    const uint32_t resource = 0x38230, config = 0x8100, end = context.size() * 4;
    put(end, {0xC0076D00, (resource - 0x38000) / 4, 1, 2, 3, 4, 5, 6, 7, 0xC0016800, (config - 0x8000) / 4, 7});
    uint64_t before[9];
    for (uint32_t i = 0; i < 7; i++) before[i] = stats.registers[resource / 4 + i];
    before[7] = stats.registers[config / 4];
    before[8] = stats.registers[0x288BC / 4];
    const uint64_t bit19 = stats.context_bits[(0x28814 - 0x28000) / 4][19].load();
    const uint64_t bit20 = stats.context_bits[(0x28814 - 0x28000) / 4][20].load();
    assert(cp.submit({ram, end + 48}, 0, stamp) && cp.pump(100) == Result::Idle);
    assert(cp.read(0x28380) == 0xFF && cp.read(0x28384) == 0x22 && cp.read(0x28388) == 0xFF &&
           cp.read(0x2838C) == 0x44);
    assert(cp.read(0x28814) == ((1u << 19) | (1u << 20)) && cp.read(0x288BC) == 0x1234 && cp.read(0x288E0) == 5);
    for (uint32_t i = 0; i < 7; i++) {
        assert(cp.read(resource + 4 * i) == i + 1);
        assert(stats.registers[resource / 4 + i] == before[i] + 1);
    }
    assert(cp.read(config) == 7 && stats.registers[config / 4] == before[7] + 1);
    assert(stats.registers[0x288BC / 4] == before[8] + 1);
    assert(stats.context_bits[(0x28814 - 0x28000) / 4][19] == bit19 &&
           stats.context_bits[(0x28814 - 0x28000) / 4][20] == bit20 + 1);
    // LOAD_CONTEXT_REG goes through the same path.
    put(0x9BC, {0x4321});
    put(0x9E0, {0x2});
    const uint32_t load = put(0, {0xC0012800, 0x80000002, 0x80000002, 0xC0056100, 0x100, 0, 0x22F, 1, 0x238, 1});
    assert(cp.submit({ram, load * 4}, 0, stamp) && cp.pump(100) == Result::Idle);
    assert(cp.read(0x288BC) == 0x4321 && stats.registers[0x288BC / 4] == before[8] + 2);
    assert(cp.read(0x288E0) == 2 && cp.read(0x28384) == 0xFF && cp.read(0x2838C) == 0x44);
}
void ordered_occlusion_clears() {
    static uint64_t submitted, completed, samples;
    latte::Processor cp(
        map, clock_value, nullptr, nullptr, [] { completed = submitted; }, nullptr, [](bool) { return ++submitted; },
        [] { return completed; }, nullptr,
        [](bool begin) -> std::optional<latte::OcclusionSample> {
            return latte::OcclusionSample{0, 42 + (begin ? 0 : samples)};
        });
    // Reuse an old, visible result. A pending replacement must not predicate a NO_WAIT draw on it.
    samples = 9;
    submit(cp, {0xC0024600, 0x115, 0x900, 0, 0xC0024600, 0x115, 0x908, 0});
    assert(cp.run(20) == Result::Idle);
    samples = 0;
    std::fill_n(ram + 0x8ff, 34, 0x6d);
    submit(cp, {0xC0033D00, 0x900,      0,          0,       0,          0xC0033D00, 0x908,      0,     0,
                0,          0xC0033D00, 0x910,      0,       0,          0,          0xC0033D00, 0x918, 0,
                0,          0,          0xC0024600, 0x115,   0x900,      0,          0xC0024600, 0x115, 0x908,
                0,          0xC0012000, 0x900,      0x10000, 0xC0012D00, 3,          2});
    assert(cp.run(20) == Result::Idle && submitted == 0 && cp.draws == 1);
    assert(cp.has_pending_writes() && load(0x900) == 0x6d6d6d6d);
    // A real read of the second backend still submits and waits for the counter.
    submit(cp, {0xC0043B00, 1, 0x91C, 0, 0x28B2C / 4, 0});
    assert(cp.run(20) == Result::Waiting && submitted == 1);
    completed = submitted;
    assert(cp.run(20) == Result::Idle && cp.read(0x28B2C) == 0x80000000);
    assert(ram[0x8ff] == 0x6d && ram[0x920] == 0x6d);
    for (unsigned off = 0; off < 32; off += 8) {
        uint64_t value;
        memcpy(&value, ram + 0x900 + off, 8);
        assert(value == ((1ull << 63) | (off < 16 ? 42 : 0)));
    }
    // An ordinary write with payload must still be visible before the query replaces it.
    submit(cp, {0xC0033D00, 0x900, 0, 7, 0, 0xC0024600, 0x115, 0x900, 0});
    assert(cp.run(20) == Result::Waiting && submitted == 2);
    completed = submitted;
    assert(cp.run(20) == Result::Idle);
    // HINT_WAIT must resolve the new query and use its nonzero delta to skip this draw.
    samples = 5;
    submit(cp, {0xC0033D00, 0xA00,      0,          0,       0,          0xC0033D00, 0xA08,      0,     0,
                0,          0xC0033D00, 0xA10,      0,       0,          0,          0xC0033D00, 0xA18, 0,
                0,          0,          0xC0024600, 0x115,   0xA00,      0,          0xC0024600, 0x115, 0xA08,
                0,          0xC0012000, 0xA00,      0x11000, 0xC0012D00, 3,          2});
    assert(cp.run(20) == Result::Idle && submitted == 3 && completed == 3 && cp.draws == 1);
    // A lone clear of the second backend must finish before the immediate sample writes it.
    submit(cp, {0xC0033D00, 0xB10, 0, 0, 0, 0xC0024600, 0x115, 0xB00, 0});
    assert(cp.run(20) == Result::Waiting && submitted == 4);
    completed = submitted;
    assert(cp.run(20) == Result::Idle);
    uint64_t second;
    memcpy(&second, ram + 0xB10, 8);
    assert(second == (1ull << 63));
}
void predication_progress() {
    static uint64_t submitted, completed;
    static unsigned waits;
    latte::Processor cp(
        map, clock_value, [](latte::Processor &) { completed = submitted; }, nullptr,
        [] {
            ++waits;
            completed = submitted;
        },
        nullptr, [](bool) { return ++submitted; }, [] { return completed; }, nullptr,
        [](bool begin) -> std::optional<latte::OcclusionSample> {
            if (begin) return latte::OcclusionSample{};
            return latte::OcclusionSample{
                latte::kNextSubmission, 0, {}, [](const std::shared_ptr<void> &) { return uint64_t(5); }};
        });
    // Submit the query without waiting. The first draw runs before completion, the second sees five samples.
    submit(cp, {0xC0024600, 0x115, 0xC00, 0, 0xC0024600, 0x115, 0xC08, 0, 0xC0012000, 0xC00, 0x10000, 0xC0012D00, 3, 2,
                0xC0012D00, 3, 2});
    assert(cp.run(20) == Result::Idle && cp.draws == 1 && submitted == 1 && !waits && !cp.has_pending_writes());
    // In a long run of queries, the ninth initialization orders the first eight results.
    for (uint32_t i = 0; i <= 8; ++i) {
        const uint32_t a = 0xD00 + 32 * i;
        submit(cp, {0xC0033D00, a,      0, 0, 0, 0xC0033D00, a + 8, 0, 0, 0,          0xC0033D00, a + 16, 0, 0, 0,
                    0xC0033D00, a + 24, 0, 0, 0, 0xC0024600, 0x115, a, 0, 0xC0024600, 0x115,      a + 8,  0});
        if (i == 8) {
            assert(cp.run(20) == Result::Waiting && submitted == 2);
            completed = submitted;
        }
        assert(cp.run(20) == Result::Idle);
    }
    // NO_WAIT can cull from the first batch. HINT_WAIT waits only for the remaining query.
    submit(cp, {0xC0012000, 0xD00, 0x10000, 0xC0012D00, 3, 2, 0xC0012000, 0xE00, 0x11000, 0xC0012D00, 3, 2});
    assert(cp.run(20) == Result::Idle && cp.draws == 1 && submitted == 3 && waits == 1 && !cp.has_pending_writes());
}
void idle_load() {
    static unsigned waits;
    static uint64_t submitted, completed;
    latte::Processor cp(
        map, clock_value, nullptr, nullptr,
        [] {
            ++waits;
            completed = submitted;
        },
        nullptr, [](bool) { return ++submitted; }, [] { return completed; }, nullptr);
    uint64_t stamp;
    // The idle request does not block on GPU work when no pending write overlaps the loaded words.
    put(0x310, {0x12345678});
    auto n = put(0, {0xC0012800, 0x80000002, 0x80000002, 0xC0036100, 0x300, 0x80000000, 4, 1});
    assert(cp.submit({ram, n * 4}, 0, stamp) && cp.pump(100) == Result::Idle);
    assert(cp.read(0x28010) == 0x12345678 && waits == 0);
    // A pending EOP write elsewhere stays queued while the load runs.
    put(0x310, {0x2468});
    n = put(0, {0xC0044700, 0x528, 0x402, 0x20000000, 0x1357, 0, 0xC0036100, 0x300, 0x80000000, 4, 1});
    assert(cp.submit({ram, n * 4}, 0, stamp) && cp.pump(100) == Result::Idle);
    assert(cp.read(0x28010) == 0x2468 && load(0x400) == 0 && waits == 0);
    completed = submitted;
    cp.publish_completed_writes();
    assert(load(0x400) == 0x1357);
    // A pending EOP write into the loaded words is waited for once, then loaded.
    n = put(0, {0xC0044700, 0x528, 0x312, 0x20000000, 0xCAFEF00D, 0, 0xC0036100, 0x300, 0x80000000, 4, 1});
    assert(cp.submit({ram, n * 4}, 0, stamp) && cp.pump(100) == Result::Idle);
    assert(cp.read(0x28010) == 0xCAFEF00D && waits == 1);
    const auto before = submitted;
    n = put(0, {0xC0044700, 0x528, 0x402, 0x20000000, 0x1111, 0, 0xC0033D00, 0x406, 0x40000, 0x2222, 0, 0xC0044700,
                0x528, 0x40a, 0x20000000, 0x3333, 0});
    assert(cp.submit({ram, n * 4}, 0, stamp) && cp.pump(100) == Result::Idle);
    assert(submitted == before + 1 && load(0x400) == 0x1357);
    cp.publish_completed_writes(submitted);
    assert(load(0x400) == 0x1111 && load(0x404) == 0x2222 && load(0x408) == 0x3333);
}
// Another core writes into an indirect buffer while the command processor decodes it. A map() call
// or a draw falls between the processor's checks and its uses, so a packet field read again would show.
uint32_t racing_map_address, racing_word, racing_value;
uint8_t *racing_map(uint32_t address, uint32_t bytes) {
    if (address == racing_map_address) put(racing_word, {racing_value});
    return list_map(address, bytes);
}
void racing_writes() {
    uint64_t stamp;
    auto run = [&](latte::Processor &p, uint32_t words) {
        const uint32_t ring = put(0, {0xC0023200, 0x1000, 0, words});
        assert(p.submit({ram, ring * 4}, 0, stamp) && p.pump(100) == Result::Idle);
    };
    {
        // LOAD_CONTEXT_REG: the offset changes when the processor maps the whole bank.
        latte::Processor cp(racing_map, clock_value);
        put(0x3800, {0x1234, 0x5678});
        const uint32_t n = put(0x1000, {0xC0012800, 0x80000002, 0x80000002, 0xC0036100, 0x3000, 0, 0x200, 1});
        racing_map_address = 0x3000;
        racing_word = 0x1000 + 6 * 4;
        racing_value = 0x201;
        run(cp, n);
        assert(load(racing_word) == 0x201);
        assert(cp.read(0x28800) == 0x1234 && cp.read(0x28804) == 0);
    }
    {
        // STRMOUT_BUFFER_UPDATE: the save address changes after it was mapped.
        latte::Processor cp(racing_map, clock_value);
        put(0x3100, {0xAAAAAAAA});
        put(0x3200, {0xAAAAAAAA});
        const uint32_t n = put(0x1000, {0xC0043400, 7, 0x3102, 0, 0, 0});
        racing_map_address = 0x3100;
        racing_word = 0x1000 + 2 * 4;
        racing_value = 0x3202;
        run(cp, n);
        assert(load(racing_word) == 0x3202);
        assert(load(0x3100) == 0 && load(0x3200) == 0xAAAAAAAA);
    }
    {
        // Immediate index data stays as it was checked for the whole draw.
        static std::vector<uint8_t> indices;
        latte::Processor cp(list_map, clock_value, [](latte::Processor &p) {
            put(0x1000 + 3 * 4, {0xFFFFFFFF, 0xFFFFFFFF});
            indices.assign(p.last_draw.immediate.begin(), p.last_draw.immediate.end());
        });
        const uint32_t n = put(0x1000, {0xC0032E00, 4, 2, 0x00010002, 0x00030004});
        run(cp, n);
        assert((indices == std::vector<uint8_t>{0, 1, 0, 2, 0, 3, 0, 4}));
    }
}
void saved_state() {
    static uint64_t done;
    latte::Processor cp(
        map, clock_value, nullptr, nullptr, nullptr, nullptr, [](bool) { return uint64_t(1); }, [] { return done; });
    assert(cp.idle());
    // Shadowed registers, draw setup, a sampled clock and an active predicate.
    submit(cp, {0xC0012800, 0x80000002, 0x80000002, 0xC0036100, 0x300, 0, 4, 1, 0xC0002A00, 9, 0xC0002F00, 3,
                0xC0012000, 0x400, 0x10100, 0x3F40 / 4, 1});
    assert(!cp.idle());
    assert(cp.pump(100) == Result::Idle && cp.idle());
    submit(cp, {0xC0044700, 0x528, 0x402, 0x20000000, 1, 0});
    assert(cp.pump(100) == Result::Idle && !cp.idle());
    done = 1;
    cp.publish_completed_writes();
    assert(cp.idle());
    const auto state = cp.save_state();

    auto continues = [&](latte::Processor &next) {
        assert(next.idle() && next.retired == 2 && next.read(0x8700) == cp.read(0x8700));
        assert(next.read(0x3F38) == uint32_t(clock_value()) && next.dirty.cb == 0xFF);
        put(0x310, {0});
        submit(next, {0xC0016900, 4, 0x77, 0xC0012D00, 3, 2});
        assert(next.pump(100) == Result::Idle && next.retired == 3 && next.draws == state.fixed.draws + 1);
        assert(next.last_draw.index_type == 9 && next.last_draw.instances == 3 && load(0x310) == 0x77);
    };
    latte::Processor other(map, clock_value);
    other.restore_state(state);
    continues(other);
    // A restore abandons a submission that is still waiting.
    submit(other, {0xC0053C00, 0x13, 0x202, 0, 1, 0xFFFFFFFF, 4});
    put(0x200, {0});
    assert(other.pump(100) == Result::Waiting && !other.idle());
    other.restore_state(state);
    continues(other);
    // The restored predicate decides the next draw from its query.
    for (uint64_t samples : {0, 1}) {
        auto queried = state;
        queried.query_samples = {{state.fixed.predicate_address, samples}};
        other.restore_state(queried);
        submit(other, {0xC0012D00, 3, 2});
        assert(other.pump(100) == Result::Idle && other.draws == state.fixed.draws + samples);
    }
    done = 0;
}
void invalid(std::initializer_list<uint32_t> words) {
    latte::Processor cp(map, clock_value);
    uint64_t stamp;
    auto n = put(0, words);
    assert(cp.submit({ram, n * 4}, 0x20000000, stamp));
    assert(cp.pump(100) == Result::Fault && cp.error && cp.retired == 0 && !cp.take_interrupt());
    assert(!cp.submit({ram, n * 4}, 0, stamp));
}
void unsupported_feature_totals() {
    assert(latte::is_benign_setup_register(0x8C00));   // SQ_CONFIG
    assert(latte::is_benign_setup_register(0x280C0));  // CB_COLOR0_TILE
    assert(latte::is_benign_setup_register(0x28850));  // SQ_PGM_RESOURCES_PS
    assert(latte::is_benign_setup_register(0x28C0C));  // PA_CL_GB_VERT_CLIP_ADJ
    assert(!latte::is_benign_setup_register(0x8C01));  // unaligned
    assert(!latte::is_benign_setup_register(0x8B40));  // PA_SC_AA_SAMPLE_LOCS_2S
    assert(!latte::is_benign_setup_register(0x28204)); // PA_SC_WINDOW_SCISSOR_TL
    assert(!latte::is_benign_setup_register(0x286D0)); // SPI_PS_IN_CONTROL_1
    assert(!latte::is_benign_setup_register(0x286D4)); // SPI_INTERP_CONTROL_0
    assert(!latte::is_benign_setup_register(0x28804)); // CB_BLEND_CONTROL
    assert(!latte::is_benign_setup_register(0x28854)); // SQ_PGM_EXPORTS_PS
    assert(!latte::is_benign_setup_register(0x28A08)); // PA_SU_LINE_CNTL
    assert(!latte::is_benign_setup_register(0x28A10)); // VGT_OUTPUT_PATH_CNTL
    assert(!latte::is_benign_setup_register(0x28A4C)); // PA_SC_MODE_CNTL
    assert(!latte::is_benign_setup_register(0x28C30)); // CB_CLRCMP_CONTROL

    // Primitive restart registers are consumed by the draw path, not unused.
    auto &global = latte::feature_stats();
    latte::Processor cp(map, clock_value);
    const uint64_t idx_before = global.registers[0x2840C / 4].load();
    const uint64_t en_before = global.registers[0x28A94 / 4].load();
    const uint64_t en_bit0 = global.context_bits[(0x28A94 - 0x28000) / 4][0].load();
    const uint64_t en_bit1 = global.context_bits[(0x28A94 - 0x28000) / 4][1].load();
    const uint64_t benign_before = global.registers[0x8C00 / 4].load();
    assert(cp.write(0x2840C, 0xFFFF) && cp.write(0x28A94, 3) && cp.write(0x8C00, 1));
    assert(global.registers[0x2840C / 4].load() == idx_before);
    assert(global.registers[0x28A94 / 4].load() == en_before);
    assert(global.context_bits[(0x28A94 - 0x28000) / 4][0].load() == en_bit0);
    assert(global.context_bits[(0x28A94 - 0x28000) / 4][1].load() == en_bit1 + 1);
    assert(global.registers[0x8C00 / 4].load() == benign_before + 1);

    auto capture = [](const latte::FeatureStats &stats, bool verbose) {
        FILE *f = std::tmpfile();
        assert(f);
        stats.print(f, verbose);
        std::fflush(f);
        std::fseek(f, 0, SEEK_END);
        long len = std::ftell(f);
        assert(len >= 0);
        std::fseek(f, 0, SEEK_SET);
        std::string out(static_cast<size_t>(len), '\0');
        assert(std::fread(out.data(), 1, out.size(), f) == out.size());
        std::fclose(f);
        return out;
    };

    const std::string global_summary = capture(global, false);
    assert(global_summary.find("08C00") == std::string::npos);
    assert(global_summary.find("benign setup registers:") != std::string::npos);

    latte::FeatureStats local;
    local.features[{"test feature", 0x12}] = 4;
    local.registers[0x8C00 / 4].store(3);
    local.registers[0x28850 / 4].store(2);
    local.registers[0x28C0C / 4].store(2);
    local.registers[0x286D4 / 4].store(2);
    local.registers[0x28A08 / 4].store(1);
    local.context_bits[(0x28814 - 0x28000) / 4][20].store(1);

    const std::string summary = capture(local, false);
    const size_t pos_feature = summary.find("  test feature 12 4\n");
    const size_t pos_reg1 = summary.find("  register 286D4 2\n");
    const size_t pos_reg2 = summary.find("  register 28A08 1\n");
    const size_t pos_bit = summary.find("  register 28814 bit 20 1\n");
    const size_t pos_benign =
        summary.find("  benign setup registers: 3 registers, 7 writes (set RECOMP_LATTE_STATS_VERBOSE=1 to list)\n");
    assert(pos_feature != std::string::npos);
    assert(pos_reg1 != std::string::npos && pos_reg2 != std::string::npos);
    assert(pos_bit != std::string::npos && pos_benign != std::string::npos);
    assert(pos_feature < pos_reg1 && pos_reg1 < pos_reg2 && pos_reg2 < pos_bit && pos_bit < pos_benign);
    assert(summary.find("08C00") == std::string::npos);
    assert(summary.find("28850") == std::string::npos);
    assert(summary.find("28C0C") == std::string::npos);

    const std::string verbose = capture(local, true);
    const size_t v_reg1 = verbose.find("  register 286D4 2\n");
    const size_t v_benign = verbose.find("  benign setup registers: 3 registers, 7 writes\n");
    const size_t v_b1 = verbose.find("    register 08C00 3\n");
    const size_t v_b2 = verbose.find("    register 28850 2\n");
    const size_t v_b3 = verbose.find("    register 28C0C 2\n");
    assert(v_reg1 != std::string::npos && v_benign != std::string::npos);
    assert(v_b1 != std::string::npos && v_b2 != std::string::npos && v_b3 != std::string::npos);
    assert(v_reg1 < v_benign && v_benign < v_b1 && v_b1 < v_b2 && v_b2 < v_b3);

    latte::FeatureStats unknown_only;
    unknown_only.registers[0x286D4 / 4].store(1);
    const std::string clean = capture(unknown_only, false);
    assert(clean.find("  register 286D4 1\n") != std::string::npos);
    assert(clean.find("benign setup registers") == std::string::npos);
}
}

int main() {
    automatic_quads();
    assert(latte::feature_stats_enabled() == (std::getenv("RECOMP_LATTE_STATS") != nullptr));
    writes_before_watching();
    display_list_cache();
    noop_semantic_clear();
    shadow_stores();
    dirty_registers();
    performance_overlay();
    register_side_effects();
    nested_fence();
    command_buffer_read_pointer();
    registers_and_draws();
    context_shadow();
    idle_load();
    saved_state();
    ordered_occlusion_clears();
    predication_progress();
    stream_offsets();
    stream_forwarding();
    racing_writes();
    ring_wrap();
    invalid({0xC0033D00, 2});                               // truncated
    invalid({0xC0002A00, 4, 0xC0022E00, 3, 1, 0x10000});    // missing final halfword
    invalid({0xC0002A00, 9, 0xC0022E00, 0xFFFFFFFF, 1, 0}); // oversized immediate count
    invalid({0xC0023200, 0xF00, 0, 128});                   // IB crosses mapped RAM
    invalid({0xC0023200, 0, 0, 4});                         // recursive IB
    invalid({0xC0026900, 0x3FF, 1, 2});                     // register block crosses the context bank
    invalid({0xC0044700, 0x528, 4094, 0x42000000, 7, 8});   // partial write must fault
    invalid({0xC000FF00, 0});
    auto &stats = latte::feature_stats();
    assert(stats.features.at(std::make_pair(std::string("CP unsupported opcode"), 255u)) == 1);
    latte::Processor cp(map, clock_value);
    const uint32_t addr = 0x288BC;
    uint64_t prior = stats.registers[addr / 4];
    assert(cp.write(addr, 0x1234) && cp.write(addr, 0));
    assert(stats.registers[addr / 4] == prior + 1);
    auto &raster = stats.context_bits[(0x28814 - 0x28000) / 4];
    assert(cp.write(0x28814, (1u << 19) | (1u << 20)) && cp.write(0x28814, 1u << 19));
    assert(raster[20] == 1 && raster[19] == 0);
    register_runs();
    shadow_cache();
    unsupported_feature_totals();
    puts("latte_test: ok");
}
