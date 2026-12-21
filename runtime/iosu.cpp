// IOSU processes recompiled from ARM (rpxrecomp iosu) and the kernel stand-in they run on: one
// address space at IOS_MEM_BASE, threads that run one at a time by priority, and the kernel's
// message queues, timers, heaps and semaphores. Resource managers and IPC are in iosu_ipc.cpp.
//
// Each IOSU thread is a host thread. Only the current one runs ARM code; it hands over at system
// calls, to the highest-priority ready thread, as the console's kernel does at its scheduling
// points. A thread readied from outside (a timer, a PowerPC
// request) of higher priority runs at the current thread's next system call.
//
// RECOMP_IOSU_TRACE logs every system call.
#include "iosu.h"
#include "iosu_abi.h"
#include "iosu_kernel.h"
#include "platform.h"
#include "rpx_source.h"
#include "runtime.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <thread>
#include <unistd.h>
#include <unordered_map>

namespace iosu {

// The kernel's state is never destroyed: IOSU threads still wait on it and use it while the
// program exits.
std::mutex &g_kernel = *new std::mutex;

namespace {

const char *const kProcessNames[kProcessCount] = {"KERNEL", "MCP", "BSP", "CRYPTO", "USB",  "FS",       "PAD",
                                                  "NET",    "ACP", "NSEC", "AUXIL", "NIM-BOSS", "FPD", "TEST"};

const bool g_trace = getenv("RECOMP_IOSU_TRACE") != nullptr;
std::unordered_map<uint32_t, arm_func_t *> &g_functions = *new std::unordered_map<uint32_t, arm_func_t *>;
struct FuncEntry {
    uint32_t addr = 0;
    arm_func_t *fn = nullptr;
};
FuncEntry *g_func_table = nullptr;
uint32_t g_func_mask = 0;

inline uint32_t hash_arm_addr(uint32_t addr) {
    uint32_t h = addr >> 1;
    h ^= h >> 16;
    h *= 0x85EBCA6Bu;
    h ^= h >> 13;
    return h;
}
const auto g_boot = std::chrono::steady_clock::now();
// Guarded by g_iosu_clock_seq (even = stable, odd = writer updating under g_kernel).
std::atomic<uint32_t> g_iosu_clock_seq{0};
std::atomic<int64_t> g_iosu_paused_us{0};
std::atomic<int64_t> g_iosu_frozen_us{-1};

uint64_t raw_uptime_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - g_boot).count();
}

uint64_t uptime_us() {
    for (;;) {
        const uint32_t seq = g_iosu_clock_seq.load(std::memory_order_acquire);
        if (seq & 1) continue;
        const int64_t frozen = g_iosu_frozen_us.load(std::memory_order_relaxed);
        const int64_t offset = g_iosu_paused_us.load(std::memory_order_relaxed);
        const uint64_t raw = frozen >= 0 ? 0 : raw_uptime_us();
        std::atomic_thread_fence(std::memory_order_acquire);
        if (g_iosu_clock_seq.load(std::memory_order_relaxed) != seq) continue;
        if (frozen >= 0) return (uint64_t)frozen;
        return raw > (uint64_t)offset ? raw - (uint64_t)offset : 0;
    }
}

// Threads and the scheduler.

constexpr uint32_t kThreadCount = 180, kTlsSize = 0x24, kStackFill = 0xF5A5A5A5;
// The word the kernel stores the running thread's TLS block to on every switch (0x0812e804).
constexpr uint32_t kTlsSlot = 0x0814f40c;

std::array<Thread, kThreadCount> &g_threads = *new std::array<Thread, kThreadCount>;
// Whether a slot's host thread still runs; a slot is reused only after it ends.
std::array<bool, kThreadCount> g_host_alive;
// Thread 0 is the kernel's root thread on the console, and ID 0 names the caller in thread calls.
uint32_t g_thread_hint = 1;
Thread *g_current;
// Highest priority among ready threads, or -1 when g_ready is empty.
std::atomic<int32_t> g_top_ready_priority{-1};

struct ReadyQueue {
    struct Bucket {
        Thread *head = nullptr, *tail = nullptr;
    };
    uint64_t mask[2] = {};
    Bucket buckets[128];

    bool empty() const { return (mask[0] | mask[1]) == 0; }

    int32_t top_priority() const {
        if (mask[1]) return 64 + (63 - std::countl_zero(mask[1]));
        if (mask[0]) return 63 - std::countl_zero(mask[0]);
        return -1;
    }

    void update_top() const { g_top_ready_priority.store(top_priority(), std::memory_order_release); }

    void push(Thread *t) {
        uint32_t p = t->priority & 0x7F;
        Bucket &b = buckets[p];
        t->ready_prev = b.tail;
        t->ready_next = nullptr;
        t->ready_priority = p;
        t->in_ready = true;
        if (b.tail) b.tail->ready_next = t;
        else b.head = t;
        b.tail = t;
        mask[p >> 6] |= 1ull << (p & 63);
        update_top();
    }

    void remove(Thread *t) {
        if (!t->in_ready) return;
        uint32_t p = t->ready_priority;
        Bucket &b = buckets[p];
        if (t->ready_prev) t->ready_prev->ready_next = t->ready_next;
        else b.head = t->ready_next;
        if (t->ready_next) t->ready_next->ready_prev = t->ready_prev;
        else b.tail = t->ready_prev;
        t->ready_prev = t->ready_next = nullptr;
        t->in_ready = false;
        if (!b.head) mask[p >> 6] &= ~(1ull << (p & 63));
        update_top();
    }

    Thread *pop() {
        int32_t p = top_priority();
        if (p < 0) return nullptr;
        Thread *t = buckets[p].head;
        remove(t);
        return t;
    }
};
ReadyQueue &g_ready = *new ReadyQueue;
// MCP's start of the PowerPC side: whether it has taken the PowerPC out of reset, and its answer to
// the kernel's startup wait.
bool g_ppc_running;
std::optional<int32_t> g_ppc_startup;
std::condition_variable &g_ppc_event = *new std::condition_variable;

void insert(WaitList &list, Thread *thread) {
    auto at = std::find_if(list.begin(), list.end(), [thread](Thread *t) { return t->priority < thread->priority; });
    list.insert(at, thread);
    thread->list = &list;
}

void unlink(Thread *thread) {
    if (thread->in_ready) g_ready.remove(thread);
    else if (thread->list) std::erase(*thread->list, thread);
}

void run_next() {
    g_current = g_ready.pop();
    if (!g_current) return;
    g_current->list = nullptr;
    g_current->state = State::Running;
    ist32(kTlsSlot, g_current->tls);
    g_current->turn.notify_one();
}

void await_turn(Lock &lock, Thread *self) {
    self->turn.wait(lock, [self] { return g_current == self || self->cancelled.load(std::memory_order_acquire); });
}

void make_ready(Thread *thread) {
    thread->state = State::Ready;
    thread->list = nullptr;
    g_ready.push(thread);
    if (!g_current) run_next();
}

// Hands over to a ready thread of higher priority, or of equal priority when yielding.
void reschedule(Lock &lock, Thread *self, bool yield) {
    if (g_current != self || g_ready.empty()) return;
    uint32_t head = (uint32_t)g_ready.top_priority();
    if (head < self->priority || (head == self->priority && !yield)) return;
    self->state = State::Ready;
    self->list = nullptr;
    g_ready.push(self);
    run_next();
    await_turn(lock, self);
}

Thread *find_thread(uint32_t id, Thread *self) {
    if (id == 0) return self;
    if (id >= kThreadCount) return nullptr;
    Thread *thread = &g_threads[id];
    if (thread->state == State::Free || (self->pid != 0 && thread->pid != self->pid)) return nullptr;
    return thread;
}

[[noreturn]] void run(Thread *thread);

void thread_body(Thread *thread) {
    crash_thread_init();
    bool cancelled;
    {
        Lock lock(g_kernel);
        await_turn(lock, thread);
        cancelled = thread->cancelled;
    }
    if (!cancelled) {
        if (!_setjmp(thread->exit_point)) run(thread);
    }
    Lock lock(g_kernel);
    g_host_alive[thread->id] = false;
}

int32_t create_thread(uint32_t pid, uint32_t creator_priority, uint32_t entry, uint32_t arg, uint32_t stack_top,
                      uint32_t stack_size, uint32_t priority, uint32_t flags) {
    if (priority >= 0x80 || priority > creator_priority || !stack_top || stack_top & 3 || stack_size < 0x68 ||
        stack_size & 3)
        return kInvalid;
    uint32_t id = g_thread_hint;
    for (uint32_t n = 0;; n++, id = (id + 1) % kThreadCount) {
        if (n == kThreadCount) return kMax;
        if (id && g_threads[id].state == State::Free && !g_host_alive[id]) break;
    }
    g_thread_hint = (id + 1) % kThreadCount;
    Thread &t = g_threads[id];
    t.c = ARMContext{};
    t.id = id;
    t.pid = pid;
    t.priority = t.base_priority = priority;
    t.flags = flags;
    t.entry = entry;
    t.exit_value = 0;
    t.list = nullptr;
    t.ready_prev = t.ready_next = nullptr;
    t.in_ready = false;
    t.joiners.clear();
    t.cancelled.store(false, std::memory_order_release);
    t.state = State::Suspended;
    for (uint32_t a = stack_top - stack_size; a < stack_top; a += 4) ist32(a, kStackFill);
    uint32_t sp = stack_top;
    t.tls = 0;
    if (flags & 2) {
        sp -= kTlsSize;
        memset(IMEM(sp), 0, kTlsSize);
        t.tls = sp;
    }
    t.c.r[0] = arg;
    t.c.r[13] = sp;
    t.c.r[14] = kThreadExit;
    t.c.thread = &t;
    g_host_alive[id] = true;
    std::thread(thread_body, &t).detach();
    return (int32_t)id;
}

// Ends a thread with a value: a detached one frees its slot, any other waits to be joined.
void end_thread(Thread *thread, uint32_t value) {
    if (thread->state != State::Suspended) unlink(thread);
    thread->list = nullptr;
    ipc_forget_waiter(thread);
    thread->exit_value = value;
    thread->state = thread->flags & 1 ? State::Free : State::Exited;
    while (!thread->joiners.empty()) wake(thread->joiners.front(), kOk);
    thread->cancelled.store(true, std::memory_order_release);
    if (thread == g_current) run_next();
    else thread->turn.notify_one();
}

[[noreturn]] void run(Thread *thread) {
    ARMContext *c = &thread->c;
    uint32_t pc = thread->entry;
    for (;;) {
        arm_call(c, pc);
        pc = c->r[15];
        if (pc == kThreadExit) {
            // The kernel's stub: CancelThread(0, returned value).
            c->r[1] = c->r[0];
            c->r[0] = 0;
            ios_syscall(c, 0x02);
        }
    }
}

// Message queues.

constexpr uint32_t kQueueCount = 750;

struct Queue {
    uint32_t handle = 0, pid = 0, array = 0, capacity = 0, count = 0, read = 0;
    WaitList receivers, senders;
};
std::array<Queue, kQueueCount> &g_queues = *new std::array<Queue, kQueueCount>;
uint32_t g_queue_generation = 1;

uint32_t make_handle(uint32_t slot, uint32_t &generation) { return slot | ((generation++ << 12) & 0x7FFFFFFF); }

Queue *find_queue(uint32_t handle) {
    uint32_t slot = handle & 0xFFF;
    if ((int32_t)handle < 0 || slot >= kQueueCount) return nullptr;
    Queue &queue = g_queues[slot];
    return queue.capacity && queue.handle == handle ? &queue : nullptr;
}

int32_t create_queue(uint32_t pid, uint32_t array, uint32_t capacity) {
    if (!array || !capacity) return kInvalid;
    for (uint32_t slot = 0; slot < kQueueCount; slot++) {
        Queue &queue = g_queues[slot];
        if (queue.capacity) continue;
        queue = Queue{make_handle(slot, g_queue_generation), pid, array, capacity, 0, 0, {}, {}};
        return (int32_t)queue.handle;
    }
    return kMax;
}

int32_t destroy_queue(uint32_t pid, uint32_t handle) {
    Queue *queue = find_queue(handle);
    if (!queue) return kInvalid;
    if (queue->pid != pid) return kAccess;
    while (!queue->receivers.empty()) wake(queue->receivers.front(), kDestroyed);
    while (!queue->senders.empty()) wake(queue->senders.front(), kDestroyed);
    *queue = Queue{};
    ipc_retry_closes();
    return kOk;
}

// Puts a message at the back, or at the front for jam; flags bit 0 fails at once when full.
int32_t put_message(Lock *lock, uint32_t handle, uint32_t message, uint32_t flags, bool jam) {
    for (;;) {
        Queue *queue = find_queue(handle);
        if (!queue) return kInvalid;
        if (queue->count < queue->capacity) {
            uint32_t slot;
            if (jam) {
                queue->read = (queue->read + queue->capacity - 1) % queue->capacity;
                slot = queue->read;
            } else {
                slot = (queue->read + queue->count) % queue->capacity;
            }
            ist32(queue->array + 4 * slot, message);
            queue->count++;
            if (!queue->receivers.empty()) wake(queue->receivers.front(), kOk);
            return kOk;
        }
        if (flags & 1 || !lock) return kFull;
        if (int32_t result = wait(*lock, &queue->senders)) return result;
    }
}

int32_t receive_message(Lock &lock, uint32_t pid, uint32_t handle, uint32_t out, uint32_t flags) {
    for (;;) {
        Queue *queue = find_queue(handle);
        if (!queue) return kInvalid;
        if (queue->pid != pid) return kAccess;
        if (queue->count) {
            uint32_t message = ild32(queue->array + 4 * queue->read);
            queue->read = (queue->read + 1) % queue->capacity;
            queue->count--;
            if (out) ist32(out, message);
            if (queue->count + 1 == queue->capacity) ipc_retry_closes();
            if (!queue->senders.empty()) wake(queue->senders.front(), kOk);
            return kOk;
        }
        if (flags & 1) return kEmpty;
        if (int32_t result = wait(lock, &queue->receivers)) return result;
    }
}

// Timers: delays in microseconds; an expiry sends the timer's
// message to its queue without blocking.

constexpr uint32_t kTimerCount = 256, kTimersPerProcess = 64;
enum TimerState : uint8_t { kTimerFree, kTimerIdle, kTimerScheduled, kTimerExpired, kTimerStoppedState };

struct Timer {
    uint32_t handle = 0, pid = 0, queue = 0, message = 0, period = 0;
    uint64_t deadline = 0;
    TimerState state = kTimerFree;
};
std::array<Timer, kTimerCount> g_timers;
uint64_t g_scheduled_timers[4] = {};
std::array<uint32_t, kProcessCount> g_process_timers{};
uint64_t g_timer_wake_deadline = UINT64_MAX;
uint32_t g_timer_generation = 1;
std::condition_variable &g_timers_changed = *new std::condition_variable;

inline void set_timer_scheduled(uint32_t slot, bool scheduled) {
    uint64_t bit = 1ull << (slot & 63);
    if (scheduled) g_scheduled_timers[slot >> 6] |= bit;
    else g_scheduled_timers[slot >> 6] &= ~bit;
}

Timer *find_timer(uint32_t handle, uint32_t pid, int32_t &error) {
    uint32_t slot = handle & 0xFFF;
    if ((int32_t)handle < 0 || slot >= kTimerCount) {
        error = kInvalid;
        return nullptr;
    }
    Timer &timer = g_timers[slot];
    if (timer.state == kTimerFree || timer.handle != handle) {
        error = kNotFound;
        return nullptr;
    }
    if (timer.pid != pid) {
        error = kAccess;
        return nullptr;
    }
    return &timer;
}

void schedule_timer(Timer &timer, uint32_t delay, uint32_t period) {
    uint32_t slot = (uint32_t)(&timer - g_timers.data());
    timer.period = period;
    if (!delay) delay = period;
    if (!delay) {
        if (timer.state == kTimerScheduled) {
            timer.state = kTimerStoppedState;
            set_timer_scheduled(slot, false);
        }
        return;
    }
    timer.deadline = uptime_us() + delay;
    timer.state = kTimerScheduled;
    set_timer_scheduled(slot, true);
    if (timer.deadline < g_timer_wake_deadline) g_timers_changed.notify_one();
}

int32_t create_timer(uint32_t pid, uint32_t delay, uint32_t period, uint32_t queue, uint32_t message) {
    Queue *target = find_queue(queue);
    if (!target) return kInvalid;
    if (target->pid != pid) return kAccess;
    if (pid < kProcessCount && g_process_timers[pid] >= kTimersPerProcess) return kMax;
    for (uint32_t slot = 0; slot < kTimerCount; slot++) {
        Timer &timer = g_timers[slot];
        if (timer.state != kTimerFree) continue;
        timer = Timer{slot | ((g_timer_generation++ & 0x7FFFF) << 12), pid, queue, message, 0, 0, kTimerIdle};
        if (pid < kProcessCount) g_process_timers[pid]++;
        schedule_timer(timer, delay, period);
        return (int32_t)timer.handle;
    }
    return kNoRequest;
}

[[noreturn]] void timer_thread() {
    Lock lock(g_kernel);
    for (;;) {
        if (g_iosu_frozen_us.load(std::memory_order_relaxed) >= 0) {
            g_timer_wake_deadline = UINT64_MAX;
            g_timers_changed.wait(lock);
            continue;
        }
        Timer *next = nullptr;
        uint32_t next_slot = 0;
        for (uint32_t w = 0; w < 4; w++) {
            uint64_t bits = g_scheduled_timers[w];
            while (bits) {
                uint32_t slot = w * 64 + (uint32_t)std::countr_zero(bits);
                bits &= bits - 1;
                Timer &timer = g_timers[slot];
                if (!next || timer.deadline < next->deadline) {
                    next = &timer;
                    next_slot = slot;
                }
            }
        }
        if (!next) {
            g_timer_wake_deadline = UINT64_MAX;
            g_timers_changed.wait(lock);
            continue;
        }
        uint64_t now = uptime_us();
        if (next->deadline > now) {
            g_timer_wake_deadline = next->deadline;
            g_timers_changed.wait_for(lock, std::chrono::microseconds(next->deadline - now));
            continue;
        }
        g_timer_wake_deadline = UINT64_MAX;
        send_message(next->queue, next->message);
        if (next->period) {
            next->deadline += next->period;
            if (next->deadline <= now) next->deadline = now + next->period;
        } else {
            next->state = kTimerExpired;
            set_timer_scheduled(next_slot, false);
        }
    }
}

void iosu_on_pause(bool paused) {
    Lock lock(g_kernel);
    const int64_t prev_frozen = g_iosu_frozen_us.load(std::memory_order_relaxed);
    if (paused == (prev_frozen >= 0)) return;
    const uint64_t raw = raw_uptime_us();
    const uint32_t seq = g_iosu_clock_seq.load(std::memory_order_relaxed);
    g_iosu_clock_seq.store(seq + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    if (paused) {
        const uint64_t offset = (uint64_t)g_iosu_paused_us.load(std::memory_order_relaxed);
        g_iosu_frozen_us.store((int64_t)(raw > offset ? raw - offset : 0), std::memory_order_relaxed);
    } else {
        const uint64_t frozen = (uint64_t)prev_frozen;
        g_iosu_paused_us.store((int64_t)(raw > frozen ? raw - frozen : 0), std::memory_order_relaxed);
        g_iosu_frozen_us.store(-1, std::memory_order_relaxed);
    }
    g_iosu_clock_seq.store(seq + 2, std::memory_order_release);
    g_timers_changed.notify_all();
}
const int g_iosu_pause_hook = (guest_on_pause(iosu_on_pause, false), 0);

// Heaps: sizes and alignments round up to 0x20, and every block has
// a 0x10-byte header before it.

constexpr uint32_t kHeapCount = 48, kLocalHeap = 0xCAFE, kCrossHeap = 0xCAFF;
constexpr uint32_t kGlobalHeapBase = 0x1D000000, kGlobalHeapSize = 0x2B00000, kKernelHeapSize = 0x20000;
// Where the kernel copies PowerPC requests' buffers to: free IOSU memory inside the PowerPC's
// first window, so a process sees them where it expects PowerPC buffers.
constexpr uint32_t kBridgeBase = 0x30000000, kBridgeSize = 0x1000000;
constexpr uint32_t kBlockHeader = 0x10, kBlockUsed = 0xBABE0001;

struct Heap {
    uint32_t base = 0, size = 0, pid = 0;
    // Free ranges by start, and blocks in use by the address handed out: (start, end).
    std::map<uint32_t, uint32_t> free;
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> used;
};
std::array<Heap, kHeapCount> &g_heaps = *new std::array<Heap, kHeapCount>;
std::array<int32_t, kProcessCount> g_local_heaps, g_cross_heaps;
// Not a heap any process can name: it is the kernel's.
Heap &g_bridge_heap = *new Heap{kBridgeBase, kBridgeSize, 0, {{kBridgeBase, kBridgeBase + kBridgeSize}}, {}};

uint32_t round_up(uint32_t value, uint32_t alignment) { return (value + alignment - 1) & ~(alignment - 1); }

int32_t create_heap(uint32_t pid, uint32_t base, uint32_t size) {
    if (!base || size < 0x40) return kInvalid;
    for (uint32_t id = 1; id < kHeapCount; id++) {
        Heap &heap = g_heaps[id];
        if (heap.size) continue;
        heap = Heap{base, size, pid, {{base, base + size}}, {}};
        return (int32_t)id;
    }
    return kMax;
}

Heap *find_heap(uint32_t handle, uint32_t pid) {
    int32_t id;
    if (handle == 0 || handle == kCrossHeap) id = pid < kProcessCount ? g_cross_heaps[pid] : -1;
    else if (handle == kLocalHeap) id = pid < kProcessCount ? g_local_heaps[pid] : -1;
    else id = (int32_t)handle;
    if (id < 1 || id >= (int32_t)kHeapCount || !g_heaps[id].size) return nullptr;
    if (handle > 1 && handle < kHeapCount && g_heaps[id].pid != pid) return nullptr;
    return &g_heaps[id];
}

uint32_t heap_alloc(Heap &heap, uint32_t size, uint32_t alignment) {
    if (size > 0xFFFFFFE0) return 0;
    size = round_up(size ? size : 1, 0x20);
    uint64_t aligned = ((uint64_t)std::max(alignment, 0x20u) + 0x1F) & ~0x1Full;
    for (auto [start, end] : heap.free) {
        uint64_t user = (start + (uint64_t)kBlockHeader + aligned - 1) & ~(aligned - 1);
        if (user + size > end) continue;
        uint32_t block_end = (uint32_t)user + size;
        heap.free.erase(start);
        if (user - kBlockHeader > start) heap.free[start] = (uint32_t)user - kBlockHeader;
        if (block_end < end) heap.free[block_end] = end;
        heap.used[(uint32_t)user] = {(uint32_t)user - kBlockHeader, block_end};
        ist32((uint32_t)user - kBlockHeader, kBlockUsed);
        ist32((uint32_t)user - kBlockHeader + 4, size);
        return (uint32_t)user;
    }
    return 0;
}

int32_t heap_free(Heap &heap, uint32_t addr, bool clear) {
    auto found = heap.used.find(addr);
    if (found == heap.used.end()) return kInvalid;
    auto [start, end] = found->second;
    heap.used.erase(found);
    if (clear) memset(IMEM(addr), 0, end - addr);
    auto next = heap.free.find(end);
    if (next != heap.free.end()) {
        end = next->second;
        heap.free.erase(next);
    }
    auto previous = heap.free.lower_bound(start);
    if (previous != heap.free.begin() && std::prev(previous)->second == start) {
        std::prev(previous)->second = end;
    } else {
        heap.free[start] = end;
    }
    return kOk;
}

// 0x08123894: a null address allocates, a zero size frees, and a block keeps its place when the
// rounded size does not change.
uint32_t heap_realloc(Heap &heap, uint32_t addr, uint32_t size) {
    if (!addr) return heap_alloc(heap, size, 0x20);
    auto found = heap.used.find(addr);
    if (found == heap.used.end()) return 0;
    if (!size) {
        heap_free(heap, addr, false);
        return 0;
    }
    uint32_t old_size = found->second.second - addr;
    if (round_up(size, 0x20) == old_size) return addr;
    uint32_t moved = heap_alloc(heap, size, 0x20);
    if (!moved) return 0;
    memmove(IMEM(moved), IMEM(addr), std::min(size, old_size));
    heap_free(heap, addr, false);
    return moved;
}

// The process heaps the kernel creates from the global heap (0x081234ec).
int32_t create_cross_heap(uint32_t pid, uint32_t size) {
    if (g_cross_heaps[pid] > 0) return kInvalid;
    uint32_t base = heap_alloc(g_heaps[1], size, 0x20);
    if (!base) return kMax;
    int32_t id = create_heap(pid, base, size);
    if (id > 0) g_cross_heaps[pid] = id;
    return id;
}

// Semaphores.

constexpr uint32_t kSemaphoreCount = 750;

struct Semaphore {
    uint32_t handle = 0, pid = 0;
    int32_t count = 0, maximum = 0;
    bool used = false;
    WaitList waiters;
};
std::array<Semaphore, kSemaphoreCount> &g_semaphores = *new std::array<Semaphore, kSemaphoreCount>;
uint32_t g_semaphore_generation = 1;

Semaphore *find_semaphore(uint32_t handle, uint32_t pid, int32_t &error) {
    uint32_t slot = handle & 0xFFF;
    if ((int32_t)handle < 0 || slot >= kSemaphoreCount || !g_semaphores[slot].used ||
        g_semaphores[slot].handle != handle) {
        error = kInvalid;
        return nullptr;
    }
    if (g_semaphores[slot].pid != pid) {
        error = kAccess;
        return nullptr;
    }
    return &g_semaphores[slot];
}

// The system calls.

// The kernel's security level word (0x081430c0): 10 Test, 20 Development, 30 production. MCP sets
// it as it starts.
std::atomic<uint32_t> g_security_level{30};

// The physical ranges of the PowerPC's memory that IOSU accepts buffers in (0x08140d48).
constexpr std::pair<uint32_t, uint32_t> kPpcWindows[] = {
    {0x28000000, 0xD0000000}, {0x14000000, 0x1D000000}, {0x00000000, 0x02000000}, {0x08000000, 0x08120000}};

int32_t write_time(uint32_t out, uint64_t microseconds) {
    if (!out) return kInvalid;
    ist32(out, (uint32_t)(microseconds >> 32));
    ist32(out + 4, (uint32_t)microseconds);
    return kOk;
}

int32_t write_seconds(uint32_t out, uint64_t microseconds) {
    if (!out) return kInvalid;
    ist32(out, (uint32_t)(microseconds % 1000000));
    ist32(out + 4, (uint32_t)(microseconds / 1000000));
    return kOk;
}

// The calendar in microseconds since 1970-01-01. The RTC counts from 2000, but the kernel's calendar
// is Unix time: ACP (0xe0022554) and FPD (0xe31186ac) subtract 946684800 seconds from it.
uint64_t calendar_us() {
    constexpr uint64_t kEpoch2000 = (uint64_t)guest_clock::kEpochOffset * 1000000;
    if (guest_clock::enabled()) return guest_clock::ticks_to_us(guest_clock::fixed_os_time()) + kEpoch2000;
    timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    return (uint64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
}

void trace(const ARMContext *c, uint32_t number, int32_t result) {
    const Thread *t = (const Thread *)c->thread;
    log_line("iosu: %s thread %u: syscall 0x%02x(0x%x, 0x%x, 0x%x, 0x%x) = 0x%x", process_name(t->pid), t->id, number,
             c->r[0], c->r[1], c->r[2], c->r[3], (uint32_t)result);
}

int32_t kernel_syscall(Lock &lock, ARMContext *c, uint32_t number) {
    Thread *self = (Thread *)c->thread;
    uint32_t pid = self->pid;
    auto a = [c](uint32_t n) { return arg(c, n); };
    int32_t error = kOk;
    switch (number) {
    case 0x00: // CreateThread(entry, arg, stack top, stack size, priority, flags)
        return create_thread(pid, self->base_priority, a(0), a(1), a(2), a(3), a(4), a(5));
    case 0x01: { // JoinThread(id, value out)
        Thread *target = find_thread(a(0), self);
        if (!target || target == self || target->flags & 1 || !target->joiners.empty()) return kInvalid;
        if (target->state != State::Exited)
            if (int32_t result = wait(lock, &target->joiners)) return result;
        if (a(1)) ist32(a(1), target->exit_value);
        if (target->state != State::Exited) return kInvalid;
        target->state = State::Free;
        return kOk;
    }
    case 0x02: { // CancelThread(id, value)
        Thread *target = find_thread(a(0), self);
        if (!target) return kInvalid;
        end_thread(target, a(1));
        return kOk;
    }
    case 0x03:
        return (int32_t)self->id;
    case 0x04:
        return (int32_t)kTlsSlot;
    case 0x05:
        return (int32_t)pid;
    case 0x06: { // GetProcessName(pid, out): 32 bytes
        if (a(0) >= kProcessCount || !a(1)) return kInvalid;
        memset(IMEM(a(1)), 0, 32);
        strncpy((char *)IMEM(a(1)), kProcessNames[a(0)], 31);
        return kOk;
    }
    case 0x07: { // StartThread(id)
        Thread *target = find_thread(a(0), self);
        if (!target || target->state != State::Suspended) return kInvalid;
        if (!target->list) {
            make_ready(target);
        } else {
            target->state = State::Waiting;
            insert(*target->list, target);
        }
        return kOk;
    }
    case 0x08: { // SuspendThread(id)
        Thread *target = find_thread(a(0), self);
        if (!target || (target->state != State::Ready && target->state != State::Running &&
                        target->state != State::Waiting))
            return kInvalid;
        if (target == self) {
            self->state = State::Suspended;
            self->list = nullptr;
            run_next();
            await_turn(lock, self);
            return kOk;
        }
        unlink(target);
        target->state = State::Suspended;
        return kOk;
    }
    case 0x09:
        reschedule(lock, self, true);
        return kOk;
    case 0x0A: { // GetThreadPriority(id)
        Thread *target = find_thread(a(0), self);
        return target ? (int32_t)target->priority : kInvalid;
    }
    case 0x0B: { // SetThreadPriority(id, priority)
        Thread *target = find_thread(a(0), self);
        if (!target || a(1) >= 0x80) return kInvalid;
        if (target->state == State::Ready) {
            g_ready.remove(target);
            target->priority = a(1);
            g_ready.push(target);
        } else if (target->state == State::Waiting) {
            WaitList *list = target->list;
            unlink(target);
            target->priority = a(1);
            insert(*list, target);
        } else {
            target->priority = a(1);
        }
        return kOk;
    }
    case 0x0C:
        return create_queue(pid, a(0), a(1));
    case 0x0D:
        return destroy_queue(pid, a(0));
    case 0x0E:
        return put_message(&lock, a(0), a(1), a(2), false);
    case 0x0F:
        return put_message(&lock, a(0), a(1), a(2), true);
    case 0x10:
        return receive_message(lock, pid, a(0), a(1), a(2));
    case 0x11: // Registers a hardware event to a queue; no hardware event ever arrives.
    case 0x12:
        return kOk;
    case 0x13:
        return create_timer(pid, a(0), a(1), a(2), a(3));
    case 0x14: { // RestartTimer(handle, delay, period)
        Timer *timer = find_timer(a(0), pid, error);
        if (!timer) return error;
        schedule_timer(*timer, a(1), a(2));
        return kOk;
    }
    case 0x15: { // StopTimer(handle)
        Timer *timer = find_timer(a(0), pid, error);
        if (!timer) return error;
        bool scheduled = timer->state == kTimerScheduled;
        timer->state = kTimerStoppedState;
        set_timer_scheduled((uint32_t)(timer - g_timers.data()), false);
        return scheduled ? kOk : kTimerStopped;
    }
    case 0x16: { // DestroyTimer(handle)
        Timer *timer = find_timer(a(0), pid, error);
        if (!timer) return error;
        set_timer_scheduled((uint32_t)(timer - g_timers.data()), false);
        if (pid < kProcessCount && g_process_timers[pid] > 0) g_process_timers[pid]--;
        *timer = Timer{};
        return kOk;
    }
    case 0x17:
        return (int32_t)(uint32_t)uptime_us();
    case 0x18: // The hardware counter at 0x0d800010: the IOP bus clock, 248.625 MHz, over 128.
        return (int32_t)(uint32_t)(uptime_us() * 248625 / 128000);
    case 0x19: // (out): {microseconds, seconds} of uptime
        return write_seconds(a(0), uptime_us());
    case 0x1A:
        return write_time(a(0), uptime_us());
    case 0x1B: // SetBspData(time), MCP's only: the calendar's base, which 0x1D and 0x1E add to the uptime
               // (0x0812a400). The calendar here is the host's clock.
        return pid == 1 ? kOk : kAccess;
    case 0x1C: { // (out): {year, month, day, hour, minute, second, microsecond} of the calendar (0x08131528)
        if (!a(0)) return kInvalid;
        uint64_t now = calendar_us();
        time_t seconds = (time_t)(now / 1000000);
        tm date;
        gmtime_r(&seconds, &date);
        const uint32_t fields[] = {(uint32_t)date.tm_year + 1900, (uint32_t)date.tm_mon + 1, (uint32_t)date.tm_mday,
                                   (uint32_t)date.tm_hour, (uint32_t)date.tm_min, (uint32_t)date.tm_sec,
                                   (uint32_t)(now % 1000000)};
        for (uint32_t i = 0; i < 7; i++) ist32(a(0) + 4 * i, fields[i]);
        return kOk;
    }
    case 0x1D:
        return write_time(a(0), calendar_us());
    case 0x1E: // (out): {microseconds, seconds} of the calendar
        return write_seconds(a(0), calendar_us());
    case 0x1F: // EnablePanicOnException
        return kOk;
    case 0x20: // Whether OTP word 0x20 marks a development key (0x08120360): not on a production console.
        return kInvalid;
    case 0x23:
        return create_heap(pid, a(0), a(1));
    case 0x24: { // Creates the process's local heap (0xCAFE) in memory it supplies.
        if (g_local_heaps[pid] > 0) return kInvalid;
        int32_t id = create_heap(pid, a(0), a(1));
        if (id > 0) g_local_heaps[pid] = id;
        return id;
    }
    case 0x25: // Creates the process's cross-process heap (0xCAFF) from the global heap.
        return create_cross_heap(pid, a(0));
    case 0x26: { // DestroyHeap(id)
        if (a(0) < 2 || a(0) >= kHeapCount || g_heaps[a(0)].pid != pid) return kInvalid;
        for (auto *defaults : {&g_local_heaps, &g_cross_heaps})
            if ((*defaults)[pid] == (int32_t)a(0)) (*defaults)[pid] = -4;
        g_heaps[a(0)] = Heap{};
        return kOk;
    }
    case 0x27:
    case 0x28: { // Alloc(heap, size), AllocAligned(heap, size, alignment)
        Heap *heap = find_heap(a(0), pid);
        return heap ? (int32_t)heap_alloc(*heap, a(1), number == 0x28 ? a(2) : 0x20) : 0;
    }
    case 0x29:
    case 0x2A: { // Free(heap, address), FreeAndClear(heap, address)
        Heap *heap = find_heap(a(0), pid);
        return heap ? heap_free(*heap, a(1), number == 0x2A) : kInvalid;
    }
    case 0x2B: { // Realloc(heap, address, size)
        Heap *heap = find_heap(a(0), pid);
        return heap ? (int32_t)heap_realloc(*heap, a(1), a(2)) : 0;
    }
    case 0x50: { // ClearAndEnableEvent(device) (0x08120590); no hardware event arrives here.
        constexpr uint64_t kDevices = 0xFFFFE40587FEull; // the jump table's cases, 1 to 47
        if (a(0) >= 64 || !(kDevices >> a(0) & 1)) return kInvalid;
        return (a(0) == 10 || a(0) == 29) && pid != 0 ? kAccess : kOk;
    }
    case 0x51: // InvalidateDCache and FlushDCache: one coherent address space here.
    case 0x52:
        return kOk;
    case 0x5E: { // Whether (address, size) lies in one of the PowerPC's memory windows.
        if (!a(1)) return kOk;
        uint64_t end = (uint64_t)a(0) + a(1);
        for (auto [low, high] : kPpcWindows)
            if (a(0) >= low && a(0) < high && end <= high) return kOk;
        return kAccess;
    }
    case 0x57: { // CreateSemaphore(maximum, initial)
        for (uint32_t slot = 0; slot < kSemaphoreCount; slot++) {
            Semaphore &semaphore = g_semaphores[slot];
            if (semaphore.used) continue;
            semaphore = Semaphore{make_handle(slot, g_semaphore_generation), pid, (int32_t)a(1), (int32_t)a(0), true, {}};
            return (int32_t)semaphore.handle;
        }
        return kMax;
    }
    case 0x58: { // WaitSemaphore(handle, try)
        uint32_t handle = a(0);
        for (;;) {
            Semaphore *semaphore = find_semaphore(handle, pid, error);
            if (!semaphore) return error;
            if (semaphore->count > 0) {
                semaphore->count--;
                return kOk;
            }
            if (a(1)) return kSemaphoreEmpty;
            if (int32_t result = wait(lock, &semaphore->waiters)) return result;
        }
    }
    case 0x59: { // SignalSemaphore(handle)
        Semaphore *semaphore = find_semaphore(a(0), pid, error);
        if (!semaphore) return error;
        int32_t result = kSemaphoreFull;
        if (semaphore->count < semaphore->maximum) {
            semaphore->count++;
            result = kOk;
        }
        if (!semaphore->waiters.empty()) wake(semaphore->waiters.front(), kOk);
        return result;
    }
    case 0x5A: { // DestroySemaphore(handle)
        Semaphore *semaphore = find_semaphore(a(0), pid, error);
        if (!semaphore) return error;
        while (!semaphore->waiters.empty()) wake(semaphore->waiters.front(), kInvalid);
        *semaphore = Semaphore{};
        return kOk;
    }
    case 0x6D: // (word), MCP's only: a word it leaves at physical 0xC for the PowerPC (0x08129870), which
               // the PowerPC side here does not read.
        return pid == 1 ? kOk : kAccess;
    case 0x71: // (mask): those bits of the debug register boot1 saved (0x0d8005a4), clear on a production console.
        return kOk;
    case 0x73: { // Panic(text, length)
        std::string text((const char *)IMEM(a(0)), strnlen((const char *)IMEM(a(0)), a(1) ? a(1) : 256));
        fatal("IOSU %s panics: %s", process_name(pid), text.c_str());
    }
    case 0x75: // SetPanicBehavior(mode): a panic always ends the program here.
        return kOk;
    case 0x76: // (block): MCP's 16-byte block the kernel keeps a pointer to (0x08173b9c); nothing reads it here.
        return kOk;
    case 0x77: // Protection windows for the PowerPC kernel's image (0x08121D58) and for an application's
    case 0x78: // memory (0x08121E34), MCP's only. The host's memory has no such windows.
        return pid == 1 ? kOk : kAccess;
    case 0x79: // SetSecurityLevel(level): MCP's only; a no-op that succeeds for the others.
        if (pid == 1) g_security_level.store(a(0), std::memory_order_relaxed);
        return kOk;
    case 0x7A:
        return (int32_t)g_security_level.load(std::memory_order_relaxed);
    case 0x7E: // Whether (address, size) is mapped for the process; one address space here.
        return a(0) + a(1) > a(0) ? kOk : kAccess;
    }
    static std::array<bool, 0x100> reported;
    if (!reported[number & 0xFF]) {
        reported[number & 0xFF] = true;
        log_line("iosu: %s calls system call 0x%02x, which is not implemented", process_name(pid), number);
    }
    return kInvalid;
}

} // namespace

Thread *current() { return g_current; }

int32_t wait(Lock &lock, WaitList *list) {
    Thread *self = g_current;
    self->state = State::Waiting;
    self->list = nullptr;
    if (list) insert(*list, self);
    run_next();
    await_turn(lock, self);
    return self->cancelled ? kDestroyed : self->wake_result;
}

// A suspended thread keeps the result, and StartThread makes it ready instead of waiting again.
void wake(Thread *thread, int32_t result) {
    if (thread->state == State::Exited || thread->state == State::Free) return;
    unlink(thread);
    thread->wake_result = result;
    if (thread->state == State::Suspended) thread->list = nullptr;
    else make_ready(thread);
}

uint32_t arg(const ARMContext *c, uint32_t n) { return n < 4 ? c->r[n] : ild32(c->r[13] + 4 * (n - 4)); }

const char *process_name(uint32_t pid) { return pid < kProcessCount ? kProcessNames[pid] : "?"; }

int32_t send_message(uint32_t queue, uint32_t message) { return put_message(nullptr, queue, message, 1, false); }

uint32_t bridge_alloc(uint32_t size) { return heap_alloc(g_bridge_heap, size, 0x40); }

void bridge_free(uint32_t address) { heap_free(g_bridge_heap, address, false); }

void start(const std::string &path, const std::function<void(uint32_t)> &before_processes) {
    if (access(path.c_str(), F_OK) != 0) {
        log_line("iosu: no IOSU bundle at %s; its processes' devices (/dev/im, /dev/usr_cfg) are missing", path.c_str());
        return;
    }
    void *library = platform::library_open(path);
    if (!library) fatal("cannot load %s: %s", path.c_str(), platform::library_error().c_str());
    auto *bundle = (const IosuBundle *)platform::library_symbol(library, "iosu_bundle");
    if (!bundle || bundle->abi_version != IOSU_ABI_VERSION) fatal("%s is not an IOSU bundle of this runtime", path.c_str());
    if (!platform::map_fixed(IOS_MEM_BASE, 1ull << 32)) fatal("cannot reserve IOSU's address space at %#llx", IOS_MEM_BASE);
    if (bundle->fw_sha256 && *bundle->fw_sha256) {
        std::string fw_path;
        if (const char *env = getenv("RECOMP_FW_IMG"); env && *env) {
            fw_path = env;
        } else {
            namespace fs = std::filesystem;
            std::vector<fs::path> dirs;
            if (const char *dump_dir = getenv("RECOMP_DUMP_DIR"); dump_dir && *dump_dir) dirs.push_back(dump_dir);
            fs::path bdir = fs::path(path).parent_path();
            if (!bdir.empty()) dirs.push_back(bdir);
            for (const fs::path &d : dirs) {
                for (const char *name : {"fw.img", "fw-body.bin", "fw.bin"}) {
                    fs::path cand = d / name;
                    std::error_code ec;
                    if (fs::is_regular_file(cand, ec)) {
                        fw_path = cand.string();
                        break;
                    }
                }
                if (!fw_path.empty()) break;
            }
        }
        if (fw_path.empty()) {
            fatal("%s requires original fw.img (SHA-256 %s); set RECOMP_FW_IMG", path.c_str(), bundle->fw_sha256);
        }
        std::string err;
        std::string actual = sha256_file_hex(fw_path, err);
        if (actual.empty()) fatal("cannot hash %s: %s", fw_path.c_str(), err.c_str());
        if (strcasecmp(actual.c_str(), bundle->fw_sha256) != 0) {
            fatal("fw.img SHA-256 mismatch for %s: expected %s, got %s", fw_path.c_str(), bundle->fw_sha256, actual.c_str());
        }
        std::ifstream fw(fw_path, std::ios::binary);
        if (!fw) fatal("cannot open %s", fw_path.c_str());
        for (uint32_t i = 0; i < bundle->segment_count; i++) {
            const IosuSegment &segment = bundle->segments[i];
            if (segment.filesz == 0) continue;
            fw.seekg(segment.file_offset, std::ios::beg);
            if (!fw.read(reinterpret_cast<char *>(IMEM(segment.vaddr)), segment.filesz)) {
                fatal("cannot read IOSU segment %u from %s", i, fw_path.c_str());
            }
        }
    }
    for (uint32_t i = 0; i < bundle->func_count; i++) g_functions[bundle->funcs[i].addr] = bundle->funcs[i].fn;
    uint32_t cap = 64;
    while (cap < bundle->func_count * 2) cap <<= 1;
    g_func_table = new FuncEntry[cap]{};
    g_func_mask = cap - 1;
    for (uint32_t i = 0; i < bundle->func_count; i++) {
        uint32_t addr = bundle->funcs[i].addr;
        uint32_t idx = hash_arm_addr(addr) & g_func_mask;
        while (g_func_table[idx].fn && g_func_table[idx].addr != addr) idx = (idx + 1) & g_func_mask;
        g_func_table[idx] = {addr, bundle->funcs[i].fn};
    }

    Lock lock(g_kernel);
    g_local_heaps.fill(-4);
    g_cross_heaps.fill(-4);
    create_heap(0, kGlobalHeapBase, kGlobalHeapSize);
    create_cross_heap(0, kKernelHeapSize);
    uint32_t recompiled = 0;
    for (uint32_t i = 0; i < bundle->process_count; i++) recompiled |= 1u << bundle->processes[i].pid;
    if (!(recompiled & 1u << 1)) fatal("%s has no MCP, which the other IOSU processes need", path.c_str());
    ipc_init(recompiled);
    if (before_processes) before_processes(recompiled);
    std::thread(timer_thread).detach();
    // The kernel's launcher: each process's main thread, by ascending PID, with its PID in r0.
    for (uint32_t i = 0; i < bundle->process_count; i++) {
        const IosuProcess &process = bundle->processes[i];
        int32_t id = create_thread(process.pid, 0x7F, process.entry, process.pid,
                                   process.stack_bottom + process.stack_size, process.stack_size,
                                   process.priority, 3);
        if (id < 0) fatal("cannot start IOSU process %s: %d", process.name, id);
        make_ready(&g_threads[id]);
        log_line("iosu: started %s, PID %u", process.name, process.pid);
    }
    // The PowerPC side runs once MCP takes the PowerPC out of reset and answers its kernel's startup
    // wait, as it resumes /dev/ppc_app at the end of its start.
    constexpr int kStartSeconds = 30;
    if (!g_ppc_event.wait_for(lock, std::chrono::seconds(kStartSeconds), [] { return g_ppc_startup.has_value(); }))
        fatal("MCP has not started the PowerPC side after %d seconds", kStartSeconds);
    if (*g_ppc_startup < 0) fatal("MCP refuses the PowerPC kernel's startup: %d", *g_ppc_startup);
}

void set_ppc_execute(uint8_t value) {
    Lock lock(g_kernel);
    if (value != 1 || g_ppc_running) return;
    g_ppc_running = true;
    request_ppc_startup([](int32_t result) {
        g_ppc_startup = result;
        g_ppc_event.notify_all();
    });
}

} // namespace iosu

using namespace iosu;

extern "C" void ios_syscall(ARMContext *c, uint32_t number) {
    Thread *self = (Thread *)c->thread;
    if (__builtin_expect(!g_trace && !self->cancelled.load(std::memory_order_acquire) &&
                             g_top_ready_priority.load(std::memory_order_acquire) <= (int32_t)self->priority,
                         1)) {
        switch (number) {
        case 0x03: c->r[0] = self->id; return;
        case 0x04: c->r[0] = kTlsSlot; return;
        case 0x05: c->r[0] = self->pid; return;
        case 0x17: c->r[0] = (uint32_t)uptime_us(); return;
        case 0x18: c->r[0] = (uint32_t)(uptime_us() * 248625 / 128000); return;
        case 0x51:
        case 0x52: c->r[0] = (uint32_t)kOk; return;
        case 0x5E: {
            uint32_t addr = c->r[0], size = c->r[1];
            int32_t res = kAccess;
            if (!size) {
                res = kOk;
            } else {
                uint64_t end = (uint64_t)addr + size;
                for (auto [low, high] : kPpcWindows)
                    if (addr >= low && addr < high && end <= high) {
                        res = kOk;
                        break;
                    }
            }
            c->r[0] = (uint32_t)res;
            return;
        }
        case 0x7A: c->r[0] = g_security_level.load(std::memory_order_relaxed); return;
        case 0x7E: c->r[0] = (uint32_t)(c->r[0] + c->r[1] > c->r[0] ? kOk : kAccess); return;
        default: break;
        }
    }
    {
        Lock lock(g_kernel);
        int32_t result;
        if (!ipc_syscall(lock, c, number, result)) result = kernel_syscall(lock, c, number);
        if (!self->cancelled.load(std::memory_order_acquire)) reschedule(lock, self, false);
        if (g_trace) trace(c, number, result);
        c->r[0] = (uint32_t)result;
    }
    // A cancelled thread ends here; no frame between this and its start holds anything to release.
    if (self->cancelled.load(std::memory_order_acquire)) _longjmp(self->exit_point, 1);
}

extern "C" void arm_call(ARMContext *c, uint32_t target) {
    if (__builtin_expect(g_func_table != nullptr, 1)) {
        uint32_t idx = hash_arm_addr(target) & g_func_mask;
        for (;;) {
            const FuncEntry &e = g_func_table[idx];
            if (__builtin_expect(e.addr == target && e.fn != nullptr, 1)) {
                e.fn(c);
                return;
            }
            if (!e.fn) break;
            idx = (idx + 1) & g_func_mask;
        }
    }
    auto found = g_functions.find(target);
    if (found == g_functions.end()) {
        const Thread *t = (const Thread *)c->thread;
        fatal("IOSU %s calls 0x%08x, which is not a recompiled function (from 0x%08x)", process_name(t->pid), target,
              c->r[14]);
    }
    found->second(c);
}

extern "C" void arm_unsupported(ARMContext *c, uint32_t addr, uint32_t word) {
    const Thread *t = (const Thread *)c->thread;
    fatal("IOSU %s reaches 0x%08x, an instruction the recompiler does not support (0x%08x)", process_name(t->pid), addr,
          word);
}

extern "C" void arm_bad_branch(ARMContext *c, uint32_t addr, uint32_t target) {
    const Thread *t = (const Thread *)c->thread;
    fatal("IOSU %s at 0x%08x jumps to 0x%08x, which the recompiler did not find", process_name(t->pid), addr, target);
}
