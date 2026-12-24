// Host test of the vehicles that run a process on the recompiled coreinit: an exiting thread's last
// OSSaveContext leaves its vehicle free for another context, and the vehicles of an exited process
// end their host threads.
#include "runtime.h"
#include <cassert>
#include <dirent.h>
#ifdef PPC_FIBERS
#include <execinfo.h>
#endif
#include <sys/mman.h>
#include <sys/wait.h>

inline HleFunction::HleFunction(const char *, ppc_func_t *) {}
#include "../runtime/threads.cpp"
#include "../runtime/contexts.cpp"

namespace {
std::vector<std::pair<void *(*)(), void (*)(void *)>> &local_types() {
    static std::vector<std::pair<void *(*)(), void (*)(void *)>> types;
    return types;
}
} // namespace
size_t process_local_register(void *(*create)(), void (*destroy)(void *)) {
    local_types().push_back({create, destroy});
    return local_types().size() - 1;
}
Process::Process(bool) {
    for (size_t i = 0; i < local_types().size(); i++) locals[i] = local_types()[i].first();
}
Process::~Process() {
    for (size_t i = 0; i < local_types().size(); i++) local_types()[i].second(locals[i]);
}
__thread Process *tls_process;
__thread uint8_t *ppc_mem;
void ppc_no_process(const char *) { abort(); }
static void (*on_fatal)();
void fatal(const char *, ...) {
    if (on_fatal) on_fatal();
    abort();
}
void crash_thread_init() {}
namespace display {
void quit(int) {}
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
    if (!strcmp(name, "OSAllocFromSystem")) return kAllocate;
    if (!strcmp(name, "DefaultHeaps")) return kHeaps;
    if (!strcmp(name, "CoreInitDefaultHeap") || !strcmp(name, "StaticInit")) return kNoOp;
    abort();
}
uint32_t bundle_link_or_zero(const char *name) { return links_modules && !strcmp(name, "ModuleList") ? kModuleList : 0; }
uint32_t program_export(const char *) { return kPreinit; }
void modules_start_static(PPCContext *) {}
void kernel::register_drivers(PPCContext *) {}
uint32_t loaded_library_function(const char *, const char *) { abort(); }
uint32_t Arena::alloc(uint32_t, int32_t) { abort(); }
bool kernel::log_enabled() { return false; }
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
        try { timer_main(nullptr); }
        catch (StopTimer) { sched_leave(); }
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

// The module records are as coreinit's __tls_get_addr reads them: found by number through the list,
// with the block's flags, alignment shift, address and size.
void test_tls_modules(Process &process) {
    constexpr uint32_t kTls = 0x04000003;
    const RecompModule modules[] = {{"plain", 0, ""}, {"program", 0, ""}, {"empty", 0, ""}, {"library", 0, ""}};
    // One module's block can span two sections.
    const RecompSection sections[] = {
        {".data", 0, 0x11000000, 0x40, 3, -1, 0x40},   {".tdata", 1, 0x11001008, 0x18, kTls, -1, 0x18},
        {".tbss", 1, 0x11001020, 0x30, kTls, -1, 0},   {".tdata", 2, 0x11002000, 0, kTls, -1, 0},
        {".tdata", 3, 0x12000000, 0x10, kTls, -1, 0x10},
    };
    RecompBundle bundle{};
    bundle.modules = modules;
    bundle.sections = sections;
    process.bundle = &bundle;
    PPCContext c{};

    // A program recompiled without the links still starts.
    bundle.module_count = std::size(modules);
    bundle.section_count = std::size(sections);
    publish_tls_modules(&c);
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
    const struct { uint32_t shift, start, size; } expected[] = {{3, 0x11001008, 0x48}, {12, 0x12000000, 0x10}};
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
    if (after != before || left)
        fprintf(stderr, "exited process: %zu vehicles, host threads %d then %d, vehicles left %zu\n", vehicles, before,
                after, left);
    return after == before && !left;
}

} // namespace

#ifdef PPC_FIBERS
extern "C" void ppc_guest_longjmp(PPCContext *);
extern "C" int ppc_guest_invoke(PPCContext *, ppc_func_t *, uint32_t);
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

extern "C" void fiber_test_call(PPCContext *);
extern "C" void fiber_test_callback(PPCContext *c) {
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
    sched_enter();
    stress->finished = true;
    while (true) sched_wait(&stress->finished);
}

extern "C" size_t bundle_jump_count(PPCContext *);
extern "C" void bundle_save_point_call(PPCContext *, uint32_t, ppc_func_t *, ppc_func_t *);
extern "C" void bundle_setjmp_call(PPCContext *, ppc_func_t *, ppc_func_t *);
extern "C" void ppc_forget_jumps(PPCContext *, uintptr_t);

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
    bundle_setjmp_call(c, load_interrupted, do_nothing);
    abort();
}

static void interrupt_and_return(PPCContext *c) {
    interrupt(c, 0x2018);
    check(bundle_jump_count(c) == 1, c, "a load of the interrupted context keeps the wrong setjmps");
}

static void load_saved_context(PPCContext *c) {
    write_context(*c, kThread, self("load")->resume, kMsrUser);
    sched_enter();
    load(c, kThread);
}

static void setjmp_then_load(PPCContext *c) { bundle_setjmp_call(c, load_saved_context, do_nothing); }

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

static void setjmp_then_switch(PPCContext *c) { bundle_setjmp_call(c, load_other_context, do_nothing); }

static void after_load(PPCContext *c) {
    check(!bundle_jump_count(c), c, "a setjmp deeper than a resumed save point is still live");
}

static void save_then_longjmp(PPCContext *c) {
    bundle_save_point_call(c, kThread, longjmp_from_interrupt, do_nothing);
}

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
    bundle_setjmp_call(c, do_nothing, do_nothing);
    bundle_setjmp_call(c, longjmp_from_interrupt, after_longjmp_below_save);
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

static void setjmp_then_restart(PPCContext *c) { bundle_setjmp_call(c, restart_stack, do_nothing); }

static void frames_restarted(PPCContext *c) {
    check(!self("restarted")->point, c, "a save point survives a restart");
    check(!bundle_jump_count(c), c, "a setjmp survives a restart");
    sched_enter();
    frames.finished = true;
    while (true) sched_wait(&frames.finished);
}

static void frames_entry(PPCContext *c) {
    Vehicle *v = self("frames");
    bundle_save_point_call(c, kThread, do_nothing, do_nothing);
    check(!v->point, c, "a save point survives the return of its function");
    bundle_setjmp_call(c, do_nothing, do_nothing);
    check(!bundle_jump_count(c), c, "a setjmp survives the return of its function");
    bundle_setjmp_call(c, interrupt_and_longjmp, after_longjmp_past_interrupt);
    bundle_setjmp_call(c, save_then_longjmp, after_longjmp_past_save);
    bundle_save_point_call(c, kThread, longjmp_under_save_point, do_nothing);
    bundle_setjmp_call(c, interrupt_and_return, do_nothing);
    bundle_save_point_call(c, kThread, setjmp_then_load, after_load);
    bundle_save_point_call(c, kThread, setjmp_then_switch, after_load);
    bundle_save_point_call(c, kOtherContext, setjmp_then_restart, do_nothing);
    abort();
}

static bool test_popped_frames(bool fibers) {
    Process process;
    process.mem = (uint8_t *)mmap(nullptr, 1ull << 32, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(process.mem != MAP_FAILED);
    ProcessScope scope(&process);
    RecompBundle bundle{};
    bundle.forget_jumps = ppc_forget_jumps;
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

static void stress_carriers(Process &process) {
    process.mem = (uint8_t *)mmap(nullptr, 1ull << 32, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    assert(process.mem != MAP_FAILED);
    ProcessScope scope(&process);
    RecompBundle bundle{};
    bundle.forget_jumps = ppc_forget_jumps;
    process.bundle = &bundle;
    sched_enter();
    Cores &cores = *g_cores;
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

int main() {
    Process process;
    process.mem = (uint8_t *)mmap(nullptr, 1ull << 32, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
                                  -1, 0);
    ProcessScope scope(&process);
    // Sanitizer runtimes start a helper thread on the first pthread_create, which would count as a leak.
    std::thread([] {}).join();
    int before = task_count();
    if (!test_load_of_running_context(kThread)) return 1;
    test_event_interrupt(process);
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
    }
#endif
    puts("contexts_test: ok");
}
