// Host scheduler tests: a process exiting during an audio interrupt or a coreinit context wait, the
// audio interrupt's own OSDisableInterrupts, OSSuspendThread of another thread, mutexes held by an
// ending thread, periodic alarms after a stall, and the host threads of an exited process.
#include "runtime.h"
#include <atomic>
#include <chrono>
#include <dirent.h>
#include <fstream>
#include <latch>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>

inline HleFunction::HleFunction(const char *, ppc_func_t *) {}
#include "../runtime/threads.cpp"
#include "process_stubs.h"

__thread Process *tls_process;
__thread uint8_t *ppc_mem;
void fatal(const char *, ...) { abort(); }
void log_line(const char *, ...) {}
extern "C" RecompBundle *fault_test_bundle();
extern "C" void fault_test_read(const uint8_t *);
const char *hle_name(uint32_t, bool &) { return nullptr; }
uint64_t title_id() { return current_bundle().title_id; }
char crash_directory[] = "/tmp/cafe-thread-crash-XXXXXX";
std::string default_output_dir() { return crash_directory; }
bool g_synced_at_exit = false;
void sync_files_at_exit() { g_synced_at_exit = host_workers.empty(); }
bool gx2::finish_renderer() { return host_workers.empty(); }
namespace display {
int run(bool *user_quit) {
    *user_quit = true;
    return 0;
}
void quit(int) {}
} // namespace display
const std::vector<Process *> &processes() {
    static std::vector<Process *> none;
    return none;
}
bool g_runs_coreinit = false;
PPCContext *g_running_ctx = nullptr;
PPCContext *kernel::running_context() { return g_running_ctx; }
bool kernel::runs_coreinit() { return g_runs_coreinit; }
bool kernel::exit_process() { return false; }
Process *g_power_off_title;
Process *kernel::request_power_off() {
    if (guest_is_paused()) abort();
    return g_power_off_title;
}
void kernel::start_process(PPCContext *) {}
void modules_start_static(PPCContext *) {}
uint32_t Arena::alloc(uint32_t bytes, int32_t) {
    uint32_t addr = (base + size + 15) & ~15u;
    size = addr + bytes - base;
    return addr;
}

std::atomic<uint64_t> g_ticks;
uint64_t os_ticks() { return g_ticks; }

struct ContextStopped {};
thread_local Process *context_process;
void kernel::stop_context_if_exiting() {
    if (context_process && context_process->exiting) {
        sched_leave();
        throw ContextStopped{};
    }
}

namespace {

// Guest functions by address, for the threads and alarms the tests start.
constexpr uint32_t kGetTime = 0x1000, kAlarmCallback = 0x1004, kSteps = 0x1008, kLockAndExit = 0x100C;
constexpr uint32_t kLockAndReturn = 0x1010, kWaitForever = 0x1014, kWaitAndCount = 0x102C;
constexpr uint32_t kFakeCreateThreadType = 0x101C;
constexpr uint32_t kFakeSetThreadName = 0x1020, kFakeResumeThread = 0x1024, kFakeSysEntry = 0x1028;
constexpr uint32_t kMutexA = 0x30000000, kMutexB = 0x30000100, kMutexC = 0x30000200, kEvent = 0x30000300;
constexpr uint32_t kAlarm = 0x30000400;
constexpr uint32_t kRearmOtherAlarm = 0x1030, kTimedWait = 0x1034, kFault = 0x1038, kReturn = 0x103C;
constexpr uint64_t kGuestTime = 5000000;
std::atomic<int> g_alarm_fires, g_steps, g_woken, g_timed_result{-1}, g_alarm_slack;
std::atomic<bool> g_waited, g_stop_steps;

struct FakeCoreinitCreate {
    bool called_type = false;
    uint32_t thread = 0, stack_type = 0, resumed_type = 0, resumed_eff_prio = 0, resumed_base_prio = 0;
} g_fake_create;

void fake_create_thread_type(PPCContext *c) {
    uint32_t thread = c->r[3], prio = c->r[9], type = ld32(c->r[1] + 8);
    g_fake_create.called_type = true;
    g_fake_create.thread = thread;
    g_fake_create.stack_type = type;
    st32(thread + 0x32C, prio + type * 32);
    st32(thread + 0x330, prio + type * 32);
    st32(thread + 0x5BC, type);
    c->r[3] = 1;
}
void fake_set_thread_name(PPCContext *) {}
void fake_resume_thread(PPCContext *c) {
    uint32_t thread = c->r[3];
    g_fake_create.resumed_type = ld32(thread + 0x5BC);
    g_fake_create.resumed_eff_prio = ld32(thread + 0x32C);
    g_fake_create.resumed_base_prio = ld32(thread + 0x330);
    c->r[3] = 1;
}

void get_time(PPCContext *c) { return_u64(c, kGuestTime); }
void alarm_callback(PPCContext *) {
    g_alarm_slack = prctl(PR_GET_TIMERSLACK, 0, 0, 0, 0);
    g_alarm_fires++;
}
// Moves the other of two alarms one second away, as a callback that restarts a timeout does.
void rearm_other_alarm(PPCContext *c) {
    g_alarm_fires++;
    uint32_t other = c->r[3] == kAlarm ? kAlarm + 0x100 : kAlarm;
    sched_enter();
    c->r[3] = other;
    c->r[5] = 0;
    c->r[6] = kTicksPerSecond;
    c->r[7] = kRearmOtherAlarm;
    impl_OSSetAlarm(c);
    sched_leave();
}
// Waits on kEvent once, then counts its runtime entries until told to stop.
void steps(PPCContext *c) {
    sched_enter();
    c->r[3] = kEvent;
    impl_OSWaitEvent(c);
    g_waited = true;
    sched_leave();
    for (;;) {
        sched_enter();
        g_steps++;
        bool stop = g_stop_steps;
        sched_leave();
        if (stop) return;
        usleep(1000);
    }
}
// Waits on kEvent for half a second of guest time.
void timed_wait(PPCContext *c) {
    sched_enter();
    c->r[3] = kEvent;
    c->r[5] = 0;
    c->r[6] = 500000000;
    impl_OSWaitEventWithTimeout(c);
    g_timed_result = c->r[3];
    sched_leave();
}
// Waits on kEvent and counts the wake-up.
void wait_and_count(PPCContext *c) {
    sched_enter();
    c->r[3] = kEvent;
    impl_OSWaitEvent(c);
    g_woken++;
    sched_leave();
}
void lock_and_exit(PPCContext *c) {
    sched_enter();
    c->r[3] = kMutexA;
    impl_OSLockMutex(c);
    c->r[3] = kMutexB;
    impl_OSFastMutex_Lock(c);
    c->r[3] = 0;
    impl_OSExitThread(c);
}
void lock_and_return(PPCContext *c) {
    sched_enter();
    c->r[3] = kMutexC;
    impl_OSLockMutex(c);
    sched_leave();
}
void wait_forever(PPCContext *c) {
    sched_enter();
    c->r[3] = kEvent;
    impl_OSWaitEvent(c);
    abort();
}

} // namespace

ppc_func_t *ppc_lookup(uint32_t addr) {
    switch (addr) {
    case kFault:
        return [](PPCContext *) {
            sched_enter();
            interrupts_block();
            sched_leave();
            fault_test_read(current_process().mem);
            abort();
        };
    case kReturn: return [](PPCContext *c) { c->r[3] = 0; };
    case kGetTime: return get_time;
    case kAlarmCallback: return alarm_callback;
    case kRearmOtherAlarm: return rearm_other_alarm;
    case kSteps: return steps;
    case kLockAndExit: return lock_and_exit;
    case kLockAndReturn: return lock_and_return;
    case kWaitForever: return wait_forever;
    case kWaitAndCount: return wait_and_count;
    case kTimedWait: return timed_wait;
    case kFakeCreateThreadType: return fake_create_thread_type;
    case kFakeSetThreadName: return fake_set_thread_name;
    case kFakeResumeThread: return fake_resume_thread;
    }
    abort();
}
uint32_t hle_address(const char *name) {
    if (strcmp(name, "OSGetTime") == 0) return kGetTime;
    if (strcmp(name, "RecompSystemThreadEntry") == 0) return kFakeSysEntry;
    return 0;
}
uint32_t bundle_link_or_zero(const char *name) {
    if (strcmp(name, "OSCreateThreadType") == 0) return kFakeCreateThreadType;
    if (strcmp(name, "OSSetThreadName") == 0) return kFakeSetThreadName;
    if (strcmp(name, "OSResumeThread") == 0) return kFakeResumeThread;
    return 0;
}
uint32_t bundle_link(const char *name) {
    uint32_t addr = bundle_link_or_zero(name);
    if (!addr) abort();
    return addr;
}

namespace {

// A process with guest memory and a guest thread for the test's own host thread, on core 1. Its
// threads may outlive the test, so it is never destroyed.
struct TestProcess {
    Process process;
    RecompBundle bundle{};
    GuestThread main;
    explicit TestProcess(uint64_t address = 0) {
        process.mem =
            (uint8_t *)mmap((void *)address, 1ull << 32, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | (address ? MAP_FIXED_NOREPLACE : 0), -1, 0);
        if (process.mem == MAP_FAILED) abort();
        process.bundle = &bundle;
        process.system_arena.base = 0x40000000;
        main.process = &process;
        main.core = 1;
        main.started = true;
    }
    // Runs as the process's thread under the runtime lock.
    void enter() {
        ProcessScope::enter(&process);
        tls_thread = &main;
        sched_enter();
    }
    void leave() {
        sched_leave();
        tls_thread = nullptr;
        ProcessScope::enter(nullptr);
    }
    // OSCreateThread and OSResumeThread for a thread on core 0 at a guest address.
    uint32_t start(uint32_t addr, uint32_t entry) {
        uint32_t stack = system_arena().alloc(0x10000, 16);
        main.ctx.r[3] = addr;
        main.ctx.r[4] = entry;
        main.ctx.r[7] = stack + 0x10000;
        main.ctx.r[8] = 0x10000;
        main.ctx.r[9] = 16;
        main.ctx.r[10] = 1;
        impl_OSCreateThread(&main.ctx);
        main.ctx.r[3] = addr;
        impl_OSResumeThread(&main.ctx);
        return addr;
    }
    uint32_t call(void (*impl)(PPCContext *), uint32_t a0) {
        main.ctx.r[3] = a0;
        impl(&main.ctx);
        return main.ctx.r[3];
    }
};

bool test_interrupt_exit(bool acquired) {
    Process process;
    GuestThread audio;
    audio.process = &process;
    audio.core = 1;
    std::latch exiting(1);
    std::thread worker([&] {
        tls_thread = &audio;
        sched_enter();
        if (acquired) interrupts_block();
        process.exiting = true;
        exiting.count_down();
        if (acquired) stop_thread_if_exiting();
        else interrupts_block(); // Registers the interrupter before core_acquire checks for exit.
        abort();
    });
    exiting.wait();
    sched_enter();
    bool released = !g_core_owners[1] && !g_core_interrupters[1] && !g_interrupt_owner;
    sched_leave();
    pthread_cancel(worker.native_handle());
    worker.join();
    return released;
}

bool test_context_wake(bool timed) {
    Process process;
    std::latch waiting(1);
    bool stopped = false;
    std::thread worker([&] {
        context_process = &process;
        sched_enter();
        waiting.count_down();
        try {
            while (!process.exiting) {
                if (timed) sched_wait_until(os_ticks() + kTicksPerSecond, &process);
                else sched_wait(&process);
            }
            sched_leave();
        } catch (ContextStopped &) {
            stopped = true;
        }
    });
    waiting.wait();
    sched_enter();
    process.exiting = true;
    wake_threads_for_exit();
    sched_leave();
    worker.join();
    return stopped;
}

// The audio callback's OSDisableInterrupts finds interrupts disabled, and its restore keeps them so.
bool test_interrupt_callback() {
    Process process;
    GuestThread audio;
    audio.process = &process;
    audio.core = 1;
    tls_thread = &audio;
    sched_enter();
    interrupts_block();
    impl_OSDisableInterrupts(&audio.ctx);
    uint32_t level = audio.ctx.r[3];
    impl_OSRestoreInterrupts(&audio.ctx);
    bool kept = g_interrupt_owner == &audio;
    interrupts_unblock();
    bool released = !g_interrupt_owner && !audio.interrupt_depth;
    sched_leave();
    tls_thread = nullptr;
    if (level != 0 || !kept || !released)
        fprintf(stderr, "interrupt callback: level %u, kept %d, released %d\n", level, kept, released);
    return level == 0 && kept && released;
}

// OSSetThreadAffinity of another thread to all cores leaves it on none; it must not index a core by -1 when
// it next offers its core to an interrupt (visible under AddressSanitizer).
bool test_affinity_of_running_thread() {
    Process process;
    GuestThread running;
    running.process = &process;
    running.core = 0;
    running.on_core = true;
    // The slot before g_core_interrupters is what core -1 would index. A higher priority interrupter
    // there makes an unguarded yield_to_interrupt hand the thread's core away.
    GuestThread interrupter;
    interrupter.priority = 0;
    GuestThread **before_slots =
        reinterpret_cast<GuestThread **>(reinterpret_cast<uintptr_t>(g_core_interrupters) - sizeof(GuestThread *));
    GuestThread *saved = *before_slots;
    *before_slots = &interrupter;
    tls_thread = &running;
    sched_enter();
    set_affinity(&running, 7);
    yield_to_interrupt();
    sched_leave();
    tls_thread = nullptr;
    *before_slots = saved;
    return running.core == -1 && running.on_core;
}

// A thread suspended by another stops when its wait ends and at its next runtime entry.
bool test_suspend() {
    TestProcess &test = *new TestProcess;
    test.enter();
    test.call(impl_OSInitEvent, kEvent);
    uint32_t worker = test.start(0x30001000, kSteps);
    test.leave();
    usleep(50000);
    test.enter();
    test.call(impl_OSSuspendThread, worker);
    test.call(impl_OSSignalEvent, kEvent);
    test.leave();
    usleep(50000);
    bool held_in_wait = !g_waited;
    test.enter();
    test.call(impl_OSResumeThread, worker);
    test.leave();
    usleep(50000);
    bool resumed = g_waited && g_steps > 0;
    test.enter();
    test.call(impl_OSSuspendThread, worker);
    int suspended_at = g_steps;
    test.leave();
    usleep(50000);
    bool held_at_entry = g_steps == suspended_at;
    test.enter();
    test.call(impl_OSResumeThread, worker);
    test.leave();
    usleep(50000);
    bool running = g_steps > suspended_at;
    g_stop_steps = true;
    test.enter();
    test.main.ctx.r[4] = 0;
    test.call(impl_OSJoinThread, worker);
    test.leave();
    if (!held_in_wait || !resumed || !held_at_entry || !running)
        fprintf(stderr, "suspend: held in wait %d, resumed %d, held at entry %d, running again %d\n", held_in_wait,
                resumed, held_at_entry, running);
    return held_in_wait && resumed && held_at_entry && running;
}

// Starts threads that wait on an event of the given kind and returns how many queued up.
uint32_t queue_waiters(TestProcess &test, uint32_t automatic, uint32_t threads) {
    test.enter();
    test.main.ctx.r[4] = 0;
    test.main.ctx.r[5] = automatic;
    test.call(impl_OSInitEvent, kEvent);
    for (uint32_t n = 0; n < threads; n++) test.start(0x30001000 + 0x1000 * n, kWaitAndCount);
    test.leave();
    uint32_t waiting = 0;
    for (int tries = 0; tries < 200 && waiting < threads; tries++) {
        usleep(10000);
        test.enter();
        waiting = g_tables->events[kEvent].waits.size();
        test.leave();
    }
    return waiting;
}

// OSSignalEventAll wakes every thread waiting on an auto-reset event, not only the first.
bool test_signal_all_auto_reset() {
    TestProcess &test = *new TestProcess;
    const uint32_t waiting = queue_waiters(test, 1, 2);
    test.enter();
    test.call(impl_OSSignalEventAll, kEvent);
    test.leave();
    for (int tries = 0; tries < 200 && g_woken < 2; tries++) usleep(10000);
    if (waiting != 2 || g_woken != 2)
        fprintf(stderr, "signal all: %u waiting, %d of 2 waiters woke\n", waiting, (int)g_woken);
    return waiting == 2 && g_woken == 2;
}

// Two threads wait on an event of the given kind, then signal() runs before either can wake.
bool wakes_both_waiters(uint32_t automatic, const char *name, void (*signal)(TestProcess &)) {
    TestProcess &test = *new TestProcess;
    const uint32_t waiting = queue_waiters(test, automatic, 2);
    test.enter();
    signal(test);
    test.leave();
    for (int tries = 0; tries < 200 && g_woken < 2; tries++) usleep(10000);
    test.enter();
    const bool left = g_tables->events[kEvent].value;
    test.leave();
    if (waiting != 2 || g_woken != 2 || left)
        fprintf(stderr, "%s: %u waiting, %d of 2 waiters woke, signaled %d\n", name, waiting, (int)g_woken, left);
    return waiting == 2 && g_woken == 2 && !left;
}

// Each OSSignalEvent on an auto-reset event releases one waiter, also when the second signal comes
// before the first waiter has run.
bool test_signal_auto_reset_twice() {
    return wakes_both_waiters(1, "two signals", [](TestProcess &test) {
        test.call(impl_OSSignalEvent, kEvent);
        test.call(impl_OSSignalEvent, kEvent);
    });
}

// A manual-reset signal releases every waiter, also when a reset follows before they have run.
bool test_signal_then_reset() {
    return wakes_both_waiters(0, "signal and reset", [](TestProcess &test) {
        test.call(impl_OSSignalEvent, kEvent);
        test.call(impl_OSResetEvent, kEvent);
    });
}

// Starts threads that wait on an auto-reset event, runs signal() before any can wake, and returns
// how many woke by the time things settle. The event must then hold no signal for a later wait.
int woken_by(TestProcess &test, uint32_t threads, void (*signal)(TestProcess &)) {
    if (queue_waiters(test, 1, threads) != threads) return -1;
    test.enter();
    signal(test);
    test.leave();
    usleep(100000);
    return g_woken;
}

// OSWaitEventWithTimeout with no time to wait.
bool poll_event(TestProcess &test) {
    test.main.ctx.r[5] = test.main.ctx.r[6] = 0;
    return test.call(impl_OSWaitEventWithTimeout, kEvent);
}

// A signal that goes to a waiter is not left over for a later wait, whatever comes in between.
bool test_signal_all_then_signal_and_reset() {
    TestProcess &test = *new TestProcess;
    const int woken = woken_by(test, 1, [](TestProcess &test) {
        test.call(impl_OSSignalEventAll, kEvent);
        test.call(impl_OSSignalEvent, kEvent);
        test.call(impl_OSResetEvent, kEvent);
    });
    test.enter();
    const bool left = poll_event(test);
    test.leave();
    if (woken != 1 || left) fprintf(stderr, "signal all, signal, reset: %d of 1 woke, signal left %d\n", woken, left);
    return woken == 1 && !left;
}

// A thread that starts to wait after an auto-reset signal cannot take it from the one it released.
bool test_signal_keeps_its_waiter() {
    static bool stolen;
    TestProcess &test = *new TestProcess;
    const int woken = woken_by(test, 1, [](TestProcess &test) {
        test.call(impl_OSSignalEvent, kEvent);
        stolen = poll_event(test);
    });
    if (woken != 1 || stolen) fprintf(stderr, "late waiter: %d of 1 woke, signal stolen %d\n", woken, stolen);
    return woken == 1 && !stolen;
}

// A second init with a waiter still queued leaves no signal behind either.
bool test_init_with_released_waiter() {
    TestProcess &test = *new TestProcess;
    const int woken = woken_by(test, 1, [](TestProcess &test) {
        test.call(impl_OSSignalEvent, kEvent);
        test.main.ctx.r[4] = test.main.ctx.r[5] = 0;
        test.call(impl_OSInitEvent, kEvent);
        test.call(impl_OSSignalEvent, kEvent);
        test.call(impl_OSResetEvent, kEvent);
    });
    test.enter();
    const bool left = poll_event(test);
    test.leave();
    if (woken != 1 || left) fprintf(stderr, "init again: %d of 1 woke, signal left %d\n", woken, left);
    return woken == 1 && !left;
}

// A wait that times out leaves the queue, so the next signal goes to a thread that still waits.
bool test_timed_out_wait() {
    TestProcess &test = *new TestProcess;
    const int woken = woken_by(test, 1, [](TestProcess &test) {
        test.main.priority = 0; // ahead of the other waiter
        test.main.ctx.r[5] = 0;
        test.main.ctx.r[6] = 20000000;
        std::thread clock([&] {
            ProcessScope scope(&test.process);
            for (;;) {
                sched_enter();
                auto &event = g_tables->events[kEvent];
                const bool queued = event.waits.size() >= 2;
                if (queued) {
                    g_ticks = kTicksPerSecond;
                    sched_notify(&event);
                }
                sched_leave();
                if (queued) return;
                usleep(1000);
            }
        });
        const uint32_t got = test.call(impl_OSWaitEventWithTimeout, kEvent);
        clock.join();
        if (got) g_woken += 100;
        test.call(impl_OSSignalEvent, kEvent);
    });
    if (woken != 1) fprintf(stderr, "timed out wait: %d (expected 1)\n", woken);
    return woken == 1;
}

// A wait whose time is up takes no signal, even while its thread is suspended and has not returned.
bool test_expired_wait_takes_no_signal() {
    constexpr uint32_t kTimed = 0x30008000;
    static int early;
    TestProcess &test = *new TestProcess;
    const int woken = woken_by(test, 1, [](TestProcess &test) {
        auto &waits = g_tables->events[kEvent].waits;
        test.start(kTimed, kTimedWait);
        while (waits.size() < 2) sched_wait_until(os_ticks() + 1, nullptr);
        thread_at(kTimed)->priority = 0;
        std::ranges::rotate(waits, waits.begin() + 1); // ahead of the wait without a deadline
        test.call(impl_OSSuspendThread, kTimed);
        g_ticks = kTicksPerSecond;
        test.call(impl_OSSignalEvent, kEvent);
        while (!g_woken && early++ < 1000) sched_wait_until(os_ticks() + kTicksPerSecond / 1000, nullptr);
        early = g_woken;
        test.call(impl_OSResumeThread, kTimed);
    });
    if (early != 1 || woken != 1 || g_timed_result)
        fprintf(stderr, "expired wait: %d woke first, %d in all, timed wait returned %d\n", early, woken,
                (int)g_timed_result);
    return early == 1 && woken == 1 && !g_timed_result;
}

// One auto-reset signal wakes one thread, the one of highest priority.
bool test_signal_wakes_by_priority() {
    TestProcess &test = *new TestProcess;
    const int woken = woken_by(test, 3, [](TestProcess &test) {
        auto &waits = g_tables->events[kEvent].waits;
        std::thread high([&test] {
            static GuestThread thread;
            thread.process = &test.process;
            thread.started = true;
            thread.priority = 1;
            ProcessScope::enter(&test.process);
            tls_thread = &thread;
            sched_enter();
            thread.ctx.r[3] = kEvent;
            impl_OSWaitEvent(&thread.ctx);
            g_woken += 10;
            sched_leave();
            tls_thread = nullptr;
            ProcessScope::enter(nullptr);
        });
        while (waits.size() < 4) sched_wait_until(os_ticks() + 1, nullptr);
        test.call(impl_OSSignalEvent, kEvent);
        while (g_woken < 10) sched_wait_until(os_ticks() + 1, nullptr);
        high.join();
    });
    if (woken != 10) fprintf(stderr, "signal by priority: %d (expected only the first, 10)\n", woken);
    return woken == 10;
}

// With no waiter to wake, OSSignalEventAll leaves an auto-reset event signaled, as OSSignalEvent does.
bool test_signal_all_without_waiters() {
    TestProcess &test = *new TestProcess;
    test.enter();
    bool ok = true;
    for (uint32_t initial = 0; initial < 2; initial++) {
        test.main.ctx.r[4] = initial;
        test.main.ctx.r[5] = 1;
        test.call(impl_OSInitEvent, kEvent);
        test.call(impl_OSSignalEventAll, kEvent);
        bool value = g_tables->events[kEvent].value;
        if (!value) fprintf(stderr, "signal all without waiters: initial %u left the event clear\n", initial);
        ok = ok && value;
    }
    test.leave();
    return ok;
}

// Mutexes a thread holds when it exits or returns are free for others.
bool test_mutexes_of_ended_threads() {
    TestProcess &test = *new TestProcess;
    test.enter();
    test.call(impl_OSInitMutex, kMutexA);
    test.call(impl_OSFastMutex_Init, kMutexB);
    test.call(impl_OSInitMutex, kMutexC);
    uint32_t exiting = test.start(0x30002000, kLockAndExit), returning = test.start(0x30003000, kLockAndReturn);
    test.main.ctx.r[4] = 0;
    test.call(impl_OSJoinThread, exiting);
    test.main.ctx.r[4] = 0;
    test.call(impl_OSJoinThread, returning);
    bool a = test.call(impl_OSTryLockMutex, kMutexA), b = test.call(impl_OSFastMutex_TryLock, kMutexB);
    bool c = test.call(impl_OSTryLockMutex, kMutexC);
    test.leave();
    if (!a || !b || !c) fprintf(stderr, "mutexes of ended threads: OSExitThread %d %d, return %d\n", a, b, c);
    return a && b && c;
}

// A periodic alarm with a past start fires on the next period boundary, and after a stall it fires
// once and moves on to the next boundary.
bool test_periodic_alarm() {
    constexpr uint64_t kPeriod = 1000, kNow = 1000000;
    TestProcess &test = *new TestProcess;
    prctl(PR_SET_TIMERSLACK, 50000, 0, 0, 0); // The alarm thread starts with this thread's.
    g_ticks = kNow;
    test.enter();
    test.call(impl_OSCreateAlarm, kAlarm);
    PPCContext &c = test.main.ctx;
    c.r[3] = kAlarm;
    c.r[5] = 0;
    c.r[6] = (uint32_t)(kGuestTime - 2500);
    c.r[7] = 0;
    c.r[8] = kPeriod;
    c.r[9] = kAlarmCallback;
    impl_OSSetPeriodicAlarm(&c);
    uint64_t first = g_tables->alarms[kAlarm].deadline;
    g_ticks = first + 5 * kPeriod;
    sched_notify(&g_tables->alarms);
    test.leave();
    for (int tries = 0; tries < 200 && g_alarm_fires < 1; tries++) usleep(10000);
    test.enter();
    int fires = g_alarm_fires;
    uint64_t next = g_tables->alarms[kAlarm].deadline;
    test.call(impl_OSCancelAlarm, kAlarm);
    test.leave();
    bool aligned = first == kNow + 500, once = fires == 1, moved = next == first + 6 * kPeriod,
         precise = g_alarm_slack == 1;
    if (!aligned || !once || !moved || !precise)
        fprintf(stderr, "periodic alarm: first %llu, fires %d, next %llu, timer slack %d ns\n",
                (unsigned long long)first, fires, (unsigned long long)next, (int)g_alarm_slack);
    return aligned && once && moved && precise;
}

// Two alarms are due together and the first callback moves the other into the future: that one
// must wait for its new time and stay armed.
bool test_alarm_rearmed_by_callback() {
    constexpr uint32_t kOther = kAlarm + 0x100;
    TestProcess &test = *new TestProcess;
    g_ticks = 1000;
    test.enter();
    PPCContext &c = test.main.ctx;
    for (uint32_t alarm : {kAlarm, kOther}) {
        test.call(impl_OSCreateAlarm, alarm);
        c.r[3] = alarm;
        c.r[5] = 0;
        c.r[6] = 500;
        c.r[7] = kRearmOtherAlarm;
        impl_OSSetAlarm(&c);
    }
    g_ticks = 2000;
    sched_notify(&g_tables->alarms);
    test.leave();
    usleep(100000);
    test.enter();
    int fires = g_alarm_fires;
    int armed = g_tables->alarms[kAlarm].armed + g_tables->alarms[kOther].armed;
    test.leave();
    if (fires != 1 || armed != 1) fprintf(stderr, "re-armed alarm: %d fires (expected 1), %d armed\n", fires, armed);
    return fires == 1 && armed == 1;
}

int task_count() {
    int count = 0;
    DIR *tasks = opendir("/proc/self/task");
    while (dirent *entry = readdir(tasks)) count += entry->d_name[0] != '.';
    closedir(tasks);
    return count;
}

// A fault while the title owns the interrupt gate must leave the next
// title free to claim the same core. Its main return ends just that title.
bool test_library_exit() {
    alarm(5);
    if (!mkdtemp(crash_directory)) return false;
    crash_init();
    static int reports;
    kernel::crash_process = [](const char *message, const char *path) {
        if (!sched_holds_lock()) abort();
        if (current_bundle().entry == kFault) {
            std::ifstream file(path);
            std::string line;
            if (!strstr(message, "guest address 00000000") || !std::getline(file, line) || line != message) abort();
            if (unlink(path)) abort();
            ++reports;
        } else if (*message || *path) abort();
        current_process().exiting = true;
        wake_threads_for_exit();
    };
    for (uint32_t entry : {kFault, kReturn, kFault, kReturn}) {
        // Use the real slot. An anonymous mapping can sit directly above
        // the host stack, inside the stack-overflow guard.
        TestProcess test(PPC_DEFAULT_MEM_BASE);
        if (mprotect(test.process.mem, 4096, PROT_NONE)) return false;
        test.process.recoverable = true;
        auto *bundle = fault_test_bundle();
        bundle->entry = entry;
        test.process.bundle = bundle;
        sched_enter();
        ProcessScope::enter(&test.process);
        start_host_thread(create_main_thread(entry));
        ProcessScope::enter(nullptr);
        auto &tables = g_tables.of(test.process);
        while (tables.host_threads) sched_wait(&tables.host_threads);
        if (!test.process.exiting || !tables.threads.empty() || g_interrupt_owner || g_core_owners[1]) return false;
        sched_leave();
        munmap(test.process.mem, 1ull << 32);
    }
    return reports == 2 && !rmdir(crash_directory);
}

bool test_display_exit() {
    alarm(5);
    TestProcess test;
    static std::atomic<bool> wake, finished;
    test.enter();
    start_host_worker(
        "display test",
        [](Process *p) {
            wake.wait(false);
            finished = p->exiting.load();
        },
        [](Process *) {
            wake = true;
            wake.notify_one();
        });
    test.leave();
    // A paused guest that never answers EXIT must not keep the window open indefinitely, whoever paused it.
    guest_set_paused(true);
    guest_set_held(true);
    g_power_off_title = &test.process;
    static const auto start = std::chrono::steady_clock::now();
    std::atexit([] {
        if (!finished || !g_synced_at_exit || !host_workers.empty() ||
            std::chrono::steady_clock::now() - start < std::chrono::seconds(1))
            _exit(1);
    });
    threads_run_display();
    return false;
}

// The host threads of an exited process end, and its guest threads are freed.
bool test_exited_process_threads() {
    TestProcess &test = *new TestProcess;
    int before = task_count();
    test.enter();
    test.call(impl_OSInitEvent, kEvent);
    test.start(0x30004000, kWaitForever);
    test.start(0x30005000, kWaitForever);
    test.leave();
    usleep(50000);
    int running = task_count();
    test.enter();
    test.call(impl_OSSuspendThread, 0x30004000);
    test.leave();
    sched_enter();
    test.process.exiting = true;
    wake_threads_for_exit();
    sched_leave();
    int after = running;
    for (int tries = 0; tries < 100 && after > before; tries++) {
        usleep(10000);
        after = task_count();
    }
    sched_enter();
    size_t threads = g_tables.of(test.process).threads.size();
    sched_leave();
    if (running != before + 2 || after != before || threads)
        fprintf(stderr, "exited process: host threads %d, then %d, then %d; guest threads left %zu\n", before, running,
                after, threads);
    return running == before + 2 && after == before && !threads;
}

// On the recompiled coreinit, host system threads (Latte CP, vsync, audio) must be type 1 (App IO,
// internal priorities 32..63) so coreinit's __OSSetMaxSchedulingBand(1) in OSDrivers_Done does not
// freeze them while GX2Driver_OnReleaseForeground waits for timestamps and vsync.
bool test_coreinit_system_thread_band() {
    TestProcess &test = *new TestProcess;
    g_runs_coreinit = true;
    g_running_ctx = &test.main.ctx;
    test.main.ctx.r[1] = 0x30010000;
    uint32_t saved_args[8] = {11, 22, 33, 44, 55, 66, 77, 88};
    memcpy(&test.main.ctx.r[3], saved_args, sizeof saved_args);

    if (!hle_internal_names().contains("RecompSystemThreadEntry")) return false;
    g_fake_create = {};
    test.enter();
    start_system_thread("Latte CP", [](PPCContext *) {}, -1, 16);
    test.leave();
    bool ok = g_fake_create.resumed_type == 1 && g_fake_create.resumed_eff_prio == 48 &&
              g_fake_create.resumed_base_prio == 48 && test.main.ctx.r[1] == 0x30010000 &&
              memcmp(&test.main.ctx.r[3], saved_args, sizeof saved_args) == 0 && g_fake_create.called_type &&
              g_fake_create.stack_type == 1;
    if (!ok)
        fprintf(stderr, "coreinit system thread: called_type=%d stack_type=%u resumed type=%u prio=%u/%u sp=%08X\n",
                g_fake_create.called_type, g_fake_create.stack_type, g_fake_create.resumed_type,
                g_fake_create.resumed_eff_prio, g_fake_create.resumed_base_prio, test.main.ctx.r[1]);
    return ok;
}

// The system thread entry's address is in guest memory: a body runs once, and only for a thread
// the host started.
bool test_coreinit_system_thread_entry() {
    TestProcess &test = *new TestProcess;
    g_runs_coreinit = true;
    g_running_ctx = &test.main.ctx;
    test.main.ctx.r[1] = 0x30010000;
    static std::atomic<int> runs{0};
    const uint32_t index = g_tables.of(test.process).coreinit_thread_bodies.size();
    test.enter();
    start_system_thread("once", [](PPCContext *) { runs++; }, -1, 16);
    test.leave();
    ProcessScope scope(&test.process);
    for (uint32_t argument : {index + 1, 0xFFFFFFFFu, index, index}) {
        PPCContext c{};
        c.r[3] = argument;
        impl_RecompSystemThreadEntry(&c);
    }
    if (runs != 1) fprintf(stderr, "coreinit system thread entry: body ran %d times\n", runs.load());
    return runs == 1;
}

// Pausing parks guest threads, triggers pause hooks, resumes cleanly, and does not hang on exit.
bool test_pause_resume_and_exit() {
    alarm(5);
    TestProcess &test = *new TestProcess;
    int before = task_count();
    static std::atomic<int> locked_calls{0}, unlocked_calls{0};
    guest_on_pause([](bool paused) { locked_calls += paused ? 1 : 10; }, true);
    guest_on_pause([](bool paused) { unlocked_calls += paused ? 1 : 10; }, false);
    g_steps = 0;
    g_stop_steps = false;
    test.enter();
    test.call(impl_OSInitEvent, kEvent);
    test.call(impl_OSSignalEvent, kEvent);
    GuestThread *worker = make_thread(0x30002000, kSteps, 0x30010000);
    set_affinity(worker, 4);
    start_host_thread(worker);
    test.leave();
    for (int i = 0; i < 100 && g_steps < 5; i++) usleep(1000);
    if (g_steps < 5) return false;
    const uint64_t gen0 = guest_pause_generation();
    guest_set_paused(true);
    if (!guest_is_paused() || guest_pause_generation() != gen0 + 1) return false;
    usleep(20000);
    const int frozen = g_steps.load();
    usleep(40000);
    if (g_steps.load() != frozen) {
        fprintf(stderr, "pause: thread kept running (%d -> %d)\n", frozen, g_steps.load());
        return false;
    }
    guest_set_paused(false);
    if (guest_is_paused()) return false;
    for (int i = 0; i < 100 && g_steps <= frozen + 3; i++) usleep(1000);
    if (g_steps <= frozen + 3) {
        fprintf(stderr, "pause: thread did not resume (%d)\n", g_steps.load());
        return false;
    }
    if (locked_calls != 11 || unlocked_calls != 11) {
        fprintf(stderr, "pause hooks: locked=%d unlocked=%d\n", locked_calls.load(), unlocked_calls.load());
        return false;
    }
    // The menu opens and closes while the kernel holds the guest, or stays open after. Nothing resumes
    // before both have let go.
    const uint64_t gen1 = guest_pause_generation();
    guest_set_held(true);
    guest_set_paused(true);
    guest_set_paused(false);
    if (!guest_is_paused()) return false;
    guest_set_paused(true);
    guest_set_held(false);
    if (!guest_is_paused()) return false;
    guest_set_paused(false);
    if (guest_is_paused() || guest_pause_generation() != gen1 + 1 || locked_calls != 22 || unlocked_calls != 22) {
        fprintf(stderr, "nested pause: locked=%d unlocked=%d\n", locked_calls.load(), unlocked_calls.load());
        return false;
    }
    // Exiting while paused must wake the paused thread cleanly.
    guest_set_paused(true);
    usleep(10000);
    sched_enter();
    test.process.exiting = true;
    wake_threads_for_exit();
    sched_leave();
    int after = task_count();
    for (int i = 0; i < 100 && after > before; i++) {
        usleep(10000);
        after = task_count();
    }
    guest_set_paused(false);
    if (after != before) return false;
    // A helper thread marked pausable (like contexts' timer thread) also parks while paused.
    std::atomic<int> helper_ticks{0};
    std::atomic<bool> helper_stop{false};
    std::thread helper([&] {
        sched_mark_pausable();
        while (!helper_stop.load(std::memory_order_acquire)) {
            sched_enter();
            helper_ticks.fetch_add(1, std::memory_order_relaxed);
            sched_leave();
            usleep(1000);
        }
    });
    for (int i = 0; i < 100 && helper_ticks < 3; i++) usleep(1000);
    guest_set_paused(true);
    usleep(10000);
    const int helper_frozen = helper_ticks.load();
    usleep(30000);
    const bool stayed_frozen = helper_ticks.load() == helper_frozen;
    guest_set_paused(false);
    for (int i = 0; i < 100 && helper_ticks <= helper_frozen + 2; i++) usleep(1000);
    const bool helper_resumed = helper_ticks.load() > helper_frozen + 2;
    helper_stop.store(true, std::memory_order_release);
    helper.join();
    return stayed_frozen && helper_resumed;
}

// The host keeps a queue's messages, so a title cannot ask for more than fit in guest memory.
bool test_queue_capacity() {
    Process process;
    ProcessScope scope(&process);
    PPCContext c{};
    c.r[3] = 0x1000;
    c.r[5] = 0xFFFFFFFF;
    impl_OSInitMessageQueue(&c);
    if (g_tables->queues[0x1000].capacity == 1 << 20) return true;
    fprintf(stderr, "a message queue has no limit\n");
    return false;
}

// Runs a test in a child process, so the threads one leaves behind do not affect the next.
bool run(bool (*test)()) {
    fflush(stderr);
    pid_t child = fork();
    if (!child) {
        alarm(15);
        _exit(test() ? 0 : 1);
    }
    int status = 0;
    waitpid(child, &status, 0);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

} // namespace

int main() {
    bool waiting = test_interrupt_exit(false);
    bool holding = test_interrupt_exit(true);
    bool context = test_context_wake(false);
    bool timed = test_context_wake(true);
    if (!waiting || !holding || !context || !timed) {
        fprintf(stderr, "exit cleanup: waiting interrupt %d, held interrupt %d, context wait %d, timed wait %d\n",
                waiting, holding, context, timed);
        return 1;
    }
    bool interrupts = run(test_interrupt_callback);
    bool affinity = run(test_affinity_of_running_thread);
    bool suspend = run(test_suspend);
    bool signal_all = run(test_signal_all_auto_reset);
    bool signal_twice = run(test_signal_auto_reset_twice);
    bool signal_reset = run(test_signal_then_reset);
    bool signal_kept = run(test_signal_all_then_signal_and_reset) && run(test_signal_keeps_its_waiter) &&
                       run(test_init_with_released_waiter) && run(test_timed_out_wait) &&
                       run(test_expired_wait_takes_no_signal) && run(test_signal_wakes_by_priority);
    bool signal_none = run(test_signal_all_without_waiters);
    bool mutexes = run(test_mutexes_of_ended_threads);
    bool alarm = run(test_periodic_alarm);
    bool rearmed = run(test_alarm_rearmed_by_callback);
    bool exited = run(test_exited_process_threads) && run(test_library_exit) && run(test_display_exit);
    bool paused = run(test_pause_resume_and_exit);
    bool band = run(test_coreinit_system_thread_band) && run(test_coreinit_system_thread_entry);
    bool capacity = run(test_queue_capacity);
    if (!capacity || !interrupts || !affinity || !suspend || !signal_all || !signal_twice || !signal_reset ||
        !signal_kept || !signal_none || !mutexes || !alarm || !rearmed || !exited || !paused || !band)
        return 1;
    puts("threads_test: ok");
}
