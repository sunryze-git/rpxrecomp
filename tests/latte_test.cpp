// Big-endian guest packet streams, including a CPU-owned fence inside a display list.
#include "latte_cp.h"
#include "latte_stats.h"
#include "gx2_frame_stats.h"
#include "gx2_texture_tracker.h"
#include <cassert>
#include <cstdio>
#include <cstring>

using latte::Result;
__thread uint8_t *ppc_mem;
void ppc_no_process(const char *) { std::abort(); }
namespace {
void performance_overlay() {
    gx2::vk::FrameStats stats;
    CafeUiPerformance sample;
    auto flip = [&](uint64_t interval) {
        stats.record(interval, 42, 1000000, 2000000, 3000000, 4000000, 5, 6, 7, 8, 1024, 512, 2, 500000);
    };
    stats.poll(true, sample);
    flip(1000000000);
    flip(10000000);
    flip(30000000);
    stats.poll(true, sample);
    assert(sample.frames == 2 && sample.elapsed == 40000000 && sample.longest == 30000000);
    assert(sample.draws == 84 && sample.draw_cpu == 2000000 && sample.draw_time == 4000000);
    assert(sample.waits == 6000000 && sample.readback == 8000000 && sample.submits == 10);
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
    return uint64_t(address)+bytes <= sizeof ram ? ram+address : nullptr;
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
    const auto count = put(0,words);
    assert(cp.submit({ram,count*4},0x20200000,stamp));
}

struct ListFixture {
    gx2::GuestPageTable pages;
    gx2::WriteTracker writes{ram,&pages};
    std::recursive_mutex lock;
    std::shared_ptr<gx2::DisplayListTracker> tracker = std::make_shared<gx2::DisplayListTracker>(pages,writes,lock);
    bool watched(uint32_t addr) const { return pages.range_has_flag(addr,1,gx2::PageKind::DisplayList); }
};

struct DrawSnapshot {
    std::array<uint32_t,9> args;
    std::vector<uint8_t> indices;
    latte::Processor::DirtyState dirty;
    bool operator==(const DrawSnapshot &) const = default;
};
std::vector<DrawSnapshot> draw_stream;
void record_draw(latte::Processor &cp) {
    const auto &d = cp.last_draw;
    draw_stream.push_back({{d.opcode,d.primitive,d.count,d.instances,d.index_type,d.address,d.fetch,d.vertex,d.pixel},
                           {d.immediate.begin(),d.immediate.end()},cp.dirty});
    cp.dirty.attrib = cp.dirty.tex[0] = cp.dirty.sampler[0] = cp.dirty.ubo[0] = 0;
    cp.dirty.cb = cp.dirty.blend = cp.dirty.ucp_mask = 0;
    cp.dirty.vs_regs = cp.dirty.fs_prog = cp.dirty.viewport = cp.dirty.db = false;
}

void nested_lists(ListFixture &f) {
    latte::Processor ref(list_map,clock_value,record_draw), cp(list_map,clock_value,record_draw);
    cp.set_display_list_tracker(f.tracker);
    auto n = put(0x7000,{
        0x80000000, 0xC0001000,0, 0x8958/4,4, 0xC0017400,0x238,1,
        0xC0002A00,0, 0xC0002F00,3, 0xC0032E00,3,2,0x00010002,0x00030000,
        0xC0026800,(0xA400-0x8000)/4,3,5, 0xC0036900,16,1,2,3,
        0xC0046A00,1022,1,2,3,4, 0xC0016B00,0,17, 0xC0026C00,31,1,2,
        0xC0046D00,5,1,2,3,4, 0xC0026E00,2,5,6, 0xC0026F00,0,7,8,
        0x10000+0x28380/4,9,10, 0xC0016900,0x238,1, 0xC0016900,0x10F,77,
        0xC0042700,12,0x800,0,9,0, 0xC0032B00,0x400,0,6,0,
        0x28B28/4,4, 0x28B2C/4,28, 0x28B30/4,2, 0xC0012D00,0,64,
    });
    for (uint32_t i = 6; i; --i)
        n = put(i*4096,{0xC0012D00,i,2, 0xC0023200,(i+1)*4096,0,n, 0xC0012D00,20+i,2});
    auto run = [&](latte::Processor &p, unsigned budget) {
        draw_stream.clear();
        submit(p,{0xC0023200,0x1000,0,n});
        unsigned steps = 1;
        while (p.run(budget) == Result::Busy) ++steps;
        assert(!p.error && p.retired == p.submitted && p.last_draw.immediate.empty());
        return std::pair{steps,draw_stream};
    };
    auto shadow = [](latte::Processor &p, uint32_t address) {
        submit(p,{0xC0012800,0x80000002,0x80000002, 0xC0036100,address,0,0,0});
        assert(p.run(10) == Result::Idle);
    };
    const auto scans = f.writes.scan_count();
    for (unsigned pass = 0; pass < 5; ++pass) {
        if (pass == 3) {
            shadow(ref,0x10000);
            shadow(cp,0x11000);
        }
        const unsigned budget = pass == 4 ? 1 : 1000;
        const auto reference = run(ref,budget);
        assert(reference == run(cp,budget) && reference.second.size() == 16);
        assert(reference.second[6].indices.size() == 8 && reference.second[9].args[2] == 12);
        assert(ref.dirty == cp.dirty && ref.draws == cp.draws);
        for (uint32_t reg = 0; reg < 0x40000; reg += 4) assert(ref.reg(reg) == cp.reg(reg));
        assert(!memcmp(ram+0x10000,ram+0x11000,4096));
        assert(load(0x11040) == (pass >= 3 ? 1u : 0u));
        assert(cp.display_list_compiles() == (pass ? 7u : 0u));
        if (!pass) assert(!f.watched(0x1000) && f.writes.scan_count() == scans);
        if (pass == 2) assert(cp.display_list_hits() == 7);
    }
    assert(cp.display_list_hits() == 21 && !cp.display_list_invalidations());
    std::printf("latte_test: nested lists, %llu hits, %llu compiles, %llu invalidations\n",
                (unsigned long long)cp.display_list_hits(),(unsigned long long)cp.display_list_compiles(),
                (unsigned long long)cp.display_list_invalidations());
    // An active shadow over the leaf must force interpretation even on a warm hit.
    shadow(cp,0x7000);
    run(cp,1000);
    assert(cp.display_list_hits() == 27);
    cp.reset();
    assert(f.pages.tracked_static_ranges().empty());
}

void patched_lists(ListFixture &f) {
    latte::Processor cp(list_map,clock_value);
    cp.set_display_list_tracker(f.tracker);
    const auto n = put(0x8FF8,{0x8958/4,4, 0xC0012D00,3,2});
    auto run = [&] {
        submit(cp,{0xC0023200,0x8FF8,0,n});
        assert(cp.run(10) == Result::Idle);
    };
    run();
    run();
    assert(cp.display_list_compiles() == 1 && f.watched(0x8000) && f.watched(0x9000));
    put(0x9100,{7});
    run();
    assert(!cp.display_list_invalidations() && cp.display_list_hits() == 1);
    put(0x9004,{13});
    run();
    assert(cp.last_draw.count == 13 && cp.display_list_invalidations() == 1 && cp.display_list_compiles() == 2);
    run();
    put(0x8FFC,{5});
    run();
    assert(cp.last_draw.primitive == 5 && cp.display_list_invalidations() == 2);
    assert(!f.watched(0x8000) && !f.watched(0x9000) && f.pages.is_dynamic(0x9000));
    const auto scans = f.writes.scan_count();
    for (uint32_t i = 0; i < 20; ++i) {
        put(0x9004,{i});
        run();
        assert(cp.last_draw.count == i);
    }
    assert(f.writes.scan_count() == scans && cp.display_list_compiles() == 2);
    std::printf("latte_test: patched list, %llu hits, %llu compiles, %llu invalidations\n",
                (unsigned long long)cp.display_list_hits(),(unsigned long long)cp.display_list_compiles(),
                (unsigned long long)cp.display_list_invalidations());
    f.pages.reset_dynamic(0x8000,8192);
    // A list that changes on every call must never arm a watch in the first place.
    for (uint32_t i = 0; i < 10; ++i) {
        put(0x9004,{i});
        run();
        assert(!f.watched(0x9000) && cp.last_draw.count == i);
    }
}

void suspended_lists(ListFixture &f) {
    static uint64_t submitted, completed;
    latte::Processor cp(list_map,clock_value,nullptr,nullptr,nullptr,nullptr,
                        [](bool) { return ++submitted; },[] { return completed; });
    cp.set_display_list_tracker(f.tracker);
    const auto leaf = put(0xB000,{0xC0012D00,2,2});
    const auto n = put(0xA000,{0xC0012D00,1,2, 0xC0023200,0xB000,0,leaf, 0xC0012D00,3,2});
    for (unsigned i = 0; i < 3; ++i) {
        submit(cp,{0xC0023200,0xA000,0,n});
        assert(cp.run(20) == Result::Idle);
    }
    assert(cp.draws == 9 && cp.display_list_hits() == 2);
    submit(cp,{0xC0033D00,0xB006,0x40000,17,0, 0xC0023200,0xA000,0,n});
    assert(cp.run(20) == Result::Waiting && cp.draws == 10 && cp.last_draw.count == 1);
    assert(cp.run(20) == Result::Waiting && cp.draws == 10);
    assert(cp.wait_reason == latte::Processor::Wait::Writeback && cp.blocked_work == submitted);
    completed = submitted;
    assert(cp.run(2) == Result::Busy && cp.draws == 11 && cp.last_draw.count == 17);
    put(0xA020,{33});
    assert(cp.run(20) == Result::Idle && cp.draws == 12 && cp.last_draw.count == 33);
    submit(cp,{0xC0023200,0xA000,0,n});
    assert(cp.run(20) == Result::Idle && cp.display_list_invalidations() == 2);
}

void published_lists(ListFixture &f) {
    static gx2::WriteTracker *publisher;
    latte::Processor cp(list_map,clock_value,[](latte::Processor &p) {
        if (publisher && p.last_draw.count == 1) {
            put(0xD010,{19});
            publisher->publish({0xD010,4});
        }
    });
    cp.set_display_list_tracker(f.tracker);
    const auto n = put(0xD000,{0xC0012D00,1,2, 0xC0012D00,2,2});
    auto run = [&] {
        submit(cp,{0xC0023200,0xD000,0,n});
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
    submit(cp,{0xC0033D00,0xD012,0x40000,23,0, 0xC0023200,0xD000,0,n});
    assert(cp.run(20) == Result::Idle && cp.last_draw.count == 23 && cp.display_list_invalidations() == 2);
    assert(!f.watched(0xD000));
}

void list_bypasses(ListFixture &f) {
    latte::Processor cp(list_map,clock_value);
    cp.set_display_list_tracker(f.tracker);
    const auto n = put(0xF000,{0xC0012D00,7,2});
    auto run = [&] {
        submit(cp,{0xC0023200,0xF000,0,n});
        assert(cp.run(20) == Result::Idle && cp.last_draw.count == 7);
    };
    run();
    run();
    assert(cp.display_list_compiles() == 1);
    latte::track_registers.store(true);
    run();
    latte::track_registers.store(false);
    submit(cp,{0xC0012000,0,0x10100});
    assert(cp.run(20) == Result::Idle);
    run();
    assert(!cp.display_list_hits() && cp.draws == 4);
    submit(cp,{0xC0012000,0,0});
    assert(cp.run(20) == Result::Idle);
    run();
    assert(cp.display_list_hits() == 1);
    put(0xF000,{0xC0026900,0,1});
    submit(cp,{0xC0023200,0xF000,0,n});
    assert(cp.run(20) == Result::Fault && cp.fault_address == 0xF000 && !f.watched(0xF000));
}

void volatile_lists(ListFixture &f) {
    latte::Processor cp(list_map,clock_value);
    cp.set_display_list_tracker(f.tracker);
    const auto wait = put(0xC000,{0xC0012D00,3,2, 0xC0053C00,0x13,0xE002,0,1,1,1, 0xC0012D00,5,2});
    const auto sync = put(0xC100,{0xC0034300,0,1,1,1});
    const auto event = put(0xC200,{0xC0004600,0x16});
    const auto pred = put(0xC300,{0xC0012000,0,0});
    for (unsigned i = 0; i < 4; ++i) {
        put(0xE000,{0});
        submit(cp,{0xC0023200,0xC000,0,wait, 0xC0023200,0xC100,0,sync,
                   0xC0023200,0xC200,0,event, 0xC0023200,0xC300,0,pred});
        assert(cp.run(100) == Result::Waiting && cp.draws == 2*i+1);
        assert(cp.wait_reason == latte::Processor::Wait::Memory);
        put(0xE000,{1});
        assert(cp.run(100) == Result::Idle && cp.draws == 2*i+2 && cp.syncs == i+1 && cp.events == i+1);
    }
    assert(!cp.display_list_compiles() && !f.watched(0xC000));
    assert(cp.write(0x8958,0));
    submit(cp,{0xC0053C00,3,0x8958/4,0,1,1,1});
    assert(cp.run(20) == Result::Waiting && cp.wait_reason == latte::Processor::Wait::Register);
    assert(cp.write(0x8958,1) && cp.run(20) == Result::Idle);
}

void list_sync_boundaries(ListFixture &f) {
    latte::Processor cp(list_map,clock_value);
    cp.set_display_list_tracker(f.tracker);
    const auto n = put(0x12000,{0xC0012D00,3,2});
    for (int i = 0; i < 2; ++i) {
        submit(cp,{0xC0023200,0x12000,0,n});
        assert(cp.run(20) == Result::Idle);
    }
    assert(f.watched(0x12000));
    submit(cp,{0xC0034300,0x08800000,0xFFFFFF,0,0, 0xC0034300,0x08800000,1,0x170,0,
               0xC0033D00,0x17002,0x40000,7,0, 0xC0053C00,0,0,0,0,0,1,
               0xC0023200,0x12000,0,n});
    assert(cp.run(1) == Result::Busy && cp.static_pages_synced());
    auto scans = f.writes.scan_count();
    while (cp.run(1,false) == Result::Busy) assert(cp.static_pages_synced());
    assert(!cp.error && cp.static_pages_synced() && f.writes.scan_count() == scans);
    assert(cp.display_list_hits() == 1 && cp.last_draw.count == 3);
    put(0x12004,{8});
    submit(cp,{0xC0034300,0x08800000,1,0x120,0, 0xC0023200,0x12000,0,n});
    assert(cp.run(20,false) == Result::Idle && cp.last_draw.count == 8);
    assert(f.writes.scan_count() == scans+1 && cp.display_list_invalidations() == 1);
}

void display_list_cache() {
    ListFixture f;
    f.writes.publish({4095,2});
    assert(f.pages.page_dirty_epoch(0) && f.pages.page_dirty_epoch(4096) == f.writes.current_epoch());
    if (!latte::feature_stats_enabled() && !std::getenv("RECOMP_LATTE_PACKETS") && f.writes.track({0x1000,4})) {
        f.writes.untrack({0x1000,4});
        nested_lists(f);
        patched_lists(f);
        suspended_lists(f);
        assert(f.pages.tracked_static_ranges().empty());
        published_lists(f);
        list_sync_boundaries(f);
        list_bypasses(f);
        volatile_lists(f);
    }
    f.writes.close();
    latte::Processor cp(list_map,clock_value);
    cp.set_display_list_tracker(f.tracker);
    for (unsigned i : {1,1,1,5}) {
        put(0xD000,{0xC0012D00,i,2});
        submit(cp,{0xC0023200,0xD000,0,3});
        assert(cp.run(20) == Result::Idle && cp.last_draw.count == i && !cp.display_list_compiles());
    }
    const auto epoch = f.writes.current_epoch();
    f.writes.publish({0xD000,4});
    assert(f.pages.page_dirty_epoch(0xD000) > epoch);
}

void register_side_effects() {
    latte::Processor cp(map, clock_value);
    cp.write(0x288E0, 1);
    cp.write(0x28380, 7);
    cp.dirty.vs_regs = false;
    auto gen = cp.dirty.shader_regs_gen;
    cp.write(0x288E0, 1);
    assert(cp.read(0x28380) == 0xFF && cp.dirty.vs_regs && cp.dirty.shader_regs_gen != gen);

    uint64_t stamp;
    cp.write(0x28380, 7);
    cp.dirty.vs_regs = false;
    gen = cp.dirty.shader_regs_gen;
    uint32_t n = put(0x100, {0xC0016900, 0x238, 1});
    assert(cp.submit({ram + 0x100, n * 4}, 0, stamp) && cp.pump(10) == Result::Idle);
    assert(cp.read(0x28380) == 0xFF && cp.dirty.vs_regs && cp.dirty.shader_regs_gen != gen);

    cp.dirty.sampler[0] = 0;
    n = put(0x100, {0x10000u + 0x3BFFCu / 4, 0, 7});
    assert(cp.submit({ram + 0x100, n * 4}, 0, stamp));
    assert(cp.pump(10) == Result::Idle);
    assert(cp.read(0x3C000) == 7 && (cp.dirty.sampler[0] & 1));
}
void dirty_registers() {
    using Dirty = latte::Processor::DirtyState;
    latte::Processor cp(map, clock_value);
    auto &d = cp.dirty;
    const struct { unsigned address; bool Dirty::*flag; } groups[] = {
        {0x28858,&Dirty::vs_prog}, {0x28844,&Dirty::ps_prog}, {0x28898,&Dirty::fs_prog},
        {0x288E0,&Dirty::fs_prog}, {0x28880,&Dirty::gs_prog}, {0x28870,&Dirty::gs_prog},
        {0x28450,&Dirty::viewport}, {0x28C08,&Dirty::viewport}, {0x28244,&Dirty::scissor},
        {0x28810,&Dirty::clip}, {0x28E0C,&Dirty::raster}, {0x28C48,&Dirty::raster},
        {0x28434,&Dirty::depth_state}, {0x2802C,&Dirty::depth_state}, {0x28808,&Dirty::blend_common},
        {0x2823C,&Dirty::blend_common}, {0x28D44,&Dirty::alpha}, {0x28B0C,&Dirty::stream_out},
        {0x28B50,&Dirty::stream_out}, {0x896C,&Dirty::stream_out}, {0x3CFF4,&Dirty::draw_params},
        {0x3E384,&Dirty::draw_params}, {0x28A94,&Dirty::draw_params}, {0x8C4C,&Dirty::gs_rings},
        {0x288C8,&Dirty::gs_rings}, {0x28A40,&Dirty::gs_rings}, {0x28A6C,&Dirty::gs_rings},
    };
    for (const auto &[address,flag] : groups) {
        const auto value = cp.reg(address) ^ 1;
        d.*flag = false;
        assert(cp.write(address,value) && d.*flag);
        d.*flag = false;
        assert(cp.write(address,value) && !(d.*flag));
    }
    auto run = [&](std::initializer_list<uint32_t> words) {
        uint64_t stamp;
        auto n = put(0,words);
        assert(cp.submit({ram,n*4},0,stamp) && cp.pump(100) == Result::Idle);
    };
    d.ucp_mask = d.cb = d.tex[2] = d.sampler[2] = d.ubo[2] = 0;
    run({0x28E7C/4,1, 0xC0017400,(0x28E20-0x28000)/4,1,
         0xC0036900,0x10,0,7,0, 0xC0026D00,336*7+6,1,0,
         0xC0026E00,36*3+2,0,1, 0x289FC/4,3, (0x38000+28*464)/4,1});
    assert(d.ucp_mask == 0x21 && d.cb == 2 && d.tex[2] == 1 && d.sampler[2] == 2 && d.ubo[2] == 0x18000);
    d.cb = d.tex[2] = d.sampler[2] = 0;
    run({0xC0036900,0x10,0,7,0, 0xC0026D00,336*7+6,1,0, 0xC0026E00,36*3+2,0,1});
    assert(!d.cb && !d.tex[2] && !d.sampler[2]);
    auto all_dirty = [&] {
        for (const auto &group : groups) assert(d.*group.flag);
        assert(d.cb == 255 && d.blend == 255 && d.db && d.attrib == 65535 && d.ucp_mask == 63);
        for (unsigned i = 0; i < 3; ++i)
            assert(d.tex[i] == 65535 && d.sampler[i] == 65535 && d.ubo[i] == UINT32_MAX);
        for (const auto &group : groups) d.*group.flag = false;
        d.cb = d.ucp_mask = d.attrib = d.tex[2] = 0;
    };
    run({0xC0012800,0x80000002,0});
    all_dirty();
    const auto gen = d.shader_regs_gen;
    run({0xC0036100,0x800,0,0,1});
    assert(d.shader_regs_gen > gen);
    all_dirty();
    cp.reset();
    all_dirty();
}
void nested_fence() {
    latte::Processor cp(map, clock_value);
    uint32_t size = put(0x200, {
        0xC0026900, 2, 0xAA, 0xBB,
        0xC0053C00, 0x13, 0x802, 0, 5, 0xFF, 10,
        0x0000304A, 0x40000000,
        0xC0012D00, 9, 2,
        0xC0044700, 0x528, 0x812, 0x42000000, 0x12345678, 0xABCDEF01,
    });
    uint32_t outer = put(0x100, {
        0xC0023200, 0x200, 0, size,
        0xC0033D00, 0x822, 0x40000, 0x10014080, 0,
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
    latte::Processor cp(map,clock_value,nullptr,nullptr,[] { ++waits; },nullptr);
    const auto list_words = put(0x200,{0xC0012D00,3,2});
    const uint32_t end = 0x200 + 4*list_words;
    auto send = [&](uint32_t value) {
        const auto size = put(0x100,{0xC0023200,0x200,0,list_words,0xC0033D00,0x822,0x40000,value,0});
        uint64_t stamp;
        assert(cp.submit({ram+0x100,size*4},0x20000000,stamp));
        assert(cp.pump(100) == Result::Idle);
        assert(load(0x820) == value);
    };
    send(end);
    assert(cp.draws == 1 && waits == 0);
    send(end+4);
    assert(cp.draws == 2 && waits == 1);
}
void registers_and_draws() {
    static unsigned invalidations;
    latte::Processor cp(map, clock_value, nullptr, [](uint32_t addr, uint32_t size) {
        constexpr std::pair<uint32_t,uint32_t> writes[]{{0x10000,8192},{0x840,8},{0x848,8}};
        assert(invalidations < std::size(writes) && writes[invalidations] == std::make_pair(addr,size));
        ++invalidations;
    });
    auto n = put(0, {
        0xC0001000, 0, 0xC0006900, 0x1B2,
        0xC0002300, 0x02000003, 0xC0017400, 0x202, 0xFF,
        0xC0002300, 0x01000003, 0xC0017400, 0x1B2, 0x16,
        0xC0016800, (0x8958 - 0x8000) / 4, 4,
        0xC0016900, 0x10, 0x12345,
        0xC0016900, 0x18, (1279u << 10) | 39,
        0xC0016900, 0x28, 0x2468,
        0xC0016900, 0x8E, 7,
        0xC0002A00, 1, 0xC0002F00, 3,
        0xC0012000, 0, 0,
        0xC0042701, 100, 0x420, 0, 6, 0,
        0xC0034300, 0x80800000, 32, 0x100, 4,
        0xC0053C00, 3, 0x217F, 0, 0, 0x80000000, 4,
        0xC0004600, 0x16,
        0xC0033D00, 0x842, 0x10000, 0, 0,
        0xC0033D00, 0x84B, 0x10000, 0, 0,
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
    auto n = put(0, {0xC0043400, 0x200, 0, 0, 11, 0,
                     0xC0043400, 0x207, 0x902, 0, 0, 0,
                     0xC0043400, 0x104, 0, 0, 0x912, 0,
                     0xC0043400, 0x002, 0, 0, 0, 0});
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
    latte::Processor cp(map,clock_value,nullptr,nullptr,[] { assert(false); },nullptr,
        [](bool) { return ++submissions; },[] { return completed; },nullptr,
        [](bool) -> std::optional<latte::OcclusionSample> { return latte::OcclusionSample{latte::kNextSubmission,7}; },
        {[] { ++requests; }});
    const uint32_t expected[3][3] = {{0x11223344,0x22114433,0x44332211},
                                     {0x22114433,0x11223344,0x33441122},
                                     {0x44332211,0x33441122,0x11223344}};
    for (unsigned dst = 0; dst < 3; ++dst) {
        for (unsigned src = 0; src < 3; ++src) {
            cp.write(0x8960,0x11223344);
            put(0x900,{0xDEADBEEF});
            submit(cp,{0xC0033D00,0x902,0x40000,0xBAD,0,
                       0xC0043400,7,0x900|dst,0,0,0, 0xC0043400,4,0,0,0x900|src,0,
                       0xC0043B00,1,0x900|src,0,0x28B2C/4,0});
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
    for (auto control : {0u,0x50000u}) {
        completed = submissions;
        submit(cp,{0xC0033D00,0x906,0x40000,0xBAD,0, 0xC0033D00,0x902,control,7,42,
                   0xC0043B00,1,control ? 0x902u : 0x906u,0,0x28B2C/4,0});
        assert(cp.run(20) == Result::Waiting);
        completed = submissions;
        assert(cp.run(20) == Result::Idle && cp.read(0x28B2C) == (control ? 0x55667788u : 42u));
    }
    submit(cp,{0xC0024600,0x115,0x942,0, 0xC0043400,4,0,0,0x952,0});
    assert(cp.run(20) == Result::Waiting);
    completed = submissions;
    assert(cp.run(20) == Result::Idle && !cp.read(0x28ADC));

    latte::Processor shadow(map,clock_value,nullptr,nullptr,[] { completed = submissions; },nullptr,
                            [](bool) { return ++submissions; },[] { return completed; });
    shadow.write(0x8960,19);
    submit(shadow,{0xC0012800,0x80000010,0x80000010, 0xC0036400,0x400,0,0,1,
                   0xC0043400,7,0x402,0,0,0, 0xC0016C00,0,0xBEEF,
                   0xC0043B00,1,0x402,0,0x28B2C/4,0});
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
    auto n = put(0, {0xC0012800, 0x80000002, 0x80000002,
                     0xC0036000, 0x200, 0x80000000, 0, 0,
                     0xC0036100, 0x300, 0, 4, 1,
                     0xC0016900, 5, 0x87654321});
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
    for (uint32_t k = 0; k < 4; k++)
        assert(load(0x400 + 4 * k) == 0x110 + k && cp.read(0x3E200 + 4 * k) == 0x110 + k);
    for (uint32_t n : {1u, 3u, 4u, 6u, 7u}) {
        const uint32_t words = put(0x600, {0xC0006C00u | (n << 16), 19, 1, 2, 3, 4, 5, 6, 7, 8, 9});
        run({0xC0023200, 0x600, 0, n + 2});
        for (uint32_t i = 0; i < n; ++i)
            assert(cp.read(0x3E24C + 4 * i) == i + 1 && load(0x44C + 4 * i) == i + 1);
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
    put(end, {0xC0076D00, (resource - 0x38000) / 4, 1, 2, 3, 4, 5, 6, 7,
              0xC0016800, (config - 0x8000) / 4, 7});
    uint64_t before[9];
    for (uint32_t i = 0; i < 7; i++) before[i] = stats.registers[resource / 4 + i];
    before[7] = stats.registers[config / 4];
    before[8] = stats.registers[0x288BC / 4];
    const uint64_t bit19 = stats.context_bits[(0x28814 - 0x28000) / 4][19].load();
    const uint64_t bit20 = stats.context_bits[(0x28814 - 0x28000) / 4][20].load();
    assert(cp.submit({ram, end + 48}, 0, stamp) && cp.pump(100) == Result::Idle);
    assert(cp.read(0x28380) == 0xFF && cp.read(0x28384) == 0x22 && cp.read(0x28388) == 0xFF && cp.read(0x2838C) == 0x44);
    assert(cp.read(0x28814) == ((1u << 19) | (1u << 20)) && cp.read(0x288BC) == 0x1234 && cp.read(0x288E0) == 5);
    for (uint32_t i = 0; i < 7; i++) {
        assert(cp.read(resource + 4 * i) == i + 1);
        assert(stats.registers[resource / 4 + i] == before[i] + 1);
    }
    assert(cp.read(config) == 7 && stats.registers[config / 4] == before[7] + 1);
    assert(stats.registers[0x288BC / 4] == before[8] + 1);
    assert(stats.context_bits[(0x28814 - 0x28000) / 4][19] == bit19 && stats.context_bits[(0x28814 - 0x28000) / 4][20] == bit20 + 1);
    // LOAD_CONTEXT_REG goes through the same path.
    put(0x9BC, {0x4321});
    put(0x9E0, {0x2});
    const uint32_t load = put(0, {0xC0012800, 0x80000002, 0x80000002,
                                  0xC0056100, 0x100, 0, 0x22F, 1, 0x238, 1});
    assert(cp.submit({ram, load * 4}, 0, stamp) && cp.pump(100) == Result::Idle);
    assert(cp.read(0x288BC) == 0x4321 && stats.registers[0x288BC / 4] == before[8] + 2);
    assert(cp.read(0x288E0) == 2 && cp.read(0x28384) == 0xFF && cp.read(0x2838C) == 0x44);
}
void idle_load() {
    static unsigned waits;
    static uint64_t submitted, completed;
    latte::Processor cp(map,clock_value,nullptr,nullptr,[] { ++waits; completed = submitted; },nullptr,
                        [](bool) { return ++submitted; },[] { return completed; },nullptr);
    uint64_t stamp;
    // The idle request does not block on GPU work when no pending write overlaps the loaded words.
    put(0x310,{0x12345678});
    auto n = put(0,{0xC0012800,0x80000002,0x80000002,0xC0036100,0x300,0x80000000,4,1});
    assert(cp.submit({ram,n*4},0,stamp) && cp.pump(100) == Result::Idle);
    assert(cp.read(0x28010) == 0x12345678 && waits == 0);
    // A pending EOP write elsewhere stays queued while the load runs.
    put(0x310,{0x2468});
    n = put(0,{0xC0044700,0x528,0x402,0x20000000,0x1357,0,0xC0036100,0x300,0x80000000,4,1});
    assert(cp.submit({ram,n*4},0,stamp) && cp.pump(100) == Result::Idle);
    assert(cp.read(0x28010) == 0x2468 && load(0x400) == 0 && waits == 0);
    completed = submitted;
    cp.publish_completed_writes();
    assert(load(0x400) == 0x1357);
    // A pending EOP write into the loaded words is waited for once, then loaded.
    n = put(0,{0xC0044700,0x528,0x312,0x20000000,0xCAFEF00D,0,0xC0036100,0x300,0x80000000,4,1});
    assert(cp.submit({ram,n*4},0,stamp) && cp.pump(100) == Result::Idle);
    assert(cp.read(0x28010) == 0xCAFEF00D && waits == 1);
    const auto before = submitted;
    n = put(0,{0xC0044700,0x528,0x402,0x20000000,0x1111,0,
               0xC0033D00,0x406,0x40000,0x2222,0,
               0xC0044700,0x528,0x40a,0x20000000,0x3333,0});
    assert(cp.submit({ram,n*4},0,stamp) && cp.pump(100) == Result::Idle);
    assert(submitted == before+1 && load(0x400) == 0x1357);
    cp.publish_completed_writes(submitted);
    assert(load(0x400) == 0x1111 && load(0x404) == 0x2222 && load(0x408) == 0x3333);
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
    const size_t pos_benign = summary.find(
        "  benign setup registers: 3 registers, 7 writes (set RECOMP_LATTE_STATS_VERBOSE=1 to list)\n");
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
    assert(latte::feature_stats_enabled() == (std::getenv("RECOMP_LATTE_STATS") != nullptr));
    display_list_cache();
    dirty_registers();
    performance_overlay();
    register_side_effects();
    nested_fence();
    command_buffer_read_pointer();
    registers_and_draws();
    context_shadow();
    idle_load();
    stream_offsets();
    stream_forwarding();
    ring_wrap();
    invalid({0xC0033D00, 2}); // truncated
    invalid({0xC0002A00, 4, 0xC0022E00, 3, 1, 0x10000}); // missing final halfword
    invalid({0xC0002A00, 9, 0xC0022E00, 0xFFFFFFFF, 1, 0}); // oversized immediate count
    invalid({0xC0023200, 0xF00, 0, 128}); // IB crosses mapped RAM
    invalid({0xC0023200, 0, 0, 4}); // recursive IB
    invalid({0xC0026900, 0x3FF, 1, 2}); // register block crosses the context bank
    invalid({0xC0044700, 0x528, 4094, 0x42000000, 7, 8}); // partial write must fault
    invalid({0xC000FF00, 0});
    auto &stats = latte::feature_stats();
    assert(stats.features.at(std::make_pair(std::string("CP unsupported opcode"), 255u)) == 1);
    latte::Processor cp(map, clock_value);
    const uint32_t addr = 0x288BC;
    uint64_t prior = stats.registers[addr/4];
    assert(cp.write(addr, 0x1234) && cp.write(addr, 0));
    assert(stats.registers[addr/4] == prior + 1);
    auto &raster = stats.context_bits[(0x28814 - 0x28000)/4];
    assert(cp.write(0x28814, (1u << 19) | (1u << 20)) && cp.write(0x28814, 1u << 19));
    assert(raster[20] == 1 && raster[19] == 0);
    register_runs();
    shadow_cache();
    unsupported_feature_totals();
    puts("latte_test: ok");
}
