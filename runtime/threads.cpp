// Guest threads and the coreinit synchronization primitives.
#include "display.h"
#include "frame_timeline.h"
#include "guest_fault.h"
#include "gx2.h"
#include "kernel.h"
#include "platform.h"
#include "runtime.h"
#include <algorithm>
#include <array>
#include <csetjmp>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <memory>
#include <pthread.h>
#include <sched.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace {

constexpr size_t kHostStackSize = 256u << 20;
constexpr uint32_t kThreadStructSize = 0x6A0;
constexpr uint32_t kThreadStateOffset = 0x324;
constexpr uint8_t kThreadInactive = 0, kThreadMoribund = 8;

pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
// Threads waiting for each core, and how many.
pthread_cond_t g_core_available[3] = {PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER, PTHREAD_COND_INITIALIZER};
uint32_t g_core_waiters[3];
pthread_cond_t g_interrupt_available = PTHREAD_COND_INITIALIZER;
uint32_t g_interrupt_waiters = 0;
pthread_cond_t g_pause_cond = PTHREAD_COND_INITIALIZER;
std::atomic<bool> g_guest_paused{false};
// Who pauses the guest, under the runtime lock: the menu (guest_set_paused) and the kernel (guest_set_held).
constexpr uint32_t kPausedByMenu = 1, kPausedByKernel = 2;
uint32_t g_pausers = 0;
std::atomic<uint64_t> g_pause_generation{0};
thread_local bool tls_pausable = false;

std::vector<void (*)(bool)> &pause_hooks(bool locked) {
    static std::vector<void (*)(bool)> locked_hooks, unlocked_hooks;
    return locked ? locked_hooks : unlocked_hooks;
}

thread_local GuestThread *tls_thread;
bool is_pausable_thread() { return tls_thread || kernel::running_context() || tls_pausable; }
GuestThread *g_core_owners[3];
// The thread waiting in interrupts_block for each core: no other thread takes the core meanwhile.
GuestThread *g_core_interrupters[3];
// The thread an interrupt took each core from, which gets it back before any other thread.
GuestThread *g_core_preempted[3];

// The thread that has interrupts disabled, guarded by the runtime lock.
GuestThread *g_interrupt_owner;

void interrupts_give(GuestThread *thread) {
    if (g_interrupt_owner != thread) return;
    g_interrupt_owner = nullptr;
    if (g_interrupt_waiters) pthread_cond_broadcast(&g_interrupt_available);
}

// Core ownership is guarded by the runtime lock. A waiting thread also lets interrupts through.
// Waking a guest event waiter on each core handoff makes idle threads repeatedly take and
// release the core even though the event they are waiting on has not changed.
void core_release() {
    GuestThread *thread = tls_thread;
    if (thread && thread->interrupt_depth) interrupts_give(thread);
    if (!thread || !thread->on_core) return;
    for (int core = 0; core < 3; core++) {
        if (g_core_owners[core] != thread) continue;
        g_core_owners[core] = nullptr;
        if (g_core_waiters[core]) pthread_cond_broadcast(&g_core_available[core]);
    }
    thread->on_core = false;
}

// Where the calling host thread ends when its process exits: the bottom of its main function.
thread_local jmp_buf *tls_stop;
thread_local bool tls_holds_g_lock = false;
thread_local bool tls_in_host_callback;

// An HLE can call back into translated code, leaving native frames with cleanup
// obligations on the stack. A fiber may resume that callback on another carrier.
const int install_fault_check = (guest_fault::eligible = [] {
    FiberState *fiber = current_fiber();
    return !sched_holds_lock() && !(fiber ? fiber->in_host_callback : tls_in_host_callback);
}, 0);

void host_thread_ended(Process &process);

// A thread of an ending process stops here for good, without its core or the runtime lock, so
// the process's memory can be released. Its host thread ends. Needs the runtime lock.
void stop_if_exiting() {
    GuestThread *thread = tls_thread;
    if (!thread) return kernel::stop_context_if_exiting();
    if (!thread->process->exiting) return;
    core_release();
    for (int core = 0; core < 3; core++) {
        if (g_core_interrupters[core] != thread && g_core_preempted[core] != thread) continue;
        if (g_core_interrupters[core] == thread) g_core_interrupters[core] = nullptr;
        if (g_core_preempted[core] == thread) g_core_preempted[core] = nullptr;
        pthread_cond_broadcast(&g_core_available[core]);
    }
    thread->blocked_in = "stopped: its process exited";
    jmp_buf *stop = tls_stop;
    if (stop) {
        tls_thread = nullptr;
        host_thread_ended(*thread->process);
    }
    tls_holds_g_lock = false;
    pthread_mutex_unlock(&g_lock);
    // Whatever the skipped frames hold is abandoned with the process.
    if (stop) _longjmp(*stop, 1);
    for (;;) pause();
}

void interrupts_take(GuestThread *thread) {
    while (g_interrupt_owner && g_interrupt_owner != thread) {
        g_interrupt_waiters++;
        pthread_cond_wait(&g_interrupt_available, &g_lock);
        g_interrupt_waiters--;
        stop_if_exiting();
    }
    g_interrupt_owner = thread;
}

bool core_busy(GuestThread *thread) {
    if (thread->core < 0) return false;
    int core = thread->core;
    if (g_core_owners[core] && g_core_owners[core] != thread) return true;
    if (g_core_interrupters[core]) return g_core_interrupters[core] != thread;
    return g_core_preempted[core] && g_core_preempted[core] != thread;
}

void core_acquire() {
    stop_if_exiting();
    GuestThread *thread = tls_thread;
    if (!thread) return;
    while (core_busy(thread)) {
        int core = thread->core;
        g_core_waiters[core]++;
        thread->blocked_in = "waiting for its core";
        pthread_cond_wait(&g_core_available[core], &g_lock);
        thread->blocked_in = nullptr;
        g_core_waiters[core]--;
        stop_if_exiting();
    }
    if (thread->core >= 0) {
        g_core_owners[thread->core] = thread;
        if (g_core_preempted[thread->core] == thread) g_core_preempted[thread->core] = nullptr;
        thread->on_core = true;
    }
    if (thread->interrupt_depth) interrupts_take(thread);
}

// A thread with interrupts enabled hands its core to a waiting interrupt of higher priority, which
// on the console would preempt it.
void yield_to_interrupt() {
    GuestThread *thread = tls_thread;
    if (!thread || !thread->on_core || thread->core < 0 || thread->interrupt_depth) return;
    GuestThread *interrupter = g_core_interrupters[thread->core];
    if (!interrupter || interrupter->priority >= thread->priority) return;
    core_release();
    g_core_preempted[thread->core] = thread;
    core_acquire();
}

void set_affinity(GuestThread *thread, uint32_t mask) {
    mask &= 7;
    thread->core = mask == 1 ? 0 : mask == 2 ? 1 : mask == 4 ? 2 : -1;
    thread->ctx.core = thread->core >= 0 ? (uint32_t)thread->core : mask & 2 ? 1 : mask & 1 ? 0 : 2;
}

struct Mutex {
    GuestThread *owner = nullptr;
    uint32_t count = 0;
    uint32_t waiters = 0;
};
struct Event {
    struct Wait {
        uint64_t id, deadline;
        uint32_t priority;
    };
    bool value = false, automatic = false;
    // The waits no signal has released yet, in the order an auto-reset signal releases them. A signal
    // takes a wait off this list, so it goes to that thread even if others run first.
    std::vector<Wait> waits;
    uint64_t next_wait = 0;
};
struct Semaphore {
    int32_t count = 0;
    uint32_t waiters = 0;
};
struct MessageQueue {
    uint32_t capacity = 0;
    std::deque<std::array<uint8_t, 16>> messages;
    uint32_t waiters = 0;
};
struct Alarm {
    uint64_t deadline = 0, period = 0;
    uint32_t callback = 0, user_data = 0;
    bool armed = false;
};

// A process's threads and synchronization objects, by guest address.
struct ThreadTables {
    std::unordered_map<uint32_t, GuestThread *> threads;
    std::unordered_map<GuestThread *, uint32_t> stack_tops;
    std::unordered_map<GuestThread *, std::vector<Mutex *>> held_mutexes;
    GuestThread *main_thread = nullptr;
    // Per-core default threads. Core 1's is the main thread.
    GuestThread *default_threads[3] = {};
    std::unordered_map<uint32_t, Mutex> mutexes;
    std::unordered_map<uint32_t, uint64_t> cond_generations;
    std::unordered_map<uint32_t, uint64_t> sleep_generations;
    std::unordered_map<uint32_t, Event> events;
    std::unordered_map<uint32_t, Semaphore> semaphores;
    std::unordered_map<uint32_t, MessageQueue> queues;
    std::unordered_map<uint32_t, Alarm> alarms;
    GuestThread *alarm_thread = nullptr;
    uint64_t alarm_next_deadline = UINT64_MAX;
    uint32_t link_sleep_ticks = 0;
    // The guest passes the index back to RecompSystemThreadEntry exactly once.
    std::vector<void (*)(PPCContext *)> coreinit_thread_bodies;
    // The host threads that run its guest threads.
    uint32_t host_threads = 0;
};
ProcessLocal<ThreadTables> g_tables;

uint32_t sleep_ticks_link() {
    uint32_t addr = __atomic_load_n(&g_tables->link_sleep_ticks, __ATOMIC_RELAXED);
    if (__builtin_expect(!addr, 0)) {
        addr = bundle_link("OSSleepTicks");
        __atomic_store_n(&g_tables->link_sleep_ticks, addr, __ATOMIC_RELAXED);
    }
    return addr;
}

// The last host thread of an exited process frees its threads and objects. Needs the runtime lock.
void host_thread_ended(Process &process) {
    ThreadTables &tables = g_tables.of(process);
    if (--tables.host_threads || !process.exiting) return;
    for (auto &[addr, thread] : tables.threads) delete thread;
    tables = ThreadTables{};
    sched_notify(&tables.host_threads);
}

timespec deadline_time(uint64_t wait) {
    timespec at;
    clock_gettime(CLOCK_MONOTONIC, &at);
    uint64_t nanos = at.tv_nsec + (wait % kTicksPerSecond) * 1000000000ull / kTicksPerSecond;
    at.tv_sec += wait / kTicksPerSecond + nanos / 1000000000ull;
    at.tv_nsec = nanos % 1000000000ull;
    return at;
}

// A thread that ends releases the mutexes it holds, as coreinit does for OSMutex and OSFastMutex
// (0x0201BC94, 0x0202C174), and wakes its joiners. Needs the runtime lock.
void finish_thread(GuestThread *thread) {
    thread->finished = true;
    ThreadTables &tables = g_tables.of(*thread->process);
    if (auto it = tables.held_mutexes.find(thread); it != tables.held_mutexes.end()) {
        for (Mutex *mutex : it->second) {
            if (mutex->owner != thread) continue;
            mutex->owner = nullptr;
            mutex->count = 0;
            if (mutex->waiters) sched_notify(mutex);
        }
        it->second.clear();
    }
    core_release();
    sched_notify(thread);
}

void *thread_main(void *arg) {
    [[maybe_unused]] frame_timeline::Guest guest_timer;
    GuestThread *thread = (GuestThread *)arg;
    tls_thread = thread;
    ProcessScope scope(thread->process);
    crash_thread_init();
    jmp_buf stop;
    if (_setjmp(stop)) {
        guest_fault::disarm();
        return nullptr;
    }
    tls_stop = &stop;
    guest_fault::Boundary boundary;
    if (thread->process->recoverable && kernel::crash_process) {
        if (GUEST_FAULT_SETJMP(boundary)) recover_guest_fault();
        guest_fault::arm(boundary, thread->process->bundle, thread->process->mem);
    }
    sched_enter();
    core_acquire();
    ppc_apply_rounding(thread->ctx.fpscr);
    if (thread == g_tables->main_thread) {
        modules_start_static(&thread->ctx);
        kernel::start_process(&thread->ctx);
    }
    sched_leave();
    ppc_lookup(thread->entry)(&thread->ctx);
    guest_fault::disarm();
    sched_enter();
    finish_thread(thread);
    // A title returning from its main function ends its process; in the whole system root goes on.
    if (thread == g_tables->main_thread) {
        if (kernel::exit_process()) stop_if_exiting();
        if (thread->process->recoverable && kernel::crash_process) request_host_exit(int(thread->ctx.r[3]));
    }
    host_thread_ended(*thread->process);
    sched_leave();
    return nullptr;
}

// Needs the runtime lock: the calling process counts the new thread as one of its own.
void spawn_host_thread(void *(*main)(void *), void *arg) {
    g_tables->host_threads++;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, kHostStackSize);
    pthread_t host;
    if (pthread_create(&host, &attr, main, arg) != 0) fatal("cannot create a host thread");
    pthread_detach(host);
}

void start_host_thread(GuestThread *thread) {
    thread->started = true;
    spawn_host_thread(thread_main, thread);
}

void reset_stack(GuestThread *thread) {
    thread->ctx.r[1] = (g_tables->stack_tops[thread] & ~7u) - 0x20;
    st32(thread->ctx.r[1], 0);
}

GuestThread *make_thread(uint32_t addr, uint32_t entry, uint32_t stack_top) {
    GuestThread *thread = new GuestThread;
    thread->process = &current_process();
    thread->addr = addr;
    thread->entry = entry;
    g_tables->stack_tops[thread] = stack_top;
    reset_stack(thread);
    thread->ctx.r[2] = thread->process->bundle->sda2_base;
    thread->ctx.r[13] = thread->process->bundle->sda_base;
    thread->ctx.fpscr = FPSCR_NI;
    // Cafe OS starts threads with GQR2-5 set to unscaled u8, u16, s8 and s16, and code relies on it.
    thread->ctx.gqr[2] = 0x00040004;
    thread->ctx.gqr[3] = 0x00050005;
    thread->ctx.gqr[4] = 0x00060006;
    thread->ctx.gqr[5] = 0x00070007;
    set_affinity(thread, 2);
    thread->ctx.reserve_addr = 0xFFFFFFFFu;
    g_tables->threads[addr] = thread;
    return thread;
}

// OSThread's stack bounds (start, the top, at 0x394 and end at 0x398) and the sentinel coreinit
// puts at the end, which its driver code checks after each callback (0x0200ABF4).
void set_stack_bounds(uint32_t thread, uint32_t top, uint32_t size) {
    st32(thread + 0x394, top);
    st32(thread + 0x398, top - size);
    st32(top - size, 0xDEADBABE);
}

GuestThread *thread_at(uint32_t addr) {
    auto found = g_tables->threads.find(addr);
    return found == g_tables->threads.end() ? nullptr : found->second;
}

GuestThread *make_system_thread(const char *name, uint32_t entry) {
    constexpr uint32_t stack_size = 0x40000;
    uint32_t stack = system_arena().alloc(stack_size, 16);
    GuestThread *thread = make_thread(system_arena().alloc(kThreadStructSize, 8), entry, stack + stack_size);
    thread->name = name;
    set_affinity(thread, 7);
    return thread;
}

// Core 0 and 2 have an idle thread for OSRunThread, created on first use.
GuestThread *default_thread(uint32_t core) {
    if (core > 2) return nullptr;
    if (core == 1) return g_tables->main_thread;
    if (!g_tables->default_threads[core]) {
        constexpr uint32_t stack_size = 0x100000;
        uint32_t stack = system_arena().alloc(stack_size, 16);
        uint32_t addr = system_arena().alloc(kThreadStructSize, 8);
        memset(MEM(addr), 0, kThreadStructSize);
        set_stack_bounds(addr, stack + stack_size, stack_size);
        GuestThread *thread = make_thread(addr, 0, stack + stack_size);
        thread->name = "default core " + std::to_string(core);
        set_affinity(thread, 1u << core);
        g_tables->default_threads[core] = thread;
    }
    return g_tables->default_threads[core];
}

void remove_held_mutex(GuestThread *thread, Mutex *mutex) {
    auto it = g_tables->held_mutexes.find(thread);
    if (it == g_tables->held_mutexes.end()) return;
    auto &held = it->second;
    for (size_t i = held.size(); i-- > 0;) {
        if (held[i] == mutex) {
            held[i] = held.back();
            held.pop_back();
            return;
        }
    }
}

void lock_mutex(uint32_t addr) {
    Mutex &mutex = g_tables->mutexes[addr];
    while (mutex.owner && mutex.owner != tls_thread) {
        mutex.waiters++;
        sched_wait(&mutex);
        mutex.waiters--;
    }
    if (mutex.owner != tls_thread) {
        mutex.owner = tls_thread;
        g_tables->held_mutexes[tls_thread].push_back(&mutex);
    }
    mutex.count++;
}

bool try_lock_mutex(uint32_t addr) {
    Mutex &mutex = g_tables->mutexes[addr];
    if (mutex.owner && mutex.owner != tls_thread) return false;
    if (mutex.owner != tls_thread) {
        mutex.owner = tls_thread;
        g_tables->held_mutexes[tls_thread].push_back(&mutex);
    }
    mutex.count++;
    return true;
}

void unlock_mutex(uint32_t addr) {
    Mutex &mutex = g_tables->mutexes[addr];
    if (mutex.owner != tls_thread) return;
    if (--mutex.count == 0) {
        mutex.owner = nullptr;
        remove_held_mutex(tls_thread, &mutex);
        if (mutex.waiters) sched_notify(&mutex);
    }
}

// Returns false when the deadline, if there is one, passed before a signal released this thread.
bool wait_event(Event &event, uint64_t deadline = UINT64_MAX) {
    const uint64_t id = event.next_wait++;
    const uint32_t priority = tls_thread ? tls_thread->priority : 16;
    if (!event.value) {
        // By priority and then arrival, as coreinit queues threads (0x0202071C).
        event.waits.insert(std::ranges::upper_bound(event.waits, priority, {}, &Event::Wait::priority),
                           {id, deadline, priority});
        for (bool waited = true; waited;) {
            if (deadline == UINT64_MAX) sched_wait(&event);
            else waited = sched_wait_until(deadline, &event);
            const auto wait = std::ranges::find(event.waits, id, &Event::Wait::id);
            if (wait == event.waits.end()) return true;
            if (!waited) event.waits.erase(wait);
        }
        if (!event.value) return false;
    }
    if (event.automatic) event.value = false;
    return true;
}

// As OSSignalEvent (0x02014D38) and OSSignalEventAll: a signaled event stays as it is, and an
// auto-reset one becomes signaled only when no thread takes the signal. A wait that has timed out
// takes none, though its thread may not have run since.
void signal_event(Event &event, bool all) {
    if (event.value) return;
    const uint64_t now = os_ticks();
    const auto live = [&](const Event::Wait &wait) { return wait.deadline > now; };
    size_t released = 0;
    if (all || !event.automatic) {
        released = std::erase_if(event.waits, live);
    } else if (const auto wait = std::ranges::find_if(event.waits, live); wait != event.waits.end()) {
        event.waits.erase(wait);
        released = 1;
    }
    event.value = !event.automatic || !released;
    if (released) sched_notify(&event);
}

// The first time after now in the series start + n * period.
uint64_t next_period(uint64_t start, uint64_t period, uint64_t now) {
    return start > now ? start : start + ((now - start) / period + 1) * period;
}

// Runs due alarm callbacks. Alarms fire on their own guest thread.
void *alarm_main(void *arg) {
    [[maybe_unused]] frame_timeline::Guest guest_timer;
    GuestThread *thread = (GuestThread *)arg;
    tls_thread = thread;
    ProcessScope scope(thread->process);
    crash_thread_init();
    platform::set_precise_timers();
    jmp_buf stop;
    if (_setjmp(stop)) return nullptr;
    tls_stop = &stop;
    ppc_apply_rounding(thread->ctx.fpscr);
    sched_enter();
    std::vector<uint32_t> due;
    for (;;) {
        auto &alarms = g_tables->alarms;
        uint64_t now = os_ticks(), next = UINT64_MAX;
        due.clear();
        for (auto &[addr, alarm] : alarms) {
            if (!alarm.armed) continue;
            if (alarm.deadline <= now) due.push_back(addr);
            else next = std::min(next, alarm.deadline);
        }
        for (uint32_t addr : due) {
            Alarm &alarm = alarms[addr];
            // An earlier callback can have cancelled it or moved it to a later time.
            if (!alarm.armed || alarm.deadline > now) continue;
            // A periodic alarm skips the periods it missed, as coreinit moves it to the next period
            // boundary after now (0x2003A20).
            if (alarm.period) alarm.deadline = next_period(alarm.deadline, alarm.period, now);
            else alarm.armed = false;
            uint32_t callback = alarm.callback;
            sched_leave();
            guest_call(&thread->ctx, callback, addr, 0);
            sched_enter();
        }
        if (!due.empty()) continue;
        g_tables->alarm_next_deadline = next;
        if (next == UINT64_MAX) sched_wait(&alarms);
        else if (guest_clock::enabled()) {
            sched_wait_host_ticks(guest_clock::timer_wait_ticks(next, now), &alarms);
            guest_clock::maybe_advance_idle(next);
        } else {
            sched_wait_until(next, &alarms);
        }
        g_tables->alarm_next_deadline = 0;
    }
    return nullptr;
}

void arm_alarm(uint32_t addr, uint64_t deadline, uint64_t period, uint32_t callback) {
    Alarm &alarm = g_tables->alarms[addr];
    alarm.deadline = deadline;
    alarm.period = period;
    alarm.callback = callback;
    alarm.armed = true;
    if (!g_tables->alarm_thread) {
        g_tables->alarm_next_deadline = 0;
        g_tables->alarm_thread = make_system_thread("alarms", 0);
        g_tables->alarm_thread->started = true;
        spawn_host_thread(alarm_main, g_tables->alarm_thread);
        return;
    }
    if (deadline < g_tables->alarm_next_deadline) {
        g_tables->alarm_next_deadline = 0;
        sched_notify(&g_tables->alarms);
    }
}

} // namespace

GuestThread *current_thread() { return tls_thread; }

namespace {
// The guest object a wait key belongs to.
std::string describe_wait_key(const ThreadTables &tables, const void *key) {
    char text[96];
    auto find = [&](auto &objects, const char *kind) {
        for (auto &[addr, object] : objects)
            if ((const void *)&object == key) {
                snprintf(text, sizeof text, "%s %08X", kind, addr);
                return true;
            }
        return false;
    };
    if (!key) return "any notification";
    for (auto &[addr, mutex] : tables.mutexes)
        if ((const void *)&mutex == key) {
            const char *owner = !mutex.owner                ? "nobody"
                                : mutex.owner->name.empty() ? "unnamed"
                                                            : mutex.owner->name.c_str();
            snprintf(text, sizeof text, "mutex %08X held by %s", addr, owner);
            return text;
        }
    for (auto &[addr, thread] : tables.threads)
        if ((const void *)thread == key) {
            snprintf(text, sizeof text, "thread %08X", addr);
            return text;
        }
    if (find(tables.events, "event") || find(tables.semaphores, "semaphore") || find(tables.queues, "message queue") ||
        find(tables.cond_generations, "condition") || find(tables.sleep_generations, "thread queue"))
        return text;
    if (key == &tables.alarms) return "alarms";
    snprintf(text, sizeof text, "host object %p", key);
    return text;
}
} // namespace

// Reads shared state without the runtime lock when another thread holds it, since a crashing
// thread may hold it itself.
void threads_for_each(void (*visit)(GuestThread *thread, const char *state)) {
    bool locked = pthread_mutex_trylock(&g_lock) == 0;
    for (Process *process : processes()) {
        const ThreadTables &tables = g_tables.of(*process);
        for (auto &[addr, thread] : tables.threads) {
            std::string state;
            if (thread->finished) state = "finished";
            else if (!thread->started) state = "not started";
            else if (thread->suspend_count) state = "suspended";
            else if (!thread->blocked_in) state = thread->on_core ? "running" : "running, off core";
            else if (strcmp(thread->blocked_in, "waiting") == 0)
                state = "waiting on " + describe_wait_key(tables, thread->wait_key);
            else state = thread->blocked_in;
            visit(thread, state.c_str());
        }
    }
    if (locked) pthread_mutex_unlock(&g_lock);
}

namespace {
// The calling thread's interrupt depth before interrupts_block, which raises it as an interrupt on
// the console runs with interrupts disabled.
thread_local uint32_t tls_unblocked_depth;
} // namespace

void interrupts_block() {
    GuestThread *thread = tls_thread;
    if (thread->core >= 0) g_core_interrupters[thread->core] = thread;
    core_acquire();
    if (thread->core >= 0) g_core_interrupters[thread->core] = nullptr;
    interrupts_take(thread);
    tls_unblocked_depth = thread->interrupt_depth;
    thread->interrupt_depth = 1;
}
void interrupts_unblock() {
    GuestThread *thread = tls_thread;
    thread->interrupt_depth = tls_unblocked_depth;
    if (!thread->interrupt_depth) interrupts_give(thread);
    core_release();
}

namespace {
struct SystemThreadStart {
    GuestThread *thread;
    void (*body)(PPCContext *);
};
void *system_thread_main(void *arg) {
    [[maybe_unused]] frame_timeline::Guest guest_timer;
    std::unique_ptr<SystemThreadStart> start((SystemThreadStart *)arg);
    tls_thread = start->thread;
    ProcessScope scope(start->thread->process);
    crash_thread_init();
    jmp_buf stop;
    if (_setjmp(stop)) return nullptr;
    tls_stop = &stop;
    ppc_apply_rounding(start->thread->ctx.fpscr);
    start->body(&start->thread->ctx);
    sched_enter();
    host_thread_ended(*start->thread->process);
    sched_leave();
    return nullptr;
}

void start_coreinit_thread(const char *name, void (*body)(PPCContext *), int core, uint32_t priority) {
    PPCContext *c = kernel::running_context();
    if (!c) fatal("system thread %s started outside a context", name);
    constexpr uint32_t kStackSize = 0x40000, kAffinityAny = 7, kDetached = 8;
    uint32_t stack = system_arena().alloc(kStackSize, 16), thread = system_arena().alloc(kThreadStructSize, 8);
    uint32_t label = system_arena().alloc(strlen(name) + 1, 4);
    strcpy((char *)MEM(label), name);
    uint32_t index = g_tables->coreinit_thread_bodies.size();
    g_tables->coreinit_thread_bodies.push_back(body);
    uint32_t create = bundle_link("OSCreateThreadType");
    uint32_t set_name = bundle_link("OSSetThreadName");
    uint32_t resume = bundle_link("OSResumeThread"), entry = hle_address("RecompSystemThreadEntry");
    uint32_t arguments[8];
    memcpy(arguments, &c->r[3], sizeof arguments);
    sched_leave();
    // Create host system threads (Latte CP, vsync, audio) as type 1 (App IO, internal priorities
    // 32..63) rather than type 2 (App, 64..95). During process exit coreinit's OSDrivers_Done
    // calls __OSSetMaxSchedulingBand(1) (0x02025308), which stops all type 2 threads before
    // GX2Driver_OnReleaseForeground runs GX2DrawDone (Latte CP) and GX2WaitForVsync (vsync).
    constexpr uint32_t kTypeAppIo = 1;
    c->r[7] = stack + kStackSize;
    c->r[8] = kStackSize;
    c->r[9] = priority;
    c->r[10] = (core >= 0 ? 1u << core : kAffinityAny) | kDetached;
    // OSCreateThreadType(thread, entry, argc, argv, stack top, stack size, priority, attr, type)
    uint32_t old_sp = c->r[1], sp = old_sp - 16;
    st32(sp, old_sp);
    st32(sp + 8, kTypeAppIo);
    c->r[1] = sp;
    uint32_t ok = guest_call(c, create, thread, entry, index, 0);
    c->r[1] = old_sp;
    if (!ok) fatal("cannot create system thread %s", name);
    guest_call(c, set_name, thread, label);
    guest_call(c, resume, thread);
    sched_enter();
    memcpy(&c->r[3], arguments, sizeof arguments);
}
} // namespace

// The entry of a system thread on the recompiled coreinit.
static HleInternal internal_system_thread_entry("RecompSystemThreadEntry");
HLE_UNLOCKED(RecompSystemThreadEntry) {
    // The entry's address and argument are in guest memory: a guest call must not end the host or
    // start a second service loop.
    void (*body)(PPCContext *) = nullptr;
    sched_enter();
    if (ARG(0) < g_tables->coreinit_thread_bodies.size())
        body = std::exchange(g_tables->coreinit_thread_bodies[ARG(0)], nullptr);
    sched_leave();
    if (body) body(c);
}

struct HostWorkerStart {
    Process *process;
    void (*body)(Process *);
    void (*wake)(Process *);
};
static std::vector<HostWorkerStart *> host_workers;
static bool shutting_down;

void *host_worker_main(void *arg) {
    std::unique_ptr<HostWorkerStart> start((HostWorkerStart *)arg);
    ProcessScope scope(start->process);
    crash_thread_init();
    start->body(start->process);
    sched_enter();
    std::erase(host_workers, start.get());
    sched_notify(&host_workers);
    host_thread_ended(*start->process);
    sched_leave();
    return nullptr;
}

bool start_host_worker(const char *, void (*body)(Process *), void (*wake)(Process *)) {
    if (shutting_down) request_host_exit(0);
    auto *worker = new HostWorkerStart{&current_process(), body, wake};
    host_workers.push_back(worker);
    spawn_host_thread(host_worker_main, worker);
    return true;
}

void start_system_thread(const char *name, void (*body)(PPCContext *), int core, uint32_t priority) {
    if (kernel::runs_coreinit()) return start_coreinit_thread(name, body, core, priority);
    GuestThread *thread = make_system_thread(name, 0);
    if (core >= 0) set_affinity(thread, 1u << core);
    thread->priority = priority;
    thread->started = true;
    spawn_host_thread(system_thread_main, new SystemThreadStart{thread, body});
}

void system_thread_sleep(PPCContext *c, std::chrono::nanoseconds duration) {
    if (duration.count() <= 0) return;
    if (!kernel::runs_coreinit()) {
        if (guest_clock::enabled()) {
            static int system_sleep_key;
            uint64_t ns = (uint64_t)duration.count();
            const uint64_t frame_ticks = guest_clock::max_frame_ticks();
            uint64_t ticks =
                ns >= 1'000'000'000ull ? frame_ticks : std::max<uint64_t>(1, ns * kTicksPerSecond / 1'000'000'000ull);
            sched_enter();
            sched_wait_host_ticks(std::min(ticks, frame_ticks), &system_sleep_key);
            sched_leave();
            return;
        }
        return std::this_thread::sleep_for(duration);
    }
    uint64_t ticks = (uint64_t)duration.count() * kTicksPerSecond / 1000000000u;
    guest_call(c, sleep_ticks_link(), (uint32_t)(ticks >> 32), (uint32_t)ticks);
}

void system_thread_sleep_host(PPCContext *c, std::chrono::nanoseconds duration) {
    if (!kernel::runs_coreinit() || guest_clock::enabled()) return system_thread_sleep(c, duration);
    if (duration.count() <= 0) return;
    static int host_sleep_key;
    const uint64_t until = guest_clock::host_ticks() + (uint64_t)duration.count() * kTicksPerSecond / 1000000000u;
    sched_enter();
    // The first wait on a core only prepares its event.
    for (uint64_t now; !current_process().exiting && (now = guest_clock::host_ticks()) < until;)
        kernel::wait_event(c, &host_sleep_key, until - now);
    sched_leave();
}

const char *thread_label() {
    static thread_local char label[64];
    if (!tls_thread) return "host";
    if (!tls_thread->name.empty()) return tls_thread->name.c_str();
    snprintf(label, sizeof label, "thread@%08X", tls_thread->entry);
    return label;
}

namespace {
void check_host_wait() {
    if (auto *c = kernel::running_context(); c && host_function(c))
        fatal("%s waits in host code, which keeps its core from coreinit's threads", host_function(c));
}
} // namespace

thread_local const char *tls_host_function;

namespace {
// A thread that OSSuspendThread suspended from another thread stops at its next runtime entry or
// wakeup with interrupts enabled. Needs the runtime lock.
bool held_by_suspend(const GuestThread *thread) {
    return thread && thread->suspend_count && thread->started && !thread->finished && !thread->interrupt_depth &&
           g_interrupt_owner != thread;
}
void wait_while_suspended();
void wait_while_paused() {
    if (!g_guest_paused.load(std::memory_order_acquire) || !is_pausable_thread()) return;
    while (g_guest_paused.load(std::memory_order_acquire) && !shutting_down &&
           (!tls_process || !tls_process->exiting.load(std::memory_order_acquire))) {
        pthread_cond_wait(&g_pause_cond, &g_lock);
    }
    stop_if_exiting();
}
} // namespace

void sched_mark_pausable() { tls_pausable = true; }
bool guest_is_paused() { return g_guest_paused.load(std::memory_order_acquire); }
uint64_t guest_pause_generation() { return g_pause_generation.load(std::memory_order_acquire); }

void guest_on_pause(void (*callback)(bool paused), bool locked) {
    pthread_mutex_lock(&g_lock);
    pause_hooks(locked).push_back(callback);
    pthread_mutex_unlock(&g_lock);
}

static void set_pausers(uint32_t clear, uint32_t set) {
    // One change at a time, so that the unlocked hooks of two threads run in the order of the changes.
    static std::mutex changing;
    std::lock_guard change(changing);
    std::vector<void (*)(bool)> unlocked;
    pthread_mutex_lock(&g_lock);
    g_pausers = (g_pausers & ~clear) | set;
    const bool paused = g_pausers != 0;
    if (shutting_down || g_guest_paused.load(std::memory_order_relaxed) == paused) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    g_guest_paused.store(paused, std::memory_order_release);
    if (paused) g_pause_generation.fetch_add(1, std::memory_order_acq_rel);
    for (auto fn : pause_hooks(true)) fn(paused);
    if (!paused) pthread_cond_broadcast(&g_pause_cond);
    unlocked = pause_hooks(false);
    pthread_mutex_unlock(&g_lock);
    for (auto fn : unlocked) fn(paused);
}

void guest_set_paused(bool paused) { set_pausers(kPausedByMenu, paused ? kPausedByMenu : 0); }
void guest_set_held(bool held) { set_pausers(kPausedByKernel, held ? kPausedByKernel : 0); }

// A host function that calls guest code between these can go on to another carrier. On ARM64 the compiler keeps the
// address of a thread-local variable in a register, so it must not see into them.
CARRIER_ACCESS void sched_enter() {
    pthread_mutex_lock(&g_lock);
    tls_holds_g_lock = true;
    stop_if_exiting();
    wait_while_paused();
    if (held_by_suspend(tls_thread)) {
        core_release();
        wait_while_suspended();
        core_acquire();
    }
    yield_to_interrupt();
}
CARRIER_ACCESS void sched_leave() {
    tls_holds_g_lock = false;
    pthread_mutex_unlock(&g_lock);
}
CARRIER_ACCESS bool sched_unlock_raw() {
    if (!tls_holds_g_lock) return false;
    tls_holds_g_lock = false;
    pthread_mutex_unlock(&g_lock);
    return true;
}
CARRIER_ACCESS void sched_relock_raw(bool was_locked) {
    if (!was_locked) return;
    pthread_mutex_lock(&g_lock);
    tls_holds_g_lock = true;
}
CARRIER_ACCESS bool sched_holds_lock() { return tls_holds_g_lock; }

namespace {
// A thread blocked in sched_wait. Each has its own condition and links into a per-key list so a
// notification wakes only the threads waiting on its key in O(woken) time.
struct Waiter {
    pthread_cond_t cond;
    const void *key = nullptr;
    Waiter *prev = nullptr, *next = nullptr;
    bool in_list = false;
    Waiter() { platform::cond_init_monotonic(&cond); }
    ~Waiter() { pthread_cond_destroy(&cond); }
};
struct WaiterList {
    Waiter *head = nullptr, *tail = nullptr;
};
thread_local Waiter tls_waiter;
std::unordered_map<const void *, WaiterList> g_waiter_map;

void add_waiter(Waiter *waiter, const void *key) {
    waiter->key = key;
    WaiterList &list = g_waiter_map[key];
    waiter->prev = list.tail;
    waiter->next = nullptr;
    if (list.tail) list.tail->next = waiter;
    else list.head = waiter;
    list.tail = waiter;
    waiter->in_list = true;
}

void forget_waiter(Waiter *waiter) {
    if (!waiter->in_list) return;
    if (auto it = g_waiter_map.find(waiter->key); it != g_waiter_map.end()) {
        WaiterList &list = it->second;
        if (waiter->prev) waiter->prev->next = waiter->next;
        else list.head = waiter->next;
        if (waiter->next) waiter->next->prev = waiter->prev;
        else list.tail = waiter->prev;
        if (!list.head) g_waiter_map.erase(it);
    }
    waiter->prev = waiter->next = nullptr;
    waiter->in_list = false;
}

bool wait_on(const void *key, const timespec *deadline) {
    check_host_wait();
    Waiter &waiter = tls_waiter;
    add_waiter(&waiter, key);
    core_release();
    if (tls_thread) {
        tls_thread->blocked_in = "waiting";
        tls_thread->wait_key = key;
    }
    int rc = deadline ? platform::cond_wait_until(&waiter.cond, &g_lock, *deadline)
                      : pthread_cond_wait(&waiter.cond, &g_lock);
    if (tls_thread) tls_thread->blocked_in = nullptr;
    forget_waiter(&waiter);
    stop_if_exiting();
    wait_while_paused();
    wait_while_suspended();
    core_acquire();
    return rc == ETIMEDOUT;
}

// Without its core, until OSResumeThread notifies the thread.
void wait_while_suspended() {
    Waiter &waiter = tls_waiter;
    while (held_by_suspend(tls_thread)) {
        add_waiter(&waiter, tls_thread);
        pthread_cond_wait(&waiter.cond, &g_lock);
        forget_waiter(&waiter);
        stop_if_exiting();
    }
}
} // namespace

void sched_wait(const void *key) { wait_on(key, nullptr); }

void sched_notify(const void *key) {
    if (key) {
        auto it = g_waiter_map.find(key);
        if (it == g_waiter_map.end()) return;
        Waiter *waiter = it->second.head;
        g_waiter_map.erase(it);
        while (waiter) {
            Waiter *next = waiter->next;
            waiter->prev = waiter->next = nullptr;
            waiter->in_list = false;
            pthread_cond_signal(&waiter->cond);
            waiter = next;
        }
        return;
    }
    for (auto &[k, list] : g_waiter_map) {
        Waiter *waiter = list.head;
        while (waiter) {
            Waiter *next = waiter->next;
            waiter->prev = waiter->next = nullptr;
            waiter->in_list = false;
            pthread_cond_signal(&waiter->cond);
            waiter = next;
        }
    }
    g_waiter_map.clear();
}

void wake_threads_for_exit() {
    for (auto *worker : host_workers)
        if (worker->process->exiting) worker->wake(worker->process);
    sched_notify();
    for (pthread_cond_t &available : g_core_available) pthread_cond_broadcast(&available);
    pthread_cond_broadcast(&g_interrupt_available);
    pthread_cond_broadcast(&g_pause_cond);
}

bool sched_wait_until(uint64_t deadline, const void *key) {
    uint64_t now = os_ticks();
    if (now >= deadline) return false;
    timespec at = deadline_time(guest_clock::host_wait_ticks(deadline - now));
    wait_on(key, &at);
    return true;
}

bool sched_wait_host_ticks(uint64_t wait_ticks, const void *key) {
    timespec at = deadline_time(wait_ticks);
    return wait_on(key, &at);
}

void wake_alarms() {
    for (Process *process : processes()) {
        if (!process->exiting) sched_notify(&g_tables.of(*process).alarms);
    }
}

bool hle_wait_until(PPCContext *c, uint64_t deadline) {
    if (!kernel::runs_coreinit()) return sched_wait_until(deadline);
    uint64_t now = os_ticks();
    if (now >= deadline) return false;
    uint32_t sleep_fn = sleep_ticks_link();
    sched_leave();
    guest_call(c, sleep_fn, (uint32_t)((deadline - now) >> 32), (uint32_t)(deadline - now));
    sched_enter();
    return true;
}

void sched_sleep(uint64_t ticks) {
    check_host_wait();
    timespec duration;
    duration.tv_sec = ticks / kTicksPerSecond;
    duration.tv_nsec = (ticks % kTicksPerSecond) * 1000000000ull / kTicksPerSecond;
    core_release();
    if (tls_thread) tls_thread->blocked_in = "sleeping";
    sched_leave();
    nanosleep(&duration, nullptr);
    sched_enter();
    if (tls_thread) tls_thread->blocked_in = nullptr;
    core_acquire();
}

uint32_t guest_call(PPCContext *c, uint32_t addr, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {
    c->r[3] = a0;
    c->r[4] = a1;
    c->r[5] = a2;
    c->r[6] = a3;
    const char *outer = host_function(c);
    bool &nested = c->fiber ? static_cast<FiberState *>(c->fiber)->in_host_callback : tls_in_host_callback;
    const bool was_nested = nested;
    nested = true;
    host_function(c) = nullptr;
    ppc_lookup(addr)(c);
    host_function(c) = outer;
    nested = was_nested;
    return c->r[3];
}

namespace {
// The calling process's main thread, which runs the program's entry point.
GuestThread *create_main_thread(uint32_t entry) {
    // At least 256 KiB: frd declares 64 KiB but its main thread runs a function with a 125 KiB
    // frame, which faults below a smaller stack here.
    uint32_t stack_size = std::max(current_bundle().stack_size, 0x40000u);
    uint32_t stack = system_arena().alloc(stack_size, 16);
    uint32_t addr = system_arena().alloc(kThreadStructSize, 8);
    set_stack_bounds(addr, stack + stack_size, stack_size);
    GuestThread *thread = make_thread(addr, entry, stack + stack_size);
    thread->name = "main";
    g_tables->main_thread = thread;
    return thread;
}
} // namespace

void stop_thread_if_exiting() { stop_if_exiting(); }

// Back on the host thread's own stack, outside the signal handler. Lock without
// waiting for a paused game. Another core may already have initiated the exit.
[[noreturn]] void recover_guest_fault() {
    guest_fault::disarm();
    sched_relock_raw(true);
    if (!current_process().exiting) {
        auto report = guest_fault::report();
        kernel::crash_process(report.message.c_str(), report.path.c_str());
    }
    stop_if_exiting();
    fatal("the scheduler could not stop a faulted title");
}

bool wait_threads_stopped(Process &process) {
    uint64_t instance = process.instance;
    ThreadTables &tables = g_tables.of(process);
    while (tables.host_threads) {
        sched_wait(&tables.host_threads);
        if (!process_by_instance(instance)) return false;
    }
    return true;
}

void start_program(Process *process) {
    ProcessScope scope(process);
    if (kernel::runs_coreinit()) return kernel::start_cores();
    start_host_thread(create_main_thread(current_bundle().entry));
}

void threads_start_main(uint32_t entry) {
    if (kernel::runs_coreinit()) {
        sched_enter();
        kernel::start_cores();
        sched_leave();
        return;
    }
    GuestThread *thread = create_main_thread(entry);
    sched_enter();
    start_host_thread(thread);
    sched_leave();
    // The main thread owns the window; another host thread waits for the program to end.
    std::thread([thread] {
        sched_enter();
        while (!thread->finished) sched_wait(thread);
        sched_leave();
        display::quit((int)thread->ctx.r[3]);
    }).detach();
}

[[noreturn]] void request_host_exit(int status) {
    if (tls_process && tls_process->recoverable && kernel::crash_process) {
        kernel::crash_process(status ? "The guest exited with a failure." : "", "");
        stop_if_exiting();
        fatal("the scheduler could not stop an exiting title");
    }
    display::quit(status);
    core_release();
    sched_leave();
    for (;;) pause();
}

void threads_run_display() {
    bool user_quit = false;
    int status = display::run(&user_quit);
    // Resume before taking the lock so the unlocked hooks (audio, IOSU clock) also run.
    set_pausers(kPausedByMenu | kPausedByKernel, 0);
    sched_enter();
    if (user_quit) {
        if (Process *title = kernel::request_power_off()) {
            const timespec deadline = deadline_time(2 * kTicksPerSecond);
            while (!title->exiting && !wait_on(title, &deadline)) {}
            if (!title->exiting) log_line("Timed out waiting for the foreground title to exit");
        }
    }
    // Exit handlers release the renderer: keep guest threads out of the runtime meanwhile.
    shutting_down = true;
    for (Process *process : processes()) process->exiting = true;
    while (!host_workers.empty()) {
        for (auto *worker : host_workers) worker->process->exiting = true;
        wake_threads_for_exit();
        sched_wait(&host_workers);
    }
    sync_files_at_exit();
    if (!gx2::finish_renderer() && !status) status = 1;
    exit(status);
}

HLE(OSCreateThread) {
    uint32_t stack_top = ARG(4);
    GuestThread *thread = make_thread(ARG(0), ARG(1), stack_top);
    thread->ctx.r[3] = ARG(2);
    thread->ctx.r[4] = ARG(3);
    thread->priority = ARG(6);
    thread->suspend_count = 1;
    // Without an affinity in the attributes, a thread runs on its creator's core.
    uint32_t attributes = c->r[10];
    if (attributes & 7) set_affinity(thread, attributes);
    else thread->core = tls_thread->core, thread->ctx.core = tls_thread->ctx.core;
    memset(MEM(ARG(0)), 0, kThreadStructSize);
    set_stack_bounds(ARG(0), stack_top, ARG(5));
    RETURN(1);
}
// OSCreateThread with a thread type, the ninth argument, which nothing here tells apart.
HLE(__OSCreateThreadType) { impl_OSCreateThread(c); }

HLE(OSResumeThread) {
    GuestThread *thread = thread_at(ARG(0));
    if (!thread) RETURN(0);
    uint32_t previous = thread->suspend_count;
    if (thread->suspend_count && --thread->suspend_count == 0) {
        if (!thread->started) start_host_thread(thread);
        sched_notify(thread);
    }
    RETURN(previous);
}

HLE(OSGetDefaultThread) {
    GuestThread *thread = default_thread(ARG(0));
    RETURN(thread ? thread->addr : 0);
}

// Runs a function on an idle thread, as the console does for the default threads of cores 0 and 2.
HLE(OSRunThread) {
    GuestThread *thread = thread_at(ARG(0));
    if (!thread || (thread->started && !thread->finished)) RETURN(0);
    thread->entry = ARG(1);
    thread->ctx.r[3] = ARG(2);
    thread->ctx.r[4] = ARG(3);
    reset_stack(thread);
    thread->finished = false;
    thread->suspend_count = 0;
    start_host_thread(thread);
    sched_notify(thread);
    RETURN(1);
}

HLE(OSSuspendThread) {
    GuestThread *thread = thread_at(ARG(0));
    if (!thread) RETURN(0xFFFFFFFFu);
    uint32_t previous = thread->suspend_count++;
    if (thread == tls_thread)
        while (thread->suspend_count) sched_wait(thread);
    RETURN(previous);
}

HLE(OSJoinThread) {
    GuestThread *thread = thread_at(ARG(0));
    uint32_t exit_value = ARG(1);
    if (!thread) RETURN(0);
    while (!thread->finished) sched_wait(thread);
    if (exit_value) st32(exit_value, thread->ctx.r[3]);
    RETURN(1);
}

HLE(OSExitThread) {
    tls_thread->ctx.r[3] = ARG(0);
    finish_thread(tls_thread);
    if (tls_thread == g_tables->main_thread && tls_thread->process->recoverable && kernel::crash_process) {
        if (kernel::exit_process()) stop_if_exiting();
        request_host_exit(int(tls_thread->ctx.r[3]));
    }
    if (tls_stop) host_thread_ended(*tls_thread->process);
    sched_leave();
    pthread_exit(nullptr);
}

HLE(OSIsThreadTerminated) {
    uint32_t addr = ARG(0);
    if (GuestThread *thread = thread_at(addr)) RETURN(thread->finished);
    if (!addr) RETURN(0);
    // Titles may check an inactive OSThread record before calling OSCreateThread.
    uint8_t state = ld8(addr + kThreadStateOffset);
    RETURN(state == kThreadInactive || state == kThreadMoribund);
}

HLE_UNLOCKED(OSGetCurrentThread) { RETURN(tls_thread->addr); }
HLE(OSGetThreadPriority) {
    GuestThread *thread = thread_at(ARG(0));
    RETURN(thread ? thread->priority : 16);
}
HLE(OSSetThreadPriority) {
    if (GuestThread *thread = thread_at(ARG(0))) thread->priority = ARG(1);
    RETURN(1);
}
HLE(OSSetThreadAffinity) {
    GuestThread *thread = thread_at(ARG(0));
    if (!thread) RETURN(0);
    if (thread == tls_thread) core_release();
    set_affinity(thread, ARG(1));
    if (thread == tls_thread) core_acquire();
    else
        for (pthread_cond_t &available : g_core_available) pthread_cond_broadcast(&available);
    RETURN(1);
}
HLE_UNLOCKED(OSGetCoreId) { RETURN(c->core); }
HLE_UNLOCKED(OSGetMainCoreId) { RETURN(1); }
HLE_UNLOCKED(OSIsMainCore) { RETURN(c->core == 1); }
// Disabling interrupts is used as a lock against interrupt handlers, here the audio callback.
HLE(OSDisableInterrupts) {
    bool were_enabled = tls_thread->interrupt_depth == 0;
    interrupts_take(tls_thread);
    tls_thread->interrupt_depth++;
    RETURN(were_enabled);
}
HLE(OSRestoreInterrupts) {
    bool were_enabled = tls_thread->interrupt_depth == 0;
    if (ARG(0)) {
        tls_thread->interrupt_depth = 0;
        interrupts_give(tls_thread);
    }
    RETURN(were_enabled);
}
HLE(OSEnableInterrupts) {
    bool were_enabled = tls_thread->interrupt_depth == 0;
    tls_thread->interrupt_depth = 0;
    interrupts_give(tls_thread);
    RETURN(were_enabled);
}

HLE(OSSetThreadName) {
    if (GuestThread *thread = thread_at(ARG(0))) thread->name = guest_string(ARG(1));
}

HLE_UNLOCKED(OSGetThreadSpecific) { RETURN(ARG(0) < 16 ? tls_thread->specific[ARG(0)] : 0); }
HLE_UNLOCKED(OSSetThreadSpecific) {
    if (ARG(0) < 16) tls_thread->specific[ARG(0)] = ARG(1);
}

HLE(OSYieldThread) {
    GuestThread *thread = tls_thread;
    if (thread && thread->on_core && thread->core >= 0 && g_core_waiters[thread->core] > 0) {
        core_release();
        sched_leave();
        sched_yield();
        sched_enter();
        core_acquire();
    } else {
        sched_leave();
        sched_yield();
        sched_enter();
    }
}
HLE(OSSleepTicks) { sched_sleep(arg_u64(c, 3)); }

HLE(OSInitMutex) {
    Mutex &mutex = g_tables->mutexes[ARG(0)];
    if (mutex.owner) remove_held_mutex(mutex.owner, &mutex);
    uint32_t waiters = mutex.waiters;
    mutex = Mutex{};
    mutex.waiters = waiters;
}
HLE(OSInitMutexEx) { impl_OSInitMutex(c); }
HLE(OSLockMutex) { lock_mutex(ARG(0)); }
HLE(OSTryLockMutex) { RETURN(try_lock_mutex(ARG(0))); }
HLE(OSUnlockMutex) { unlock_mutex(ARG(0)); }
HLE(OSFastMutex_Init) { impl_OSInitMutex(c); }
HLE(OSFastMutex_Lock) { lock_mutex(ARG(0)); }
HLE(OSFastMutex_TryLock) { RETURN(try_lock_mutex(ARG(0))); }
HLE(OSFastMutex_Unlock) { unlock_mutex(ARG(0)); }

// Thread queues: a wakeup releases the threads asleep on the queue and is lost when there are none.
HLE(OSSleepThread) {
    uint64_t &generation = g_tables->sleep_generations[ARG(0)];
    uint64_t start = generation;
    while (generation == start) sched_wait(&generation);
}
HLE(OSWakeupThread) {
    uint64_t &generation = g_tables->sleep_generations[ARG(0)];
    generation++;
    sched_notify(&generation);
}

HLE(OSInitCond) { g_tables->cond_generations[ARG(0)] = 0; }
HLE(OSSignalCond) {
    uint64_t &generation = g_tables->cond_generations[ARG(0)];
    generation++;
    sched_notify(&generation);
}
HLE(OSWaitCond) {
    uint32_t cond = ARG(0), mutex_addr = ARG(1);
    Mutex &mutex = g_tables->mutexes[mutex_addr];
    uint32_t held = mutex.owner == tls_thread ? mutex.count : 0;
    if (held) {
        mutex.owner = nullptr;
        mutex.count = 0;
        remove_held_mutex(tls_thread, &mutex);
        if (mutex.waiters) sched_notify(&mutex);
    }
    uint64_t &generation = g_tables->cond_generations[cond];
    uint64_t start = generation;
    while (generation == start) sched_wait(&generation);
    if (held) {
        lock_mutex(mutex_addr);
        g_tables->mutexes[mutex_addr].count = held;
    }
}

HLE(OSInitEvent) {
    Event &event = g_tables->events[ARG(0)];
    event.value = false;
    event.automatic = ARG(2) == 1;
    if (ARG(1)) signal_event(event, false);
}
HLE(OSInitEventEx) { impl_OSInitEvent(c); }
HLE(OSSignalEvent) { signal_event(g_tables->events[ARG(0)], false); }
HLE(OSSignalEventAll) { signal_event(g_tables->events[ARG(0)], true); }
HLE(OSResetEvent) { g_tables->events[ARG(0)].value = false; }
HLE(OSWaitEvent) {
    Event &event = g_tables->events[ARG(0)];
    wait_event(event);
}
HLE(OSWaitEventWithTimeout) {
    Event &event = g_tables->events[ARG(0)];
    uint64_t nanos = arg_u64(c, 5);
    uint64_t deadline = os_ticks() + nanos / 1000 * kTicksPerSecond / 1000000;
    RETURN(wait_event(event, deadline));
}

HLE(OSInitSemaphore) {
    Semaphore &sem = g_tables->semaphores[ARG(0)];
    sem.count = (int32_t)ARG(1);
    if (sem.count > 0 && sem.waiters) sched_notify(&sem);
}
HLE(OSInitSemaphoreEx) { impl_OSInitSemaphore(c); }
HLE(OSGetSemaphoreCount) { RETURN(g_tables->semaphores[ARG(0)].count); }
HLE(OSSignalSemaphore) {
    Semaphore &sem = g_tables->semaphores[ARG(0)];
    int32_t previous = sem.count++;
    if (sem.waiters) sched_notify(&sem);
    RETURN(previous);
}
HLE(OSWaitSemaphore) {
    Semaphore &sem = g_tables->semaphores[ARG(0)];
    while (sem.count <= 0) {
        sem.waiters++;
        sched_wait(&sem);
        sem.waiters--;
    }
    RETURN(sem.count--);
}
HLE(OSTryWaitSemaphore) {
    Semaphore &sem = g_tables->semaphores[ARG(0)];
    int32_t previous = sem.count;
    if (sem.count > 0) sem.count--;
    RETURN(previous);
}

HLE(OSInitMessageQueue) {
    MessageQueue &queue = g_tables->queues[ARG(0)];
    // The host keeps the messages, so this bounds them, at 16 MiB.
    constexpr uint32_t kMaxCapacity = 1 << 20;
    queue.capacity = std::min(ARG(2), kMaxCapacity);
    queue.messages.clear();
    if (queue.waiters) sched_notify(&queue);
}
HLE(OSInitMessageQueueEx) { impl_OSInitMessageQueue(c); }
HLE(OSSendMessage) {
    MessageQueue &queue = g_tables->queues[ARG(0)];
    uint32_t message = ARG(1), flags = ARG(2);
    while (queue.messages.size() >= queue.capacity) {
        if (!(flags & 1)) RETURN(0);
        queue.waiters++;
        sched_wait(&queue);
        queue.waiters--;
    }
    std::array<uint8_t, 16> data;
    memcpy(data.data(), MEM(message), 16);
    if (flags & 2) queue.messages.push_front(data);
    else queue.messages.push_back(data);
    if (queue.waiters) sched_notify(&queue);
    RETURN(1);
}
HLE(OSReceiveMessage) {
    MessageQueue &queue = g_tables->queues[ARG(0)];
    uint32_t message = ARG(1), flags = ARG(2);
    while (queue.messages.empty()) {
        if (!(flags & 1)) RETURN(0);
        queue.waiters++;
        sched_wait(&queue);
        queue.waiters--;
    }
    std::array<uint8_t, 16> data = queue.messages.front();
    if (message) memcpy(MEM(message), data.data(), 16);
    queue.messages.pop_front();
    if (queue.waiters) sched_notify(&queue);
    system_message_received(c, ARG(0), (uint32_t)data[4] << 24 | data[5] << 16 | data[6] << 8 | data[7]);
    RETURN(1);
}
HLE(OSPeekMessage) {
    MessageQueue &queue = g_tables->queues[ARG(0)];
    if (queue.messages.empty()) RETURN(0);
    memcpy(MEM(ARG(1)), queue.messages.front().data(), 16);
    RETURN(1);
}

bool message_queue_empty(uint32_t queue) { return g_tables->queues[queue].messages.empty(); }
void message_queue_wait(uint32_t queue) {
    MessageQueue &target = g_tables->queues[queue];
    target.waiters++;
    sched_wait(&target);
    target.waiters--;
}
void message_queue_create(uint32_t queue, uint32_t capacity) {
    MessageQueue &target = g_tables->queues[queue];
    target.capacity = capacity;
    target.messages.clear();
    if (target.waiters) sched_notify(&target);
}
void message_queue_post(uint32_t queue, const std::array<uint8_t, 16> &message) {
    MessageQueue &target = g_tables->queues[queue];
    // A title can post these to itself without end; a process's mailbox holds as many.
    if (target.messages.size() >= 0xFFFF) return;
    target.messages.push_back(message);
    if (target.waiters) sched_notify(&target);
}

HLE(OSCreateAlarm) { g_tables->alarms[ARG(0)] = Alarm{}; }
HLE(OSCreateAlarmEx) { impl_OSCreateAlarm(c); }
HLE(OSSetAlarmUserData) { g_tables->alarms[ARG(0)].user_data = ARG(1); }
HLE(OSGetAlarmUserData) { RETURN(g_tables->alarms[ARG(0)].user_data); }
HLE(OSSetAlarm) {
    arm_alarm(ARG(0), os_ticks() + arg_u64(c, 5), 0, c->r[7]);
    RETURN(1);
}
HLE(OSSetPeriodicAlarm) {
    // (alarm, start, interval, callback): both times are 64-bit and start is absolute.
    uint32_t alarm = ARG(0), callback = c->r[9];
    uint64_t start = arg_u64(c, 5), interval = arg_u64(c, 7);
    uint64_t deadline = os_ticks() + interval;
    if (start) {
        // OSTime is not os_ticks(); get the title's own clock to convert. A past start moves to the
        // next period boundary (0x2003A20).
        uint32_t get_time = hle_address("OSGetTime");
        sched_leave();
        guest_call(c, get_time);
        sched_enter();
        uint64_t now = arg_u64(c, 3);
        uint64_t first = interval ? next_period(start, interval, now) : std::max(start, now);
        deadline = os_ticks() + (first - now);
    }
    arm_alarm(alarm, deadline, interval, callback);
    RETURN(1);
}
HLE(OSCancelAlarm) {
    bool armed = g_tables->alarms[ARG(0)].armed;
    g_tables->alarms[ARG(0)].armed = false;
    RETURN(armed);
}

HLE_UNLOCKED(OSCompareAndSwapAtomic) {
    uint32_t expected = __builtin_bswap32(ARG(1));
    RETURN(atomic_write(ARG(0), [&] {
        return __atomic_compare_exchange_n(host<uint32_t>(ARG(0)), &expected, __builtin_bswap32(ARG(2)), false,
                                           __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }));
}
HLE_UNLOCKED(OSCompareAndSwapAtomicEx) {
    uint32_t expected = __builtin_bswap32(ARG(1));
    bool swapped = atomic_write(ARG(0), [&] {
        return __atomic_compare_exchange_n(host<uint32_t>(ARG(0)), &expected, __builtin_bswap32(ARG(2)), false,
                                           __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    });
    st32(ARG(3), __builtin_bswap32(expected));
    RETURN(swapped);
}
HLE_UNLOCKED(OSAddAtomic) {
    uint32_t *ptr = host<uint32_t>(ARG(0));
    uint32_t delta = ARG(1);
    uint32_t old_be;
    atomic_write(ARG(0), [&] {
        old_be = __atomic_load_n(ptr, __ATOMIC_RELAXED);
        for (;;) {
            uint32_t new_be = __builtin_bswap32(__builtin_bswap32(old_be) + delta);
            if (__atomic_compare_exchange_n(ptr, &old_be, new_be, true, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED))
                return true;
        }
    });
    RETURN(__builtin_bswap32(old_be));
}
HLE_UNLOCKED(OSSwapAtomic) {
    uint32_t old_be;
    atomic_write(ARG(0), [&] {
        old_be = __atomic_exchange_n(host<uint32_t>(ARG(0)), __builtin_bswap32(ARG(1)), __ATOMIC_SEQ_CST);
        return true;
    });
    RETURN(__builtin_bswap32(old_be));
}
