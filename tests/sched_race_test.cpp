// Multi-core races between the three cores of a process on the recompiled coreinit (contexts.cpp,
// threads.cpp): interrupts and idle cores, IPC completions, event timeouts, context switches with
// pauses and exits, and rendezvous. Guest code is played by host functions that make the real system
// calls. Seeds are fixed; the invariants hold for every order the host runs the cores in.
// RECOMP_FIBERS=0 leaves out the fiber passes, as ThreadSanitizer needs.
#include "runtime.h"
#include <atomic>
#include <barrier>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <random>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <thread>

inline HleFunction::HleFunction(const char *, ppc_func_t *) {}
#include "../runtime/contexts.cpp"
#include "../runtime/ppc_support.cpp"
#include "../runtime/threads.cpp"
#include "process_stubs.h"

__thread Process *tls_process;
__thread uint8_t *ppc_mem;

namespace {
std::atomic<const char *> g_phase{"start"};
static_assert(std::atomic<const char *>::is_always_lock_free);
std::atomic<int> g_failures;
void failed(int line, const char *what) {
    if (g_failures++ < 20)
        fprintf(stderr, "sched_race_test.cpp:%d: %s: failed: %s\n", line, g_phase.load(std::memory_order_relaxed),
                what);
}
#define CHECK(condition)                                \
    do {                                                \
        if (!(condition)) failed(__LINE__, #condition); \
    } while (0)

// A lost wakeup or a deadlock ends here. The invariants that failed before it have been printed.
void watchdog(int) {
    const char *phase = g_phase.load(std::memory_order_relaxed);
    (void)!write(2, "sched_race_test: stuck in ", 26);
    (void)!write(2, phase, strlen(phase));
    (void)!write(2, "\n", 1);
    _exit(1);
}

std::vector<Process *> g_live;  // under the runtime lock
constexpr uint64_t kNow = 1000; // guest time stands still, so a timer set for it is due
} // namespace

void log_line(const char *, ...) {}
void fatal(const char *format, ...) {
    va_list args;
    va_start(args, format);
    fprintf(stderr, "sched_race_test: %s: fatal: ", g_phase.load(std::memory_order_relaxed));
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    abort();
}
void crash_thread_init() {}
namespace display {
void quit(int) {}
} // namespace display
const std::vector<Process *> &processes() { return g_live; }
uint64_t os_ticks() { return kNow; }
uint64_t title_id() { return 0x0005000012345678ull; }
uint32_t read_register(uint32_t, uint32_t) { abort(); }
void write_register(uint32_t, uint32_t, uint32_t) { abort(); }
bool kernel::log_enabled() { return false; }
void kernel::log(const char *, ...) { abort(); }
bool kernel::exit_process() { abort(); }
void kernel::register_drivers(PPCContext *) {}
void modules_start_static(PPCContext *) {}
uint32_t program_export(const char *) { return 0; }

namespace {

// Guest functions.
constexpr uint32_t kIciFn = 0x1000, kIpcFn = 0x1004, kTimerFn = 0x1008, kSignalFn = 0x100C, kInitEventFn = 0x1010;
constexpr uint32_t kWaitEventFn = 0x1014, kInterruptCoreFn = 0x1018, kIdleCoreFn = 0x101C, kWaiterFn = 0x1020;
constexpr uint32_t kIpcBoundsFn = 0x1024, kIpcCoreFn = 0x1028, kWorkerFn = 0x102C, kSchedulerFn = 0x1030;
constexpr uint32_t kPreemptFn = 0x1034, kNoOpFn = 0x1038, kAnswersFn = 0x103C, kEventSignalFn = 0x1040;
constexpr uint32_t kTimeoutWaiterFn = 0x1044, kParkFn = 0x1048, kFaultFn = 0x104C, kNestedFn = 0x1050;

// Guest memory. Each context and thread has 0x1000 bytes, more than an OSContext and an OSThread.
constexpr uint32_t kZeroWords = 0x10000000, kHandlers = 0x10000100, kBatches = 0x10001000;
constexpr uint32_t kCallbackContexts = 0x10010000, kIdleContexts = 0x10020000, kStacks = 0x10100000;
constexpr uint32_t kRendezvousThreads = 0x10200000, kRendezvous = 0x10210000, kThreadContexts = 0x11000000;
constexpr uint32_t kThreadStacks = 0x12000000, kMessages = 0x20000000;

uint32_t thread_context(uint32_t n) { return kThreadContexts + n * 0x1000; }
uint32_t callback_context(uint32_t core, uint32_t kind) { return kCallbackContexts + (core * 3 + kind) * 0x1000; }
uint32_t callback_stack(uint32_t core, uint32_t kind) { return kStacks + (core * 4 + kind) * 0x1000 + 0xF00; }
uint32_t core_stack(uint32_t core) { return callback_stack(core, 3); }
uint32_t batch_of(uint32_t core) { return kBatches + core * 0x100; }
uint32_t message_at(uint32_t id) { return kMessages + id * 0x40; }
bool interrupts_enabled(uint32_t core) { return ld32(core_word(core, kWordEnabled)) & 1; }
// Other cores set this word, so it is read as coreinit reads it: with one access.
bool pending_word(uint32_t core) {
    return __atomic_load_n((uint32_t *)MEM(core_word(core, kWordPending)), __ATOMIC_ACQUIRE);
}

void system_call(PPCContext *c, uint32_t number, uint32_t a0 = 0, uint32_t a1 = 0, uint32_t a2 = 0, uint32_t a3 = 0,
                 uint32_t a4 = 0) {
    c->r[0] = number;
    c->r[3] = a0;
    c->r[4] = a1;
    c->r[5] = a2;
    c->r[6] = a3;
    c->r[7] = a4;
    CHECK(kernel::context_syscall(c, 0x100));
}

// The end of every interrupt callback here: loads the interrupted context.
[[noreturn]] void load_context(PPCContext *c, uint32_t context) {
    system_call(c, 8, context, 1);
    abort();
}

// What coreinit does to enable interrupts (0x02016F5C).
void enable_interrupts(PPCContext *c) {
    if (pending_word(c->core)) system_call(c, 0x4A00);
    else st32(core_word(c->core, kWordEnabled), 1);
}

// A loop back-edge as generated code has it.
void back_edge(PPCContext *c) {
    if (ppc_attention(c)) ppc_interrupt(c, 0x200);
}

// --- A process ------------------------------------------------------------------------------------

// The kernel's count of this process's threads. A listing of /proc/self/task can miss some while others exit.
int thread_count() {
    int count = 0;
    char line[64];
    FILE *status = fopen("/proc/self/status", "r");
    while (fgets(line, sizeof line, status))
        if (sscanf(line, "Threads: %d", &count) == 1) break;
    fclose(status);
    return count;
}
int g_threads; // host threads that outlive every process: this one, the timer and a sanitizer's

struct Machine {
    Process process;
    RecompBundle bundle{};

    explicit Machine(bool recoverable = false) {
        process.recoverable = recoverable;
        process.mem = (uint8_t *)mmap(nullptr, 1ull << 32, PROT_READ | PROT_WRITE,
                                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        CHECK(process.mem != MAP_FAILED);
        process.bundle = &bundle;
        process.system_arena.base = 0x40000000;
        ProcessScope::enter(&process);
        sched_enter();
        g_live.push_back(&process);
        Cores &cores = *g_cores;
        cores.runs_coreinit = 1;
        cores.signal_event = kSignalFn;
#ifdef PPC_FIBERS
        start_carriers(cores);
#endif
        sched_leave();
    }
    Cores &cores() { return g_cores.of(process); }
    // Needs the runtime lock.
    Vehicle *start(uint32_t number, uint32_t entry) {
        Vehicle *v = new_vehicle(cores());
        v->start = entry;
        v->next = Vehicle::Next::Start;
        v->ctx.r[1] = core_stack(number);
        give(cores().core[number], number, v);
        return v;
    }
    // As a process's exit ends it, wherever its contexts are.
    ~Machine() {
        sched_enter();
        process.exiting = true;
        end_contexts(process);
        wake_threads_for_exit();
        CHECK(wait_contexts_stopped(process));
        CHECK(cores().vehicles.empty() && cores().free_vehicles.empty() && cores().saved_map.empty());
        for (Core &core : cores().core) CHECK(!core.running && !core.scheduler);
#ifdef PPC_FIBERS
        CHECK(!cores().carriers);
#endif
        std::erase(g_live, &process);
        sched_leave();
        // A host thread is counted until a moment after its function returned.
        const uint64_t until = clock_ns(CLOCK_MONOTONIC) + 2'000'000'000;
        while (thread_count() > g_threads && clock_ns(CLOCK_MONOTONIC) < until) sched_yield();
        CHECK(thread_count() <= g_threads);
        ProcessScope::enter(nullptr);
        munmap(process.mem, 1ull << 32);
    }
};

// Parks the calling context for good: the process's exit ends it.
[[noreturn]] void park_until_exit() {
    static const int key = 0;
    sched_enter();
    for (;;) sched_wait(&key);
}

template<typename Predicate>
void spin_until(Predicate done) {
    while (!done()) sched_yield();
}

template<typename Predicate>
bool locked(Predicate test) {
    sched_enter();
    const bool result = test();
    sched_leave();
    return result;
}

// --- Interrupts on three cores ---------------------------------------------------------------------

enum Source : uint32_t { kFromTimer = 1, kFromIci, kFromIpc, kFromEvent };
constexpr uint32_t kRounds = 40;

struct Interrupts {
    std::barrier<> barrier{3};
    // What each core has taken, written by its context only.
    std::vector<uint32_t> ipc[3], events[3], order[3];
    uint32_t timers[3] = {}, icis[3] = {}, timer_id[3] = {};
    std::atomic<uint32_t> finished{0}, idle_returns{0};
    size_t taken(uint32_t core) const { return order[core].size(); }
};
Interrupts *g_interrupts;

// While a source is pending, coreinit has to find the word set when it enables interrupts.
void check_pending_word(uint32_t core) {
    CHECK(locked([&] { return !g_cores->core[core].pending || pending_word(core); }));
}

void on_ici(PPCContext *c) {
    const uint32_t core = c->core, interrupted = c->r[4];
    CHECK(c->r[3] == kExceptionIci && interrupted == thread_context(core) && c->r[5] == callback_context(core, 0));
    CHECK(!interrupts_enabled(core));
    check_pending_word(core);
    g_interrupts->icis[core]++;
    g_interrupts->order[core].push_back(kFromIci);
    load_context(c, interrupted);
}

void on_ipc(PPCContext *c) {
    const uint32_t core = c->core, interrupted = c->r[3];
    CHECK(interrupted == thread_context(core) && c->r[4] == callback_context(core, 1));
    CHECK(!interrupts_enabled(core));
    check_pending_word(core);
    const uint32_t count = ld32(batch_of(core));
    CHECK(count && count <= kIpcSlots);
    for (uint32_t n = 0; n < kIpcSlots; n++) {
        const uint32_t message = ld32(batch_of(core) + 4 + 4 * n);
        if (n < count) g_interrupts->ipc[core].push_back(message);
        else CHECK(!message);
    }
    g_interrupts->order[core].push_back(kFromIpc);
    load_context(c, interrupted);
}

void on_timer(PPCContext *c) {
    const uint32_t core = c->core, interrupted = c->r[4];
    CHECK(c->r[3] == 0 && interrupted == thread_context(core) && c->r[6] == 100 + core);
    CHECK(!interrupts_enabled(core));
    check_pending_word(core);
    g_interrupts->timers[core]++;
    g_interrupts->order[core].push_back(kFromTimer);
    load_context(c, interrupted);
}

void on_signal(PPCContext *c) {
    CHECK(!sched_holds_lock() && !interrupts_enabled(c->core));
    check_pending_word(c->core);
    g_interrupts->events[c->core].push_back(c->r[3]);
    g_interrupts->order[c->core].push_back(kFromEvent);
}

// The core's ICI handler, IPC driver and timer, and a current context to interrupt.
void register_interrupts(PPCContext *c) {
    const uint32_t core = c->core, handler = kHandlers + core * 16;
    st32(handler, kIciFn);
    st32(handler + 4, callback_stack(core, 0));
    st32(handler + 8, callback_context(core, 0));
    system_call(c, 0x0800, kExceptionIci, handler);
    system_call(c, 0x1E00, kIpcSlots, batch_of(core), kIpcFn, callback_stack(core, 1), callback_context(core, 1));
    system_call(c, 0x0B00, kTimerFn, callback_stack(core, 2), callback_context(core, 2));
    g_interrupts->timer_id[core] = c->r[3];
    system_call(c, 8, thread_context(core));
    st32(core_word(core, kWordEnabled), 0);
}

// Arms the core's timer to fire at once. Needs the runtime lock.
void fire_timer(uint32_t core) {
    PPCContext c{};
    c.core = core;
    c.r[3] = g_interrupts->timer_id[core];
    c.r[5] = 0;
    c.r[6] = kNow;
    c.r[9] = 100 + core;
    kernel::timer_call(&c, 0x0D);
    CHECK(c.r[3] == 0);
}

// Needs the runtime lock.
void post_event(uint32_t core, uint32_t event) {
    g_cores->waiters.push_back({(const void *)uintptr_t(event), event, core, UINT64_MAX});
    kernel::signal_event((const void *)uintptr_t(event));
}

uint32_t interrupt_id(uint32_t round, uint32_t from, uint32_t to) { return (round << 8 | from << 4 | to) + 1; }

// Each round every core sends an ICI, an IPC answer and an event to the two others and arms its timer,
// with its interrupts disabled. Even rounds wait until all of it is pending at once; odd rounds take
// interrupts while the others still send.
void interrupt_core(PPCContext *c) {
    Interrupts &state = *g_interrupts;
    const uint32_t core = c->core;
    std::mt19937 rng(100 + core);
    register_interrupts(c);
    Core &kernel_core = g_cores->core[core];
    for (uint32_t round = 0; round < kRounds; round++) {
        const bool together = round % 2 == 0;
        state.barrier.arrive_and_wait();
        const size_t before_posts = state.taken(core);
        for (uint32_t other = 0; other < 3; other++) {
            if (other == core) continue;
            system_call(c, 0x1D00, 2, other);
            sched_enter();
            complete_ipc(other, message_at(interrupt_id(round, core, other)));
            post_event(other, interrupt_id(round, core, other));
            sched_leave();
        }
        sched_enter();
        fire_timer(core);
        sched_leave();
        const auto done = [&] {
            return state.ipc[core].size() == 2 * (round + 1) && state.events[core].size() == 2 * (round + 1) &&
                   state.timers[core] == round + 1 && !locked([&] { return kernel_core.pending != 0; });
        };
        if (together) {
            state.barrier.arrive_and_wait();
            spin_until([&] { return locked([&] { return kernel_core.pending & 1; }); });
            CHECK(locked([&] {
                return kernel_core.pending == (1u | kSourceIci | kSourceIpc | kSourceEvent) && pending_word(core);
            }));
            // Disabled: the back-edge takes nothing, and everything stays pending.
            back_edge(c);
            ppc_interrupt(c, 0x200);
            CHECK(state.taken(core) == before_posts && pending_word(core));
            enable_interrupts(c);
            while (!done()) back_edge(c);
            const std::vector<uint32_t> order(state.order[core].begin() + before_posts, state.order[core].end());
            CHECK((order == std::vector<uint32_t>{kFromTimer, kFromIci, kFromIpc, kFromEvent, kFromEvent}));
        } else {
            while (!done()) {
                switch (rng() % 4) {
                case 0: back_edge(c); break;
                case 1: enable_interrupts(c); break;
                case 2: {
                    st32(core_word(core, kWordEnabled), 0);
                    const size_t before = state.taken(core);
                    ppc_interrupt(c, 0x200);
                    CHECK(state.taken(core) == before);
                    enable_interrupts(c);
                    break;
                }
                case 3:
                    // Only with something pending, so the idle poll has a reason to return.
                    if (locked([&] { return kernel_core.pending != 0; })) {
                        st32(core_word(core, kWordEnabled), 1);
                        c->lr = 0x300;
                        host_IdlePoll(c);
                    } else {
                        sched_yield();
                    }
                    break;
                }
            }
        }
        // Nothing is left behind, also after an idle poll took an ICI and left the word set.
        enable_interrupts(c);
        CHECK(!pending_word(core) && interrupts_enabled(core));
        CHECK(locked(
            [&] { return !kernel_core.pending && kernel_core.ipc_done.empty() && kernel_core.signals.empty(); }));
        CHECK(c->r[1] == core_stack(core));
        st32(core_word(core, kWordEnabled), 0);
        state.barrier.arrive_and_wait();
    }
    state.finished++;
    park_until_exit();
}

void test_interrupts() {
    g_phase = "interrupts";
    Interrupts state;
    g_interrupts = &state;
    {
        Machine machine;
        sched_enter();
        for (uint32_t core = 0; core < 3; core++) machine.start(core, kInterruptCoreFn);
        sched_leave();
        spin_until([&] { return state.finished == 3; });
    }
    for (uint32_t core = 0; core < 3; core++) {
        std::vector<uint32_t> expected;
        for (uint32_t round = 0; round < kRounds; round++)
            for (uint32_t from = 0; from < 3; from++)
                if (from != core) expected.push_back(interrupt_id(round, from, core));
        std::vector<uint32_t> events = state.events[core], ipc = state.ipc[core];
        std::sort(events.begin(), events.end());
        std::sort(ipc.begin(), ipc.end());
        CHECK(events == expected);
        for (uint32_t &id : expected) id = message_at(id);
        CHECK(ipc == expected);
        CHECK(state.timers[core] == kRounds);
    }
}

// An idle core, with the idle loop's scheduler vehicle.
void idle_core(PPCContext *c) {
    register_interrupts(c);
    st32(core_word(c->core, kWordEnabled), 1);
    for (;;) {
        c->lr = 0x300;
        host_IdlePoll(c);
        g_interrupts->idle_returns++;
    }
}

// Each source wakes a core that waits in the idle poll. sched_notify removes the waiter from
// g_waiter_map synchronously under the runtime lock, so a missing notification fails deterministically
// without depending on wall-clock scheduling latency.
void test_idle_wakeups() {
    g_phase = "idle wakeups";
    constexpr uint32_t kWakes = 20;
    Interrupts state;
    g_interrupts = &state;
    Machine machine;
    sched_enter();
    Core &core = machine.cores().core[1];
    Core &from = machine.cores().core[0];
    Vehicle *sender = machine.start(0, kParkFn);
    Vehicle *idle = machine.start(1, kIdleCoreFn);
    idle->scheduler = true;
    core.scheduler = idle;
    sched_leave();
    for (uint32_t n = 0; n < kWakes * 4; n++) {
        const uint32_t source = n % 4;
        // With the lock held and the waiter listed, the target thread is asleep.
        for (;;) {
            sched_enter();
            if (g_waiter_map.contains(&core) && (source != 3 || g_waiter_map.contains(&g_timer_key))) break;
            sched_leave();
            sched_yield();
        }
        const uint32_t returns = state.idle_returns;
        if (source == 0) {
            sender->ctx.r[3] = 2;
            sender->ctx.r[4] = 1;
            send_ici(&sender->ctx);
            CHECK(!g_waiter_map.contains(&core));
            // With the runtime lock still held, the idle core cannot have resumed yet.
            CHECK(core.woken && ppc_attention(&sender->ctx));
            set_attention(sender, false);
            check_wakes(from, from.wake_time + 1'000);
            CHECK(core.woken && ppc_attention(&sender->ctx));
            // Once the sender has run well past a normal wake, it yields until the
            // idle loop takes the ICI, without waiting for guest code to run.
            check_wakes(from, from.wake_time + 1'000'000);
            CHECK(!core.woken && !from.waking);
            set_attention(sender, false);
        } else if (source == 1) {
            complete_ipc(1, message_at(n + 1));
            CHECK(!g_waiter_map.contains(&core));
        } else if (source == 2) {
            post_event(1, n + 1);
            CHECK(!g_waiter_map.contains(&core));
        } else {
            fire_timer(1);
            CHECK(!g_waiter_map.contains(&g_timer_key));
        }
        sched_leave();
        spin_until([&] { return state.idle_returns != returns; });
    }
    CHECK(state.ipc[1].size() == kWakes && state.events[1].size() == kWakes && state.timers[1] == kWakes);
    CHECK(!state.icis[1]); // an ICI wakes an idle core without a callback
}

// --- IPC completions --------------------------------------------------------------------------------

enum MessageState : int { kNotSubmitted, kInFlight, kWaiting, kDelivered, kDropped };
constexpr uint32_t kPerCore = 500;

struct Ipc {
    std::atomic<int> state[3 * kPerCore + 1] = {};
    // Requests a device kept, under the runtime lock.
    std::vector<std::pair<uint32_t, uint32_t>> kept;
    bool (*keeps)(uint32_t id);
    std::atomic<uint32_t> finished{0}, rejected{0}, unregistered{0};
    // Only the bounds test, with its one core, records these.
    bool record = false;
    std::vector<uint32_t> delivered, batches;
};
Ipc *g_ipc;

uint32_t message_id(uint32_t message) { return (message - kMessages) / 0x40; }

// The device behind system call 0x2000: keeps a request or answers it at once.
bool submit_to_device(uint32_t message, uint32_t core) {
    const uint32_t id = message_id(message);
    CHECK(g_ipc->state[id] == kNotSubmitted);
    if (g_ipc->keeps(id)) {
        g_ipc->state[id] = kInFlight;
        g_ipc->kept.push_back({core, message});
        return false;
    }
    g_ipc->state[id] = kWaiting;
    return true;
}

// A device answers a request it kept. Needs the runtime lock.
void answer_kept(size_t index) {
    const auto [core, message] = g_ipc->kept[index];
    g_ipc->kept[index] = g_ipc->kept.back();
    g_ipc->kept.pop_back();
    Core &kernel_core = g_cores->core[core];
    g_ipc->state[message_id(message)] = kernel_core.ipc_batch ? kWaiting : kDropped;
    complete_ipc(core, message);
}

void on_answers(PPCContext *c) {
    const uint32_t core = c->core;
    const uint32_t count = ld32(batch_of(core));
    CHECK(count && count <= kIpcSlots);
    for (uint32_t n = 0; n < kIpcSlots; n++) {
        const uint32_t message = ld32(batch_of(core) + 4 + 4 * n);
        if (n >= count) {
            CHECK(!message);
            continue;
        }
        CHECK(ld32(message + kMessageCpu) == core + 1);
        CHECK(g_ipc->state[message_id(message)].exchange(kDelivered) == kWaiting);
        if (g_ipc->record) g_ipc->delivered.push_back(message_id(message));
    }
    if (g_ipc->record) g_ipc->batches.push_back(count);
    load_context(c, c->r[3]);
}

void register_answers(PPCContext *c) {
    system_call(c, 0x1E00, kIpcSlots, batch_of(c->core), kAnswersFn, callback_stack(c->core, 1),
                callback_context(c->core, 1));
}

uint32_t submit(PPCContext *c, uint32_t id) {
    system_call(c, 0x2000, message_at(id));
    return c->r[3];
}

// Takes all answers that wait.
void take_answers(PPCContext *c) {
    enable_interrupts(c);
    while (pending_word(c->core)) back_edge(c);
    st32(core_word(c->core, kWordEnabled), 0);
}

// The limit of 48 answers, batches beyond it from answers that devices kept, and the driver's close.
void ipc_bounds(PPCContext *c) {
    Ipc &ipc = *g_ipc;
    register_answers(c);
    system_call(c, 8, thread_context(c->core));
    st32(core_word(c->core, kWordEnabled), 0);
    Core &core = g_cores->core[c->core];
    // Junk in the batch: the slots past the count must be cleared.
    for (uint32_t n = 0; n <= kIpcSlots; n++) st32(batch_of(c->core) + 4 * n, 0xDEADBEEF);

    for (uint32_t id = 1; id <= 48; id++) CHECK(submit(c, id) == 0);
    st32(message_at(49) + kMessageCpu, 0x1234);
    CHECK(submit(c, 49) == uint32_t(-8));
    CHECK(ipc.state[49] == kNotSubmitted && ld32(message_at(49) + kMessageCpu) == 0x1234);
    take_answers(c);
    CHECK(ipc.batches == std::vector<uint32_t>{48});
    for (uint32_t id = 49; id <= 53; id++) CHECK(submit(c, id) == 0);
    take_answers(c);
    CHECK((ipc.batches == std::vector<uint32_t>{48, 5}));

    // 70 kept requests (ids from 101) and 40 answered at once: 110 wait, in two full batches and the rest.
    for (uint32_t id = 101; id <= 170; id++) CHECK(submit(c, id) == 0);
    for (uint32_t id = 201; id <= 240; id++) CHECK(submit(c, id) == 0);
    sched_enter();
    while (!ipc.kept.empty()) answer_kept(0);
    CHECK(core.ipc_done.size() == 110);
    sched_leave();
    ipc.delivered.clear();
    ipc.batches.clear();
    take_answers(c);
    CHECK((ipc.batches == std::vector<uint32_t>{48, 48, 14}));
    CHECK(ipc.delivered.size() == 110);
    for (uint32_t n = 0; n < 40 && n < ipc.delivered.size(); n++) CHECK(ipc.delivered[n] == 201 + n);

    // The driver closes with answers waiting and one still kept: none arrives, nor after it opens again.
    CHECK(submit(c, 101 + 200) == 0);
    for (uint32_t id = 302; id <= 304; id++) CHECK(submit(c, id) == 0);
    ipc.batches.clear();
    CHECK(pending_word(c->core));
    system_call(c, 0x1F00);
    CHECK(!pending_word(c->core) && locked([&] { return !core.pending && core.ipc_done.empty(); }));
    enable_interrupts(c);
    back_edge(c);
    sched_enter();
    CHECK(ipc.kept.size() == 1);
    answer_kept(0);
    CHECK(ipc.state[301] == kDropped && !core.pending && core.ipc_done.empty());
    sched_leave();
    register_answers(c);
    take_answers(c);
    CHECK(ipc.batches.empty());
    ipc.finished++;
    park_until_exit();
}

void test_ipc_bounds() {
    g_phase = "ipc bounds";
    Ipc ipc;
    g_ipc = &ipc;
    ipc.keeps = [](uint32_t id) { return (id > 100 && id <= 170) || id == 301; };
    ipc.record = true;
    Machine machine;
    sched_enter();
    machine.start(1, kIpcBoundsFn);
    sched_leave();
    spin_until([&] { return ipc.finished == 1; });
}

// Three cores send bursts past the limit and close and reopen their drivers while two devices answer.
void ipc_core(PPCContext *c) {
    Ipc &ipc = *g_ipc;
    const uint32_t core = c->core, first = core * kPerCore + 1, end = first + kPerCore;
    std::mt19937 rng(200 + core);
    register_answers(c);
    system_call(c, 8, thread_context(core));
    Core &kernel_core = g_cores->core[core];
    for (uint32_t id = first; id < end;) {
        // Every few bursts are longer than the limit, with interrupts disabled.
        st32(core_word(core, kWordEnabled), 0);
        const uint32_t burst = rng() % 4 ? 1 + rng() % 16 : 80;
        for (uint32_t n = 0; n < burst && id < end; n++) {
            const uint32_t result = submit(c, id);
            if (result == uint32_t(-8)) {
                ipc.rejected++;
                break;
            }
            CHECK(result == 0);
            id++;
        }
        if (rng() % 8 == 0) {
            sched_enter();
            for (uint32_t message : kernel_core.ipc_done) ipc.state[message_id(message)] = kDropped;
            PPCContext close{};
            close.core = core;
            unregister_ipc(&close);
            ipc.unregistered++;
            CHECK(!(kernel_core.pending & kSourceIpc) && !pending_word(core));
            sched_leave();
            sched_yield();
            register_answers(c);
        }
        enable_interrupts(c);
        for (uint32_t n = rng() % 32; n; n--) back_edge(c);
    }
    const auto all_done = [&] {
        for (uint32_t id = first; id < end; id++)
            if (ipc.state[id] != kDelivered && ipc.state[id] != kDropped) return false;
        return true;
    };
    while (!all_done()) take_answers(c);
    CHECK(locked([&] { return !kernel_core.pending && kernel_core.ipc_done.empty(); }));
    ipc.finished++;
    park_until_exit();
}

void test_ipc_race() {
    g_phase = "ipc race";
    Ipc ipc;
    g_ipc = &ipc;
    // Two of three are answered at once, so a long burst reaches the limit whatever the devices do.
    ipc.keeps = [](uint32_t id) { return id % 3 == 0; };
    {
        Machine machine;
        sched_enter();
        for (uint32_t core = 0; core < 3; core++) machine.start(core, kIpcCoreFn);
        sched_leave();
        const auto device = [&](uint32_t seed) {
            ProcessScope scope(&machine.process);
            std::mt19937 rng(seed);
            while (ipc.finished < 3) {
                sched_enter();
                // Answers pile up and come in bursts.
                if (ipc.kept.size() > rng() % 64)
                    for (uint32_t n = 1 + rng() % 64; n && !ipc.kept.empty(); n--) answer_kept(rng() % ipc.kept.size());
                else if (!ipc.kept.empty() && rng() % 8 == 0) answer_kept(rng() % ipc.kept.size());
                sched_leave();
                sched_yield();
            }
        };
        std::thread first(device, 1), second(device, 2);
        first.join();
        second.join();
    }
    uint32_t delivered = 0;
    for (uint32_t id = 1; id <= 3 * kPerCore; id++) {
        CHECK(ipc.state[id] == kDelivered || ipc.state[id] == kDropped);
        delivered += ipc.state[id] == kDelivered;
    }
    // The races the test is for did happen.
    CHECK(delivered && ipc.rejected && ipc.unregistered);
}

// --- Events: a signal against a timeout -------------------------------------------------------------

constexpr uint32_t kWaits = 60;
constexpr uint64_t kTicksPerUs = kTicksPerSecond / 1000000;

struct Events {
    // By core: coreinit's event of its vehicle, what it has been signaled, and the current wait.
    std::atomic<uint32_t> event[3] = {}, waits[3] = {}, done[3] = {};
    std::atomic<uint32_t> signals[3] = {}, delivered[3] = {};
    std::atomic<uint32_t> signaled{0}, expired{0}, finished{0};
    const char keys[3] = {}, shared_key = 0;
};
Events *g_events;

uint32_t event_core(uint32_t event) {
    for (uint32_t core = 0; core < 3; core++)
        if (g_events->event[core] == event) return core;
    failed(__LINE__, "an event no vehicle has");
    return 0;
}

void init_event(PPCContext *c) { g_events->event[c->core] = c->r[3]; }

// OSWaitEvent of an auto-reset event. The interrupt that signals it comes to this context.
void wait_for_event(PPCContext *c) {
    const uint32_t core = event_core(c->r[3]);
    while (!g_events->signals[core].load()) {
        back_edge(c);
        sched_yield();
    }
    g_events->signals[core]--;
}

void signal_wait(PPCContext *c) {
    const uint32_t core = event_core(c->r[3]);
    g_events->delivered[core]++;
    g_events->signals[core]++;
}

// 0: signaled at once, 1: signaled near the timeout, 2: never signaled (private key so it must expire).
uint32_t wait_kind(uint32_t core, uint32_t n) { return (n + core) % 3; }
const void *wait_key(uint32_t core, uint32_t n) {
    if (wait_kind(core, n) == 2) return &g_events->keys[core];
    return n % 5 == 4 ? &g_events->shared_key : &g_events->keys[core];
}
bool has_waiter(uint32_t event) {
    return std::ranges::any_of(g_cores->waiters, [&](const auto &wait) { return wait.event == event; });
}

void waiter(PPCContext *c) {
    Events &events = *g_events;
    const uint32_t core = c->core;
    system_call(c, 8, thread_context(core));
    st32(core_word(core, kWordThread), thread_context(core));
    st32(core_word(core, kWordEnabled), 1);
    sched_enter();
    // The vehicle's first wait prepares its event and returns.
    kernel::wait_event(c, &events.keys[core], kTicksPerSecond);
    CHECK(events.event[core] && !has_waiter(events.event[core]));
    for (uint32_t n = 0; n < kWaits; n++) {
        const uint32_t kind = wait_kind(core, n), before = events.delivered[core];
        const uint64_t ticks = kind == 0 ? 5 * kTicksPerSecond : 200 * kTicksPerUs;
        events.waits[core] = n + 1; // registered before the lock drops
        kernel::wait_event(c, wait_key(core, n), ticks);
        // One delivery released the wait, and no second one is on its way.
        CHECK(events.delivered[core] == before + 1 && !events.signals[core]);
        CHECK(!has_waiter(events.event[core]) && g_cores->core[core].signals.empty() && !pending_word(core));
        events.done[core] = n + 1;
    }
    sched_leave();
    events.finished++;
    park_until_exit();
}

void signaler(Process &process, uint32_t core) {
    ProcessScope scope(&process);
    Events &events = *g_events;
    std::mt19937 rng(300 + core);
    for (uint32_t n = 0; n < kWaits; n++) {
        spin_until([&] { return events.waits[core] > n; });
        const uint32_t kind = wait_kind(core, n);
        if (kind == 2) {
            spin_until([&] { return events.done[core] > n; });
            events.expired++;
            continue;
        }
        if (kind == 1) {
            const uint64_t at = guest_clock::host_ticks() + (100 + rng() % 200) * kTicksPerUs;
            spin_until([&] { return guest_clock::host_ticks() >= at; });
        }
        sched_enter();
        if (events.waits[core] == n + 1) {
            // After the timeout won, the signal has no wait of this core to release.
            if (has_waiter(events.event[core])) events.signaled++;
            kernel::signal_event(wait_key(core, n));
        }
        sched_leave();
        // A signal that is lost leaves a wait of kind 0 to its five-second timeout.
        const uint64_t start = clock_ns(CLOCK_MONOTONIC);
        spin_until([&] { return events.done[core] > n; });
        CHECK(clock_ns(CLOCK_MONOTONIC) - start < 2'000'000'000);
    }
}

void test_events() {
    g_phase = "events";
    Events events;
    g_events = &events;
    Machine machine;
    sched_enter();
    Cores &cores = machine.cores();
    cores.init_event = kInitEventFn;
    cores.wait_event = kWaitEventFn;
    cores.signal_event = kEventSignalFn;
    for (uint32_t core = 0; core < 3; core++) machine.start(core, kWaiterFn);
    sched_leave();
    std::thread signalers[3];
    for (uint32_t core = 0; core < 3; core++) signalers[core] = std::thread(signaler, std::ref(machine.process), core);
    for (auto &thread : signalers) thread.join();
    spin_until([&] { return events.finished == 3; });
    CHECK(events.signaled && events.expired);
    CHECK(locked([&] { return cores.waiters.empty(); }));
    for (uint32_t core = 0; core < 3; core++) CHECK(events.delivered[core] == kWaits);
}

// The kernel's timer thread sleeps until a distant timeout. A nearer one has to wake it.
struct Timeouts {
    std::atomic<uint32_t> finished{0};
    const char keys[3] = {};
    uint64_t slowest = 0;
};
Timeouts *g_timeouts;

void timeout_waiter(PPCContext *c) {
    const uint32_t core = c->core;
    system_call(c, 8, thread_context(core));
    st32(core_word(core, kWordEnabled), 1);
    sched_enter();
    kernel::wait_event(c, &g_timeouts->keys[core], kTicksPerSecond);
    if (core == 0) {
        kernel::wait_event(c, &g_timeouts->keys[0], 10 * kTicksPerSecond);
    } else {
        const auto asleep = [] { return g_waiter_map.contains(&g_timer_key) && g_event_next_deadline != UINT64_MAX; };
        while (!asleep()) {
            sched_leave();
            sched_yield();
            sched_enter();
        }
        const uint64_t start = clock_ns(CLOCK_MONOTONIC);
        kernel::wait_event(c, &g_timeouts->keys[core], 200 * kTicksPerUs);
        g_timeouts->slowest = clock_ns(CLOCK_MONOTONIC) - start;
    }
    sched_leave();
    g_timeouts->finished++;
    park_until_exit();
}

void test_nearer_timeout() {
    g_phase = "nearer timeout";
    Events events; // for the fake coreinit's event functions
    g_events = &events;
    Timeouts timeouts;
    g_timeouts = &timeouts;
    Machine machine;
    sched_enter();
    Cores &cores = machine.cores();
    cores.init_event = kInitEventFn;
    cores.wait_event = kWaitEventFn;
    cores.signal_event = kEventSignalFn;
    machine.start(0, kTimeoutWaiterFn);
    machine.start(1, kTimeoutWaiterFn);
    sched_leave();
    spin_until([&] { return timeouts.finished == 1; });
    CHECK(timeouts.slowest < 2'000'000'000);
    sched_enter();
    kernel::signal_event(&timeouts.keys[0]);
    sched_leave();
    spin_until([&] { return timeouts.finished == 2; });
}

// --- Context switches, pauses and exits -------------------------------------------------------------

// Threads, their contexts (each reused by the next thread after its thread exited) and a life's yields.
constexpr uint32_t kSlots = 6, kQuota = 8, kResume = 0x400;

struct Switching {
    std::vector<uint32_t> ready; // under the runtime lock
    bool idle[3] = {};
    uint32_t lives = 0;
    std::atomic<uint32_t> live{0};
    // drain ends every thread; quiet keeps each one in a loop that never enters the runtime.
    std::atomic<bool> drain{false}, quiet{false};
    std::atomic<uint64_t> spins{0}, locked_steps{0}, switches{0}, migrations{0}, preemptions{0}, owner_flushes{0},
        saved_flushes{0};
    std::atomic<double> fpr[kSlots] = {};
};
Switching *g_switching;

uint32_t slot_of(uint32_t context) { return (context - kThreadContexts) / 0x1000; }
double context_fpr(uint32_t context) { return load_bef64(MEM(context + kFpr + 8 * 14)); }

// Asks idle cores to look again. Needs the runtime lock.
void wake_idle(uint32_t core) {
    for (uint32_t other = 0; other < 3; other++) {
        if (!g_switching->idle[other] || other == core) continue;
        PPCContext c{};
        c.core = core;
        c.r[3] = 2;
        c.r[4] = other;
        send_ici(&c);
    }
}

// A new thread in a slot's context, ready to run. Needs the runtime lock.
void spawn(uint32_t core, uint32_t slot) {
    Switching &state = *g_switching;
    const uint32_t context = thread_context(slot);
    memset(MEM(context), 0, 0x400);
    PPCContext c{};
    c.r[1] = kThreadStacks + slot * 0x1000 + 0xF00;
    c.r[3] = context;
    c.r[4] = state.lives++;
    write_context(c, context, kWorkerFn, kMsrUser | kMsrEnabled);
    state.ready.push_back(context);
    wake_idle(core);
}

// To the scheduler, with the thread that stays ready or the one that exited.
[[noreturn]] void switch_away(PPCContext *c, uint32_t previous, uint32_t exited = 0) {
    c->r[5] = previous;
    c->r[6] = exited;
    c->r[3] = kSchedulerFn;
    c->r[4] = core_stack(c->core);
    host_SwitchStack(c);
    abort();
}

// coreinit's pick-next on the core's scheduler stack, with interrupts disabled.
void scheduler(PPCContext *c) {
    Switching &state = *g_switching;
    const uint32_t core = c->core, previous = c->r[5], exited = c->r[6];
    uint32_t next = 0;
    system_call(c, 8, kIdleContexts + core * 0x1000);
    system_call(c, 9);
    if (const uint32_t owner = c->r[3]) {
        // The thread that left still has the FPU: its registers go to its context now, while it is parked.
        CHECK(owner == previous);
        system_call(c, 0x10);
        CHECK(context_fpr(previous) == state.fpr[slot_of(previous)]);
        state.saved_flushes++;
    }
    std::minstd_rand rng(uint32_t(state.switches) * 3 + core + 1);
    sched_enter();
    if (previous) {
        state.ready.push_back(previous);
        wake_idle(core);
    }
    if (exited) {
        if (state.drain) state.live--;
        else spawn(core, slot_of(exited));
    }
    while (state.ready.empty()) {
        state.idle[core] = true;
        sched_leave();
        st32(core_word(core, kWordThread), 0);
        st32(core_word(core, kWordEnabled), 1);
        c->lr = 0x300;
        host_IdlePoll(c);
        st32(core_word(core, kWordEnabled), 0);
        sched_enter();
        state.idle[core] = false;
    }
    const size_t pick = rng() % state.ready.size();
    next = state.ready[pick];
    state.ready.erase(state.ready.begin() + pick);
    // A source that is pending keeps its word set.
    CHECK(!g_cores->core[core].pending || pending_word(core));
    sched_leave();
    st32(core_word(core, kWordThread), next);
    load_context(c, next);
}

// The ICI callback reschedules: the interrupted thread goes back to the ready queue and may resume on
// another core, from the interrupt's save point.
void preempt(PPCContext *c) {
    const uint32_t interrupted = c->r[4];
    if (interrupted >= kThreadContexts && interrupted < thread_context(kSlots)) {
        g_switching->preemptions++;
        switch_away(c, interrupted);
    }
    load_context(c, interrupted);
}

// A guest thread: it keeps a value in a register and one in an FPR over whatever happens to it.
void worker(PPCContext *c) {
    Switching &state = *g_switching;
    const uint32_t context = c->r[3], life = c->r[4], slot = slot_of(context);
    std::minstd_rand rng(life + 1);
    uint32_t token = life, yields = 0;
    double value = life;
    uint32_t core = c->core;
    for (;;) {
        token = token * 31 + 7;
        value += 1.5;
        c->r[14] = token;
        c->f[14] = value;
        state.fpr[slot] = value;
        back_edge(c);
        CHECK(c->r[14] == token && c->f[14] == value);
        CHECK(ld32(core_word(c->core, kWordThread)) == context);
        if (core != c->core) state.migrations++;
        core = c->core;
        state.spins.fetch_add(1, std::memory_order_relaxed);
        if (state.quiet.load(std::memory_order_relaxed)) continue;
        const uint32_t action = rng() % 64;
        if (action == 0 || action == 1) {
            if (yields == kQuota || state.drain) break;
            yields++;
            if (action == 0) system_call(c, 0xA, context);
            st32(core_word(c->core, kWordEnabled), 0);
            c->r[3] = context;
            c->lr = kResume;
            jmp_buf point;
            if (!ppc_setjmp(c, point)) {
                ppc_save_point(c, &point, (uintptr_t)__builtin_frame_address(0));
                write_context(*c, context, kResume, kMsrUser | kMsrEnabled);
                // OSSaveContext leaves the FPRs to the lazy switch: a resume keeps the thread's own.
                store_bef64(MEM(context + kFpr + 8 * 14), -1.0);
                switch_away(c, context);
            }
            state.switches++;
            CHECK(c->r[14] == token && c->f[14] == value && c->lr == kResume && interrupts_enabled(c->core));
            CHECK(ld32(core_word(c->core, kWordThread)) == context);
        } else if (action == 2) {
            system_call(c, 0x1D00, 2, rng() % 3);
        } else if (action == 3) {
            store_bef64(MEM(context + kFpr + 8 * 14), -1.0);
            system_call(c, 0xA, context);
            system_call(c, 0x10);
            CHECK(context_fpr(context) == value);
            system_call(c, 9);
            CHECK(!c->r[3]);
            state.owner_flushes++;
        } else if (action == 4) {
            sched_enter();
            state.locked_steps++;
            sched_leave();
        }
        if (state.drain) break;
    }
    // The thread exits: coreinit saves its context a last time and never loads it again.
    st32(context + 0x320, 0x74487244);
    st8(context + 0x324, 8);
    st32(core_word(c->core, kWordEnabled), 0);
    system_call(c, 0xA, 0);
    c->r[3] = context;
    jmp_buf point;
    if (!ppc_setjmp(c, point)) {
        ppc_save_point(c, &point, (uintptr_t)__builtin_frame_address(0));
        switch_away(c, 0, context);
    }
    abort();
}

// Three cores with a scheduler each and more threads than cores.
struct Scheduled {
    Switching state;
    Machine machine;
    Scheduled() {
        g_switching = &state;
        sched_enter();
        for (uint32_t core = 0; core < 3; core++) {
            Core &kernel_core = machine.cores().core[core];
            kernel_core.ici = {kPreemptFn, callback_stack(core, 0), callback_context(core, 0)};
        }
        state.live = kSlots;
        for (uint32_t n = 0; n < kSlots; n++) spawn(0, n);
        for (uint32_t core = 0; core < 3; core++) {
            Vehicle *v = machine.start(core, kSchedulerFn);
            v->scheduler = true;
            machine.cores().core[core].scheduler = v;
        }
        sched_leave();
    }
};

void test_switching() {
    g_phase = "context switches and pauses";
    Scheduled run;
    Switching &state = run.state;
    for (uint32_t pause = 0; pause < 8; pause++) {
        const uint64_t spins = state.spins;
        spin_until([&] { return state.spins > spins + 200; });
        guest_set_paused(true);
        const uint64_t at_pause = state.spins, steps = state.locked_steps;
        usleep(500);
        // Each running context goes on to its next back-edge at most, however long it takes to get there.
        CHECK(state.spins - at_pause <= 3 && state.locked_steps == steps);
        guest_set_paused(false);
    }
    spin_until([&] { return state.switches >= 600; });
    // One busy carrier can reach the switch quota before another core gets a turn.
    // Keep the workers alive for the events we check, with a deadline for a missing event.
    const auto deadline = clock_ns(CLOCK_MONOTONIC) + 2'000'000'000;
    spin_until([&] {
        return (state.migrations && state.preemptions && state.owner_flushes && state.saved_flushes) ||
               clock_ns(CLOCK_MONOTONIC) >= deadline;
    });
    state.drain = true;
    spin_until([&] { return !state.live.load(); });
    // Threads that exit leave their vehicles to the next ones.
    CHECK(state.lives > 2 * kSlots);
    CHECK(locked([&] { return run.machine.cores().vehicles.size() <= 3 + kSlots + 3; }));
    CHECK(state.migrations);
    CHECK(state.preemptions);
    CHECK(state.owner_flushes);
    CHECK(state.saved_flushes);
}

// The process exits with its contexts anywhere: also while the guest is paused, and while they loop
// without entering the runtime.
void test_abrupt_exit() {
    g_phase = "abrupt exit";
    std::mt19937 rng(400);
    for (uint32_t n = 0; n < 6; n++) {
        const bool paused = n % 2;
        {
            Scheduled run;
            const uint64_t switches = rng() % 60;
            spin_until([&] { return run.state.switches >= switches; });
            if (paused) {
                guest_set_paused(true);
            } else if (n % 4 == 0) {
                run.state.quiet = true;
                const uint64_t spins = run.state.spins;
                spin_until([&] { return run.state.spins > spins + 1000; });
            }
        }
        if (paused) guest_set_paused(false);
    }
}

// The signal classifier has its own tests. Enter the scheduler here exactly as a
// verified fault does, with each core on its own guest stack.
std::barrier fault_barrier(3);
std::atomic<unsigned> reports;

void faulting_core(PPCContext *c) {
    CHECK(guest_fault::eligible());
    sched_enter();
    CHECK(!guest_fault::eligible());
    sched_leave();
    guest_call(c, kNestedFn);
    CHECK(guest_fault::eligible());
    fault_barrier.arrive_and_wait();
    auto *boundary = guest_fault::active.load();
    if (!boundary) fatal("unarmed guest core");
#ifdef PPC_FIBERS
    CHECK(bool(boundary->return_to_carrier) == bool(c->fiber));
#endif
    guest_fault::recover(*boundary);
}

void test_fault_exit() {
    g_phase = "simultaneous guest faults";
    guest_fault::prepare = [](guest_fault::Boundary &, const void *, const uint8_t *) {};
    guest_fault::write_report = [] {
        CHECK(sched_holds_lock());
        ++reports;
        return guest_fault::Report{"guest fault", "report.txt"};
    };
    kernel::crash_process = [](const char *message, const char *path) {
        CHECK(!strcmp(message, "guest fault") && !strcmp(path, "report.txt"));
        auto &process = current_process();
        process.exiting = true;
        end_contexts(process);
        wake_threads_for_exit();
    };
    for (unsigned n = 1; n <= 2; n++) {
        reports = 0;
        Machine machine(true);
        sched_enter();
        for (uint32_t i = 0; i < 3; ++i) machine.start(i, kFaultFn);
        CHECK(wait_contexts_stopped(machine.process));
        CHECK(machine.process.exiting && reports == 1);
        sched_leave();
    }
    kernel::crash_process = nullptr;
    guest_fault::prepare = nullptr;
    guest_fault::write_report = nullptr;
}

// --- Rendezvous -------------------------------------------------------------------------------------

constexpr uint32_t kWaves = 100;

struct Waves {
    std::atomic<uint32_t> arrived[kWaves] = {}, finished[kWaves] = {};
    // By core: the waves it has ended its work of, and when it got out of coreinit's function.
    std::atomic<uint32_t> ended[3] = {}, returned[kWaves] = {};
    uint64_t passed[3] = {};
    std::atomic<uint32_t> ordered{0}, stalled{0};
};
Waves *g_waves;

// coreinit's OSWaitRendezvous: marks the core's arrival and waits for the others in the mask.
void meet(PPCContext *c) {
    Waves &waves = *g_waves;
    const uint32_t mask = c->r[4], wave = c->r[5];
    st32(c->r[3] + 4 * c->core, 1);
    waves.arrived[wave]++;
    spin_until([&] { return waves.arrived[wave] == uint32_t(std::popcount(mask)); });
    waves.passed[c->core] = clock_ns(CLOCK_MONOTONIC);
}

void wave_core(Process &process, ppc_func_t *wait, uint32_t core) {
    ProcessScope scope(&process);
    Waves &waves = *g_waves;
    Cores &cores = *g_cores;
    const uint32_t thread = kRendezvousThreads + core * 0x1000;
    std::mt19937 rng(500 + core);
    const auto busy = [&](uint32_t us) {
        const uint64_t until = clock_ns(CLOCK_MONOTONIC) + us * 1000ull;
        spin_until([&] { return clock_ns(CLOCK_MONOTONIC) >= until; });
    };
    for (uint32_t wave = 0; wave < kWaves; wave++) {
        // The same draw on every core: who takes part, and whether this wave stalls past the limit.
        std::mt19937 shared(600 + wave);
        const uint32_t mask = wave % 7 == 6 ? 7 & ~(1u << (shared() % 3)) : 7;
        const bool stall = wave % 50 == 25;
        const bool takes_part = mask >> core & 1;
        if (takes_part) {
            st8(thread + 0x325, rng() % 3 == 0 ? 8 : 0); // detached
            if (rng() % 2) sched_yield();
            busy(rng() % 50);
            PPCContext c{};
            c.core = core;
            c.r[3] = kRendezvous + (wave % 8) * 16;
            st32(c.r[3] + 4 * core, 0);
            c.r[4] = mask;
            c.r[5] = wave;
            wait(&c);
            const uint64_t returned = clock_ns(CLOCK_MONOTONIC), took = returned - waves.passed[core];
            const bool detached = cores.rendezvous[core].detached;
            const uint64_t arrival = cores.rendezvous[core].arrival;
            for (uint32_t other = 0; other < 3; other++) {
                if (other == core || !(mask >> other & 1)) continue;
                const auto &first = cores.rendezvous[other];
                // Who goes first: a detached thread, and among equals the last to arrive.
                if (!(detached != first.detached ? first.detached.load() : first.arrival > arrival)) continue;
                if (stall) {
                    CHECK(took >= kRendezvousLimit);
                    waves.stalled++;
                } else if (took < kRendezvousLimit) {
                    // It got through its work before this core went on.
                    CHECK(waves.ended[other] > wave);
                    waves.ordered++;
                }
            }
            CHECK(took < 2'000'000'000);
        }
        if (stall) {
            // Blocked, without CPU time, until the others are back: only the limit releases those behind.
            waves.returned[wave]++;
            waves.returned[wave].notify_all();
            for (uint32_t n; (n = waves.returned[wave]) < uint32_t(std::popcount(mask));) waves.returned[wave].wait(n);
        } else {
            // The host pauses the thread before the little work that ends it.
            usleep(100 + rng() % 200);
        }
        waves.ended[core] = wave + 1;
        // A core that got through stays busy, so that the others see it get CPU time. Yielding in
        // spin_until gives a busy host's CPU away before that adds up.
        const uint64_t lead = clock_ns(CLOCK_THREAD_CPUTIME_ID) + kRendezvousLead;
        while (clock_ns(CLOCK_THREAD_CPUTIME_ID) < lead) {}
        waves.finished[wave]++;
        spin_until([&] { return waves.finished[wave] == 3; });
    }
}

void test_rendezvous_waves() {
    g_phase = "rendezvous waves";
    Waves waves;
    g_waves = &waves;
    Process process;
    process.mem = (uint8_t *)mmap(nullptr, 1ull << 32, PROT_READ | PROT_WRITE,
                                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    CHECK(process.mem != MAP_FAILED);
    ProcessScope scope(&process);
    for (uint32_t core = 0; core < 3; core++)
        st32(kernel::core_word(core, kernel::kWordThread), kRendezvousThreads + core * 0x1000);
    ppc_func_t *const wait = kernel::bind_rendezvous(meet);
    std::thread cores[3];
    for (uint32_t core = 0; core < 3; core++) cores[core] = std::thread(wave_core, std::ref(process), wait, core);
    for (auto &thread : cores) thread.join();
    // At least one non-stall wait must finish inside kRendezvousLimit so ordering is verified (under heavy host
    // load many waves can exceed the 20 ms limit), and the stalled waves must hit the limit.
    CHECK(waves.ordered > 0);
    CHECK(waves.stalled > 0);
    munmap(process.mem, 1ull << 32);
}

} // namespace

uint32_t bundle_link(const char *name) {
    if (!strcmp(name, "MessagesReady")) return kZeroWords;
    if (!strcmp(name, "KernelNotify")) return kZeroWords + 4;
    if (!strcmp(name, "PumpThreadMessages") || !strcmp(name, "PumpKernelMessages")) return kNoOpFn;
    abort();
}
uint32_t bundle_link_or_zero(const char *) { return 0; }
uint32_t loaded_library_function(const char *, const char *) { abort(); }
uint32_t Arena::alloc(uint32_t bytes, int32_t) {
    const uint32_t address = (base + size + 15) & ~15u;
    size = address + bytes - base;
    return address;
}
bool ios::submit(uint32_t message, uint32_t core) { return submit_to_device(message, core); }

ppc_func_t *ppc_lookup(uint32_t address) {
    switch (address) {
    case kFaultFn: return faulting_core;
    case kNestedFn: return [](PPCContext *) { CHECK(!guest_fault::eligible()); };
    case kIciFn: return on_ici;
    case kIpcFn: return on_ipc;
    case kAnswersFn: return on_answers;
    case kTimerFn: return on_timer;
    case kSignalFn: return on_signal;
    case kEventSignalFn: return signal_wait;
    case kInitEventFn: return init_event;
    case kWaitEventFn: return wait_for_event;
    case kInterruptCoreFn: return interrupt_core;
    case kIdleCoreFn: return idle_core;
    case kParkFn: return [](PPCContext *) { park_until_exit(); };
    case kWaiterFn: return waiter;
    case kTimeoutWaiterFn: return timeout_waiter;
    case kIpcBoundsFn: return ipc_bounds;
    case kIpcCoreFn: return ipc_core;
    case kWorkerFn: return worker;
    case kSchedulerFn: return scheduler;
    case kPreemptFn: return preempt;
    case kNoOpFn: return [](PPCContext *) {};
    }
    fatal("no guest function at %08X", address);
}

int main() {
    signal(SIGALRM, watchdog);
    alarm(30);
    // Sanitizer runtimes start a helper thread on the first pthread_create. A joined thread is still counted
    // for a moment.
    pid_t first = 0;
    std::thread([&] { first = gettid(); }).join();
    spin_until([&] { return ::syscall(SYS_tgkill, getpid(), first, 0) != 0; });
    sched_enter();
    arm_timer_thread();
    sched_leave();
    g_threads = thread_count();
    const char *set = getenv("RECOMP_FIBERS");
    const std::string outer = set ? set : "";
    std::vector<bool> passes{false};
#ifdef PPC_FIBERS
    if (fibers_enabled()) passes.push_back(true);
#endif
    for (const bool fibers : passes) {
        setenv("RECOMP_FIBERS", fibers ? "1" : "0", 1);
        test_interrupts();
        test_idle_wakeups();
        test_ipc_bounds();
        test_ipc_race();
        test_events();
        test_nearer_timeout();
        test_switching();
        test_abrupt_exit();
        test_fault_exit();
        if (g_failures) fprintf(stderr, "failed with %s\n", fibers ? "carriers" : "host thread vehicles");
    }
    if (set) setenv("RECOMP_FIBERS", outer.c_str(), 1);
    else unsetenv("RECOMP_FIBERS");
    test_rendezvous_waves();
    if (g_failures) fprintf(stderr, "sched_race_test: %d checks failed\n", g_failures.load());
    else puts("sched_race_test: ok");
    // The kernel's timer thread stays parked for the life of the process, so no static destructor may run.
    fflush(nullptr);
    _exit(g_failures ? 1 : 0);
}
