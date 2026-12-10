// Host scheduler tests: a process exiting during an audio interrupt or a coreinit context wait, the
// audio interrupt's own OSDisableInterrupts, OSSuspendThread of another thread, mutexes held by an
// ending thread, periodic alarms after a stall, and the host threads of an exited process.
#include "runtime.h"
#include <atomic>
#include <dirent.h>
#include <latch>
#include <sys/mman.h>
#include <sys/wait.h>

inline HleFunction::HleFunction(const char *, ppc_func_t *) {}
#include "../runtime/threads.cpp"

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
void fatal(const char *, ...) { abort(); }
void crash_thread_init() {}
const std::vector<Process *> &processes() {
    static std::vector<Process *> none;
    return none;
}
PPCContext *kernel::running_context() { return nullptr; }
bool kernel::runs_coreinit() { return false; }
bool kernel::exit_process() { return false; }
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
constexpr uint32_t kLockAndReturn = 0x1010, kWaitForever = 0x1014;
constexpr uint32_t kMutexA = 0x30000000, kMutexB = 0x30000100, kMutexC = 0x30000200, kEvent = 0x30000300;
constexpr uint32_t kAlarm = 0x30000400;
constexpr uint64_t kGuestTime = 5000000;
std::atomic<int> g_alarm_fires, g_steps;
std::atomic<bool> g_waited, g_stop_steps;

void get_time(PPCContext *c) { return_u64(c, kGuestTime); }
void alarm_callback(PPCContext *) { g_alarm_fires++; }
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
    case kGetTime: return get_time;
    case kAlarmCallback: return alarm_callback;
    case kSteps: return steps;
    case kLockAndExit: return lock_and_exit;
    case kLockAndReturn: return lock_and_return;
    case kWaitForever: return wait_forever;
    }
    abort();
}
uint32_t hle_address(const char *name) { return strcmp(name, "OSGetTime") == 0 ? kGetTime : 0; }

namespace {

// A process with guest memory and a guest thread for the test's own host thread, on core 1. Its
// threads may outlive the test, so it is never destroyed.
struct TestProcess {
    Process process;
    RecompBundle bundle{};
    GuestThread main;
    TestProcess() {
        process.mem = (uint8_t *)mmap(nullptr, 1ull << 32, PROT_READ | PROT_WRITE,
                                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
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
    usleep(50000);
    test.enter();
    int fires = g_alarm_fires;
    uint64_t next = g_tables->alarms[kAlarm].deadline;
    test.call(impl_OSCancelAlarm, kAlarm);
    test.leave();
    bool aligned = first == kNow + 500, once = fires == 1, moved = next == first + 6 * kPeriod;
    if (!aligned || !once || !moved)
        fprintf(stderr, "periodic alarm: first %llu, fires %d, next %llu\n", (unsigned long long)first, fires,
                (unsigned long long)next);
    return aligned && once && moved;
}

int task_count() {
    int count = 0;
    DIR *tasks = opendir("/proc/self/task");
    while (dirent *entry = readdir(tasks)) count += entry->d_name[0] != '.';
    closedir(tasks);
    return count;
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
        fprintf(stderr, "exited process: host threads %d, then %d, then %d; guest threads left %zu\n", before,
                running, after, threads);
    return running == before + 2 && after == before && !threads;
}

// Runs a test in a child process, so the threads one leaves behind do not affect the next.
bool run(bool (*test)()) {
    fflush(stderr);
    pid_t child = fork();
    if (!child) _exit(test() ? 0 : 1);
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
    bool suspend = run(test_suspend);
    bool mutexes = run(test_mutexes_of_ended_threads);
    bool alarm = run(test_periodic_alarm);
    bool exited = run(test_exited_process_threads);
    if (!interrupts || !suspend || !mutexes || !alarm || !exited) return 1;
    puts("threads_test: ok");
}
