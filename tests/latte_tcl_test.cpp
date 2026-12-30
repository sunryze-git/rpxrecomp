// Drive the recompiled TCL entry points through the same guest register ABI as a bundle.
#include "avm.h"
#include "latte_capture.h"
#include "latte_cp.h"
#include "latte_render.h"
#include "runtime.h"
#include <bit>
#include <cassert>
#include <cstring>
#include <filesystem>
#include <new>
#include <thread>

// Count both the guest submitter and the host CP worker during the threaded ring test.
static std::atomic<bool> track_allocations{};
static std::atomic<unsigned> allocations{};
void *operator new(size_t bytes) {
    if (track_allocations.load(std::memory_order_relaxed)) ++allocations;
    if (auto *p = std::malloc(bytes ? bytes : 1)) return p;
    throw std::bad_alloc();
}
[[gnu::noinline]] void operator delete(void *p) noexcept { std::free(p); }
[[gnu::noinline]] void operator delete(void *p, size_t) noexcept { std::free(p); }

static std::atomic<bool> hold_draw{}, entered_draw{};
static std::atomic<unsigned> draws{}, allowed_draws{UINT32_MAX};
void latte::render_draw(Processor &) {
    for (const auto draw = ++draws; draw > allowed_draws;) std::this_thread::yield();
    if (!hold_draw) return;
    entered_draw = true;
    while (hold_draw) std::this_thread::yield();
}
static unsigned renderer_prepares{};
void latte::prepare_renderer() { ++renderer_prepares; }
void latte::bind_display_lists(Processor &) {}
void latte::invalidate_textures(uint32_t, uint32_t) {}
void latte::invalidate_texture_cache() {}
bool latte::has_pending_stream_publishes() { return false; }
latte::StreamCallbacks latte::stream_callbacks() { return {}; }
static std::atomic<bool> step_worker{};
static std::atomic<bool> request_swap{}, in_swap{};
static std::atomic<unsigned> swaps{}, released_swaps{};
static std::atomic<unsigned> worker_step{}, released_step{};
bool latte::present_scans(Processor &cp) {
    if (step_worker) {
        const auto step = ++worker_step;
        while (step_worker && released_step < step) std::this_thread::yield();
    }
    return request_swap && cp.retired;
}
static std::atomic<unsigned> frames_to_show{}, frames_shown{};
bool latte::present_scans(Processor &, const avm::ScanBuffer (&)[2]) {
    if (!frames_to_show) return false;
    --frames_to_show;
    return true;
}
void latte::swap_frame() {
    ++frames_shown;
    const auto swap = ++swaps; // Before in_swap, whose waiters read the count.
    in_swap = true;
    while (request_swap && swap > released_swaps) std::this_thread::yield();
    in_swap = false;
}
void latte::present(Processor &) {}
void latte::present_osscreen(uint32_t) {}
void latte::set_cp_lock(void (*)(), void (*)()) {}
static std::atomic<uint64_t> submitted_work{};
static std::atomic<uint64_t> completed_work{};
static std::atomic<uint64_t> waiting_work{}, wake_value{};
static std::atomic<unsigned> gpu_waits{};
std::unique_ptr<latte::WorkWait> latte::make_work_wait() {
    struct Wait : WorkWait {
        bool wait(uint64_t work, uint64_t interrupt, uint64_t ns) override {
            ++gpu_waits;
            waiting_work = work;
            const auto start = std::chrono::steady_clock::now();
            while (::completed_work.load() < work && wake_value < interrupt) {
                auto elapsed = std::chrono::steady_clock::now() - start;
                assert(elapsed < std::chrono::seconds(2));
                if (uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()) >= ns) {
                    waiting_work = 0;
                    return false;
                }
                std::this_thread::yield();
            }
            waiting_work = 0;
            return true;
        }
        void signal(uint64_t value) override { wake_value = value; }
    };
    return std::make_unique<Wait>();
}
static bool complete_after_snapshot{};
static bool complete_on_wait{};
static bool service_in_wait{};
static unsigned occlusion_resets{};
static std::atomic<bool> frame_ahead{};
bool latte::speculative_retirement() { return frame_ahead; }
bool latte::keep_awake() { return true; }
uint64_t latte::submit_work(bool) { return ++::submitted_work; }
uint64_t latte::submitted_work() { return ::submitted_work.load(); }
uint64_t latte::completed_work() {
    const auto snapshot = ::completed_work.load();
    if (complete_after_snapshot) {
        complete_after_snapshot = false;
        ::completed_work = ::submitted_work.load();
    }
    return snapshot;
}
void latte::wait_work() {
    if (complete_on_wait) ::completed_work = ::submitted_work.load();
}
std::optional<uint64_t> latte::sample_occlusion(bool) { return 0; }
std::optional<latte::OcclusionSample> latte::queue_occlusion(bool) { return latte::OcclusionSample{}; }
std::vector<latte::SavedTarget> latte::store_targets() { return {}; }
void latte::reset_occlusion() { ++occlusion_resets; }
void latte::set_work_publisher(void (*)()) {}
void mem_commit(uint32_t, uint32_t) { abort(); }
static bool guest_scheduler;
namespace kernel {
bool runs_coreinit() { return guest_scheduler; }
}
namespace kernel {
std::pair<uint32_t, uint32_t> foreground_bucket(Process &) { return {}; }
}

#include "../runtime/latte_tcl.cpp"
#include "process_stubs.h"

namespace {
uint8_t ram[4096];
std::atomic<uint64_t> ticks{10000};
thread_local unsigned locked = 0;
PPCContext cpu{}, gpu_thread{}, vsync_thread{};
using Body = void (*)(PPCContext *);
Body vsync;
bool first_vblank;
auto &functions() {
    static std::map<std::string, ppc_func_t *> table;
    return table;
}
Body service_body;
std::vector<uint32_t> callbacks;
std::vector<uint32_t> drc_connections;
unsigned tv_completions;
struct TickOver {};

void tick() {
    try {
        service_body(&gpu_thread);
    } catch (TickOver) {}
    assert(locked == 0);
}
uint32_t call(ppc_func_t *fn, std::initializer_list<uint32_t> args) {
    std::copy(args.begin(), args.end(), &cpu.r[3]);
    fn(&cpu);
    assert(!locked);
    return cpu.r[3];
}
}

__thread uint8_t *ppc_mem;
__thread Process *tls_process;
thread_local const char *tls_host_function;
HleFunction::HleFunction(const char *name, ppc_func_t *fn) { functions()[name] = fn; }
void fatal(const char *, ...) { abort(); }
void log_line(const char *, ...) {}
static std::mutex scheduler;
void sched_enter() {
    assert(locked++ == 0);
    scheduler.lock();
}
void sched_leave() {
    assert(locked-- == 1);
    scheduler.unlock();
}
static std::atomic<unsigned> signals{};
static const void *ih_key;
static std::atomic<unsigned> retire_signals{};
static unsigned timestamp_parks;
namespace kernel {
void signal_event(const void *key) {
    assert(locked);
    if (ih_key && key != ih_key) ++retire_signals;
    ++signals;
}
void wait_event(PPCContext *c, const void *key, uint64_t budget) {
    assert(locked);
    if (c == &gpu_thread) {
        assert(budget == UINT64_MAX);
        ih_key = key;
        sched_leave();
        throw TickOver{};
    }
    assert(c == &cpu && key != ih_key);
    const auto before = retire_signals.load();
    sched_leave();
    ++timestamp_parks;
    if (budget == 5) {
        ticks += budget;
    } else {
        assert(budget == kTicksPerSecond);
        if (hold_draw) ticks += 2 * kTicksPerSecond;
        hold_draw = step_worker = false;
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (retire_signals == before) {
            assert(std::chrono::steady_clock::now() < until);
            completed_work = submitted_work.load();
            std::this_thread::yield();
        }
    }
    sched_enter();
}
}
bool guest_is_paused() { return false; }
uint64_t guest_pause_generation() { return 0; }
bool sched_unlock_raw() { return false; }
void sched_relock_raw(bool) {}
static bool threaded;
static std::thread worker;
static void (*wake_worker)(Process *);
bool start_host_worker(const char *, void (*body)(Process *), void (*wake)(Process *)) {
    if (!threaded) return false;
    wake_worker = wake;
    worker = std::thread([p = tls_process, body] {
        ProcessScope scope(p);
        body(p);
    });
    return true;
}
uint64_t os_ticks() { return ticks; }
uint8_t *mapped_memory(uint32_t addr, uint32_t size) {
    return addr && uint64_t(addr) + size <= sizeof ram ? ram + addr : nullptr;
}
std::vector<MappedRange> mapped_ranges() { return {{0, sizeof ram}}; }
void start_system_thread(const char *name, Body body, int, uint32_t) {
    Body &thread = !strcmp(name, "vsync") ? vsync : service_body;
    assert(locked && !thread);
    thread = body;
}
void system_thread_sleep(PPCContext *c, std::chrono::nanoseconds) {
    assert(!locked);
    assert(!guest_scheduler && "a parked IH must not poll");
    if (c == &vsync_thread && first_vblank) {
        first_vblank = false;
        return;
    }
    throw TickOver{};
}
bool hle_wait_until(PPCContext *, uint64_t deadline) {
    assert(locked);
    assert(!threaded && "a timestamp must park until retirement or timeout");
    ticks = deadline;
    if (service_in_wait) {
        // The Latte CP thread runs while the guest thread waits.
        sched_leave();
        tick();
        sched_enter();
        completed_work = submitted_work.load();
    }
    return true;
}
uint32_t bundle_link(const char *name) {
    if (!strcmp(name, "AddrAlloc")) return 0x1008;
    if (!strcmp(name, "AddrFree")) return 0x100C;
    if (!strcmp(name, "AddrDebug")) return 0x1010;
    assert(!strcmp(name, "AddrCreate"));
    return 0x1004;
}
uint32_t guest_call(PPCContext *c, uint32_t fn, uint32_t a0, uint32_t a1, uint32_t, uint32_t) {
    assert(!locked);
    if (fn == 0x1230) {
        assert(c == &cpu && a0 == 0 && a1 == 0xABCDEF);
        ++tv_completions;
        return 42;
    }
    if (fn == 0x1234 || fn == 0x5678) {
        assert(c == &cpu && a0 == 0 && a1 == 1);
        drc_connections.push_back(fn);
        return 0;
    }
    if (fn == 0x1004) {
        assert(c == &cpu && ld32(a0) == 0x44 && ld32(a0 + 4) == 6 && ld32(a0 + 8) == 0x51);
        assert(ld32(a0 + 16) == 0x1008 && ld32(a0 + 20) == 0x100C && ld32(a0 + 24) == 0x1010);
        assert(ld32(a0 + 32) == 0x44902 && ld32(a1) == 8);
        st32(a1 + 4, 0x808);
        return 0;
    }
    if (c == &vsync_thread) {
        assert(ld32(a0) == (fn == 0x1110 ? 2u : 6u) && ld32(a0 + 4) == 3 && a1 == fn + 4);
        avm::ScanBuffer scans[2];
        assert(!avm::scan_buffers(scans));
    } else {
        assert(c == &gpu_thread && ld32(0x208) == 0x11223344 && a0 > c->r[1]);
        assert(ld32(a0) == (fn == 0x8880 ? 181u : 177u) && ld32(a0 + 4) == 0);
        assert(a1 == fn + 4);
    }
    callbacks.push_back(fn);
    return 0;
}
// Model the lock boundaries without a live worker. No timeout or unrelated IRQ can
// release a waiter if a retirement, flush request or reset notification is missing.
static void test_wait_registration() {
    Process p;
    p.mem = ram;
    ProcessScope scope(&p);
    auto &d = *driver;
    d.host_worker = true;
    // The first load saw zero. Retirement won the race to retire_lock.
    d.retired = 1;
    assert(!call(host_TCLWaitTimestamp, {1, 0, 0, 1, 0, 5}));
    assert(!timestamp_parks && d.waiters.empty());
    d.retired_atomic = 1;
    assert(call(host_TCLWaitTimestamp, {1, 0, 0, 2, 0, 5}) == 22);
    assert(d.flush_requested && d.flip_pending && !d.first_goal && d.waiters.empty());
    d.waiters = {{&cpu, 3}, {&vsync_thread, 4}};
    d.first_goal = 3;
    d.retire_later(2, 0, {}, false);
    d.collect();
    assert(!d.signal_stamp);
    d.retire_later(3, 0, {}, false);
    d.collect();
    assert(d.signal_stamp);
    d.signal_waiters();
    assert(signals == 1);
    assert(!call(host_TCLReset, {}) && signals == 3 && !d.retired_atomic);
    timestamp_parks = signals = occlusion_resets = 0;
}

// Record the host worker's own processor. The worker stops for good when the process goes.
struct CaptureRun {
    Process process;
    ProcessScope scope;
    const std::string path =
        (std::filesystem::temp_directory_path() / "latte_tcl_test.").string() + std::to_string(platform::process_id());
    CaptureRun() : scope((process.mem = ram, &process)) {
        service_body = nullptr;
        setenv("RECOMP_LATTE_CAPTURE", path.c_str(), 1);
        setenv("RECOMP_LATTE_CAPTURE_START", "1", 1);
        setenv("RECOMP_LATTE_CAPTURE_FRAMES", "2", 1);
        st32(0x40, 0x20200000);
    }
    ~CaptureRun() {
        process.exiting = true;
        wake_worker(&process);
        worker.join();
        for (auto name : {"RECOMP_LATTE_CAPTURE", "RECOMP_LATTE_CAPTURE_START", "RECOMP_LATTE_CAPTURE_FRAMES"})
            unsetenv(name);
    }
    template<class Done>
    void until(Done done) {
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!done()) {
            assert(std::chrono::steady_clock::now() < limit);
            completed_work = submitted_work.load();
            std::this_thread::yield();
        }
    }
    uint64_t submit(std::initializer_list<uint32_t> words) {
        uint32_t cursor = 0x100;
        for (uint32_t word : words) {
            st32(cursor, word);
            cursor += 4;
        }
        assert(!call(host_TCLSubmitToRing, {0x100, uint32_t(words.size()), 0x40, 0x48}));
        return ld64(0x48);
    }
    void retire(uint64_t stamp) {
        until([&] { return !call(host_TCLReadTimestamp, {1, 0x58}) && ld64(0x58) >= stamp; });
    }
    void show_frame() {
        const auto before = frames_shown.load();
        ++frames_to_show;
        driver->wake();
        until([&] { return frames_shown != before; });
    }
    // The capture opens its file at the first idle point after the start frame.
    void start() {
        retire(submit({0xC0001000, 0}));
        assert(!std::filesystem::exists(path + ".partial"));
        show_frame();
        until([&] { return std::filesystem::exists(path + ".partial"); });
        std::lock_guard guard(driver->cp_lock);
        assert(driver->capture->recording());
    }
};

static void test_capture_reset() {
    CaptureRun run;
    run.start();
    assert(!call(host_TCLReset, {}));
    assert(!std::filesystem::exists(run.path + ".partial"));
    run.show_frame();
    run.show_frame();
    assert(!std::filesystem::exists(run.path));
}

static void test_capture() {
    using latte::CaptureKind;
    CaptureRun run;
    memset(ram, 0, sizeof ram);
    st32(0x40, 0x20200000);
    st32(0x800, 0x55667788);
    run.start();
    // A guest write, then a fence that waits for another one made after the submission.
    st32(0x300, 0x11223344);
    const auto waiting = run.submit({0xC0053C00, 0x13, 0x242, 0, 1, 0xFFFFFFFF, 4, 0xC0033D00, 0x222, 0x40000, 7, 0});
    run.until([] { return driver->cp_queued_words != 0; });
    run.show_frame();
    st32(0x240, 1);
    run.retire(waiting);
    assert(ld32(0x220) == 7);
    assert(!call(host_TCLWriteRegister, {0x8958 / 4, 4}));
    ticks = 5 * kTicksPerSecond;
    run.retire(run.submit({0xC0033D00, 0x232, 0x10000, 0, 0}));
    assert(!std::filesystem::exists(run.path));
    run.show_frame();
    run.until([&] { return std::filesystem::exists(run.path); });
    // Nothing is recorded past the last frame.
    run.retire(run.submit({0xC0001000, 0}));
    const auto file = latte::read_capture(run.path);
    std::filesystem::remove(run.path);
    assert(!std::filesystem::exists(run.path + ".partial"));
    assert(file.state.fixed.retired == 1 && file.frames.size() == 2);
    auto word = [](const auto &events, uint32_t address) -> std::optional<uint32_t> {
        for (const auto &e : events) {
            if (e.kind != CaptureKind::Memory || address < e.address || address - e.address >= e.bytes.size()) continue;
            uint32_t value;
            memcpy(&value, e.bytes.data() + (address - e.address), 4);
            return __builtin_bswap32(value);
        }
        return {};
    };
    assert(file.initial[0].kind == CaptureKind::Map && !file.initial[0].address && file.initial[0].value == sizeof ram);
    // Zero pieces are left out.
    assert(word(file.initial, 0x800) == 0x55667788 && !word(file.initial, 0x300) && !word(file.initial, 0xC00));
    std::vector<CaptureKind> order;
    size_t wait_ended = 0;
    bool blocked = false;
    for (size_t i = 0; i < file.events.size(); ++i) {
        const auto &e = file.events[i];
        blocked |= e.kind == CaptureKind::Wait && e.value;
        if (e.kind != CaptureKind::Memory) order.push_back(e.kind);
        else if (word(std::span(&e, 1), 0x240) == 1 && !wait_ended) wait_ended = i;
    }
    assert((order == std::vector{CaptureKind::Submission, CaptureKind::Frame, CaptureKind::Wait, CaptureKind::Register,
                                 CaptureKind::Submission, CaptureKind::Frame}) &&
           blocked);
    assert(word(file.events, 0x300) == 0x11223344);
    // The write that ended the wait is recorded before the end of the wait.
    const auto reg = std::ranges::find(file.events, CaptureKind::Register, &latte::CaptureEvent::kind);
    const auto wait = std::ranges::find(file.events, CaptureKind::Wait, &latte::CaptureEvent::kind);
    assert(wait_ended && wait_ended < size_t(wait - file.events.begin()));
    assert(reg->address == 0x8958 && reg->value == 4);
    assert(file.clocks == std::vector<uint64_t>{5ull * 27000000} && ld64(0x230) != 0);
    assert(file.frames[1].retired == 3);
}

int main() {
    test_wait_registration();
    Process process;
    process.mem = ram;
    ProcessScope scope(&process);
    cpu.r[1] = 0xF00;
    gpu_thread.r[1] = 0xC00;
    vsync_thread.r[1] = 0xA00;
    assert(call(host_TCLGetInfo, {0x80}) == 0);
    assert(renderer_prepares == (latte::render_enabled() ? 1u : 0u));
    assert(cpu.r[1] == 0xF00 && ld32(0x80) == 5 && ld32(0x98) == 0x808);
    assert(ld32(0x8C) && ld32(0x94) == 2);
    uint32_t addr = 0x100;
    for (uint32_t value : {0xC0053C00u, 0x13u, 0x202u, 0u, 1u, 0xFFFFFFFFu, 4u, 0xC0033D00u, 0x20Au, 0x40000u,
                           0x11223344u, 0u, 0x304Au, 0x40000000u}) {
        st32(addr, value);
        addr += 4;
    }
    assert(call(host_TCLIHRegister, {177, 0, 0}) == 3);
    for (unsigned i = 0; i < 4; ++i) assert(call(host_TCLIHRegister, {177, 0x5550 + 4 * i, 0x5554 + 4 * i}) == 0);
    assert(call(host_TCLIHRegister, {177, 0x9990, 0x9994}) == 6);
    for (unsigned i = 2; i < 4; ++i) assert(call(host_TCLIHUnregister, {177, 0x5550 + 4 * i, 0x5554 + 4 * i}) == 0);
    assert(call(host_TCLIHRegister, {181, 0x8880, 0x8884}) == 0);
    assert(call(host_TCLIHEnableInterrupt, {181, 1}) == 0);
    st32(0x40, 0x20000000);
    assert(call(host_TCLSubmitToRing, {0x100, 14, 0x40, 0x48}) == 0 && ld64(0x48) == 1);
    tick();
    assert(call(host_TCLReadTimestamp, {1, 0x58}) == 0 && ld64(0x58) == 0);
    assert(call(host_TCLWaitTimestamp, {1, 0, 0, 1, 0, 5}) == 22);
    assert(callbacks.empty() && ld32(0x208) == 0);
    st32(0x200, 1);
    tick();
    if (latte::render_enabled()) {
        assert(callbacks.empty());
        assert(call(host_TCLReadTimestamp, {1, 0x58}) == 0 && ld64(0x58) == 0);
        assert(call(host_TCLWaitTimestamp, {1, 0, 0, 1, 0, 5}) == 22);
        completed_work = submitted_work.load();
        tick();
    }
    assert((callbacks == std::vector<uint32_t>{0x5550, 0x5554, 0x8880}));
    assert(call(host_TCLReadTimestamp, {1, 0x58}) == 0 && ld64(0x58) == 1);
    assert(call(host_TCLWaitTimestamp, {1, 0, 0, 1, 0, 0}) == 0);
    assert(call(host_TCLIHUnregister, {177, 0x5550, 0x5554}) == 0);
    assert(call(host_TCLIHUnregister, {177, 0x5554, 0x5558}) == 0);
    assert(call(host_TCLIHEnableInterrupt, {181, 0}) == 0);
    assert(call(host_TCLSubmitToRing, {0x100, 14, 0x40, 0x48}) == 0);
    tick();
    assert(callbacks.size() == 3 && ld64(0x48) == 2);
    assert(call(host_TCLWriteRegister, {0x3F40 / 4, 1}) == 0);
    assert(call(host_TCLReadRegister, {0x3F38 / 4, 0x60}) == 0 && ld32(0x60) != 0);
    assert(call(host_TCLReadRegister, {0x3F38 / 4, 1u << 24}) != 0);
    assert(call(host_TCLReset, {}) == 0);
    assert(occlusion_resets == (latte::render_enabled() ? 1u : 0u));
    assert(call(host_TCLReadTimestamp, {1, 0x58}) == 0 && ld64(0x58) == 0);
    addr = 0x100;
    for (uint32_t value : {0xC0044700u, 0x528u, 0x212u, 0x20000000u, 0xAABBCCDDu, 0u}) {
        st32(addr, value);
        addr += 4;
    }
    assert(call(host_TCLSubmitToRing, {0x100, 6, 0x40, 0x48}) == 0 && ld64(0x48) == 1);
    tick();
    if (latte::render_enabled()) {
        assert(ld32(0x210) == 0);
        complete_after_snapshot = true;
        assert(call(host_TCLReadTimestamp, {1, 0x58}) == 0);
        assert(ld64(0x58) == 0 || ld32(0x210) == 0xAABBCCDD);
        assert(call(host_TCLReadTimestamp, {1, 0x58}) == 0 && ld64(0x58) == 1);
    }
    assert(ld32(0x210) == 0xAABBCCDD);
    st32(0x210, 0);
    addr = 0x118;
    for (uint32_t value : {0xC0012800u, 0x80000001u, 0u, 0xC0036000u, 0x20Cu, 0x80000000u, 1u, 1u}) {
        st32(addr, value);
        addr += 4;
    }
    complete_on_wait = true;
    assert(call(host_TCLSubmitToRing, {0x100, 14, 0x40, 0x48}) == 0);
    tick();
    complete_on_wait = false;
    assert(call(host_TCLReadRegister, {0x8004 / 4, 0x60}) == 0 && ld32(0x60) == 0xAABBCCDD);
    assert(ld32(0x210) == 0xAABBCCDD);
    if (latte::render_enabled()) {
        st32(0x110, 0x12345678);
        st32(0x12C, 0);
        assert(call(host_TCLSubmitToRing, {0x100, 14, 0x40, 0x48}) == 0);
        tick();
        assert(call(host_TCLReadRegister, {0x8004 / 4, 0x60}) == 0 && ld32(0x60) == 0xAABBCCDD);
        completed_work = submitted_work.load();
        tick();
        assert(call(host_TCLReadRegister, {0x8004 / 4, 0x60}) == 0 && ld32(0x60) == 0x12345678);

        st32(0x10C, 0x40000000);
        st32(0x110, 0x8004 / 4);
        st32(0x114, 0x23456789);
        st32(0x118, 0xC0023200);
        st32(0x11C, 0x210);
        st32(0x120, 0);
        st32(0x124, 2);
        assert(call(host_TCLSubmitToRing, {0x100, 10, 0x40, 0x48}) == 0);
        tick();
        assert(call(host_TCLReadRegister, {0x8004 / 4, 0x60}) == 0 && ld32(0x60) == 0x12345678);
        completed_work = submitted_work.load();
        tick();
        assert(call(host_TCLReadRegister, {0x8004 / 4, 0x60}) == 0 && ld32(0x60) == 0x23456789);
    }
    if (latte::render_enabled()) {
        uint32_t cursor = 0x100;
        for (uint32_t value :
             {0xC0044700u, 0x528u, 0x212u, 0x20000000u, 0xAABBCCDDu, 0u, 0xC0024600u, 0x115u, 0x212u, 0u}) {
            st32(cursor, value);
            cursor += 4;
        }
        st32(0x210, 0x12345678);
        st32(0x40, 0);
        assert(call(host_TCLSubmitToRing, {0x100, 10, 0x40, 0x48}) == 0);
        tick();
        completed_work = submitted_work.load();
        tick();
        assert(ld32(0x210) == 0);
        st32(0x40, 0x20000000);
    }
    // An unlimited timeout must not wrap the deadline: the wait lasts until the stamp retires.
    st32(0x100, 0xC0001000);
    st32(0x104, 0);
    assert(call(host_TCLSubmitToRing, {0x100, 2, 0x40, 0x48}) == 0);
    const uint64_t stamp = ld64(0x48);
    assert(call(host_TCLReadTimestamp, {1, 0x58}) == 0 && ld64(0x58) < stamp);
    service_in_wait = true;
    assert(call(host_TCLWaitTimestamp, {1, 0, uint32_t(stamp >> 32), uint32_t(stamp), UINT32_MAX, UINT32_MAX}) == 0);
    service_in_wait = false;
    assert(call(host_TCLReadTimestamp, {1, 0x58}) == 0 && ld64(0x58) == stamp);
    if (latte::render_enabled()) {
        auto submit_nop = [] {
            st32(0x100, 0xC0001000);
            st32(0x104, 0);
            assert(call(host_TCLSubmitToRing, {0x100, 2, 0x40, 0x48}) == 0);
            tick();
            return ld64(0x48);
        };
        auto retired = [] {
            assert(call(host_TCLReadTimestamp, {1, 0x58}) == 0);
            return ld64(0x58);
        };
        // Accurate mode retires only after the GPU completes the submission.
        uint64_t next = submit_nop();
        assert(retired() < next);
        assert(call(host_TCLWaitTimestamp, {1, 0, 0, uint32_t(next), 0, 5}) == 22);
        completed_work = submitted_work.load();
        assert(retired() == next);
        // Frame-ahead mode retires a pure GPU submission before the GPU completes it.
        frame_ahead = true;
        next = submit_nop();
        assert(completed_work < submitted_work && retired() == next);
        // A submission with a pending EOP writeback still waits for the GPU.
        completed_work = submitted_work.load();
        st32(0x210, 0);
        for (uint32_t i = 0; i < 6; ++i)
            st32(0x100 + 4 * i, std::array{0xC0044700u, 0x528u, 0x212u, 0x20000000u, 0xAABBCCDDu, 0u}[i]);
        assert(call(host_TCLSubmitToRing, {0x100, 6, 0x40, 0x48}) == 0);
        tick();
        next = ld64(0x48);
        assert(retired() < next && ld32(0x210) == 0);
        // The write lands before the rest of the submission; the retirement still waits for it.
        completed_work = submitted_work - 1;
        assert(retired() < next && ld32(0x210) == 0xAABBCCDD);
        completed_work = submitted_work.load();
        assert(retired() == next);
        // Past the in-flight bound, retirement throttles until the GPU catches up.
        for (unsigned i = 0; i < 2; ++i) {
            next = submit_nop();
            assert(retired() == next);
        }
        next = submit_nop();
        assert(retired() < next);
        ++completed_work;
        assert(retired() == next);
        frame_ahead = false;
        completed_work = submitted_work.load();
    }
    auto avm_call = [&](const char *name, std::initializer_list<uint32_t> args = {}) {
        return call(functions().at(name), args);
    };
    for (auto fill : {"DMAEFillMemPhys", "DMAEFillMem"}) {
        memset(ram + 0x80, 0xCC, 16);
        assert(avm_call(fill, {0x84, 0x12345678, 2}) == 0 && cpu.r[4] == 1);
        assert(ld32(0x80) == 0xCCCCCCCC && ld32(0x8C) == 0xCCCCCCCC);
        assert(ld32(0x84) == 0x12345678 && ld32(0x88) == 0x12345678);
        assert(avm_call(fill, {0x84, 0, 2}) == 0 && cpu.r[4] == 1 && !ld64(0x84));
        for (auto count : {0u, 1024u, 0x40000001u}) {
            assert(avm_call(fill, {0x84, 1, count}) == 0 && cpu.r[4] == 0);
            assert(!ld32(0x84));
        }
    }
    // DMA copies need both ranges mapped, whole.
    st32(0x80, 0x11223344);
    st32(0x84, 0x55667788);
    assert(avm_call("DMAECopyMem", {0x90, 0x80, 2, 2}) == 0 && cpu.r[4] == 1);
    assert(ld32(0x90) == 0x44332211 && ld32(0x94) == 0x88776655);
    assert(avm_call("DMAECopyMem", {0x90, 0x80, 0, 0}) == 0 && cpu.r[4] == 1);
    constexpr uint32_t kEnd = sizeof ram;
    st32(kEnd - 4, 0xCCCCCCCC);
    for (auto [dst, src, count] :
         {std::array{kEnd - 4, 0x80u, 2u}, std::array{0x90u, kEnd - 4, 2u}, std::array{kEnd - 4, 0x80u, 0x40000001u}}) {
        assert(avm_call("DMAECopyMem", {dst, src, count, 0}) == 0 && cpu.r[4] == 0);
        assert(ld32(kEnd - 4) == 0xCCCCCCCC && ld32(0x90) == 0x44332211);
    }
    st32(0x80, 0xABCDEF);
    st32(0x84, 0x1230);
    assert(avm_call("AVMSetTVScanResolutionAsync", {5, 0x80}) == 0 && tv_completions == 1);
    assert(avm_call("AVMGetTVScanMode", {0x90}) == 1 && ld32(0x90) == 5);
    assert(avm_call("AVMSetTVOutPortAsync", {1, 7, 0x80}) == 0 && tv_completions == 2);
    assert(avm_call("AVMGetCurrentPort", {0x90}) == 1 && ld32(0x90) == 1);
    assert(avm_call("AVMGetTVScanMode", {0x90}) == 1 && ld32(0x90) == 7);
    st32(0x84, 0);
    assert(avm_call("AVMSetTVScanResolutionAsync", {7, 0x80}) == 0);
    assert(avm_call("AVMSetTVOutPortAsync", {0, 7, 0}) == 0);
    assert(avm_call("AVMSetTVScanResolutionAsync", {7, kEnd - 4}) == 0 && tv_completions == 2);
    assert(avm_call("AVMSetTVBits", {2, 0}) == 1);
    assert(avm_call("AVMSetTVBits", {3, 255}) == 1);
    assert(avm_call("AVMSetTVBits", {3, 256}) == 0);
    assert(avm_call("AVMSetTVBits", {4, 0}) == 0);
    assert(avm_call("AVMSetDRHStateInCafe") == 0);
    assert(avm_call("AVMSetTVSurfaceMode", {0, 1}) == 0);
    assert(avm_call("AVMSetDRCSurfaceMode", {0, 1}) == 0);
    assert(!avm_call("AVMIsHDCPOn"));
    assert(avm_call("AVMSetTVUnderScanParam", {20}) == 0);
    assert(avm_call("AVMSetTVUnderScanParam", {21}) == UINT32_MAX);
    assert(avm_call("AVMGetTVUnderScan", {0x84}) == 1 && ld32(0x84) == 20);
    assert(avm_call("AVMGetTVStereoCapability", {0x84}) == 1 && ld32(0x84) == 0);
    assert(avm_call("AVMSetDRCConnectCallback", {0, 0x1234}) == 0);
    assert(avm_call("AVMSetDRCConnectCallback", {1, 0x1234}) == 0);
    assert(avm_call("AVMSetDRCConnectCallback", {0, 0x5678}) == 0x1234);
    assert(avm_call("AVMSetDRCConnectCallback", {0, 0}) == 0x5678);
    assert((drc_connections == std::vector<uint32_t>{0x1234, 0x5678}));
    assert(avm_call("AVMSetRCA", {1}) && avm_call("AVMGetRCA", {0x70}) && ld32(0x70) == 1);
    assert(avm_call("AVMGetDRCScanMode", {0x70}) && !ld32(0x70));
    avm_call("AVMSetDRCScanMode", {1});
    assert(avm_call("AVMGetDRCScanMode", {0x70}) && ld32(0x70) == 1);
    assert(avm_call("AVMSetTVVsyncCallback", {0x1110, 0x1114}) == 0);
    assert(avm_call("AVMSetDRCVsyncCallback", {0x2220, 0x2224}) == 0);
    first_vblank = true;
    try {
        vsync(&vsync_thread);
    } catch (TickOver) {}
    assert(callbacks.size() == 5 && callbacks[3] == 0x1110 && callbacks[4] == 0x2220);
    assert(avm_call("AVMGetDRCCurrentEye") && !avm_call("AVMGetDRCVertCount"));
    assert(avm_call("AVMClearTVVsyncCallback", {0x1110}) == 0);
    assert(avm_call("AVMClearTVVsyncCallback", {0x1110}) == uint32_t(-4));
    first_vblank = true;
    try {
        vsync(&vsync_thread);
    } catch (TickOver) {}
    assert(callbacks.size() == 6 && callbacks[5] == 0x2220);
    assert(!avm_call("AVMIsTVFirstFlippDone") && !avm_call("AVMIsDRCFirstFlippDone"));
    avm_call("AVMSetTVBufferAttr", {3, 1, 1536});
    assert(avm_call("AVMGetTVBufferPitch", {0x70}) == 0 && ld32(0x70) == 1536);
    avm_call("AVMSetTVRenderAttr", {1, 1, 0, 0});
    avm_call("AVMFlipTVScanBuffer", {1, 0, 0x12008});
    avm_call("AVMFlipTVScanBuffer", {2, 0, 0x18000});
    avm::ScanBuffer scans[2];
    assert(avm::scan_buffers(scans) && scans[0].addr == 0x12000 && scans[0].flips == 1);
    assert(scans[0].pitch == 3072 && scans[0].format_class == 1 && !scans[1].flips);
    assert(avm_call("AVMIsTVFirstFlippDone") && !avm_call("AVMIsDRCFirstFlippDone"));
    avm_call("AVMFlipDRCScanBuffer", {1, 0, 0x15000});
    assert(avm::scan_buffers(scans) && scans[0].addr == 0x12000 && scans[1].addr == 0x15000);
    avm_call("AVMSetTVEnable", {0});
    avm_call("AVMFlipTVScanBuffer", {1, 0, 0x18000});
    assert(avm::scan_buffers(scans) && !scans[0].flips && scans[1].addr == 0x15000);
    avm_call("AVMSetTVEnable", {1});
    assert(avm::scan_buffers(scans) && scans[0].addr == 0x18000);
    assert(avm_call("AVMIsDRCFirstFlippDone"));
    for (auto getter : {"__AVMGetTVGammaDC", "__AVMGetDRCGammaDC", "__AVMGetTVGammaBias", "__AVMGetDRCGammaBias"}) {
        st32(0x70, 0xDEADBEEF);
        assert(avm_call(getter, {0x70}) == 1 && ld32(0x70) == 0x3F800000);
    }
    cpu.f[1] = 1.28f;
    assert(avm_call("AVMSetTVGamma") == 1);
    assert(avm_call("__AVMGetTVGammaDC", {0x70}) && ld32(0x70) == std::bit_cast<uint32_t>(0.8f));
    assert(avm_call("__AVMGetDRCGammaDC", {0x70}) && ld32(0x70) == 0x3F800000);
    Process other;
    other.mem = ram;
    ProcessScope second(&other);
    assert(avm::scan_buffers(scans) && !scans[0].flips && !scans[1].flips);
    assert(!avm_call("AVMIsDRCFirstFlippDone"));
    service_body = nullptr;
    threaded = true;
    guest_scheduler = true;
    st32(0x40, 0x20000000);
    for (uint32_t i = 1; i <= 32; ++i) {
        if (i == 6) {
            // The fixture has no interrupt handler thread to drain an unbounded stream of IRQs.
            st32(0x40, 0x20200000);
            track_allocations = true;
        }
        st32(0x100, 0xC0044700);
        st32(0x104, 0x528);
        st32(0x108, 0x212);
        st32(0x10C, 0x20000000);
        st32(0x110, i);
        st32(0x114, 0);
        assert(call(host_TCLSubmitToRing, {0x100, 6, 0x40, 0x48}) == 0);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        do {
            assert(std::chrono::steady_clock::now() < deadline);
            completed_work = submitted_work.load();
            assert(call(host_TCLReadTimestamp, {1, 0x58}) == 0);
            std::this_thread::yield();
        } while (ld64(0x58) < i);
        assert(ld32(0x210) == i);
    }
    track_allocations = false;
    assert(!allocations);
    assert(signals == 1); // A burst only wakes IH on the empty-to-ready transition.
    tick();
    // Release a failed comparison without another packet. A register write can wake
    // the CP, but a plain guest store has no notification.
    auto comparison = [&](bool memory) {
        if (memory) st32(0x240, 0);
        else assert(!call(host_TCLWriteRegister, {0x8958 / 4, 0}));
        uint32_t cursor = 0x100;
        for (uint32_t word : {0xC0053C00u, memory ? 0x13u : 3u, memory ? 0x242u : 0x8958u / 4, 0u, 1u, 1u, 1u}) {
            st32(cursor, word);
            cursor += 4;
        }
        step_worker = latte::render_enabled();
        assert(!call(host_TCLSubmitToRing, {0x100, 7, 0x40, 0x48}));
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (step_worker && !worker_step) {
            assert(std::chrono::steady_clock::now() < limit);
            std::this_thread::yield();
        }
        if (memory) st32(0x240, 1);
        step_worker = false;
        if (!memory) assert(!call(host_TCLWriteRegister, {0x8958 / 4, 1}));
        do {
            assert(std::chrono::steady_clock::now() < limit);
            completed_work = submitted_work.load();
            assert(!call(host_TCLReadTimestamp, {1, 0x58}));
        } while (ld64(0x58) < ld64(0x48));
        worker_step = 0;
    };
    comparison(false);
    st32(0x40, 0x20000000);
    if (latte::render_enabled()) {
        comparison(true);
        // A flush consumed before the packet arrived must still submit the goal.
        frame_ahead = true;
        const auto flushed = submitted_work.load();
        driver->first_goal = ld64(0x48) + 1;
        st32(0x40, 0x20200000);
        st32(0x100, 0xC0001000);
        st32(0x104, 0);
        assert(!call(host_TCLSubmitToRing, {0x100, 2, 0x40, 0x48}));
        const auto flush_limit = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (driver->retired_atomic < ld64(0x48)) assert(std::chrono::steady_clock::now() < flush_limit);
        assert(submitted_work > flushed);
        driver->first_goal = 0;
        completed_work = submitted_work.load();
        st32(0x40, 0x20000000);
        // The CP worker publishes frame-ahead retirements without waiting for the GPU.
        st32(0x100, 0xC0001000);
        st32(0x104, 0);
        assert(call(host_TCLSubmitToRing, {0x100, 2, 0x40, 0x48}) == 0);
        const uint64_t ahead = ld64(0x48);
        const auto ahead_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        do {
            assert(std::chrono::steady_clock::now() < ahead_deadline);
            assert(call(host_TCLReadTimestamp, {1, 0x58}) == 0);
            std::this_thread::yield();
        } while (ld64(0x58) < ahead);
        assert(completed_work < submitted_work);
        completed_work = submitted_work.load();
        const auto start = submitted_work.load();
        // Queue the next burst while the worker is between decoding and its submit decision.
        step_worker = true;
        auto burst = [&](unsigned step, bool interrupt, bool writeback) {
            st32(0x40, interrupt ? 0x20000000 : 0x20200000);
            st32(0x100, writeback ? 0xC0033D00 : 0xC0001000);
            st32(0x104, writeback ? 0x222 : 0);
            st32(0x108, 0x40000);
            st32(0x10C, 0x12345678);
            st32(0x110, 0);
            assert(!call(host_TCLSubmitToRing, {0x100, writeback ? 5u : 2u, 0x40, 0x48}));
            assert(ld64(0x48) == ahead + step);
            released_step = step - 1;
            while (worker_step < step) {
                assert(std::chrono::steady_clock::now() < ahead_deadline);
                std::this_thread::yield();
            }
            assert(!call(host_TCLReadTimestamp, {1, 0x58}));
            return ld64(0x58);
        };
        assert(burst(1, false, false) == ahead);
        assert(burst(2, false, false) == ahead + 1);
        assert(burst(3, false, true) == ahead + 2);
        assert(burst(4, true, false) == ahead + 2 && submitted_work == start);
        assert(burst(5, false, false) == ahead + 2 && submitted_work == start + 1);
        assert(burst(6, false, false) == ahead + 2 && ld32(0x220) != 0x12345678);
        // The guest wait releases the worker and requests an immediate flush.
        assert(!call(host_TCLWaitTimestamp, {1, 0, 0, uint32_t(ahead + 6), 0, kTicksPerSecond}));
        assert(timestamp_parks == 1);
        assert(submitted_work == start + 2 && ld32(0x220) == 0x12345678);
        // No swap, interrupt or waiter. Idle retirement must still submit and publish.
        completed_work = submitted_work.load();
        st32(0x100, 0xC0033D00);
        st32(0x104, 0x222);
        st32(0x10C, 0x87654321);
        assert(!call(host_TCLSubmitToRing, {0x100, 5, 0x40, 0x48}));
        while (submitted_work == start + 2) {
            assert(std::chrono::steady_clock::now() < ahead_deadline);
            std::this_thread::yield();
        }
        assert(!call(host_TCLReadTimestamp, {1, 0x58}) && ld64(0x58) == ahead + 6);
        completed_work = submitted_work.load();
        do {
            assert(std::chrono::steady_clock::now() < ahead_deadline);
            assert(!call(host_TCLReadTimestamp, {1, 0x58}));
        } while (ld64(0x58) < ahead + 7);
        assert(ld32(0x220) == 0x87654321 && submitted_work == start + 3);
        // Submissions outside the TCL timeline (draw pressure) count against the frame-ahead bound.
        completed_work = submitted_work.load();
        submitted_work += 2;
        st32(0x40, 0x20200000);
        st32(0x100, 0xC0001000);
        st32(0x104, 0);
        assert(!call(host_TCLSubmitToRing, {0x100, 2, 0x40, 0x48}) && ld64(0x48) == ahead + 8);
        while (submitted_work == start + 5) {
            assert(std::chrono::steady_clock::now() < ahead_deadline);
            std::this_thread::yield();
        }
        assert(!call(host_TCLReadTimestamp, {1, 0x58}) && ld64(0x58) == ahead + 7);
        completed_work = submitted_work.load();
        do {
            assert(std::chrono::steady_clock::now() < ahead_deadline);
            assert(!call(host_TCLReadTimestamp, {1, 0x58}));
        } while (ld64(0x58) < ahead + 8);
        st32(0x40, 0x20000000);
        frame_ahead = false;
        completed_work = submitted_work.load();
        auto before = submitted_work.load();
        assert(call(host_TCLWriteRegister, {0xC128 / 4, 0x40000000}) == 0);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (submitted_work.load() == before) {
            assert(std::chrono::steady_clock::now() < deadline);
            std::this_thread::yield();
        }
        // Wait mid-draw. Recording takes two seconds, then the fence can complete.
        hold_draw = true;
        st32(0x100, 0xC0012D00);
        st32(0x104, 3);
        st32(0x108, 2);
        assert(call(host_TCLSubmitToRing, {0x100, 3, 0x40, 0x48}) == 0);
        const uint32_t next = ld64(0x48);
        while (!entered_draw) {
            assert(std::chrono::steady_clock::now() < deadline);
            std::this_thread::yield();
        }
        // A driver can compile inside an ordinary draw, outside an explicit shader wait.
        // Guest timers must not run several refreshes ahead of that draw.
        auto &clock = guest_clock::held_clock;
        const auto at_draw = clock.now();
        const auto refresh = std::chrono::nanoseconds(guest_clock::vsync_period_ns());
        std::this_thread::sleep_for(2 * refresh);
        assert(clock.held() && clock.now() - at_draw <= refresh.count());
        assert(call(host_TCLWaitTimestamp, {1, 0, 0, next, 0, 0}) == 22);
        assert(call(host_TCLWaitTimestamp, {1, 0, 0, next, 0, kTicksPerSecond}) == 0);
        assert(call(host_TCLWaitTimestamp, {1, 0, 0, next + 1, 0, 5}) == 22);
        // Withhold GPU completion. A new packet and then shutdown must each interrupt
        // the timeline wait without advancing the fake GPU.
        auto await_progress = [&](unsigned previous) {
            auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (gpu_waits <= previous || !waiting_work) {
                assert(std::chrono::steady_clock::now() < until);
                std::this_thread::yield();
            }
        };
        auto prior = gpu_waits.load();
        st32(0x100, 0xC0001000);
        st32(0x104, 0);
        assert(!call(host_TCLSubmitToRing, {0x100, 2, 0x40, 0x48}));
        await_progress(prior);
        prior = gpu_waits;
        auto before_wake = wake_value.load();
        assert(!call(host_TCLSubmitToRing, {0x100, 2, 0x40, 0x48}));
        await_progress(prior);
        assert(wake_value > before_wake && waiting_work > completed_work);
        prior = gpu_waits;
        assert(avm_call("AVMFlipTVScanBuffer", {1, 0, 0x18000}));
        await_progress(prior);
        prior = gpu_waits;
        assert(call(host_TCLWaitTimestamp, {1, 0, 0, uint32_t(ld64(0x48)), 0, 5}) == 22);
        await_progress(prior);
        before_wake = wake_value;
        assert(!call(host_TCLReset, {}) && wake_value > before_wake);
        request_swap = true;
        assert(!call(host_TCLSubmitToRing, {0x100, 2, 0x40, 0x48}));
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!in_swap) assert(std::chrono::steady_clock::now() < limit);
        assert(!call(host_TCLReset, {}));
        completed_work = submitted_work.load();
        request_swap = false;
        prior = gpu_waits;
        assert(!call(host_TCLSubmitToRing, {0x100, 2, 0x40, 0x48}));
        await_progress(prior);
        assert(!call(host_TCLReadTimestamp, {1, 0x58}) && !ld64(0x58));
        // A flip during one of two queued submissions is presented before the second is recorded.
        auto await = [](auto reached) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (!reached()) {
                assert(std::chrono::steady_clock::now() < until);
                std::this_thread::yield();
            }
        };
        completed_work = UINT64_MAX;
        const unsigned drawn = draws;
        allowed_draws = drawn;
        st32(0x100, 0xC0012D00);
        st32(0x104, 3);
        st32(0x108, 2);
        assert(!call(host_TCLSubmitToRing, {0x100, 3, 0x40, 0x48}));
        await([&] { return draws == drawn + 1; });
        for (unsigned i = 0; i < 2; ++i) assert(!call(host_TCLSubmitToRing, {0x100, 3, 0x40, 0x48}));
        allowed_draws = drawn + 1;
        await([&] { return draws == drawn + 2; });
        request_swap = true;
        assert(avm_call("AVMFlipTVScanBuffer", {1, 0, 0x18000}));
        allowed_draws = UINT32_MAX;
        await([] { return in_swap.load(); });
        assert(draws == drawn + 2);
        // Flips that keep coming still let a queued submission through between two swaps.
        const unsigned swapped = swaps;
        assert(avm_call("AVMFlipTVScanBuffer", {1, 0, 0x18000}));
        released_swaps = swapped;
        await([&] { return swaps == swapped + 1; });
        assert(draws == drawn + 3);
        request_swap = false;
    }
    other.exiting = true;
    wake_worker(&other);
    worker.join();
    if (latte::render_enabled()) {
        test_capture_reset();
        test_capture();
    }
    puts("latte_tcl_test: ok");
}
