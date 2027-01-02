// Host test of the vehicles that run a process on the recompiled coreinit: an exiting thread's last
// OSSaveContext leaves its vehicle free for another context, and the vehicles of an exited process
// end their host threads.
#include "runtime.h"
#include <atomic>
#include <cassert>
#include <csignal>
#include <dirent.h>
#ifdef PPC_FIBERS
#include <execinfo.h>
#endif
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>

inline HleFunction::HleFunction(const char *, ppc_func_t *) {}
#include "../runtime/contexts.cpp"
#include "../runtime/ppc_support.cpp"
#include "../runtime/threads.cpp"
#include "process_stubs.h"

__thread Process *tls_process;
__thread uint8_t *ppc_mem;
extern "C" int ppc_save_jump(PPCContext *, jmp_buf *) __attribute__((returns_twice));
static void (*on_fatal)();
void fatal(const char *, ...) {
    if (on_fatal) on_fatal();
    abort();
}
const char *hle_name(uint32_t, bool &) { return nullptr; }
static std::atomic<unsigned> log_lines;
void log_line(const char *, ...) { ++log_lines; }
static char crash_directory[] = "/tmp/cafe-context-crash-XXXXXX";
std::string default_output_dir() { return crash_directory; }
extern "C" RecompBundle *fault_test_bundle();
extern "C" void fault_test_read(const uint8_t *);
static void (*on_quit)(int);
namespace display {
void quit(int status) {
    if (on_quit) on_quit(status);
}
} // namespace display
static std::vector<Process *> live;
struct StopTimer {};
static bool stop_timer;
const std::vector<Process *> &processes() {
    if (stop_timer) throw StopTimer{};
    return live;
}
uint64_t os_ticks() { return 0; }
static bool links_modules;
constexpr uint32_t kModuleList = 0x10002000, kTlsHeader = 0x10002004, kAllocate = 0x123C;
constexpr uint32_t kHeaps = 0x10002010, kPreinit = 0x1240, kNoOp = 0x1244;
uint32_t bundle_link(const char *name) {
    assert(links_modules);
    if (!strcmp(name, "TlsHeader")) return kTlsHeader;
    if (!strcmp(name, "ModuleList")) return kModuleList;
    if (!strcmp(name, "OSAllocFromSystem")) return kAllocate;
    if (!strcmp(name, "DefaultHeaps")) return kHeaps;
    if (!strcmp(name, "CoreInitDefaultHeap") || !strcmp(name, "StaticInit")) return kNoOp;
    abort();
}
uint32_t bundle_link_or_zero(const char *) { return 0; }
uint32_t program_export(const char *) { return kPreinit; }
void modules_start_static(PPCContext *) {}
void kernel::register_drivers(PPCContext *) {}
uint32_t loaded_library_function(const char *, const char *) { abort(); }
uint32_t Arena::alloc(uint32_t, int32_t) { abort(); }
bool kernel::log_enabled() { return false; }
bool kernel::exit_process() { return false; }
// What the other system calls use.
uint64_t title_id() { return 0; }
uint32_t read_register(uint32_t, uint32_t) { abort(); }
void write_register(uint32_t, uint32_t, uint32_t) { abort(); }
bool ios::submit(uint32_t, uint32_t) { abort(); }
void kernel::log(const char *, ...) { abort(); }

static uint32_t delivered;
static void signal(PPCContext *c) {
    assert(!sched_holds_lock() && !ld32(kernel::core_word(c->core, kernel::kWordEnabled)));
    delivered = c->r[3];
    c->r[7] = 0;
    c->lr = 0;
}
static void wait_before_park(PPCContext *c) {
    assert(!sched_holds_lock());
    if (c->r[3] == 4) {
        host_IdlePoll(c);
        return;
    }
    sched_enter();
    kernel::signal_event(&current_process());
    sched_leave();
    // A completion between registration and OSWaitEvent must remain signaled.
    ppc_interrupt(c, 0);
    assert(delivered == c->r[3]);
}
// Fresh system memory is not cleared.
static void allocate(PPCContext *c) {
    static uint32_t next = 0x10003000;
    const uint32_t size = c->r[3], align = c->r[4];
    assert(std::has_single_bit(align));
    next = (next + align - 1) & ~(align - 1);
    std::memset(MEM(next), 0xFF, size);
    c->r[3] = next;
    next += size;
}
// The program's first code, which can already use its thread-local variables.
static uint32_t modules_at_preinit;
static void preinit(PPCContext *) { modules_at_preinit = ld32(kTlsHeader); }
#ifdef PPC_FIBERS
static void stress_entry(PPCContext *);
static void stress_switch(PPCContext *);
static void stress_schedule(PPCContext *);
static void longjmp_from_interrupt(PPCContext *);
static void edit_interrupted(PPCContext *);
static void setjmp_in_callback(PPCContext *);
static void frames_entry(PPCContext *);
static void frames_restarted(PPCContext *);
static void load_first_context(PPCContext *);
#endif
ppc_func_t *ppc_lookup(uint32_t addr) {
#ifdef PPC_FIBERS
    if (addr == 0x2000) return stress_entry;
    if (addr == 0x2004) return stress_switch;
    if (addr == 0x2008) return stress_schedule;
    if (addr == 0x200C) return longjmp_from_interrupt;
    if (addr == 0x2010) return frames_entry;
    if (addr == 0x2014) return frames_restarted;
    if (addr == 0x2018) return setjmp_in_callback;
    if (addr == 0x201C) return load_first_context;
    if (addr == 0x2020) return edit_interrupted;
#endif
    if (addr == 0x1238) return wait_before_park;
    if (addr == kAllocate) return allocate;
    if (addr == kPreinit) return preinit;
    if (addr == kNoOp) return [](PPCContext *) {};
    assert(addr == 0x1234);
    return signal;
}

namespace {

constexpr uint32_t kThread = 0x10000000, kOtherContext = 0x10001000, kTagThread = 0x74487244;

void test_event_interrupt(Process &process) {
    Cores &cores = g_cores.of(process);
    cores.runs_coreinit = 1;
    cores.signal_event = 0x1234;
    auto &core = cores.core[1];
    Vehicle running;
    running.process = &process;
    running.ctx.core = 1;
    running.ctx.r[1] = kThread;
    running.ctx.lr = running.ctx.r[7] = 42;
    core.context = kOtherContext;
    core.running = tls_vehicle = &running;
    sched_enter();
    cores.waiters.push_back({&process, 1, 1, UINT64_MAX});
    cores.waiters.push_back({&process, 2, 1, 10});
    kernel::signal_event(&core);
    wake_events(&process, nullptr, 9);
    assert(!core.pending);
    kernel::signal_event(&process);
    wake_events(&process, nullptr, 10);
    kernel::signal_event(&process);
    assert(core.signals.size() == 2 && ppc_attention(&running.ctx));
    sched_leave();
    ppc_interrupt(&running.ctx, 0);
    assert(!delivered && core.pending && ld32(kernel::core_word(1, kernel::kWordPending)));
    st32(kernel::core_word(1, kernel::kWordEnabled), 1);
    ppc_interrupt(&running.ctx, 0);
    assert(delivered == 1 && ppc_attention(&running.ctx));
    ppc_interrupt(&running.ctx, 0);
    assert(delivered == 2 && !core.pending && !ld32(kernel::core_word(1, kernel::kWordPending)));
    assert(running.ctx.r[1] == kThread && running.ctx.lr == 42 && running.ctx.r[7] == 42);
    sched_enter();
    cores.wait_event = 0x1238;
    running.event = 3;
    kernel::wait_event(&running.ctx, &process);
    assert(delivered == 3 && cores.waiters.empty() && !core.pending);
    guest_clock::state().configure("1");
    // The host timer must wake a core in its idle loop even with guest time frozen.
    live.push_back(&process);
    cores.idle_links_ready = true;
    running.event = 4;
    g_timer_started = true;
    std::thread timer([] {
        prctl(PR_SET_TIMERSLACK, 50000, 0, 0, 0);
        try {
            timer_main(nullptr);
        } catch (StopTimer) {
            sched_leave();
        }
        assert(prctl(PR_GET_TIMERSLACK, 0, 0, 0, 0) == 1);
    });
    kernel::wait_event(&running.ctx, &process, kTicksPerSecond / 1000);
    assert(delivered == 4 && !core.pending && guest_clock::ticks() == 0);
    kernel::signal_event(&process);
    assert(core.signals.empty());
    stop_timer = true;
    sched_notify(&g_timer_key);
    sched_leave();
    timer.join();
    g_timer_started = stop_timer = false;
    live.clear();
    guest_clock::state().configure(nullptr);
    core.running = tls_vehicle = nullptr;
    cores.runs_coreinit = -1;
    // The host-coreinit path uses the scheduler's keyed wait without a PPC vehicle.
    sched_enter();
    std::thread notifier([&] {
        ProcessScope scope(&process);
        sched_enter();
        assert(g_waiter_map.contains(&process));
        kernel::signal_event(&process);
        sched_leave();
    });
    kernel::wait_event(nullptr, &process);
    sched_leave();
    notifier.join();
}

// A core that leaves a rendezvous waits for one that goes first, but for no longer than the limit.
void test_rendezvous_order(Process &process) {
    constexpr uint32_t address = 0x10002100, thread = 0x10002200;
    constexpr uint64_t never = 10'000'000'000;
    Cores &cores = g_cores.of(process);
    auto &own = cores.rendezvous[0], &other = cores.rendezvous[1];
    std::atomic<bool> stop{false}, run{false};
    std::thread peer([&] {
        while (!stop) run.wait(false);
    });
    clockid_t clock;
    assert(!pthread_getcpuclockid(peer.native_handle(), &clock));
    // Core 0 came first, and core 1 has left with its thread still at the same point.
    const auto reset = [&] {
        run = false;
        for (uint32_t core = 0; core < 2; core++) st32(address + 4 * core, 1);
        st32(kernel::core_word(1, kernel::kWordThread), thread);
        own.arrival = own.left = 1;
        other.arrival = other.left = 2;
        own.address = other.address = address;
        own.detached = other.detached = false;
        other.thread = thread;
        other.clock = clock;
        other.has_clock = true;
        other.started = 1000;
        st64(thread + kStartTime, 1000);
        other.cpu_time = clock_ns(clock);
    };
    const auto waited = [&](uint64_t limit) {
        const uint64_t start = clock_ns(CLOCK_MONOTONIC);
        follow_rendezvous(cores, 0, address, 3, own.arrival, own.detached, limit);
        return clock_ns(CLOCK_MONOTONIC) - start;
    };
    const auto released = [&] { return waited(never) < never; };
    constexpr uint64_t brief = 3'000'000;
    const auto held = [&] { return waited(brief) >= brief; };

    // A suspended core gets no CPU time.
    reset();
    assert(held());
    // One that runs releases the other, but not before it had its lead.
    reset();
    run = true;
    run.notify_one();
    assert(released() && clock_ns(clock) - other.cpu_time >= kRendezvousLead);
    run = false;
    // Whoever does not have to wait passes a core that never leaves.
    const auto absent = [&](bool own_detached, bool other_detached, uint64_t own_arrival) {
        reset();
        other.left = 0;
        own.detached = own_detached;
        other.detached = other_detached;
        own.arrival = own_arrival;
    };
    for (const bool detached : {false, true}) {
        absent(detached, detached, 1);
        assert(held());
        absent(detached, detached, 3);
        assert(released());
    }
    absent(true, false, 1);
    assert(released());
    absent(false, true, 3);
    assert(held());
    // A core outside the mask does not count.
    reset();
    other.left = 0;
    const uint64_t start = clock_ns(CLOCK_MONOTONIC);
    follow_rendezvous(cores, 0, address, 1, own.arrival, own.detached, never);
    assert(clock_ns(CLOCK_MONOTONIC) - start < never);
    // The other core runs another thread, is at another rendezvous, or has prepared this one again.
    reset();
    st32(kernel::core_word(1, kernel::kWordThread), thread + 0x1000);
    assert(released());
    reset();
    other.left = 0;
    other.address = address + 0x10;
    assert(released());
    reset();
    other.left = 0;
    st32(address, 0);
    assert(released());
    // An interrupt gave the core to another thread. A detached thread that is ready or running has yet to end.
    const auto interrupt = [&](bool detached, uint8_t state) {
        reset();
        other.detached = detached;
        st8(thread + 0x324, state);
        st32(kernel::core_word(1, kernel::kWordThread), thread + 0x1000);
    };
    for (const uint8_t state : {1, 2}) {
        interrupt(true, state);
        assert(held());
        interrupt(false, state);
        assert(released());
    }
    for (const uint8_t state : {0, 4, 8}) {
        interrupt(true, state);
        assert(released());
    }
    // Both can share a host thread, whose CPU time then is no progress of the interrupted one.
    interrupt(true, 1);
    other.cpu_time = 1;
    assert(held());
    // Nor is it if the other thread came and went unseen. This one gets its whole lead after that.
    for (const bool detached : {false, true}) {
        reset();
        other.detached = detached;
        other.cpu_time = 1;
        st64(thread + kStartTime, other.started + 1);
        assert(held());
        run = true;
        run.notify_one();
        const uint64_t before = clock_ns(clock);
        assert(released() && clock_ns(clock) - before >= kRendezvousLead);
        run = false;
    }
    // Nor while it has the core again but has yet to start there. A core's first thread has no start time.
    for (const uint64_t started : {1000, 0}) {
        reset();
        other.started = started;
        st64(thread + kStartTime, 0);
        run = true;
        run.notify_one();
        assert(started ? held() : released());
        run = false;
    }
    st8(thread + 0x324, 0);
    // Without a thread CPU clock, progress stays zero until the thread leaves the core or the limit expires.
    reset();
    other.has_clock = false;
    run = true;
    run.notify_one();
    assert(held());
    run = false;
    st32(kernel::core_word(1, kernel::kWordThread), thread + 0x1000);
    assert(released());
    // Its host thread has ended.
    reset();
    stop = run = true;
    run.notify_one();
    peer.join();
    assert(released());
    st32(kernel::core_word(1, kernel::kWordThread), 0);
}

// The wrapper of OSWaitRendezvous records what the rule needs.
void test_wait_rendezvous(Process &process) {
    constexpr uint32_t address = 0x10002100, threads[] = {0x10002200, 0x10002700};
    static std::atomic<uint32_t> arrived;
    static std::atomic<uint64_t> passed;
    arrived = 0;
    for (uint32_t core = 0; core < 2; core++) {
        st32(address + 4 * core, 0);
        st32(kernel::core_word(core, kernel::kWordThread), threads[core]);
        st32(threads[core] + 0x324, core ? 0x00080000 : 0x00030000);
    }
    ppc_func_t *wait = kernel::bind_rendezvous([](PPCContext *c) {
        st32(c->r[3] + 4 * c->core, 1);
        arrived++;
        while (arrived < 2) usleep(10);
        passed = clock_ns(CLOCK_MONOTONIC);
    });
    std::atomic<bool> ended{false};
    const auto arrive = [&](uint32_t core) {
        ProcessScope scope(&process);
        PPCContext c{};
        c.core = core;
        c.r[3] = address;
        c.r[4] = 3;
        wait(&c);
    };
    // Core 0 arrives last. The detached thread on core 1 still ends first, though the host pauses it.
    std::thread detached([&] {
        arrive(1);
        usleep(2000);
        ended = true;
        ProcessScope scope(&process);
        st32(kernel::core_word(1, kernel::kWordThread), 0);
    });
    while (!arrived) usleep(10);
    const uint64_t start = clock_ns(CLOCK_MONOTONIC);
    arrive(0);
    assert(ended || clock_ns(CLOCK_MONOTONIC) - start >= kRendezvousLimit);
    detached.join();
    // Core 0 never goes on. Core 1 has to wait for it, and must not count as gone on until then, as a
    // third core would take the CPU time of that wait for progress.
    auto &first = g_cores.of(process).rendezvous[0], &second = g_cores.of(process).rendezvous[1];
    first.arrival = UINT64_MAX;
    first.left = 0;
    first.detached = true;
    arrived = 1;
    second.left = 0;
    std::atomic<bool> returned{false};
    std::thread waiting([&] {
        arrive(1);
        returned = true;
    });
    while (!second.left && !returned) sched_yield();
    assert(second.left && clock_ns(CLOCK_MONOTONIC) - passed >= kRendezvousLimit);
    waiting.join();
    // A thread that comes back on another core, or after another one arrived on its core, still waits, but
    // leaves the records alone.
    ppc_func_t *const interrupted[] = {[](PPCContext *c) { c->core = 2; },
                                       [](PPCContext *) { g_cores->rendezvous[1].arrival = UINT64_MAX - 1; }};
    for (ppc_func_t *fn : interrupted) {
        second.left = 0;
        wait = kernel::bind_rendezvous(fn);
        const uint64_t from = clock_ns(CLOCK_MONOTONIC);
        arrive(1);
        assert(clock_ns(CLOCK_MONOTONIC) - from >= kRendezvousLimit);
        assert(!second.left && !g_cores.of(process).rendezvous[2].left);
    }
    st32(kernel::core_word(0, kernel::kWordThread), 0);
}

// The module records are as coreinit's __tls_get_addr reads them: found by number through the list,
// with the block's flags, alignment shift, address and size.
void test_tls_modules(Process &process) {
    constexpr uint32_t kTls = 0x04000003;
    const RecompModule modules[] = {{"plain", 0, ""}, {"program", 0, ""}, {"empty", 0, ""}, {"library", 0, ""}};
    // One module's block can span two sections.
    const RecompSection sections[] = {
        {".data", 0, 0x11000000, 0x40, 3, -1, 0x40},     {".tdata", 1, 0x11001008, 0x18, kTls, -1, 0x18},
        {".tbss", 1, 0x11001020, 0x30, kTls, -1, 0},     {".tdata", 2, 0x11002000, 0, kTls, -1, 0},
        {".tdata", 3, 0x12000000, 0x10, kTls, -1, 0x10},
    };
    RecompBundle bundle{};
    bundle.modules = modules;
    bundle.sections = sections;
    process.bundle = &bundle;
    PPCContext c{};

    links_modules = true;

    // Without thread-local variables coreinit's empty list stays as it is.
    bundle.module_count = bundle.section_count = 1;
    st32(kTlsHeader, 7);
    publish_tls_modules(&c);
    assert(!ld32(kTlsHeader) && !ld32(kModuleList));

    bundle.module_count = std::size(modules);
    bundle.section_count = std::size(sections);
    host_LoaderInit(&c);
    assert(modules_at_preinit == 2);
    const struct {
        uint32_t shift, start, size;
    } expected[] = {{3, 0x11001008, 0x48}, {12, 0x12000000, 0x10}};
    assert(ld32(kTlsHeader) == std::size(expected));
    uint32_t record = ld32(kModuleList);
    for (uint32_t n = 0; n < std::size(expected); n++) {
        assert(record);
        const uint32_t info = ld32(record + 0x24);
        assert(ld32(info + 0x10) & 8 && ld16(info + 0x14) == n);
        assert(ld16(info + 0x16) == expected[n].shift);
        assert(ld32(info + 0x18) == expected[n].start && ld32(info + 0x1C) == expected[n].size);
        record = ld32(record + 0x54);
    }
    assert(!record);
    links_modules = false;
    process.bundle = nullptr;
}

int task_count() {
    int count = 0;
    DIR *tasks = opendir("/proc/self/task");
    while (dirent *entry = readdir(tasks)) count += entry->d_name[0] != '.';
    closedir(tasks);
    return count;
}

// OSSaveContext from the vehicle that runs core 1's current thread, whose state byte is `state`.
void save_current_thread(Vehicle *v, uint8_t state) {
    st32(kernel::core_word(1, kernel::kWordThread), kThread);
    st32(kThread + 0x320, kTagThread);
    st8(kThread + 0x324, state);
    PPCContext c{};
    c.core = 1;
    c.r[3] = kThread;
    c.lr = 0x02020EFC;
    jmp_buf point;
    tls_vehicle = v;
    ppc_save_point(&c, &point, (uintptr_t)__builtin_frame_address(0));
    tls_vehicle = nullptr;
}

// A moribund thread's (state 8) last save leaves its vehicle free; a running one's (2) keeps it.
bool test_exiting_thread_vehicle(Process &process) {
    Cores &cores = g_cores.of(process);
    sched_enter();
    Vehicle *v = new_vehicle(cores);
    sched_leave();
    save_current_thread(v, 8);
    sched_enter();
    bool reused = vehicle_for(cores, kOtherContext) == v;
    sched_leave();
    save_current_thread(v, 2);
    sched_enter();
    bool kept = vehicle_for(cores, kOtherContext) != v;
    sched_leave();
    if (!reused || !kept) fprintf(stderr, "exiting thread: vehicle reused %d, live thread's kept %d\n", reused, kept);
    return reused && kept;
}

// Freeing a timer whose interrupt is pending takes the interrupt back, so no source is left without a callback.
bool test_free_timer_drops_pending(Process &process) {
    Cores &cores = g_cores.of(process);
    PPCContext c{};
    c.core = 1;
    sched_enter();
    c.r[3] = 0x02000000;
    c.r[4] = 0x02001000;
    c.r[5] = 0x02002000;
    kernel::timer_call(&c, 0x0B);
    uint32_t id = c.r[3];
    kernel::set_pending(&process, 1, 1u << 0);
    c.r[3] = id;
    kernel::timer_call(&c, 0x0C);
    uint32_t pending = cores.core[1].pending, word = ld32(kernel::core_word(1, kernel::kWordPending));
    sched_leave();
    if (pending || word) fprintf(stderr, "freed timer: pending sources %08x, pending word %u\n", pending, word);
    return !pending && !word;
}

// The vehicles of an exited process end their host threads and are freed.
bool test_exited_process_vehicles(Process &process, int before) {
    Cores &cores = g_cores.of(process);
    sched_enter();
    size_t vehicles = cores.vehicles.size();
    process.exiting = true;
    end_contexts(process);
    wake_threads_for_exit();
    sched_leave();
    int after = task_count();
    for (int tries = 0; tries < 100 && after > before; tries++) {
        usleep(10000);
        after = task_count();
    }
    sched_enter();
    size_t left = cores.vehicles.size();
    sched_leave();
    // A joined thread can still be listed for a moment, so before may count one too many.
    if (after > before || left)
        fprintf(stderr, "exited process: %zu vehicles, host threads %d then %d, vehicles left %zu\n", vehicles, before,
                after, left);
    return after <= before && !left;
}

} // namespace

#ifdef PPC_FIBERS
constexpr uint32_t kCallbackContext = 0x10001800;
struct Stress {
    Vehicle *pair[2]{};
    unsigned turns = 0;
    std::atomic<bool> finished{false};
};
static ProcessLocal<Stress> stress;

static void stress_schedule(PPCContext *c) {
    sched_enter();
    Cores &cores = *g_cores;
    Core &core = cores.core[c->core];
    Vehicle *v = self("scheduler");
    assert(v == core.scheduler && c->fiber == &v->state);
    Vehicle *other = stress->pair[c->r[5]];
    if (!c->r[6] && ++stress->turns % 4 == 0) {
        // Let another core's scheduler load this saved context. The old carrier
        // goes idle and cannot release the mutex until it is on its own stack.
        unsigned dest = (c->core + 1) % 3;
        Core &idle = cores.core[dest];
        assert(!idle.running);
        if (!idle.scheduler) {
            idle.scheduler = new_vehicle(cores);
            idle.scheduler->scheduler = true;
        }
        Vehicle *next = idle.scheduler;
        next->start = 0x2008;
        next->next = Vehicle::Next::Start;
        next->ctx.r[5] = c->r[5];
        next->ctx.r[6] = 1;
        core.running = nullptr;
        v->core = -1;
        give(idle, dest, next);
        dispatch(core);
    }
    if (!other->saved) hand_over(cores, core, c->core, v, other);
    load(c, other->saved);
}

static void stress_switch(PPCContext *c) {
    assert(!host_function(c));
    Vehicle *v = self("stress");
    jmp_buf point;
    if (!ppc_setjmp(c, point)) {
        c->r[3] = v == stress->pair[0] ? kThread : kOtherContext;
        c->lr = 0x2240;
        ppc_save_point(c, &point, (uintptr_t)__builtin_frame_address(0));
        write_context(*c, c->r[3], c->lr, kMsrUser);
        // A normal save leaves the live FP state in the vehicle.
        st32(c->r[3] + kFpscr, 0);
        c->r[3] = 0x2008;
        c->r[4] = 0x20000;
        c->r[5] = v == stress->pair[0];
        c->r[6] = 0;
        host_SwitchStack(c);
        abort();
    }
    assert(self("resumed") == v && !sched_holds_lock());
    assert(fegetround() == (v == stress->pair[0] ? FE_DOWNWARD : FE_UPWARD));
    assert(current_fiber() == &v->state && current_fiber()->socket_error == int(c->fpscr));
}

static void fiber_test_callback(PPCContext *c) {
    host_function(c) = "outer";
    sched_enter();
    Core &core = g_cores->core[c->core];
    core.context = kOtherContext;
    core.signals.push_back(7);
    set_pending(&current_process(), c->core, kSourceEvent);
    st32(core_word(c->core, kWordEnabled), 1);
    sched_leave();
    ppc_interrupt(c, 0x2220);
    assert(c->r[1] == 0x10000 && !ppc_attention(c));
    assert(host_function(c) && !strcmp(host_function(c), "outer"));
    host_function(c) = nullptr;
    c->lr = 0x2222;
    ppc_guest_longjmp(c);
    abort();
}

// Keep an explicit guest setjmp live inside an exception landing pad. Both
// continuations must still be reachable after the callback changes carriers.
static void fiber_test_call(PPCContext *c) {
    jmp_buf point;
    c->lr = 0x2222;
    if (!ppc_save_jump(c, &point)) {
        ppc_guest_setjmp(c, &point, __builtin_frame_address(0));
        fiber_test_callback(c);
        abort();
    }
    c->lr = 0x3333;
    ppc_guest_longjmp(c);
    abort();
}

static void stress_entry(PPCContext *c) {
    void *frames[32];
    int depth = backtrace(frames, 32);
    assert(depth > 0 && depth < 32);
    current_fiber()->socket_error = c->fpscr;
    for (unsigned i = 0; i < 10000; ++i) {
        c->r[1] = 0x10000;
        assert(ppc_guest_invoke(c, fiber_test_call, 0x3333));
        assert(!c->fiber->jumps.count);
        host_function(c) = nullptr;
    }
    if (current_process().recoverable) {
        fault_test_read(current_process().mem);
        abort();
    }
    sched_enter();
    stress->finished = true;
    while (true) sched_wait(&stress->finished);
}

static size_t jump_count(PPCContext *c) { return records_of(c)->count; }

// Stand-ins for generated functions with a save point and with a guest setjmp. `body` runs as the
// guest code after the call does the first time, `resumed` as it does after a load or longjmp.
struct JumpScope {
    PPCContext *c;
    void *frame;
    ~JumpScope() { ppc_scope_end(c, frame); }
};
#define JUMP_SCOPE(c) \
    JumpScope scope { c, __builtin_frame_address(0) }

static __attribute__((noinline)) void save_point_call(PPCContext *c, uint32_t context, ppc_func_t *body,
                                                      ppc_func_t *resumed) {
    JUMP_SCOPE(c);
    jmp_buf point;
    c->r[3] = context;
    c->lr = 0x2230;
    if (!ppc_save_jump(c, &point)) {
        ppc_save_point(c, &point, (uintptr_t)scope.frame);
        body(c);
    } else {
        resumed(c);
    }
}

static __attribute__((noinline)) void setjmp_call(PPCContext *c, ppc_func_t *body, ppc_func_t *resumed) {
    JUMP_SCOPE(c);
    jmp_buf point;
    c->r[1] = 0x10000;
    c->lr = 0x2222;
    if (!ppc_save_jump(c, &point)) {
        ppc_guest_setjmp(c, &point, scope.frame);
        body(c);
    } else {
        resumed(c);
    }
}

// Host frames that hold jump buffers, popped in every way they can be: nothing keeps one.
struct Frames {
    std::atomic<bool> finished{false};
    bool failed = false;
};
static Frames frames;

static void check(bool ok, PPCContext *c, const char *what) {
    if (ok) return;
    frames.failed = true;
    fprintf(stderr, "%s frames: %s\n", c->fiber ? "fiber" : "thread", what);
}

static void do_nothing(PPCContext *) {}

static void longjmp_from_interrupt(PPCContext *c) {
    c->r[1] = 0x10000;
    c->lr = 0x2222;
    ppc_guest_longjmp(c);
    abort();
}

// An ICI for the current thread, whose callback is at `callback`.
static void interrupt(PPCContext *c, uint32_t callback) {
    sched_enter();
    Core &core = g_cores->core[c->core];
    core.context = kThread;
    core.ici = {callback, 0x20000, kCallbackContext};
    set_pending(&current_process(), c->core, kSourceIci);
    st32(core_word(c->core, kWordEnabled), 1);
    sched_leave();
    ppc_interrupt(c, 0x2220);
}

static void interrupt_and_longjmp(PPCContext *c) {
    interrupt(c, 0x200C);
    abort();
}

static void load_interrupted(PPCContext *c) {
    sched_enter();
    load(c, kThread);
}

static void setjmp_in_callback(PPCContext *c) {
    setjmp_call(c, load_interrupted, do_nothing);
    abort();
}

static void interrupt_and_return(PPCContext *c) {
    interrupt(c, 0x2018);
    check(jump_count(c) == 1, c, "a load of the interrupted context keeps the wrong setjmps");
}

static void edit_interrupted(PPCContext *c) {
    store_bef64(MEM(kThread + kPs1 + 8 * 20), c->p1[20] + 1);
    load_interrupted(c);
}

// Recompiled code would not see the new second half of f20. The log says so, the first time.
static void interrupt_and_edit(PPCContext *c) {
    static unsigned expected = 0; // This also runs on fibers.
    interrupt(c, 0x2018);
    const bool quiet = log_lines == expected;
    interrupt(c, 0x2020);
    interrupt(c, 0x2020);
    expected = 1;
    check(quiet && log_lines == 1, c, "an edit of interrupted registers is not logged once");
}

static void load_saved_context(PPCContext *c) {
    write_context(*c, kThread, self("load")->resume, kMsrUser);
    sched_enter();
    load(c, kThread);
}

static void setjmp_then_load(PPCContext *c) { setjmp_call(c, load_saved_context, do_nothing); }

// Leaves the core to another context, which loads the first one.
static void load_other_context(PPCContext *c) {
    constexpr uint32_t kSecondThread = 0x10002000;
    write_context(*c, kThread, self("load")->resume, kMsrUser);
    write_context(*c, kSecondThread, 0x201C, kMsrUser);
    sched_enter();
    load(c, kSecondThread);
}

static void load_first_context(PPCContext *c) {
    sched_enter();
    load(c, kThread);
}

static void setjmp_then_switch(PPCContext *c) { setjmp_call(c, load_other_context, do_nothing); }

static void after_load(PPCContext *c) {
    check(!jump_count(c), c, "a setjmp deeper than a resumed save point is still live");
}

static void save_then_longjmp(PPCContext *c) { save_point_call(c, kThread, longjmp_from_interrupt, do_nothing); }

static void after_longjmp_past_interrupt(PPCContext *c) {
    check(!self("longjmp")->point, c, "a save point survives a longjmp past its interrupt");
}

static void after_longjmp_past_save(PPCContext *c) {
    check(!self("longjmp")->point, c, "a save point survives a longjmp past its function");
}

static void after_longjmp_below_save(PPCContext *c) {
    check(self("longjmp")->point, c, "a longjmp drops a live save point above it");
}

static void longjmp_under_save_point(PPCContext *c) {
    Vehicle *v = self("longjmp");
    setjmp_call(c, do_nothing, do_nothing);
    setjmp_call(c, longjmp_from_interrupt, after_longjmp_below_save);
    check(v->point, c, "a function's return drops a live save point above it");
}

static void restart_stack(PPCContext *c) {
    Vehicle *v = self("restart");
    sched_enter();
    g_cores->core[c->core].scheduler = v;
    v->scheduler = true;
    sched_leave();
    c->r[3] = 0x2014;
    c->r[4] = 0x30000;
    host_SwitchStack(c);
    abort();
}

static void setjmp_then_restart(PPCContext *c) { setjmp_call(c, restart_stack, do_nothing); }

static void frames_restarted(PPCContext *c) {
    check(!self("restarted")->point, c, "a save point survives a restart");
    check(!jump_count(c), c, "a setjmp survives a restart");
    sched_enter();
    frames.finished = true;
    while (true) sched_wait(&frames.finished);
}

static void frames_entry(PPCContext *c) {
    Vehicle *v = self("frames");
    save_point_call(c, kThread, do_nothing, do_nothing);
    check(!v->point, c, "a save point survives the return of its function");
    setjmp_call(c, do_nothing, do_nothing);
    check(!jump_count(c), c, "a setjmp survives the return of its function");
    setjmp_call(c, interrupt_and_longjmp, after_longjmp_past_interrupt);
    setjmp_call(c, save_then_longjmp, after_longjmp_past_save);
    save_point_call(c, kThread, longjmp_under_save_point, do_nothing);
    setjmp_call(c, interrupt_and_return, do_nothing);
    setjmp_call(c, interrupt_and_edit, do_nothing);
    save_point_call(c, kThread, setjmp_then_load, after_load);
    save_point_call(c, kThread, setjmp_then_switch, after_load);
    save_point_call(c, kOtherContext, setjmp_then_restart, do_nothing);
    abort();
}

static bool test_popped_frames(bool fibers) {
    Process process;
    process.mem = (uint8_t *)mmap(nullptr, 1ull << 32, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(process.mem != MAP_FAILED);
    ProcessScope scope(&process);
    RecompBundle bundle{};
    process.bundle = &bundle;
    frames.finished = false;
    frames.failed = false;
    sched_enter();
    Cores &cores = *g_cores;
    cores.runs_coreinit = 1;
    if (fibers) start_carriers(cores);
    Vehicle *v = new_vehicle(cores);
    v->start = 0x2010;
    v->next = Vehicle::Next::Start;
    give(cores.core[0], 0, v);
    sched_leave();
    for (int i = 0; i < 10000 && !frames.finished; ++i) usleep(1000);
    assert(frames.finished);
    sched_enter();
    process.exiting = true;
    end_contexts(process);
    wake_threads_for_exit();
    while (!cores.vehicles.empty() || cores.carriers) sched_wait(&cores.vehicles);
    sched_leave();
    munmap(process.mem, 1ull << 32);
    return !frames.failed;
}

// Two contexts that switch to each other 20,000 times, moving to another carrier every fourth time.
static void start_stress(Cores &cores) {
    cores.signal_event = 0x2004;
    start_carriers(cores);
    assert(cores.carriers == 3);
    for (unsigned i = 0; i < 2; ++i) {
        Vehicle *v = stress->pair[i] = new_vehicle(cores);
        v->start = 0x2000;
        v->next = Vehicle::Next::Start;
        v->ctx.fpscr = i ? 2 : 3;
    }
    give(cores.core[0], 0, stress->pair[0]);
}

static void stress_carriers(Process &process) {
    process.mem = (uint8_t *)mmap(nullptr, 1ull << 32, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(process.mem != MAP_FAILED);
    ProcessScope scope(&process);
    RecompBundle bundle{};
    process.bundle = &bundle;
    sched_enter();
    Cores &cores = *g_cores;
    start_stress(cores);
    sched_leave();
    for (int i = 0; i < 10000 && !stress->finished; ++i) usleep(1000);
    assert(stress->finished && stress->turns == 20000);
    sched_enter();
    process.exiting = true;
    end_contexts(process);
    wake_threads_for_exit();
    while (cores.carriers) sched_wait(&cores.vehicles);
    assert(cores.vehicles.empty());
    sched_leave();
    munmap(process.mem, 1ull << 32);
}

// The stack of this host thread, and neither the signal handler's nor a fiber's.
static bool on_carrier_stack() {
    stack_t handler;
    pthread_attr_t attr;
    void *stack;
    size_t size;
    bool known = !sigaltstack(nullptr, &handler) && !pthread_getattr_np(pthread_self(), &attr);
    assert(known);
    pthread_attr_getstack(&attr, &stack, &size);
    pthread_attr_destroy(&attr);
    return !(handler.ss_flags & SS_ONSTACK) && uintptr_t(&attr) - uintptr_t(stack) < size;
}

// A fault in guest code returns from the signal handler to the carrier the context has moved to, and ends only
// its process.
static void test_fault_after_switches() {
    static unsigned reports;
    bool made = mkdtemp(crash_directory);
    assert(made);
    crash_init();
    kernel::crash_process = [](const char *message, const char *path) {
        assert(on_carrier_stack());
        assert(sched_holds_lock() && strstr(message, "guest address 00000000"));
        unlink(path);
        ++reports;
        Process &process = current_process();
        process.exiting = true;
        end_contexts(process);
        wake_threads_for_exit();
    };
    Process process;
    // Where programs have it. Elsewhere it can be next to a stack, and the fault then counts as a stack overflow.
    process.mem = (uint8_t *)mmap((void *)PPC_DEFAULT_MEM_BASE, 1ull << 32, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
    assert(process.mem != MAP_FAILED && !mprotect(process.mem, 4096, PROT_NONE));
    process.recoverable = true;
    process.bundle = fault_test_bundle();
    ProcessScope scope(&process);
    sched_enter();
    Cores &cores = *g_cores;
    start_stress(cores);
    while (cores.carriers) sched_wait(&cores.vehicles);
    assert(reports == 1 && stress->turns == 20000 && cores.vehicles.empty());
    sched_leave();
    munmap(process.mem, 1ull << 32);
    kernel::crash_process = nullptr;
    rmdir(crash_directory);
}
#endif

// Loading a context that still runs on another core ends the process before its registers change.
static bool test_load_of_running_context(uint32_t context) {
    pid_t child = fork();
    if (!child) {
        static Vehicle *running;
        sched_enter();
        Cores &cores = *g_cores;
        Vehicle *v = new_vehicle(cores);
        tls_vehicle = v;
        v->core = 0;
        running = new_vehicle(cores);
        running->core = 1;
        running->ctx.r[3] = 0x1234;
        set_saved(cores, running, context);
        on_fatal = [] { _exit(running->ctx.r[3] == 0x1234 ? 0 : 1); };
        load(&v->ctx, context);
    }
    int status = 0;
    if (waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0) return true;
    fputs("a load changes the registers of a context another core runs\n", stderr);
    return false;
}

// A program run alone ends the host program with its own status. That is no fault, so there is no crash report.
static bool test_exit_alone() {
    pid_t child = fork();
    if (!child) {
        sched_enter();
        Vehicle *v = new_vehicle(*g_cores);
        tls_vehicle = v;
        v->core = 0;
        g_cores->runs_coreinit = 1;
        sched_leave();
        on_fatal = [] { _exit(1); };
        on_quit = [](int status) { _exit(status == 7 ? 0 : 2); };
        v->ctx.r[0] = 0x1900;
        v->ctx.r[3] = 7;
        context_syscall(&v->ctx, 0x100);
        _exit(3);
    }
    int status = 0;
    if (waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0) return true;
    fputs("the exit of a program run alone is a fault\n", stderr);
    return false;
}

static void test_host_atomics(Process &process) {
    static uint64_t versions[PPC_RESERVE_SLOTS];
    RecompBundle bundle{.reserve_versions = versions};
    process.bundle = &bundle;
    constexpr uint32_t word = 0x1000;
    PPCContext reader{}, writer{};
    writer.core = 1;
    st32(word, 0);
    assert(lwarx_(&reader, word) == 0);
    writer.r[3] = word;
    writer.r[4] = 1;
    impl_OSSwapAtomic(&writer);
    assert(writer.r[3] == 0);
    writer.r[3] = word;
    writer.r[4] = 0;
    impl_OSSwapAtomic(&writer);
    assert(writer.r[3] == 1);
    assert(!stwcx_(&reader, word, 2) && ld32(word) == 0);

    // Another word on the same line also cancels the reservation.
    assert(lwarx_(&reader, word) == 0);
    writer.r[3] = word + 4;
    writer.r[4] = 1;
    impl_OSAddAtomic(&writer);
    assert(writer.r[3] == 0 && ld32(word + 4) == 1);
    assert(!stwcx_(&reader, word, 2));

    // A failed compare makes no store. A successful one counts even if it stores the same value.
    assert(lwarx_(&reader, word) == 0);
    writer.r[3] = word;
    writer.r[4] = 1;
    writer.r[5] = 3;
    writer.r[6] = word + 32;
    impl_OSCompareAndSwapAtomicEx(&writer);
    assert(!writer.r[3] && ld32(word + 32) == 0 && stwcx_(&reader, word, 2));
    assert(lwarx_(&reader, word) == 2);
    writer.r[3] = word;
    writer.r[4] = writer.r[5] = 2;
    impl_OSCompareAndSwapAtomic(&writer);
    assert(writer.r[3] && !stwcx_(&reader, word, 3) && ld32(word) == 2);

    // Stop the writer before and after it changes the value.
    assert(lwarx_(&reader, word) == 2);
    atomic_write(word, [&] {
        assert(!stwcx_(&reader, word, 3));
        assert(lwarx_(&reader, word) == 2 && !stwcx_(&reader, word, 3));
        st32(word, 4);
        assert(lwarx_(&reader, word) == 4 && !stwcx_(&reader, word, 3));
        assert(lwarx_(&reader, word) == 4);
        return true;
    });
    assert(!stwcx_(&reader, word, 3));

    // One that gives up leaves the word and earlier reservations alone.
    assert(lwarx_(&reader, word) == 4);
    atomic_write(word, [] { return false; });
    assert(stwcx_(&reader, word, 4));

    // A writer waits for a conditional store that has checked its version.
    uint64_t *slot = reserve_slot_(word);
    __atomic_fetch_or(slot, PPC_RESERVE_CLAIM, __ATOMIC_RELAXED);
    std::atomic<bool> wrote = false;
    std::thread late([&] {
        ProcessScope scope(&process);
        atomic_write(word, [&] { return !(__atomic_load_n(slot, __ATOMIC_RELAXED) & PPC_RESERVE_CLAIM); });
        wrote = true;
    });
    while (!wrote && !(__atomic_load_n(slot, __ATOMIC_RELAXED) & PPC_RESERVE_WRITER)) ppc_spin_wait();
    assert(!wrote);
    const uint64_t before = __atomic_fetch_sub(slot, PPC_RESERVE_CLAIM, __ATOMIC_RELEASE);
    late.join();
    assert(*slot == before - PPC_RESERVE_CLAIM - PPC_RESERVE_WRITER + PPC_RESERVE_STORED);
    assert(lwarx_(&reader, word) == 4 && lwarx_(&writer, word) == 4);
    assert(stwcx_(&reader, word, 5) && !stwcx_(&writer, word, 6) && ld32(word) == 5);
    process.bundle = nullptr;
}

int main() {
    Process process;
    process.mem = (uint8_t *)mmap(nullptr, 1ull << 32, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    ProcessScope scope(&process);
    test_host_atomics(process);
    // Sanitizer runtimes start a helper thread on the first pthread_create, which would count as a leak.
    std::thread([] {}).join();
    int before = task_count();
    if (!test_load_of_running_context(kThread) || !test_exit_alone()) return 1;
    test_event_interrupt(process);
    test_rendezvous_order(process);
    test_wait_rendezvous(process);
    test_tls_modules(process);
    bool reused = test_exiting_thread_vehicle(process);
    bool freed = test_free_timer_drops_pending(process);
    bool ended = test_exited_process_vehicles(process, before);
    if (!reused || !freed || !ended) return 1;
#ifdef PPC_FIBERS
    setenv("RECOMP_FIBERS", "0", 1);
    assert(!fibers_enabled());
    {
        Process opt_out;
        ProcessScope opt_scope(&opt_out);
        sched_enter();
        start_carriers(g_cores.of(opt_out));
        assert(g_cores.of(opt_out).carriers == 0);
        sched_leave();
    }
    unsetenv("RECOMP_FIBERS");
    bool popped = test_popped_frames(false);
    bool default_on = fibers_enabled();
    if (default_on) popped = test_popped_frames(true) && popped;
    if (!popped) return 1;
    setenv("RECOMP_FIBERS", "1", 1);
    assert(fibers_enabled() == default_on);
    unsetenv("RECOMP_FIBERS");
    if (default_on) {
        Process first, second;
        guest_set_paused(true);
        std::thread a(stress_carriers, std::ref(first)), b(stress_carriers, std::ref(second));
        for (;;) {
            sched_enter();
            bool ready = g_cores.of(first).carriers == 3 && g_cores.of(second).carriers == 3;
            sched_leave();
            if (ready) break;
            usleep(1000);
        }
        assert(!stress.of(first).turns && !stress.of(second).turns);
        guest_set_paused(false);
        a.join();
        b.join();
        test_fault_after_switches();
    }
#endif
    puts("contexts_test: ok");
}
