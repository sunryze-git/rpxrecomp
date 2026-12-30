// Races of title switches (kernel.cpp) between processes that run the recompiled coreinit on three
// cores each (contexts.cpp, threads.cpp): foreground releases, launches, root's recycle, exits and
// power-off. Also ICIs that arrive while a core goes from its scheduler to a thread or to the idle
// loop. Host functions play coreinit and make the real system calls. Seeds are fixed; the checks hold
// for every order the host runs the cores in. RECOMP_FIBERS=0 leaves out the fiber passes, as
// ThreadSanitizer and AddressSanitizer's stack checks need.
#include "avm.h"
#include "fs.h"
#include "ios.h"
#include "iosu.h"
#include "latte_render.h"
#include "runtime.h"
#include <atomic>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <random>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <thread>

inline HleFunction::HleFunction(const char *, ppc_func_t *) {}
#include "../runtime/contexts.cpp"
#include "../runtime/ppc_support.cpp"
#include "../runtime/threads.cpp"
// The kernel copies the 64 MiB bucket on each handover. A page of it is enough here. kError is also
// an OSContext offset in contexts.cpp.
constexpr uint32_t kTestBucketSize = 0x1000;
#define kBucketSize kTestBucketSize
#define kError kKernelError
#include "../runtime/kernel.cpp"
#undef kError
#undef kBucketSize
#include "process_stubs.h"

__thread Process *tls_process;
__thread uint8_t *ppc_mem;

namespace {
std::atomic<const char *> g_phase{"start"};
static_assert(std::atomic<const char *>::is_always_lock_free);
std::atomic<int> g_failures;
void failed(int line, const char *what) {
    if (g_failures++ < 20)
        fprintf(stderr, "switch_race_test.cpp:%d: %s: failed: %s\n", line, g_phase.load(std::memory_order_relaxed),
                what);
}
#define CHECK(condition)                                \
    do {                                                \
        if (!(condition)) failed(__LINE__, #condition); \
    } while (0)

// A lost message, a lost wakeup or a deadlock ends here.
void watchdog(int) {
    const char *phase = g_phase.load(std::memory_order_relaxed);
    (void)!write(2, "switch_race_test: stuck in ", 27);
    (void)!write(2, phase, strlen(phase));
    (void)!write(2, "\n", 1);
    _exit(1);
}

std::vector<Process *> g_live; // under the runtime lock
} // namespace

void fatal(const char *format, ...) {
    va_list args;
    va_start(args, format);
    fprintf(stderr, "switch_race_test: %s: fatal: ", g_phase.load(std::memory_order_relaxed));
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    abort();
}
void crash_thread_init() {}
namespace display {
void quit(int) {}
} // namespace display
const std::vector<Process *> &processes() { return g_live; }
uint64_t os_ticks() { return 1000; }
uint64_t os_time() { return 1000; }
void set_os_time(uint64_t) { abort(); }
uint64_t title_id() { return current_bundle().title_id; }
uint32_t read_register(uint32_t, uint32_t) { abort(); }
void write_register(uint32_t, uint32_t, uint32_t) { abort(); }
void log_line(const char *, ...) {}
void ppc_log_write(const char *, size_t) {}
void modules_start_static(PPCContext *) {}
uint32_t program_export(const char *) { return 0; }
uint32_t hle_address(const char *) { abort(); }
uint8_t *mapped_memory(uint32_t address, uint32_t) { return MEM(address); }
void mem_commit(uint32_t, uint32_t) {}
uint32_t map_codegen_area(uint32_t) { abort(); }
std::pair<uint32_t, uint32_t> shared_font(uint32_t) { abort(); }
void audio_close_stream() {}
void latte::release_bucket() {}
void latte::acquire_bucket() {}
void avm::translate_display_address(uint32_t) {}
void kernel::deliver_message(uint32_t) { abort(); }
bool ios::submit(uint32_t, uint32_t) { abort(); }
void ios::close_process() {}
void ios::end_mounts() {}
int32_t iosu::launch_title(uint32_t, uint64_t, TitleMemory &) { return 0; }
void iosu::close_title(uint32_t) {}
uint32_t loaded_library_function(const char *, const char *) { abort(); }
uint32_t Arena::alloc(uint32_t bytes, int32_t) {
    const uint32_t address = (base + size + 15) & ~15u;
    size = address + bytes - base;
    return address;
}

namespace {

// Guest functions.
constexpr uint32_t kEntryFn = 0x1000, kHelperFn = 0x1004, kSchedulerFn = 0x1008, kIciFn = 0x100C, kPumpFn = 0x1010;
constexpr uint32_t kLowFn = 0x1014, kHighFn = 0x1018, kPickFn = 0x101C, kPreemptFn = 0x1020, kSenderFn = 0x1024;
constexpr uint32_t kResume = 0x400;

// Guest memory. Each context has 0x1000 bytes.
constexpr uint32_t kMessagesReady = 0x10000000, kKernelNotify = 0x10000004, kHandlers = 0x10000100;
constexpr uint32_t kArguments = 0x10000200, kThreadContexts = 0x11000000, kStacks = 0x12000000;

uint32_t thread_context(uint32_t n) { return kThreadContexts + n * 0x1000; }
uint32_t idle_context(uint32_t core) { return thread_context(8 + core); }
uint32_t ici_context(uint32_t core) { return thread_context(12 + core); }
uint32_t stack_top(uint32_t n) { return kStacks + n * 0x1000 + 0xF00; }

void set_enabled(uint32_t core, bool enabled) { st32(core_word(core, kWordEnabled), enabled); }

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

std::atomic<uint64_t> g_calls; // system calls so far, by which power-off picks its moment

uint32_t system_call(PPCContext *c, uint32_t number, uint32_t a0 = 0, uint32_t a1 = 0, uint32_t a2 = 0,
                     uint32_t a3 = 0) {
    g_calls++;
    c->r[0] = number;
    c->r[3] = a0;
    c->r[4] = a1;
    c->r[5] = a2;
    c->r[6] = a3;
    kernel::syscall(c, 0x100);
    return c->r[3];
}

[[noreturn]] void load_context(PPCContext *c, uint32_t context) {
    system_call(c, 8, context, 1);
    abort();
}

// What coreinit does to enable interrupts (0x02016F5C).
void enable_interrupts(PPCContext *c) {
    if (__atomic_load_n((uint32_t *)MEM(core_word(c->core, kWordPending)), __ATOMIC_ACQUIRE)) system_call(c, 0x4A00);
    else set_enabled(c->core, true);
}

// A loop back-edge as generated code has it.
void back_edge(PPCContext *c) {
    if (ppc_attention(c)) ppc_interrupt(c, 0x200);
}

// The core's ICI handler, and its thread as the context to interrupt.
void start_thread(PPCContext *c, uint32_t context, uint32_t ici) {
    const uint32_t core = c->core, handler = kHandlers + core * 16;
    st32(handler, ici);
    st32(handler + 4, stack_top(12 + core));
    st32(handler + 8, ici_context(core));
    system_call(c, 0x0800, kExceptionIci, handler);
    system_call(c, 8, context);
    st32(core_word(core, kWordThread), context);
    enable_interrupts(c);
}

// The calling thread saves its context and gives the core to the scheduler. Returns when it is loaded.
void switch_away(PPCContext *c, uint32_t context, uint32_t scheduler, bool enabled = true) {
    set_enabled(c->core, false);
    c->r[3] = context;
    c->lr = kResume;
    jmp_buf point;
    if (ppc_setjmp(c, point)) return;
    ppc_save_point(c, &point, (uintptr_t)__builtin_frame_address(0));
    write_context(*c, context, kResume, kMsrUser | (enabled ? kMsrEnabled : 0));
    c->r[3] = scheduler;
    c->r[4] = stack_top(8 + c->core);
    host_SwitchStack(c);
    abort();
}

// --- Processes ------------------------------------------------------------------------------------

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
int g_threads; // host threads that outlive every process: this one and a sanitizer's

// Needs the runtime lock.
Process *create(const RecompBundle &bundle) {
    Process *process = new Process;
    process->mem = (uint8_t *)mmap(nullptr, 1ull << 32, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (process->mem == MAP_FAILED) fatal("no guest memory");
    process->bundle = &bundle;
    process->system_arena.base = 0x40000000;
    g_live.push_back(process);
    return process;
}

// As the runtime frees an ended process before it reuses its slot (create_program). Needs the runtime lock.
void reclaim(Process *process) {
    CHECK(process->exiting);
    CHECK(wait_contexts_stopped(*process));
    Cores &cores = g_cores.of(*process);
    CHECK(cores.vehicles.empty() && cores.free_vehicles.empty() && cores.saved_map.empty());
    for (Core &core : cores.core) CHECK(!core.running && !core.scheduler);
#ifdef PPC_FIBERS
    CHECK(!cores.carriers);
#endif
    std::erase(g_live, process);
    munmap(process->mem, 1ull << 32);
    delete process;
}

// Ends every process, wherever its contexts are, and the kernel's state with them.
void stop_all() {
    sched_enter();
    for (Process *process : g_live) {
        process->exiting = true;
        end_contexts(*process);
    }
    wake_threads_for_exit();
    while (!g_live.empty()) reclaim(g_live.back());
    g_state = {};
    sched_leave();
    // A host thread is counted until a moment after its function returned.
    const uint64_t until = clock_ns(CLOCK_MONOTONIC) + 5'000'000'000;
    while (thread_count() > g_threads && clock_ns(CLOCK_MONOTONIC) < until) sched_yield();
    CHECK(thread_count() <= g_threads);
}

// --- Title switches -------------------------------------------------------------------------------

constexpr uint64_t kMenuTitle = 0x0005001010040100ull, kGameTitle = 0x00050000101ABC00ull;
constexpr uint64_t kHomeTitle = 0x000500301001010Aull;
const RecompBundle kRootBundle{.title_id = 0x000500101000400Aull}, kMenuBundle{.title_id = kMenuTitle},
    kGameBundle{.title_id = kGameTitle}, kHomeBundle{.title_id = kHomeTitle};

enum class Job { Release, Recycle, Loop };

// coreinit's state of a process, under the runtime lock.
struct Os {
    std::deque<uint32_t> messages; // its system message queue, for core 1
    std::deque<Job> jobs[3];
    bool asleep[3] = {};
    bool exit_held = false; // EXIT came during a switch to root
    std::atomic<bool> pumping{false};
    std::atomic<uint32_t> up{0}, jobs_done{0};
    std::minstd_rand rng[3];
};
ProcessLocal<Os> g_os;

// How a game ends.
enum Ending : uint32_t { kClosedByHome, kQuits, kExitsDuringSwitch, kRelaunches, kEndings };
enum HomeAction : uint32_t { kResumeGame, kCloseGame };

struct Run {
    uint32_t seed, games; // root stops after so many games
    std::atomic<bool> finished{false};
    std::atomic<uint32_t> games_started{0}, masters{0}, launches{0}, homes_opened{0}, homes_seen{0};
    std::atomic<uint64_t> last_started{0};
    // What the last foreground process left in the bucket.
    std::atomic<uint32_t> bucket{0};
};
Run *g_run;

bool powered_off() {
    return locked([] { return g_state.power_off; });
}

// Lets the core's thread look again. The ICI is what wakes the core.
void wake(PPCContext *c, uint32_t core) {
    sched_enter();
    g_os->asleep[core] = false;
    sched_leave();
    system_call(c, 0x1D00, 2, core);
}

// Takes the next entry of a queue that the calling thread waits on.
template<typename T>
T take(PPCContext *c, std::deque<T> &queue) {
    for (;;) {
        sched_enter();
        if (!queue.empty()) {
            const T entry = queue.front();
            queue.pop_front();
            sched_leave();
            return entry;
        }
        g_os->asleep[c->core] = true;
        sched_leave();
        switch_away(c, thread_context(c->core), kSchedulerFn);
    }
}

// coreinit's pick-next and idle loop, for the core's one thread.
void scheduler(PPCContext *c) {
    const uint32_t core = c->core;
    system_call(c, 8, idle_context(core));
    while (locked([&] { return g_os->asleep[core]; })) {
        st32(core_word(core, kWordThread), 0);
        enable_interrupts(c);
        c->lr = 0x300;
        host_IdlePoll(c);
        set_enabled(core, false);
    }
    st32(core_word(core, kWordThread), thread_context(core));
    load_context(c, thread_context(core));
}

void on_ici(PPCContext *c) { load_context(c, c->r[4]); }

// coreinit's message pump. All idle cores call it at once; one at a time keeps the messages in order.
void pump(PPCContext *c) {
    Os &os = *g_os;
    if (os.pumping.exchange(true)) return;
    bool any = false;
    for (uint32_t code; (code = system_call(c, 0x2E00)) != kNoMessage; any = true) {
        sched_enter();
        os.messages.push_back(code);
        sched_leave();
    }
    os.pumping = false;
    if (any) wake(c, 1);
}

// The time one core is behind the others.
void delay(PPCContext *c) {
    auto &rng = g_os->rng[c->core];
    for (uint32_t n = rng() % 4; n; n--) {
        switch (rng() % 4) {
        case 0: sched_yield(); break;
        case 1: back_edge(c); break;
        case 2: system_call(c, 0x1D00, 2, rng() % 3); break;
        case 3: usleep(rng() % 30); break;
        }
    }
}

void do_job(PPCContext *c, Job job) {
    // A busy thread that never enters the runtime.
    while (job == Job::Loop) back_edge(c);
    delay(c);
    CHECK(system_call(c, job == Job::Release ? 0x2800 : 0x7300) == 0);
    g_os->jobs_done++;
}

// Cores 0 and 2.
void helper(PPCContext *c) {
    const uint32_t core = c->core;
    start_thread(c, thread_context(core), kIciFn);
    g_os->up++;
    for (;;) do_job(c, take(c, g_os->jobs[core]));
}

// A job on all three cores. Core 1 does not wait for the others to finish when it leaves early.
void on_all_cores(PPCContext *c, Job job, bool leave_early = false) {
    Os &os = *g_os;
    os.jobs_done = 0;
    for (uint32_t core : {0u, 2u}) {
        sched_enter();
        os.jobs[core].push_back(job);
        sched_leave();
        wake(c, core);
    }
    if (leave_early) return delay(c);
    do_job(c, job);
    while (os.jobs_done != 3) {
        back_edge(c);
        sched_yield();
    }
}

[[noreturn]] void exit_title(PPCContext *c) {
    system_call(c, 0x1900);
    abort();
}

// The title got EXIT from the power-off: coreinit holds it back while it switches to root.
[[noreturn]] void power_off_title(PPCContext *c) {
    CHECK(system_call(c, 0x2A00, uint32_t(kTargetRoot)) == 0);
    uint32_t code;
    // A launch just before the power-off has asked the title to exit as well.
    while ((code = take(c, g_os->messages)) == kExit) {}
    CHECK(code == kReleaseShutdown);
    on_all_cores(c, Job::Release);
    CHECK(system_call(c, 0x2900) == 0);
    exit_title(c);
}

void expect(PPCContext *c, uint32_t wanted) {
    for (;;) {
        const uint32_t code = take(c, g_os->messages);
        if (code == wanted) return;
        if (powered_off()) {
            if (code == kReleaseShutdown && wanted == kRelease) return;
            if (code == kExit) {
                // On its way to root already: it exits after that.
                if (!locked([] { return g_os->exit_held = g_state.switching; })) power_off_title(c);
                continue;
            }
        }
        fatal("process %u got message %08X instead of %08X", current_process().upid, code, wanted);
    }
}

// A request the kernel accepts, unless the power-off came first. Then the title gets its EXIT, and root
// has nothing left to do.
void accepted(PPCContext *c, uint32_t result) {
    if (!result) return;
    if (!powered_off()) fatal("process %u: a request failed with %d", current_process().upid, int(result));
    while (take(c, g_os->messages) != kExit) {}
    power_off_title(c);
}

void switch_to(PPCContext *c, int32_t target) { accepted(c, system_call(c, 0x2A00, uint32_t(target))); }

// The process got the foreground: the bucket is its own, with what the last owner left there.
void own_foreground(PPCContext *c) {
    CHECK(system_call(c, 0x2900) == kBucketBase && c->r[4] == kTestBucketSize);
    CHECK(ld32(kBucketBase) == g_run->bucket);
    st32(kBucketBase, ++g_run->bucket);
}

void acquire(PPCContext *c) {
    expect(c, kAcquire);
    system_call(c, 0x6A00);
    own_foreground(c);
}

void launch(PPCContext *c, uint64_t title) {
    uint32_t size = 0;
    if (title == kGameTitle) {
        size = snprintf((char *)MEM(kArguments), 16, "%u", ++g_run->launches) + 2;
        st8(kArguments + size - 1, 0);
    }
    accepted(c, system_call(c, 0x2B00, uint32_t(title >> 32), uint32_t(title), kArguments, size));
}

// The master launches a title: it is told to exit, gives the foreground to root and exits.
[[noreturn]] void launch_and_exit(PPCContext *c, uint64_t title) {
    launch(c, title);
    expect(c, kExit);
    switch_to(c, kTargetRoot);
    expect(c, kRelease);
    const bool leave_early = g_os->rng[1]() % 2;
    on_all_cores(c, Job::Release, leave_early);
    // Root can ask for the next title while this one is still there, and has to wait for its exit.
    while (!leave_early && !locked([] { return g_state.root_awaits_recycle || g_state.power_off; })) sched_yield();
    exit_title(c);
}

void open_home(PPCContext *c, HomeAction action) {
    st32(kArguments, action);
    st32(kArguments + 4, ++g_run->homes_opened);
    accepted(c, system_call(c, 0x2A00, uint32_t(kTargetHomeMenu), kArguments, 8));
    expect(c, kRelease);
}

[[noreturn]] void run_game(PPCContext *c) {
    const uint32_t game = g_run->games_started++;
    CHECK(system_call(c, 0x1A00, 3, kArguments, 16) == 1);
    CHECK(uint32_t(atoi((const char *)MEM(kArguments))) == g_run->launches);
    const Ending ending = Ending((g_run->seed + game) % kEndings);
    for (uint32_t resumes = g_os->rng[1]() % 3; resumes; resumes--) {
        open_home(c, kResumeGame);
        on_all_cores(c, Job::Release);
        acquire(c);
    }
    switch (ending) {
    case kClosedByHome:
        open_home(c, kCloseGame);
        on_all_cores(c, Job::Release);
        expect(c, kExit);
        break;
    case kExitsDuringSwitch:
        // Any of the cores can still hold the foreground, or the HOME Menu can be on its way back.
        open_home(c, kResumeGame);
        on_all_cores(c, Job::Release, game / kEndings % 2);
        break;
    case kRelaunches: launch_and_exit(c, kGameTitle);
    default: on_all_cores(c, Job::Loop, true); break;
    }
    exit_title(c);
}

[[noreturn]] void run_home(PPCContext *c) {
    for (uint32_t opened = 0;; acquire(c)) {
        CHECK(system_call(c, 0x2F00, kArguments, 9) == kUpidGame && c->r[4] == 0);
        const uint32_t number = ld32(kArguments + 4);
        // The same arguments again: the game exited as the HOME Menu gave it the foreground.
        if (number != opened) g_run->homes_seen++;
        CHECK(number == g_run->homes_opened);
        opened = number;
        if (ld32(kArguments) == kCloseGame) {
            launch(c, kDefaultTitleRequest);
            expect(c, kReleaseShutdown);
        } else {
            // A game that is gone leaves the HOME Menu to give root the foreground, unless the kernel has
            // asked for that already.
            uint32_t result = system_call(c, 0x2A00, kUpidGame);
            if (result == uint32_t(kSwitchNotFound)) result = system_call(c, 0x2A00, uint32_t(kTargetRoot));
            if (result && powered_off()) accepted(c, result);
            expect(c, result ? kReleaseShutdown : kRelease);
        }
        on_all_cores(c, Job::Release);
        if (locked([] { return g_os->exit_held; })) exit_title(c);
    }
}

[[noreturn]] void run_root(PPCContext *c) {
    for (;;) {
        if (system_call(c, 0x2A00, uint32_t(kTargetMaster))) fatal("root cannot start the master");
        expect(c, kRelease);
        on_all_cores(c, Job::Release);
        acquire(c);
        system_call(c, 0x6100);
        CHECK((uint64_t(c->r[3]) << 32 | c->r[4]) == g_run->last_started);
        if (g_run->games_started >= g_run->games) break;
        launch(c, kDefaultTitleRequest);
        expect(c, kRecycle);
        on_all_cores(c, Job::Recycle);
    }
    g_run->finished = true;
    take(c, g_os->messages);
    fatal("root got a message after the last game");
}

// Core 1 of a process.
void entry(PPCContext *c) {
    const uint32_t upid = current_process().upid;
    Os &os = *g_os;
    const uint32_t seed = g_run->seed * 1000 + g_run->masters * 10 + upid * 7 + 1;
    for (uint32_t core = 0; core < 3; core++) os.rng[core].seed(seed + core);
    st32(kKernelNotify, system_call(c, 0x2700));
    st32(kMessagesReady, 1);
    start_thread(c, thread_context(1), kIciFn);
    for (uint32_t core : {0u, 2u}) CHECK(system_call(c, 0x1C00, core, kHelperFn, 0, stack_top(core)) == 0);
    while (os.up != 2) {
        back_edge(c);
        sched_yield();
    }
    own_foreground(c);
    switch (upid) {
    case kUpidRoot: run_root(c);
    case kUpidHomeMenu: run_home(c);
    case kUpidMenu: launch_and_exit(c, kGameTitle);
    default: run_game(c);
    }
}

Process *load_title(uint64_t title) {
    const RecompBundle &bundle = title == kMenuTitle ? kMenuBundle : title == kGameTitle ? kGameBundle : kHomeBundle;
    CHECK(bundle.title_id == title);
    for (Process *old : g_live)
        if (old->bundle == &bundle) {
            reclaim(old);
            break;
        }
    if (title != kHomeTitle) g_run->masters++;
    return create(bundle);
}

void start_title(Process *process) {
    CHECK(g_state.foreground && g_state.foreground->process == process);
    if (process->bundle != &kHomeBundle) g_run->last_started = process->bundle->title_id;
    start_program(process);
}

void boot(Run &run) {
    g_run = &run;
    sched_enter();
    boot_system({load_title, start_title, [] { return kMenuTitle; },
                 [](Process *owner) { CHECK(g_state.foreground->process == owner); }, nullptr,
                 [] { return kMenuTitle; }});
    Process *root = create(kRootBundle);
    create_process(root, kUpidRoot, kRootBundle.title_id, false);
    start_program(root);
    sched_leave();
}

// Holds at every moment that the runtime lock is free. Needs the lock.
void check_kernel_state() {
    const auto known = [](const KProcess *p) {
        return std::ranges::any_of(g_state.processes, [&](const auto &entry) { return entry.get() == p; });
    };
    const Switch &request = g_state.pending;
    CHECK(known(g_state.foreground) && !g_state.foreground->process->exiting);
    CHECK(g_state.switching == (request.from != nullptr));
    if (g_state.switching) {
        CHECK(known(request.from) && known(request.to));
        CHECK(request.released_cores != kAllCores || g_state.foreground == request.to);
    } else {
        CHECK(!request.to && !request.released_cores);
    }
    const auto master = [](const auto &p) { return p->upid == kUpidMenu || p->upid == kUpidGame; };
    CHECK(std::ranges::count_if(g_state.processes, master) <= 1);
}

// Menu, game, HOME Menu, game and back, with each way a game can end.
void test_cycles(uint32_t seed) {
    g_phase = "title cycles";
    Run run{seed, 2 * kEndings};
    boot(run);
    while (!run.finished) {
        sched_enter();
        check_kernel_state();
        sched_leave();
        usleep(20);
    }
    sched_enter();
    check_kernel_state();
    CHECK(g_state.foreground == find_root() && !g_state.switching && !g_state.root_awaits_recycle);
    CHECK(!find_master() && find_home_menu() && g_state.processes.size() == 2);
    for (const auto &p : g_state.processes) CHECK(p->mailbox.empty() && g_os.of(*p->process).messages.empty());
    CHECK(!g_state.recycle_cores && g_state.recycles + 1 == run.masters);
    CHECK(run.games_started == run.games && run.homes_opened == run.homes_seen);
    // A message wakes every idle core at once. Their poll would find it only later. The HOME Menu ends
    // before it can take the message.
    KProcess &home = *find_home_menu();
    Cores &cores = g_cores.of(*home.process);
    const auto idle = [&](const Core &core) { return g_waiter_map.contains(&core); };
    while (!std::ranges::all_of(cores.core, idle)) {
        sched_leave();
        sched_yield();
        sched_enter();
    }
    post(home, kExit);
    CHECK(std::ranges::none_of(cores.core, idle));
    home.process->exiting = true;
    sched_leave();
    stop_all();
}

// The user ends the run after `calls` system calls, wherever the switches are then.
void test_power_off(uint32_t calls, bool insist) {
    g_phase = "power-off";
    Run run{calls, UINT32_MAX};
    const uint64_t from = g_calls;
    boot(run);
    spin_until([&] { return g_calls >= from + calls; });
    sched_enter();
    Process *title = request_power_off();
    // Refused during a switch, without a trace. The user asks again, or the host ends at once.
    while (!title && insist) {
        CHECK(!g_state.power_off);
        check_kernel_state();
        sched_leave();
        sched_yield();
        sched_enter();
        title = request_power_off();
    }
    if (title) {
        CHECK(!request_power_off());
        const uint32_t masters = run.masters;
        while (!title->exiting) sched_wait(title);
        // It gave up the foreground or exited with it, and nothing started after it.
        CHECK(g_state.foreground ? g_state.foreground->process == title : !g_state.switching);
        CHECK(run.masters == masters);
    }
    sched_leave();
    stop_all();
}

// --- ICIs around the scheduler ---------------------------------------------------------------------

// A low-priority thread and a high-priority one on core 1. An ICI follows whenever the high one gets
// ready. The kernel sends an ICI under the runtime lock, so what matters is between which two steps of the
// target it comes. The target sends it to itself there, in the name of core 0.
enum class Moment { None, BeforePick, BeforeLoad, BeforeIdle, InHandler };
constexpr uint32_t kLow = 0, kHigh = 1, kNobody = 2, kAsks = 150;

struct Priorities {
    // Under the runtime lock.
    bool ready[2] = {};
    uint32_t asked = 0;
    // By core 1.
    Moment send_at = Moment::None;
    uint32_t callbacks = 0;
    std::atomic<uint32_t> high_runs{0}, served{0}, senders{0};
    std::atomic<bool> moments_done{false}, finished{false};
};
Priorities *g_priorities;

// Needs the runtime lock.
void ask_for_high() {
    g_priorities->ready[kHigh] = true;
    g_priorities->asked++;
    PPCContext c{};
    c.r[3] = 2;
    c.r[4] = 1;
    send_ici(&c);
}

void moment(Moment now) {
    if (g_priorities->send_at != now) return;
    g_priorities->send_at = Moment::None;
    sched_enter();
    ask_for_high();
    sched_leave();
}

void pick_next(PPCContext *c) {
    Priorities &state = *g_priorities;
    system_call(c, 8, idle_context(1));
    for (;;) {
        moment(Moment::BeforePick);
        sched_enter();
        const uint32_t next = state.ready[kHigh] ? kHigh : state.ready[kLow] ? kLow : kNobody;
        if (next != kNobody) state.ready[next] = false;
        sched_leave();
        if (next != kNobody) {
            // coreinit has let go of its scheduler lock here: the thread it loads may continue anywhere.
            moment(Moment::BeforeLoad);
            st32(core_word(1, kWordThread), thread_context(next));
            load_context(c, thread_context(next));
        }
        moment(Moment::BeforeIdle);
        st32(core_word(1, kWordThread), 0);
        enable_interrupts(c);
        back_edge(c);
        c->lr = 0x300;
        host_IdlePoll(c);
        set_enabled(1, false);
    }
}

// The ICI handler: the interrupted thread gives way to one of higher priority.
void preempt(PPCContext *c) {
    Priorities &state = *g_priorities;
    const uint32_t interrupted = c->r[4];
    state.callbacks++;
    const bool reschedule = locked([&] {
        if (interrupted == idle_context(1)) state.ready[kLow] = true;
        if (!state.ready[kHigh] || interrupted != thread_context(kLow)) return false;
        state.ready[kLow] = true;
        return true;
    });
    if (reschedule) {
        c->r[3] = kPickFn;
        c->r[4] = stack_top(9);
        host_SwitchStack(c);
    }
    moment(Moment::InHandler);
    load_context(c, interrupted);
}

void high_thread(PPCContext *c) {
    Priorities &state = *g_priorities;
    for (;;) {
        sched_enter();
        state.high_runs++;
        state.served = state.asked;
        state.ready[kLow] = true;
        sched_leave();
        switch_away(c, thread_context(kHigh), kPickFn);
    }
}

void low_thread(PPCContext *c) {
    Priorities &state = *g_priorities;
    start_thread(c, thread_context(kLow), kPreemptFn);
    const auto yield = [&](Moment send_at, bool ready = true, bool enabled = true) {
        state.send_at = send_at;
        sched_enter();
        state.ready[kLow] = ready;
        sched_leave();
        switch_away(c, thread_context(kLow), kPickFn, enabled);
        CHECK(state.send_at == Moment::None);
    };
    uint32_t runs = 0, callbacks = 0;
    // Counts since the last call. One ICI is one callback: later loops and switches take no other.
    const auto settled = [&](uint32_t more_runs, uint32_t more_callbacks) {
        for (uint32_t n = 0; n < 3; n++) back_edge(c);
        yield(Moment::None);
        for (uint32_t n = 0; n < 3; n++) back_edge(c);
        CHECK(state.high_runs == runs + more_runs && state.callbacks == callbacks + more_callbacks);
        runs = state.high_runs;
        callbacks = state.callbacks;
    };

    // To a running thread: at its next back-edge.
    sched_enter();
    ask_for_high();
    sched_leave();
    CHECK(state.high_runs == 0);
    back_edge(c);
    CHECK(state.high_runs == 1);
    settled(1, 1);

    // Before the scheduler picks: it finds the thread itself. The ICI stays pending, as on the console.
    yield(Moment::BeforePick);
    CHECK(state.high_runs == runs + 1);
    settled(1, 1);

    // After it picked the low thread: that one takes the ICI at its first back-edge.
    yield(Moment::BeforeLoad);
    CHECK(state.high_runs == runs);
    back_edge(c);
    CHECK(state.high_runs == runs + 1);
    settled(1, 1);

    // The same for a thread that goes on with interrupts disabled: when it enables them.
    yield(Moment::BeforeLoad, true, false);
    back_edge(c);
    CHECK(state.high_runs == runs);
    enable_interrupts(c);
    CHECK(state.high_runs == runs + 1);
    settled(1, 1);

    // After it found no thread: the idle poll returns at once, without a callback or stale pending word.
    yield(Moment::BeforeIdle, false);
    CHECK(state.high_runs == runs + 1);
    CHECK(!ld32(core_word(1, kWordPending)));
    settled(1, 0);

    // Held back by a thread that then waits: the idle loop takes it once, on the scheduler.
    set_enabled(1, false);
    system_call(c, 0x1D00, 2, 1);
    yield(Moment::None, false);
    settled(0, 1);

    // After the handler of another ICI has looked.
    state.send_at = Moment::InHandler;
    system_call(c, 0x1D00, 2, 1);
    back_edge(c);
    CHECK(state.high_runs == runs);
    back_edge(c);
    CHECK(state.high_runs == runs + 1);
    settled(1, 2);

    // The same from the two other cores at any moment. The low thread gives way once after each run of
    // the high one and then loops, so a lost ICI leaves the core with the wrong thread for good.
    state.moments_done = true;
    while (state.senders) {
        const uint32_t seen = state.high_runs;
        yield(Moment::None);
        while (state.high_runs == seen && state.senders) back_edge(c);
    }
    state.finished = true;
    sched_enter();
    for (;;) sched_wait(&state);
}

void sender(PPCContext *c) {
    Priorities &state = *g_priorities;
    std::minstd_rand rng(c->core + 1);
    spin_until([&] { return state.moments_done.load(); });
    for (uint32_t n = 0; n < kAsks; n++) {
        sched_enter();
        ask_for_high();
        const uint32_t asked = state.asked;
        sched_leave();
        spin_until([&] { return state.served >= asked; });
        for (uint32_t spins = rng() % 2000; spins; spins--) __asm__ volatile("");
    }
    state.senders--;
    sched_enter();
    for (;;) sched_wait(&state);
}

void test_ici_moments() {
    g_phase = "ICIs around the scheduler";
    Priorities state;
    g_priorities = &state;
    state.senders = 2;
    sched_enter();
    Process *process = create(kGameBundle);
    {
        ProcessScope scope(process);
        PPCContext high{};
        high.r[1] = stack_top(kHigh);
        write_context(high, thread_context(kHigh), kHighFn, kMsrUser | kMsrEnabled);
        Cores &cores = *g_cores;
#ifdef PPC_FIBERS
        start_carriers(cores);
#endif
        for (uint32_t core = 0; core < 3; core++)
            give(cores.core[core], core, new_entry_vehicle(cores, stack_top(4 + core), core == 1 ? kLowFn : kSenderFn));
    }
    sched_leave();
    spin_until([&] { return state.finished.load(); });
    stop_all();
}

// An ICI sent before a core registers its ICI handler must not abort on load or interrupt enable,
// and must deliver once the handler is registered.
constexpr uint32_t kEarlyLowFn = 0x102C, kEarlyPickFn = 0x1030, kEarlyIciFn = 0x1034;
struct EarlyIci {
    std::atomic<uint32_t> callbacks{0};
    std::atomic<bool> send_in_pick{false};
    std::atomic<bool> finished{false};
};
EarlyIci *g_early;

void early_ici_callback(PPCContext *c) {
    g_early->callbacks++;
    load_context(c, c->r[4]);
}

void early_pick(PPCContext *c) {
    if (g_early->send_in_pick) system_call(c, 0x1D00, 2, 1);
    load_context(c, thread_context(1));
}

void early_low(PPCContext *c) {
    system_call(c, 8, thread_context(1));
    st32(core_word(1, kWordThread), thread_context(1));
    // Core 1 has no ICI handler yet; send an ICI before switching through the scheduler.
    system_call(c, 0x1D00, 2, 1);
    switch_away(c, thread_context(1), kEarlyPickFn, true);
    // Loaded with interrupts enabled, still no handler registered: must not fatal or pend.
    back_edge(c);
    CHECK(g_early->callbacks == 0 && !ld32(core_word(1, kWordPending)));
    // Register the ICI handler now: the deferred ICI becomes pending and delivers once.
    const uint32_t handler = kHandlers + 1 * 16;
    st32(handler, kEarlyIciFn);
    st32(handler + 4, stack_top(13));
    st32(handler + 8, ici_context(1));
    system_call(c, 0x0800, kExceptionIci, handler);
    back_edge(c);
    CHECK(g_early->callbacks == 1 && !ld32(core_word(1, kWordPending)));
    sched_enter();
    CHECK(!g_cores->core[1].woken && !g_cores->core[1].pending);
    sched_leave();
    // Now the scheduler receives an ICI and promotes kSourceIci while loading with interrupts disabled.
    // Unregistering the handler before enabling interrupts must clear kSourceIci and preserve woken.
    g_early->send_in_pick = true;
    switch_away(c, thread_context(1), kEarlyPickFn, false);
    sched_enter();
    CHECK((g_cores->core[1].pending & kSourceIci) && ld32(core_word(1, kWordPending)));
    sched_leave();
    st32(handler, 0);
    st32(handler + 4, 0);
    st32(handler + 8, 0);
    system_call(c, 0x0800, kExceptionIci, handler);
    sched_enter();
    CHECK(g_cores->core[1].woken && !g_cores->core[1].pending && !ld32(core_word(1, kWordPending)));
    sched_leave();
    enable_interrupts(c);
    back_edge(c);
    CHECK(g_early->callbacks == 1 && !ld32(core_word(1, kWordPending)));
    st32(handler, kEarlyIciFn);
    st32(handler + 4, stack_top(13));
    st32(handler + 8, ici_context(1));
    system_call(c, 0x0800, kExceptionIci, handler);
    back_edge(c);
    CHECK(g_early->callbacks == 2 && !ld32(core_word(1, kWordPending)));
    sched_enter();
    CHECK(!g_cores->core[1].woken && !g_cores->core[1].pending);
    sched_leave();
    g_early->finished = true;
    sched_enter();
    for (;;) sched_wait(&g_early);
}

void test_early_ici() {
    g_phase = "early ICI before handler registration";
    EarlyIci state;
    g_early = &state;
    sched_enter();
    Process *process = create(kGameBundle);
    {
        ProcessScope scope(process);
        Cores &cores = *g_cores;
#ifdef PPC_FIBERS
        start_carriers(cores);
#endif
        give(cores.core[1], 1, new_entry_vehicle(cores, stack_top(5), kEarlyLowFn));
    }
    sched_leave();
    spin_until([&] { return state.finished.load(); });
    stop_all();
}

} // namespace

uint32_t bundle_link_or_zero(const char *name) { return strcmp(name, "CoreinitEntry") ? 0 : kEntryFn; }
uint32_t bundle_link(const char *name) {
    if (!strcmp(name, "CoreinitEntry")) return kEntryFn;
    if (!strcmp(name, "MessagesReady")) return kMessagesReady;
    if (!strcmp(name, "KernelNotify")) return kKernelNotify;
    if (!strcmp(name, "PumpThreadMessages") || !strcmp(name, "PumpKernelMessages")) return kPumpFn;
    abort();
}

ppc_func_t *ppc_lookup(uint32_t address) {
    switch (address) {
    case kEntryFn: return entry;
    case kHelperFn: return helper;
    case kSchedulerFn: return scheduler;
    case kIciFn: return on_ici;
    case kPumpFn: return pump;
    case kLowFn: return low_thread;
    case kHighFn: return high_thread;
    case kPickFn: return pick_next;
    case kPreemptFn: return preempt;
    case kSenderFn: return sender;
    case kEarlyLowFn: return early_low;
    case kEarlyPickFn: return early_pick;
    case kEarlyIciFn: return early_ici_callback;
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
    g_threads = thread_count();
    std::vector<bool> passes{false};
#ifdef PPC_FIBERS
    if (fibers_enabled()) passes.push_back(true);
#endif
    for (const bool fibers : passes) {
        setenv("RECOMP_FIBERS", fibers ? "1" : "0", 1);
        alarm(30);
        test_early_ici();
        alarm(30);
        test_ici_moments();
        for (uint32_t seed = 0; seed < 4; seed++) {
            alarm(30);
            test_cycles(seed);
        }
        for (uint32_t n = 0; n < 24; n++) {
            alarm(30);
            test_power_off(60 + n * 17, n % 2);
        }
        if (g_failures) fprintf(stderr, "failed with %s\n", fibers ? "carriers" : "host thread vehicles");
    }
    if (g_failures) fprintf(stderr, "switch_race_test: %d checks failed\n", g_failures.load());
    else puts("switch_race_test: ok");
    return g_failures ? 1 : 0;
}
