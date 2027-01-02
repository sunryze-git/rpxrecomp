// Context switching for the recompiled coreinit: the kernel's system calls that set, save and load OSContexts, its
// timers and interrupt callbacks, and the start of the process on its three cores (kernel.h).
//
// Recompiled code calls with C calls and returns with C returns, so loading a context cannot be a
// jump. Each context that runs gets a host stack of its own (a vehicle), and per core one vehicle
// runs at a time. A vehicle saves its place with a jump buffer in a frame that stays alive: the
// caller of OSSaveContext (ppc_save_point), or the host function that took an interrupt. Loading
// that context later resumes the vehicle there, on its own stack. A save point is dropped when its
// frame returns or is jumped over (ppc_unwound), so no load resumes a dead frame. Loading any other
// context starts a vehicle at its SRR0 from the bottom of its stack. Pick-next and the idle loop
// run on each core's scheduler vehicle, which 0x02008998 starts on the core's scheduler stack.
//
// Frames that a _longjmp skips belong to generated code or to the functions here, which hold no
// objects with destructors across a call that can jump.
#include "frame_timeline.h"
#include "guest_fault.h"
#include "host_cores.h"
#include "ios.h"
#include "kernel.h"
#include "runtime.h"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include <unordered_map>
#include <vector>
#ifdef PPC_FIBERS
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#endif

namespace kernel {
namespace {

constexpr uint32_t kCores = 3, kTimersPerCore = 5;
constexpr size_t kHostStackSize = 256u << 20;

// OSContext fields (ctxinit 0x020081E0, the kernel's loader 0xFFF07418).
constexpr uint32_t kGpr = 0x08, kCr = 0x88, kLr = 0x8C, kCtr = 0x90, kXer = 0x94, kSrr0 = 0x98, kSrr1 = 0x9C;
constexpr uint32_t kFpscr = 0xB4, kFpr = 0xB8, kState = 0x1BA, kGqr = 0x1BC, kPs1 = 0x1E0;
constexpr uint32_t kCoreTime = 0x2E0, kStartTime = 0x2F8, kSpinLocks = 0x1B8, kError = 0x300;
// State bits: the kernel saved every register, r5-r12 too (0xFFF0295C); a kernel callback's
// context (0xFFF03414); OSSaveContext saved it (0x02008728).
constexpr uint16_t kStateAllRegisters = 0x2, kStateCallback = 0x8, kStateSaved = 0x10;
// The user-mode MSR the kernel's loader gives a context (0xFFF07460): PR, FP, ME, IP, IR, DR, RI.
constexpr uint32_t kMsrUser = 0x7072, kMsrEnabled = 0x8000;

// Per-core words, as offsets in the per-core area (ppc.h).
constexpr uint32_t kWordThread = 0xE0, kWordEnabled = 0xE4, kWordPending = 0xE8, kWordFpuOwner = 0xEC;

// Interrupt sources a core can have pending: a bit per timer slot, an ICI, and IPC completions.
constexpr uint32_t kSourceIci = 1u << 8, kSourceIpc = 1u << 9, kSourceEvent = 1u << 10;
// Exception type the kernel calls coreinit's ICI handler for (0x02016B1C).
constexpr uint32_t kExceptionIci = 0xE;

// The IPC completion batch: a count and 48 message pointers (0xFFF0C13C).
constexpr uint32_t kIpcSlots = 48;
// Fields of an IPC message the kernel fills on submission (0xFFF0CCE4): the original command and
// handle, the client core plus one, and the client's process and title.
constexpr uint32_t kMessageCommand = 0x00, kMessageHandle = 0x08, kMessageCpu = 0x10, kMessagePid = 0x14;
constexpr uint32_t kMessageTitle = 0x18, kMessagePrevCommand = 0x38, kMessagePrevHandle = 0x3C;

// What __KernelGetInfo(0) reports (fn_02003368, 0x02005990): the end of the data area free for
// coreinit's heaps, and the per-core stacks.
constexpr uint32_t kDataEnd = 0x50000000;
// MEM1, whose bounds coreinit keeps as constants (0x020059B4).
constexpr uint32_t kMem1Base = 0xF4000000, kMem1Size = 0x02000000;
constexpr uint32_t kCoreStackSize = 0x10000, kExceptionStackSize = 0x4000;
constexpr uint64_t kOsTitle = 0x000500101000400Aull;
// Each core's locked cache, 16 KiB at decaf's addresses (getType0Info). coreinit reads the bases
// from __KernelGetInfo(0) +0x68 (0x02007558) and moves data in and out with fast system call 0xE.
constexpr uint32_t kLockedCacheBase = 0xFFC00000, kLockedCacheStride = 0x40000, kLockedCacheSize = 0x4000;
// DMA_L's flags; the block count is split between DMA_U's low 5 bits and DMA_L's bits 2-3.
constexpr uint32_t kDmaLoad = 0x10, kDmaTrigger = 0x2, kDmaFlush = 0x1;

struct Vehicle {
#ifdef PPC_FIBERS
    FiberState state{};
    void *mapping = nullptr;
    size_t length = 0;
    ~Vehicle() {
        free(state.jumps.extra);
        if (mapping) munmap(mapping, length);
    }
#endif
    Process *process = nullptr;
    PPCContext ctx{};
    // Its save point: loading `saved` with SRR0 `resume` returns to `point`. An interrupt's save
    // point keeps the floating-point registers in the context too; OSSaveContext leaves them to
    // the console's lazy FPU switch, so they stay in ctx.
    uint32_t saved = 0, resume = 0;
    jmp_buf *point = nullptr;
    // The host frame that holds `point`.
    uintptr_t frame = 0;
    bool fp_saved = false;
    // The bottom of its host stack, where it starts at `start`.
    jmp_buf base;
    uint32_t start = 0;
    enum class Next { Wait, Resume, Start } next = Next::Wait;
    // The core it holds, or -1.
    int core = -1;
    bool scheduler = false;
    bool in_free = false;
    uint32_t event = 0;
};

// A user-mode callback the kernel calls with its own stack and context buffer.
struct Callback {
    uint32_t entry = 0, stack = 0, context = 0;
};

struct Timer : Callback {
    bool allocated = false, armed = false;
    uint64_t deadline = 0;
    uint32_t argument = 0;
};

struct Core {
#ifdef PPC_FIBERS
    Process *process = nullptr;
    jmp_buf dispatch;
#endif
    Vehicle *running = nullptr;
    // The kernel's current context (CTX[0x58]) and FPU owner (CTX[0x5C]).
    uint32_t context = 0, fpu_owner = 0;
    Vehicle *scheduler = nullptr;
    // Interrupt sources waiting for delivery (kSource*), and an ICI that neither the idle loop nor a thread
    // has taken yet.
    uint32_t pending = 0;
    bool woken = false;
    bool sleeping = false;
    // Idle cores this core has woken that have yet to leave their host wait.
    uint32_t waking = 0;
    uint64_t wake_time = 0;
    Timer timers[kTimersPerCore];
    Callback ici;
    // coreinit's IPC driver on the core (0x1E00): its completion callback, where it takes each
    // batch, and the messages done since the last batch.
    Callback ipc;
    uint32_t ipc_batch = 0;
    std::vector<uint32_t> ipc_done;
    std::vector<uint32_t> signals;
};

struct IdleLinks {
    uint32_t messages_ready = 0;
    uint32_t kernel_notify = 0;
    uint32_t pump_thread_messages = 0;
    uint32_t pump_kernel_messages = 0;
};

struct Cores {
#ifdef PPC_FIBERS
    unsigned carriers = 0, running_carriers = 0;
#endif
    Core core[kCores];
    std::vector<std::unique_ptr<Vehicle>> vehicles;
    std::unordered_map<uint32_t, Vehicle *> saved_map;
    std::vector<Vehicle *> free_vehicles;
    // Stacks the kernel gives the process (__KernelGetInfo(0)): low and high bounds per core.
    uint32_t stack_low[kCores] = {}, stack_high[kCores] = {};
    uint32_t exception_low[kCores] = {}, exception_high[kCores] = {};
    uint32_t data_start = 0;
    // Lazily cached bundle links (initialized on first use to keep test binaries linkable without bundle_link).
    std::atomic<int8_t> runs_coreinit{-1};
    std::atomic<bool> idle_links_ready{false};
    std::once_flag idle_links_once;
    IdleLinks idle_links;
    uint32_t init_event = 0, wait_event = 0, signal_event = 0;
    struct EventWait {
        const void *key;
        uint32_t event, core;
        uint64_t deadline;
    };
    std::vector<EventWait> waiters;
    // OSWaitRendezvous (bind_rendezvous): coreinit's function, and per core the last arrival with its
    // guest thread, and as the core went on, when that thread had got the core, the host thread's CPU
    // clock and its time.
    struct Rendezvous {
        std::atomic<uint64_t> arrival{0}, left{0};
        std::atomic<clockid_t> clock{};
        std::atomic<bool> has_clock{false};
        std::atomic<uint64_t> started{0}, cpu_time{0};
        std::atomic<uint32_t> address{0}, thread{0};
        std::atomic<bool> detached{false};
    };
    ppc_func_t *wait_rendezvous = nullptr;
    std::atomic<uint64_t> arrivals{0};
    Rendezvous rendezvous[kCores];
};
ProcessLocal<Cores> g_cores;
thread_local Vehicle *tls_vehicle;
CARRIER_ACCESS Vehicle *current_vehicle() {
    __asm__ volatile("" ::: "memory");
    return tls_vehicle;
}
// Where a vehicle's host thread ends when its process exits: the bottom of vehicle_main.
thread_local jmp_buf *tls_vehicle_stop;

// The timers of every process wait on one host thread.
pthread_t g_timer_thread;
bool g_timer_started = false;
uint64_t g_timer_next_deadline = UINT64_MAX;
uint64_t g_event_next_deadline = UINT64_MAX;
const int g_timer_key = 0;

const IdleLinks &get_idle_links(Cores &cores) {
    if (__builtin_expect(!cores.idle_links_ready.load(std::memory_order_acquire), 0)) {
        std::call_once(cores.idle_links_once, [&] {
            cores.idle_links.messages_ready = bundle_link("MessagesReady");
            cores.idle_links.kernel_notify = bundle_link("KernelNotify");
            cores.idle_links.pump_thread_messages = bundle_link("PumpThreadMessages");
            cores.idle_links.pump_kernel_messages = bundle_link("PumpKernelMessages");
            cores.idle_links_ready.store(true, std::memory_order_release);
        });
    }
    return cores.idle_links;
}

inline uint32_t load_be32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}
inline void store_be32(uint8_t *p, uint32_t v) {
    v = __builtin_bswap32(v);
    memcpy(p, &v, 4);
}
inline double load_bef64(const uint8_t *p) {
    uint64_t v;
    memcpy(&v, p, 8);
    v = __builtin_bswap64(v);
    double d;
    memcpy(&d, &v, 8);
    return d;
}
inline void store_bef64(uint8_t *p, double d) {
    uint64_t v;
    memcpy(&v, &d, 8);
    v = __builtin_bswap64(v);
    memcpy(p, &v, 8);
}

uint32_t core_word(uint32_t core, uint32_t offset) { return PPC_CORE_AREA + core * 0x100 + offset; }

Vehicle *self(const char *what) {
    Vehicle *v = current_vehicle();
    if (!v) fatal("%s outside a context of a process on the recompiled coreinit", what);
    return v;
}

// --- Vehicles ------------------------------------------------------------------------------------

[[noreturn]] void run(Vehicle *v) {
    uint32_t pc = v->start;
    for (;;) {
        ppc_lookup(pc)(&v->ctx);
        // The function returned with blr, so execution goes on at LR.
        pc = v->ctx.lr;
        if (!pc) fatal("a context started at %08X returned to address 0", v->start);
    }
}

// The host frames below `below` on the vehicle's stack are gone without having returned: drops the
// guest setjmps in them. Runs on the vehicle.
void forget_jumps(Vehicle *v, uintptr_t below) { ppc_forget_jumps(&v->ctx, below); }

#ifdef PPC_FIBERS
bool fibers_enabled() {
    const char *mode = getenv("RECOMP_FIBERS");
    if (mode && strcmp(mode, "0") == 0) return false;
    unsigned long features = 0;
#if defined(__x86_64__)
    // ARCH_SHSTK_STATUS. Older kernels without shadow stacks return EINVAL.
    if (::syscall(SYS_arch_prctl, 0x5005, &features) != 0) return errno == EINVAL;
#else
    // PR_GET_SHADOW_STACK_STATUS. Kernels and CPUs without shadow stacks return EINVAL.
    if (prctl(74, &features, 0, 0, 0) != 0) return errno == EINVAL;
#endif
    return !(features & 1);
}

[[noreturn]] void return_to_carrier(jmp_buf *point) {
    ppc_fiber_modes(point);
    ppc_fiber_restore(point);
}

[[noreturn]] void dispatch(Core &core) {
    // The outgoing continuation was saved at OSSaveContext or interrupt entry.
    // Keep g_lock until the scheduler is off the outgoing stack.
    return_to_carrier(&core.dispatch);
}

#if defined(__x86_64__)
[[noreturn]] __attribute__((naked)) void enter_stack(void *, Vehicle *, void (*)(Vehicle *)) {
    // Terminate both frame-pointer and DWARF walks inside the mapping. There
    // is no caller on this stack, even when the crash reporter unwinds it.
    __asm__("mov %rdi,%rsp; xor %ebp,%ebp; push %rbp; push %rbp;"
            "mov %rsi,%rdi; call *%rdx; ud2");
}
#else
[[noreturn]] void enter_stack(void *top, Vehicle *v, void (*entry)(Vehicle *)) {
    // A return address and a frame of 0 end both walks there too. A branch through x16 may enter a function
    // where branch targets are checked.
    register void *x16 __asm__("x16") = (void *)entry;
    register Vehicle *x0 __asm__("x0") = v;
    __asm__ volatile("mov sp, %1; mov x29, xzr; mov x30, xzr; br %0" : : "r"(x16), "r"(top), "r"(x0) : "memory");
    __builtin_unreachable();
}
#endif

[[noreturn]] void activate(Vehicle *v) {
    tls_vehicle = v;
    active_fiber = &v->state;
    auto next = v->next;
    v->next = Vehicle::Next::Wait;
    jmp_buf *point = v->point;
    v->point = nullptr;
    if (next == Vehicle::Next::Start) {
        free(v->state.jumps.extra);
        v->state = {};
    }
    sched_leave();
    if (next == Vehicle::Next::Resume) {
        forget_jumps(v, v->frame);
        ppc_jump(&v->ctx, point);
    }
    ppc_apply_rounding(v->ctx.fpscr);
    enter_stack((char *)v->mapping + v->length, v, run);
}

void *carrier_main(void *arg) {
    [[maybe_unused]] frame_timeline::Guest guest_timer;
    host_cores::avoid_slow();
    Core &core = *static_cast<Core *>(arg);
    ProcessScope::enter(core.process);
    sched_mark_pausable();
    crash_thread_init();
    Cores &cores = *g_cores;
    // The recovery frame must stay on this carrier, even when a guest stack
    // moves to another pthread. A fault returns here with its vehicle active.
    guest_fault::Boundary boundary;
    if (core.process->recoverable && crash_process) {
        // A fiber's stack can be above the carrier's. A checked siglongjmp
        // would reject that switch. Fault handlers use SA_NODEFER and an
        // empty mask, so the fiber switch need not restore a signal mask.
        boundary.return_to_carrier = return_to_carrier;
        if (ppc_fiber_save(&boundary.point)) recover_guest_fault();
        guest_fault::arm(boundary, core.process->bundle, core.process->mem);
    }
    sched_enter();
    if (ppc_fiber_save(&core.dispatch)) {
        tls_vehicle = nullptr;
        active_fiber = nullptr;
    }
    while (!core.process->exiting && !core.running) sched_wait(&core);
    if (!core.process->exiting) activate(core.running);

    guest_fault::disarm();
    // Keep every carrier's TLS alive until all carriers have left guest frames.
    if (!--cores.running_carriers) {
        for (Core &other : cores.core) other.running = other.scheduler = nullptr;
        cores.saved_map.clear();
        cores.free_vehicles.clear();
        cores.waiters.clear();
        cores.vehicles.clear();
        sched_notify(&cores.running_carriers);
    } else {
        while (cores.running_carriers) sched_wait(&cores.running_carriers);
    }
    if (!--cores.carriers) sched_notify(&cores.vehicles);
    sched_leave();
    return nullptr;
}

void start_carriers(Cores &cores) {
    if (!fibers_enabled()) return;
    for (Core &core : cores.core) {
        core.process = &current_process();
        pthread_t host;
        ++cores.carriers;
        ++cores.running_carriers;
        if (pthread_create(&host, nullptr, carrier_main, &core)) fatal("cannot create core carrier");
        pthread_detach(host);
    }
}
#endif

// Waits, with the runtime lock held, until the vehicle is given a core, then resumes it at its
// save point or starts it, without the lock.
[[noreturn]] void park(Vehicle *v) {
    while (v->next == Vehicle::Next::Wait) sched_wait(v);
    Vehicle::Next next = v->next;
    v->next = Vehicle::Next::Wait;
    jmp_buf *point = nullptr;
    if (next == Vehicle::Next::Resume) {
        point = v->point;
        v->point = nullptr;
    }
    uint32_t fpscr = v->ctx.fpscr;
    sched_leave();
    // The context's rounding mode, not the one the previous context left on this host thread.
    ppc_apply_rounding(fpscr);
    if (next == Vehicle::Next::Resume) {
        forget_jumps(v, v->frame);
        _longjmp(*point, 1);
    }
    _longjmp(v->base, 1);
}

void *vehicle_main(void *arg) {
    [[maybe_unused]] frame_timeline::Guest guest_timer;
    host_cores::avoid_slow();
    Vehicle *v = (Vehicle *)arg;
    tls_vehicle = v;
    ProcessScope::enter(v->process);
    crash_thread_init();
    jmp_buf stop;
    if (_setjmp(stop)) {
        guest_fault::disarm();
        return nullptr;
    }
    tls_vehicle_stop = &stop;
    guest_fault::Boundary boundary;
    if (v->process->recoverable && crash_process) {
        if (GUEST_FAULT_SETJMP(boundary)) recover_guest_fault();
        guest_fault::arm(boundary, v->process->bundle, v->process->mem);
    }
    if (!_setjmp(v->base)) {
        sched_enter();
        park(v);
    }
    // The stack starts over, on the first run and on each later start.
    forget_jumps(v, UINTPTR_MAX);
    run(v);
}

void maybe_mark_free(Cores &cores, Vehicle *v) {
    if (!v->in_free && !v->saved && v->core < 0 && !v->scheduler && v->next == Vehicle::Next::Wait) {
        v->in_free = true;
        cores.free_vehicles.push_back(v);
    }
}

void set_saved(Cores &cores, Vehicle *v, uint32_t saved) {
    if (v->saved != saved) {
        if (v->saved) {
            auto it = cores.saved_map.find(v->saved);
            if (it != cores.saved_map.end() && it->second == v) cores.saved_map.erase(it);
        }
        v->saved = saved;
        if (saved) cores.saved_map[saved] = v;
    }
    if (!saved) maybe_mark_free(cores, v);
}

Vehicle *new_vehicle(Cores &cores) {
    auto owned = std::make_unique<Vehicle>();
    Vehicle *v = owned.get();
    v->process = &current_process();
    cores.vehicles.push_back(std::move(owned));
#ifdef PPC_FIBERS
    if (cores.carriers) {
        size_t guard = sysconf(_SC_PAGESIZE);
        v->length = guard + kHostStackSize;
        v->mapping = mmap(nullptr, v->length, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
        if (v->mapping == MAP_FAILED || mprotect((char *)v->mapping + guard, kHostStackSize, PROT_READ | PROT_WRITE))
            fatal("cannot reserve guarded guest stack");
        v->ctx.fiber = &v->state;
        return v;
    }
#endif
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, kHostStackSize);
    pthread_t host;
    if (pthread_create(&host, &attr, vehicle_main, v) != 0) fatal("cannot create a host thread");
    pthread_attr_destroy(&attr);
    pthread_detach(host);
    return v;
}

// The vehicle that saved `context`, else one that waits with no save point, else a new one.
Vehicle *vehicle_for(Cores &cores, uint32_t context) {
    if (auto it = cores.saved_map.find(context); it != cores.saved_map.end()) return it->second;
    while (!cores.free_vehicles.empty()) {
        Vehicle *v = cores.free_vehicles.back();
        cores.free_vehicles.pop_back();
        v->in_free = false;
        if (!v->saved && v->core < 0 && !v->scheduler && v->next == Vehicle::Next::Wait) return v;
    }
    return new_vehicle(cores);
}

// Whether the context a vehicle runs tests for interrupts at its next loop back-edge.
void set_attention(Vehicle *v, bool attention) { __atomic_store_n(&v->ctx.attention, attention, __ATOMIC_RELEASE); }

void check_idle(const Vehicle *v, uint32_t number) {
    if (v->core >= 0) fatal("a context is loaded on core %u while it still runs on core %d", number, v->core);
}

void give(Core &core, uint32_t number, Vehicle *v) {
    check_idle(v, number);
    core.running = v;
    v->core = (int)number;
    v->ctx.core = number;
#ifdef PPC_FIBERS
    if (v->ctx.fiber) {
        Vehicle *source = current_vehicle();
        if (!source || source->process != core.process || source->ctx.core != number) sched_notify(&core);
        return;
    }
#endif
    sched_notify(v);
}

// Gives the core to `to` and waits in `from` until it is resumed or started again. Needs the lock.
[[noreturn]] void hand_over(Cores &cores, Core &core, uint32_t number, Vehicle *from, Vehicle *to) {
    if (frame_timeline::enabled) frame_timeline::handovers.fetch_add(1, std::memory_order_relaxed);
    from->core = -1;
    maybe_mark_free(cores, from);
    give(core, number, to);
#ifdef PPC_FIBERS
    if (from->ctx.fiber) dispatch(core);
#endif
    park(from);
}

// The registers, as the kernel's loader takes them from an OSContext. The floating-point registers
// come along when the vehicle starts afresh or an interrupt saved them.
void read_context(PPCContext &c, uint32_t context, bool fp) {
    const uint8_t *base = MEM(context);
    for (uint32_t n = 0; n < 32; n++) c.r[n] = load_be32(base + kGpr + 4 * n);
    uint32_t cr = load_be32(base + kCr);
    for (uint32_t n = 0; n < 8; n++) c.cr[n] = (cr >> (28 - 4 * n)) & 0xF;
    c.lr = load_be32(base + kLr);
    c.ctr = load_be32(base + kCtr);
    uint32_t xer = load_be32(base + kXer);
    c.so = (xer >> 31) & 1;
    c.ca = (xer >> 29) & 1;
    mtxer_(&c, xer);
    for (uint32_t n = 1; n < 8; n++) c.gqr[n] = load_be32(base + kGqr + 4 * n);
    c.reserve_addr = 0xFFFFFFFFu;
    if (!fp) return;
    for (uint32_t n = 0; n < 32; n++) {
        c.f[n] = load_bef64(base + kFpr + 8 * n);
        c.p1[n] = load_bef64(base + kPs1 + 8 * n);
    }
    c.fpscr = load_be32(base + kFpscr);
}

// The registers into an OSContext, as the kernel saves an interrupted context: all of them, with
// SRR0 = resume.
void write_context(const PPCContext &c, uint32_t context, uint32_t resume, uint32_t msr) {
    uint8_t *base = MEM(context);
    for (uint32_t n = 0; n < 32; n++) store_be32(base + kGpr + 4 * n, c.r[n]);
    store_be32(base + kCr, mfcr_(c.cr[0], c.cr[1], c.cr[2], c.cr[3], c.cr[4], c.cr[5], c.cr[6], c.cr[7]));
    store_be32(base + kLr, c.lr);
    store_be32(base + kCtr, c.ctr);
    store_be32(base + kXer, mfxer_((PPCContext *)&c, c.so, c.ca));
    store_be32(base + kSrr0, resume);
    store_be32(base + kSrr1, msr);
    for (uint32_t n = 1; n < 8; n++) store_be32(base + kGqr + 4 * n, c.gqr[n]);
    for (uint32_t n = 0; n < 32; n++) {
        store_bef64(base + kFpr + 8 * n, c.f[n]);
        store_bef64(base + kPs1 + 8 * n, c.p1[n]);
    }
    store_be32(base + kFpscr, c.fpscr);
    uint16_t state;
    memcpy(&state, base + kState, 2);
    state = __builtin_bswap16((uint16_t)(__builtin_bswap16(state) | kStateAllRegisters));
    memcpy(base + kState, &state, 2);
}

void set_pending(Process *process, uint32_t number, uint32_t source);

// Loads a context on the calling vehicle's core (system calls 6 and 8), as the loader 0xFFF07418
// does, and runs it. Needs the lock; does not return.
[[noreturn]] void load(PPCContext *c, uint32_t context) {
    Vehicle *v = self("loading a context");
    Cores &cores = *g_cores;
    uint32_t number = c->core;
    Core &core = cores.core[number];
    uint16_t state = ld16(context + kState);
    st16(context + kState, state & ~(kStateSaved | kStateAllRegisters));
    st32(core_word(number, kWordEnabled), (ld32(context + kSrr1) >> 15) & 1);
    st64(context + kStartTime, os_ticks());
    uint32_t pc = ld32(context + kSrr0);
    Vehicle *target = v->saved == context ? v : vehicle_for(cores, context);
    bool resume = target->saved == context && target->resume == pc && target->point;
    // Checked before its registers change: host code on that core still uses them.
    if (target != v) check_idle(target, number);
    read_context(target->ctx, context, !resume || target->fp_saved);
    target->ctx.core = number;
    // An ICI can come after the scheduler picked this context. Like the console, which holds it back while
    // interrupts are disabled, the core takes it once the context enables them (once a handler is registered).
    if (target != v && v->scheduler && core.woken && core.ici.entry) set_pending(v->process, number, kSourceIci);
    set_attention(target, core.pending || core.waking);
    if (resume) {
        target->next = Vehicle::Next::Resume;
    } else {
        target->point = nullptr;
        target->start = pc;
        target->next = Vehicle::Next::Start;
    }
    // Clear from saved_map while holding the lock; target->next is non-Wait so it is not marked free.
    set_saved(cores, target, 0);
    if (target == v) {
#ifdef PPC_FIBERS
        if (c->fiber) dispatch(core);
#endif
        park(v);
    }
    hand_over(cores, core, number, v, target);
}

// --- Interrupts ----------------------------------------------------------------------------------

void set_pending(Process *process, uint32_t number, uint32_t source) {
    Core &core = g_cores.of(*process).core[number];
    core.pending |= source;
    uint32_t one = __builtin_bswap32(1);
    __atomic_store_n((uint32_t *)(process->mem + core_word(number, kWordPending)), one, __ATOMIC_RELEASE);
    if (core.running) set_attention(core.running, true);
    sched_notify(&core);
}

// Remove the registration before delivering the signal. Timeouts and host completions
// compete under the runtime lock, so exactly one can release an auto-reset event.
void wake_events(Process *process, const void *key, uint64_t now) {
    Cores &cores = g_cores.of(*process);
    std::erase_if(cores.waiters, [&](const Cores::EventWait &wait) {
        if (key ? wait.key != key : wait.deadline > now) {
            if (!key) g_event_next_deadline = std::min(g_event_next_deadline, wait.deadline);
            return false;
        }
        cores.core[wait.core].signals.push_back(wait.event);
        set_pending(process, wait.core, kSourceEvent);
        return true;
    });
}

// A host worker cannot call coreinit. At an interrupt boundary the interrupted thread can
// signal the event itself, including a reschedule inside OSSignalEvent. Preserve the interrupted
// registers and leave room for the PPC stack red zone and the callee's linkage area.
void deliver_event(Vehicle *v) {
    PPCContext &c = v->ctx;
    Core &core = g_cores->core[c.core];
    uint32_t event = core.signals.front();
    core.signals.erase(core.signals.begin());
    if (core.signals.empty()) core.pending &= ~kSourceEvent;
    if (!core.pending) st32(core_word(c.core, kWordPending), 0);
    st32(core_word(c.core, kWordEnabled), 0);
    PPCContext saved = c;
    c.r[1] -= 0x140;
    st32(c.r[1], saved.r[1]);
    sched_leave();
    guest_call(&c, g_cores->signal_event, event);
    sched_enter();
    saved.core = c.core;
    saved.reserve_addr = UINT32_MAX;
    const Core &resumed = g_cores->core[c.core];
    saved.attention = resumed.pending || resumed.waking;
    c = saved;
    st32(core_word(c.core, kWordEnabled), 1);
}

// Calls the callback for one of the core's pending interrupt sources as the kernel does: the
// registers go into the current context with SRR0 = resume, the callback runs on its own stack
// with interrupts disabled, and its final load of the interrupted context returns to `point`, in
// the host frame `frame`. Needs the lock and a pending source; does not return.
[[noreturn]] void deliver(Vehicle *v, uint32_t resume, jmp_buf *point, uintptr_t frame) {
    Cores &cores = *g_cores;
    uint32_t number = v->ctx.core;
    Core &core = cores.core[number];
    uint32_t interrupted = core.context;
    if (!interrupted) fatal("an interrupt on core %u, which has no current context", number);
    uint32_t source = core.pending & -core.pending;
    if (source == kSourceEvent) {
        deliver_event(v);
        sched_leave();
        ppc_jump(&v->ctx, point);
    }
    core.pending &= ~source;
    if (!core.pending) st32(core_word(number, kWordPending), 0);
    const Callback *callback;
    uint32_t argument = 0;
    if (source == kSourceIci) {
        // On the scheduler, a newer ICI can be in here too: the idle loop still has to look again.
        if (!v->scheduler) core.woken = false;
        callback = &core.ici;
    } else if (source == kSourceIpc) {
        callback = &core.ipc;
        // The kernel copies the batch out zero-padded (0xFFF0C0B4-0xFFF0C174).
        size_t count = std::min<size_t>(core.ipc_done.size(), kIpcSlots);
        st32(core.ipc_batch, count);
        for (uint32_t n = 0; n < kIpcSlots; n++) st32(core.ipc_batch + 4 + 4 * n, n < count ? core.ipc_done[n] : 0);
        core.ipc_done.erase(core.ipc_done.begin(), core.ipc_done.begin() + count);
        // Answers that devices kept can pile up past the slots: the rest take another interrupt.
        if (!core.ipc_done.empty()) set_pending(v->process, number, kSourceIpc);
    } else {
        Timer &timer = core.timers[__builtin_ctz(source)];
        callback = &timer;
        argument = timer.argument;
    }
    if (!callback->entry) fatal("an interrupt on core %u has no callback registered", number);
    write_context(v->ctx, interrupted, resume, kMsrUser | kMsrEnabled);
    set_saved(cores, v, interrupted);
    v->resume = resume;
    v->point = point;
    v->frame = frame;
    v->fp_saved = true;
    // The callback context becomes current (0xFFF02AD4-0xFFF02B58).
    uint32_t context = callback->context;
    core.context = context;
    st16(context + kSpinLocks, 0);
    st32(context + kError, 0);
    st16(context + kState, kStateCallback);
    st32(core_word(number, kWordEnabled), 0);
    PPCContext &c = v->ctx;
    c.r[1] = callback->stack;
    c.r[2] = ld32(context + kGpr + 4 * 2);
    c.r[13] = ld32(context + kGpr + 4 * 13);
    // Exception and timer callbacks take (type, interrupted, context, argument), the IPC callback
    // (interrupted, context) (0xFFF0D434-0xFFF0D454, 0x02036A24).
    if (source == kSourceIpc) {
        c.r[3] = interrupted;
        c.r[4] = context;
        c.r[5] = c.r[6] = 0;
    } else {
        c.r[3] = source == kSourceIci ? kExceptionIci : 0;
        c.r[4] = interrupted;
        c.r[5] = context;
        c.r[6] = argument;
    }
    c.lr = 0;
    if (log_enabled()) log("c%u interrupt %X at %08X: callback %08X", number, source, resume, callback->entry);
    sched_leave();
    ppc_lookup(callback->entry)(&c);
    fatal("the interrupt callback at %08X returned", callback->entry);
}

void *timer_main(void *) {
    platform::set_precise_timers();
    sched_mark_pausable();
    sched_enter();
    for (;;) {
        uint64_t now = os_ticks(), next = UINT64_MAX;
        const uint64_t host_now = guest_clock::host_ticks();
        g_event_next_deadline = UINT64_MAX;
        for (Process *process : processes()) {
            if (process->exiting) continue;
            Cores &cores = g_cores.of(*process);
            if (!cores.waiters.empty()) wake_events(process, nullptr, host_now);
            for (uint32_t number = 0; number < kCores; number++)
                for (uint32_t slot = 0; slot < kTimersPerCore; slot++) {
                    Timer &timer = cores.core[number].timers[slot];
                    if (!timer.armed) continue;
                    if (timer.deadline <= now) {
                        timer.armed = false;
                        set_pending(process, number, 1u << slot);
                    } else {
                        next = std::min(next, timer.deadline);
                    }
                }
        }
        g_timer_next_deadline = next;
        if (next == UINT64_MAX && g_event_next_deadline == UINT64_MAX) sched_wait(&g_timer_key);
        else if (guest_clock::enabled() || g_event_next_deadline != UINT64_MAX) {
            uint64_t delay = g_event_next_deadline - host_now;
            if (next != UINT64_MAX)
                delay = std::min(delay, guest_clock::enabled() ? guest_clock::timer_wait_ticks(next, now)
                                                               : guest_clock::host_wait_ticks(next - now));
            sched_wait_host_ticks(delay, &g_timer_key);
            if (guest_clock::enabled() && next != UINT64_MAX) guest_clock::maybe_advance_idle(next);
        } else {
            sched_wait_until(next, &g_timer_key);
        }
        g_timer_next_deadline = 0;
    }
}

void arm_timer_thread() {
    g_timer_next_deadline = 0;
    if (!g_timer_started) {
        g_timer_started = true;
        if (pthread_create(&g_timer_thread, nullptr, timer_main, nullptr) != 0) fatal("cannot create a host thread");
        pthread_detach(g_timer_thread);
        return;
    }
    sched_notify(&g_timer_key);
}

// Timer IDs carry their core in bits 31-30 under the kernel's 0xBAD6CAFE mask (0xFFF06050).
constexpr uint32_t kTimerMask = 0xBAD6CAFE;
Timer *timer_from(uint32_t id, uint32_t &number) {
    uint32_t raw = id ^ kTimerMask;
    number = raw >> 30;
    uint32_t slot = raw & 0xFF;
    if (number >= kCores || slot >= kTimersPerCore) return nullptr;
    Timer &timer = g_cores->core[number].timers[slot];
    return timer.allocated ? &timer : nullptr;
}

// --- System calls --------------------------------------------------------------------------------

uint32_t msr(uint32_t number) { return kMsrUser | (ld32(core_word(number, kWordEnabled)) & 1 ? kMsrEnabled : 0); }

void set_fpu_owner(Core &core, uint32_t number, uint32_t context) {
    core.fpu_owner = context;
    st32(core_word(number, kWordFpuOwner), context);
}

// 8 with r4 = 0 and the start of 8 with r4 != 0 (0xFFF01D80): the context becomes current, and its
// saved MSR keeps FP only when it owns the FPU.
void set_current(Core &core, uint32_t context) {
    core.context = context;
    uint32_t srr1 = ld32(context + kSrr1);
    st32(context + kSrr1, core.fpu_owner == context ? srr1 | 0x2000 : srr1 & ~0x2000u);
}

// 0x600: folds the time since the context's start time into its time on this core and returns its
// total; r4 = 1 stops the clock (0xFFF019E0).
void account_time(PPCContext *c) {
    uint32_t context = c->r[3], stop = c->r[4];
    uint64_t start = ld64(context + kStartTime);
    if (start) {
        uint64_t now = os_ticks();
        uint32_t slot = context + kCoreTime + 8 * c->core;
        st64(slot, ld64(slot) + (now - start));
        st64(context + kStartTime, stop ? 0 : now);
    }
    uint64_t total = 0;
    for (uint32_t n = 0; n < kCores; n++) total += ld64(context + kCoreTime + 8 * n);
    return_u64(c, total);
}

// 0xE (DMA_U, DMA_L): a locked cache DMA (0xFFF018FC), finished before the call returns. The load
// bit moves memory into the locked cache; without it the locked cache goes to memory.
void locked_cache_dma(PPCContext *c) {
    uint32_t upper = c->r[3], lower = c->r[4];
    if (!(lower & kDmaTrigger) || (lower & kDmaFlush)) fatal("locked cache DMA_L %08X is not implemented", lower);
    uint32_t blocks = ((upper & 0x1F) << 2) | ((lower >> 2) & 3);
    if (!blocks) blocks = 128;
    uint32_t memory = upper & ~0x1Fu, cache = lower & ~0x1Fu;
    if (lower & kDmaLoad) memmove(MEM(cache), MEM(memory), blocks * 32);
    else memmove(MEM(memory), MEM(cache), blocks * 32);
    c->r[3] = 1;
}

// 0x10: the FPU owner's registers go into its context and it gives up the FPU (0xFFF0196C). Here
// every context's registers live in its vehicle.
void flush_fpu(Cores &cores, Core &core, uint32_t number) {
    if (uint32_t owner = core.fpu_owner) {
        Vehicle *v = nullptr;
        if (core.context == owner && core.running && core.running->core == (int)number) {
            v = core.running;
        } else if (auto it = cores.saved_map.find(owner); it != cores.saved_map.end()) {
            v = it->second;
        }
        if (v) {
            uint8_t *base = MEM(owner);
            for (uint32_t n = 0; n < 32; n++) {
                store_bef64(base + kFpr + 8 * n, v->ctx.f[n]);
                store_bef64(base + kPs1 + 8 * n, v->ctx.p1[n]);
            }
            store_be32(base + kFpscr, v->ctx.fpscr);
        }
        set_fpu_owner(core, number, 0);
    }
}

// A vehicle that starts at `entry` with the stack pointer `sp`, as a core's first context does.
Vehicle *new_entry_vehicle(Cores &cores, uint32_t sp, uint32_t entry) {
    Vehicle *v = new_vehicle(cores);
    v->ctx.r[1] = sp;
    st32(sp, 0);
    st32(sp + 4, 0);
    v->ctx.r[2] = current_bundle().sda2_base;
    v->ctx.r[13] = current_bundle().sda_base;
    // Default threads start in place, bypassing the first OSContext restore.
    v->ctx.fpscr = FPSCR_NI;
    v->ctx.reserve_addr = 0xFFFFFFFFu;
    v->start = entry;
    v->next = Vehicle::Next::Start;
    return v;
}

// 0x1C00: starts a core of the process at an entry point with a stack (0x020213A0). Cores 0 and 2
// start this way after the main core's OS init.
void start_core(PPCContext *c) {
    uint32_t number = c->r[3], entry = c->r[4], high = c->r[6];
    Cores &cores = *g_cores;
    if (number >= kCores || cores.core[number].running) fatal("system call 0x1C00 for core %u, which runs", number);
    give(cores.core[number], number, new_entry_vehicle(cores, (high & ~7u) - 8, entry));
    c->r[3] = 0;
}

// 0x1E00(48, batch, entry, stack, context): coreinit's IPC driver registers the core's completion
// callback (0xFFF0B568). The kernel keeps the first registration with 48 slots and answers 0
// whatever it keeps.
void register_ipc(PPCContext *c) {
    Core &core = g_cores->core[c->core];
    if (c->r[3] == kIpcSlots && c->r[4] && !core.ipc_batch) {
        core.ipc_batch = c->r[4];
        core.ipc = {c->r[5], c->r[6], c->r[7]};
    }
    c->r[3] = 0;
}

// 0x1F00: coreinit's IPC driver closes on the core as its process ends (0x020344E0). The kernel
// drops the answers not yet taken and forgets the callback (0xFFF0B680).
void unregister_ipc(PPCContext *c) {
    Core &core = g_cores->core[c->core];
    core.ipc = {};
    core.ipc_batch = 0;
    core.ipc_done.clear();
    core.pending &= ~kSourceIpc;
    if (!core.pending) st32(core_word(c->core, kWordPending), 0);
    c->r[3] = 0;
}

// 0x2000(message): passes a message of the core's IPC driver on (0xFFF0B7A4). The host's IOS layer
// answers it at once or keeps it, and an answer waits for the core's IPC callback as an interrupt.
// New submissions back off once 48 answers are queued; deferred completions can exceed 48 and drain
// in batches of 48.
void submit_ipc(PPCContext *c) {
    uint32_t message = c->r[3], number = c->core;
    Core &core = g_cores->core[number];
    if (!core.ipc_batch) fatal("an IPC message from core %u, which has no IPC callback", number);
    if (core.ipc_done.size() >= kIpcSlots) {
        c->r[3] = (uint32_t)-8;
        return;
    }
    st32(message + kMessagePrevCommand, ld32(message + kMessageCommand));
    st32(message + kMessagePrevHandle, ld32(message + kMessageHandle));
    st32(message + kMessageCpu, number + 1);
    st32(message + kMessagePid, current_process().upid);
    st64(message + kMessageTitle, title_id());
    if (ios::submit(message, number)) complete_ipc(number, message);
    c->r[3] = 0;
}

// 0x800: __KernelSetUserModeExHandler(type, {entry, stack, context}, previous out). Only the ICI
// handler (type 0xE) is called here; no exception reaches the others.
void set_exception_handler(PPCContext *c) {
    uint32_t type = c->r[3], handler = c->r[4], out = c->r[5];
    Core &core = g_cores->core[c->core];
    if (out) {
        st32(out, type == kExceptionIci ? core.ici.entry : 0);
        st32(out + 4, type == kExceptionIci ? core.ici.stack : 0);
        st32(out + 8, type == kExceptionIci ? core.ici.context : 0);
    }
    if (type == kExceptionIci) {
        core.ici = {ld32(handler), ld32(handler + 4), ld32(handler + 8)};
        if (core.ici.entry && core.woken && core.running && !core.running->scheduler) {
            set_pending(&current_process(), c->core, kSourceIci);
        } else if (!core.ici.entry && (core.pending & kSourceIci)) {
            core.pending &= ~kSourceIci;
            if (!core.pending) st32(core_word(c->core, kWordPending), 0);
            if (core.running) set_attention(core.running, core.pending || core.waking);
        }
    }
    c->r[3] = 0;
}

// 0xB00-0xE00: the core's kernel timers. A primed timer calls its callback on its own core at an
// absolute time (0x020042F0).
void timer_call(PPCContext *c, uint32_t number) {
    Core &core = g_cores->core[c->core];
    switch (number) {
    case 0x0B: {
        for (uint32_t slot = 0; slot < kTimersPerCore; slot++) {
            Timer &timer = core.timers[slot];
            if (timer.allocated) continue;
            timer = Timer{};
            timer.allocated = true;
            timer.entry = c->r[3];
            timer.stack = c->r[4];
            timer.context = c->r[5];
            c->r[3] = (c->core << 30 | slot) ^ kTimerMask;
            return;
        }
        c->r[3] = (uint32_t)-1;
        return;
    }
    case 0x0C:
    case 0x0D:
    case 0x0E: {
        uint32_t owner;
        Timer *timer = timer_from(c->r[3], owner);
        if (!timer || owner != c->core) {
            c->r[3] = (uint32_t)-1;
            return;
        }
        if (number == 0x0C) {
            *timer = Timer{};
            core.pending &= ~(1u << (timer - core.timers));
            if (!core.pending) st32(core_word(c->core, kWordPending), 0);
        } else if (number == 0x0D) {
            timer->deadline = (uint64_t)c->r[5] << 32 | c->r[6];
            timer->argument = c->r[9];
            timer->armed = true;
            if (!g_timer_started || timer->deadline < g_timer_next_deadline) arm_timer_thread();
        } else {
            timer->armed = false;
        }
        c->r[3] = 0;
        return;
    }
    }
}

// 0x1D00: __KernelSendICI(type, core). Type 2 asks the core to reschedule: an idle core goes back
// to its idle loop's check, a busy one takes the ICI callback when it next enables interrupts. A core on
// its scheduler goes on to one or the other (load, host_IdlePoll).
void send_ici(PPCContext *c) {
    uint32_t type = c->r[3], number = c->r[4];
    if (type != 2) fatal("ICI type %u is not implemented", type);
    if (number >= kCores) RETURN(0);
    Core &core = g_cores->core[number];
    Core &sender = g_cores->core[c->core];
    if (core.sleeping && sender.running && number != c->core) {
        if (!sender.waking) sender.wake_time = guest_clock::host_ns();
        sender.waking |= 1u << number;
        set_attention(sender.running, true);
    }
    core.woken = true;
    if (core.running && !core.running->scheduler && core.ici.entry) set_pending(&current_process(), number, kSourceIci);
    else sched_notify(&core);
    RETURN(0);
}

// The sender usually continues first. On the console even the slowest measured idle wake
// took 16 us. Past that point let a descheduled host thread get a CPU before we run on.
void check_wakes(Core &sender, uint64_t now) {
    if (now - sender.wake_time < 16'000) {
        set_attention(sender.running, true);
        return;
    }
    while (sender.waking) sched_wait(&sender);
}

// The fast system calls (the low five bits of r0), which answer in registers. Needs the lock.
void fast_call(PPCContext *c, Cores &cores, Core &core, uint32_t addr) {
    switch (c->r[0] & 0x1F) {
    case 6: load(c, c->r[3]);
    case 8:
        set_current(core, c->r[3]);
        if (c->r[4]) load(c, c->r[3]);
        return;
    case 0xA: set_fpu_owner(core, c->core, c->r[3]); return;
    case 0xB:
        if (core.fpu_owner == c->r[3]) set_fpu_owner(core, c->core, c->r[4]);
        return;
    case 0xE: locked_cache_dma(c); return;
    case 0x11:
        // (bank, index), from the kernel's register table (0xFFE85928).
        c->r[3] = read_register(c->r[3], c->r[4]);
        return;
    case 0x12: write_register(c->r[3], c->r[4], c->r[5]); return;
    case 0x19: // OSGetSecurityLevel on a retail process
        c->r[3] = 0;
        return;
    case 0x10:
        flush_fpu(cores, core, c->core);
        c->r[3] = c->r[4] = 0;
        return;
    default: fatal("fast system call %X at %08X is not implemented", c->r[0], addr);
    }
}

} // namespace

bool runs_coreinit() {
    Cores &cores = *g_cores;
    int8_t cached = cores.runs_coreinit.load(std::memory_order_relaxed);
    if (__builtin_expect(cached < 0, 0)) {
        cached = bundle_link_or_zero("CoreinitEntry") != 0 ? 1 : 0;
        cores.runs_coreinit.store(cached, std::memory_order_relaxed);
    }
    return cached != 0;
}

void complete_ipc(uint32_t number, uint32_t message) {
    Core &core = g_cores->core[number];
    if (!core.ipc_batch) return;
    core.ipc_done.push_back(message);
    set_pending(&current_process(), number, kSourceIpc);
}

void wait_event(PPCContext *c, const void *key, uint64_t ticks) {
    if (!runs_coreinit()) {
        if (ticks == UINT64_MAX) sched_wait(key);
        else sched_wait_host_ticks(ticks, key);
        return;
    }
    Vehicle *v = self("waiting for a host event");
    Cores &cores = *g_cores;
    if (!v->event) {
        if (!cores.init_event) {
            cores.init_event = loaded_library_function("coreinit", "OSInitEvent");
            cores.wait_event = loaded_library_function("coreinit", "OSWaitEvent");
            cores.signal_event = loaded_library_function("coreinit", "OSSignalEvent");
            if (!cores.init_event || !cores.wait_event || !cores.signal_event)
                fatal("coreinit is missing event functions");
        }
        v->event = system_arena().alloc(0x30, 8);
        if (!v->event) fatal("cannot allocate a coreinit event");
        sched_leave();
        guest_call(c, cores.init_event, v->event, 0, 1);
        sched_enter();
        return; // Initialization dropped the lock. Recheck before arming.
    }
    // A frame-locked clock can stop until this very wait ends. Use host time for the
    // wakeup, then let the caller account for pauses and excluded recording time.
    const uint64_t now = guest_clock::host_ticks();
    const uint64_t deadline = now + std::min(ticks, UINT64_MAX - now);
    cores.waiters.push_back({key, v->event, c->core, deadline});
    if (deadline < g_event_next_deadline) {
        g_event_next_deadline = deadline;
        const uint64_t guest_now = os_ticks();
        if (!g_timer_started || guest_clock::enabled() ||
            (g_timer_next_deadline > guest_now && ticks < g_timer_next_deadline - guest_now))
            arm_timer_thread();
    }
    sched_leave();
    guest_call(c, cores.wait_event, v->event);
    sched_enter();
}

void signal_event(const void *key) {
    if (!runs_coreinit()) return sched_notify(key);
    if (!current_process().exiting) wake_events(&current_process(), key, 0);
}

void map_coreinit_memory(uint32_t start) {
    mem_commit(start, kDataEnd - start);
    mem_commit(kMem1Base, kMem1Size);
    mem_commit(kBucketBase, kBucketSize);
    for (uint32_t n = 0; n < kCores; n++) mem_commit(kLockedCacheBase + n * kLockedCacheStride, kLockedCacheSize);
    g_cores->data_start = start;
}

void start_cores() {
    Cores &cores = *g_cores;
    for (uint32_t n = 0; n < kCores; n++) {
        uint32_t size = n == 1 ? std::max(current_bundle().stack_size, 0x40000u) : kCoreStackSize;
        cores.stack_low[n] = system_arena().alloc(size, 16);
        cores.stack_high[n] = cores.stack_low[n] + size;
        cores.exception_low[n] = system_arena().alloc(kExceptionStackSize, 16);
        cores.exception_high[n] = cores.exception_low[n] + kExceptionStackSize;
        if (!cores.stack_low[n] || !cores.exception_low[n]) fatal("no memory for the core stacks");
    }
#ifdef PPC_FIBERS
    start_carriers(cores);
#endif
    // The entry point runs on core 1, the main core, on its default thread's stack.
    give(cores.core[1], 1, new_entry_vehicle(cores, cores.stack_high[1] - 8, bundle_link("CoreinitEntry")));
}

bool kernel_info(uint32_t type, uint32_t buffer, uint32_t size) {
    Cores &cores = *g_cores;
    const RecompBundle &bundle = current_bundle();
    memset(MEM(buffer), 0, size);
    auto word = [&](uint32_t offset, uint32_t value) {
        if (offset + 4 <= size) st32(buffer + offset, value);
    };
    switch (type) {
    case 0:
        // fn_02003368 copies these out at 0x0200339C-0x02003560.
        word(0x00, current_process().upid);
        word(0x0C, cores.data_start);
        word(0x10, kDataEnd);
        // The physical address of 0x10000000: one address space here (0x02003120).
        word(0x14, 0x10000000);
        word(0x2C, bundle.sda_base);
        word(0x30, bundle.sda2_base);
        for (uint32_t n = 0; n < kCores; n++) {
            word(0x38 + 4 * n, cores.stack_low[n]);
            word(0x44 + 4 * n, cores.stack_high[n]);
            word(0x50 + 4 * n, cores.exception_low[n]);
            word(0x5C + 4 * n, cores.exception_high[n] - 8);
            word(0x68 + 4 * n, kLockedCacheBase + n * kLockedCacheStride);
        }
        word(0xA0, (uint32_t)(title_id() >> 32));
        word(0xA4, (uint32_t)title_id());
        // Read only by MCP_GetOverlayAppInfo (0x0205B524), which looks the applets up in MCP's title
        // list with it. The OS title, which their app.xml names as os_version, is inferred.
        word(0xA8, (uint32_t)(kOsTitle >> 32));
        word(0xAC, (uint32_t)kOsTitle);
        return true;
    case 1:
        // OSSystemInfo (0x100605C0): the clocks, the time base at boot, L2 sizes and CPU ratio.
        word(0x00, 248625000);
        word(0x04, 1243125000);
        for (uint32_t n = 0; n < kCores; n++) word(0x10 + 4 * n, 0x80000);
        word(0x1C, 5);
        return true;
    case 3: {
        // The argument string: NUL-separated arguments, then an empty one (0x020034D0).
        std::string name = std::string(bundle.modules[0].name) + ".rpx";
        if (name.size() + 2 <= size) memcpy(MEM(buffer), name.c_str(), name.size() + 1);
        return true;
    }
    case 6:
        word(0x00, (uint32_t)(kOsTitle >> 32));
        word(0x04, (uint32_t)kOsTitle);
        return true;
    }
    return false;
}

void wake_cores(Process &process) {
    Cores &cores = g_cores.of(process);
    for (Core &core : cores.core) sched_notify(&core);
}

void wake_timers() {
    if (g_timer_started) sched_notify(&g_timer_key);
}

void end_contexts(Process &process) {
    Cores &cores = g_cores.of(process);
    for (auto &v : cores.vehicles) {
        set_attention(v.get(), true);
        sched_notify(v.get());
    }
    wake_cores(process);
}

namespace {
void contexts_on_pause(bool paused) {
    if (!paused) return;
    for (Process *process : processes()) {
        if (process->exiting) continue;
        Cores &cores = g_cores.of(*process);
        for (Core &core : cores.core)
            if (core.running) set_attention(core.running, true);
    }
}
const int g_contexts_pause_hook = (guest_on_pause(contexts_on_pause, true), 0);
} // namespace

void stop_context_if_exiting() {
    Vehicle *v = current_vehicle();
    if (!v || !v->process->exiting) return;
    // The process's memory goes to the next process in its slot (create_program), so the vehicle
    // touches nothing of it again: it is freed and its host thread ends.
    Cores &cores = g_cores.of(*v->process);
#ifdef PPC_FIBERS
    if (v->ctx.fiber) dispatch(cores.core[v->core]);
#endif
    for (Core &core : cores.core) {
        if (core.running == v) core.running = nullptr;
        if (core.scheduler == v) core.scheduler = nullptr;
    }
    set_saved(cores, v, 0);
    if (v->in_free) {
        std::erase(cores.free_vehicles, v);
        v->in_free = false;
    }
    std::erase_if(cores.vehicles, [v](const std::unique_ptr<Vehicle> &owned) { return owned.get() == v; });
    if (cores.vehicles.empty()) sched_notify(&cores.vehicles);
    tls_vehicle = nullptr;
    sched_leave();
    _longjmp(*tls_vehicle_stop, 1);
}

bool wait_contexts_stopped(Process &process) {
    uint64_t instance = process.instance;
    Cores &cores = g_cores.of(process);
#ifdef PPC_FIBERS
    while (!cores.vehicles.empty() || cores.carriers) {
#else
    while (!cores.vehicles.empty()) {
#endif
        sched_wait(&cores.vehicles);
        if (!process_by_instance(instance)) return false;
    }
    return true;
}

bool context_syscall(PPCContext *c, uint32_t addr) {
    uint32_t r0 = c->r[0], fast = r0 & 0x1F, number = (r0 >> 8) & 0xFF;
    if (!fast && number != 0x06 && number != 0x08 && (number < 0x0B || number > 0x0E) && number != 0x1C &&
        number != 0x1D && number != 0x1E && number != 0x1F && number != 0x19 && number != 0x20 && number != 0x4A)
        return false;
    if (!runs_coreinit()) return false;
    // Core-local and stateless fast/regular syscalls need neither the runtime lock nor a vehicle lookup.
    if (fast == 7) {
        c->r[4] = ld32(core_word(c->core, kWordEnabled));
        c->r[3] = msr(c->core);
        return true;
    }
    if (fast == 9) {
        c->r[3] = g_cores->core[c->core].fpu_owner;
        return true;
    }
    if (!log_enabled()) {
        if (fast == 0xA) {
            set_fpu_owner(g_cores->core[c->core], c->core, c->r[3]);
            return true;
        }
        if (fast == 0xB) {
            Core &core = g_cores->core[c->core];
            if (core.fpu_owner == c->r[3]) set_fpu_owner(core, c->core, c->r[4]);
            return true;
        }
        if (fast == 0xE) {
            locked_cache_dma(c);
            return true;
        }
        if (fast == 0x19) {
            c->r[3] = 0;
            return true;
        }
        if (!fast && number == 0x06) {
            account_time(c);
            return true;
        }
    }
    Vehicle *v = self("a system call");
    jmp_buf point;
    if (number == 0x4A && ppc_setjmp(c, point)) return true;
    sched_enter();
    Cores &cores = *g_cores;
    Core &core = cores.core[c->core];
    if (log_enabled()) log("c%u sc %X(%08X, %08X, %08X) at %08X", c->core, r0, c->r[3], c->r[4], c->r[5], addr);
    if (fast) {
        fast_call(c, cores, core, addr);
        sched_leave();
        return true;
    }
    switch (number) {
    case 0x06: account_time(c); break;
    case 0x08: set_exception_handler(c); break;
    case 0x0B:
    case 0x0C:
    case 0x0D:
    case 0x0E: timer_call(c, number); break;
    case 0x19:
        if (log_enabled()) log("process exits with %d", (int)c->r[3]);
        if (!exit_process()) request_host_exit((int)c->r[3]);
        stop_thread_if_exiting();
        break;
    case 0x1C: start_core(c); break;
    case 0x1D: send_ici(c); break;
    case 0x1E: register_ipc(c); break;
    case 0x1F: unregister_ipc(c); break;
    case 0x20: submit_ipc(c); break;
    case 0x4A:
        // Coreinit enabled interrupts with one pending (0x02016F5C).
        if (core.pending) deliver(v, addr + 4, &point, (uintptr_t)__builtin_frame_address(0));
        st32(core_word(c->core, kWordEnabled), 1);
        st32(core_word(c->core, kWordPending), 0);
        break;
    }
    sched_leave();
    return true;
}

} // namespace kernel

using namespace kernel;

PPCContext *kernel::running_context() {
    Vehicle *v = current_vehicle();
    return v ? &v->ctx : nullptr;
}

namespace {
// Whether a context is the OSThread of the core's thread as it exits: its tag (0x74487244, "tHrD")
// and its state, 0 when detached or 8 when moribund (OSExitThread 0x02022578).
bool exiting_thread(uint32_t core, uint32_t context) {
    constexpr uint32_t kThreadTag = 0x320, kThreadState = 0x324, kTagThread = 0x74487244;
    constexpr uint8_t kInactive = 0, kMoribund = 8;
    if (context != ld32(core_word(core, kWordThread)) || ld32(context + kThreadTag) != kTagThread) return false;
    uint8_t state = ld8(context + kThreadState);
    return state == kInactive || state == kMoribund;
}
} // namespace

extern "C" void ppc_save_point(PPCContext *c, jmp_buf *point, uintptr_t frame) {
    Vehicle *v = self("OSSaveContext");
    sched_enter();
    // coreinit saves an exiting thread's context once more and never loads it again (0x02020B84):
    // the vehicle is then free for another context.
    bool final = exiting_thread(c->core, c->r[3]);
    v->resume = c->lr;
    v->point = final ? nullptr : point;
    v->frame = frame;
    v->fp_saved = false;
    set_saved(*g_cores, v, final ? 0 : c->r[3]);
    sched_leave();
}

extern "C" void ppc_unwound(uintptr_t below) {
    Vehicle *v = current_vehicle();
    if (!v || !v->point || v->frame >= below) return;
    sched_enter();
    v->point = nullptr;
    sched_leave();
}

// A loop back-edge at `addr` saw its core flagged (ppc.h). With interrupts disabled the source stays
// pending for system call 0x4A00, as the kernel leaves it. The recompiled code around the test keeps registers
// in host registers and does not read them again (`interrupted` in llvm_helpers.ll).
extern "C" void ppc_interrupt(PPCContext *c, uint32_t addr) {
    Vehicle *v = self("an interrupt test");
    uint8_t before[offsetof(PPCContext, pc)]; // r, f, p1, LR and CTR
    memcpy(before, c, sizeof before);
    jmp_buf point;
    if (ppc_setjmp(c, point)) {
        static std::atomic_flag logged;
        if (memcmp(before, c, sizeof before) && !logged.test_and_set())
            log_line("the program changed the registers of a thread that was interrupted at %08X, which it can miss",
                     addr);
        return;
    }
    sched_enter();
    set_attention(v, false);
    Core &core = g_cores->core[c->core];
    if (core.waking) check_wakes(core, guest_clock::host_ns());
    if (core.pending && ld32(core_word(c->core, kWordEnabled)))
        deliver(v, addr, &point, (uintptr_t)__builtin_frame_address(0));
    sched_leave();
}

// 0x02008998(entry, stack): pick-next on the core's scheduler stack, with LR = 0. It runs on the
// core's scheduler vehicle, while the caller's vehicle waits to be loaded again.
extern "C" void host_SwitchStack(PPCContext *c) {
    Vehicle *v = self("the scheduler");
    uint32_t entry = c->r[3], stack = c->r[4] - 8;
    st32(stack, 0);
    st32(stack + 4, 0);
    sched_enter();
    Cores &cores = *g_cores;
    uint32_t number = c->core;
    Core &core = cores.core[number];
    if (!core.scheduler) {
        core.scheduler = new_vehicle(cores);
        core.scheduler->scheduler = true;
    }
    Vehicle *s = core.scheduler;
    if (s != v) {
        check_idle(s, number);
        auto *fiber = s->ctx.fiber;
        s->ctx = *c;
        s->ctx.fiber = fiber;
    }
    s->ctx.r[1] = stack;
    s->ctx.lr = 0;
    s->ctx.ctr = entry;
    s->point = nullptr;
    s->start = entry;
    s->next = Vehicle::Next::Start;
    if (s == v) {
#ifdef PPC_FIBERS
        if (c->fiber) dispatch(core);
#endif
        park(s);
    }
    hand_over(cores, core, number, v, s);
}

// coreinit is ready for kernel messages and the kernel has some for the core (0x0201DB0C).
bool messages_waiting(const IdleLinks &links, uint32_t number) {
    return ld32(links.messages_ready) && (ld32(ld32(links.kernel_notify)) & (0x10000u << number));
}

// 0x0201DB00, the poll for kernel messages. Called from a thread (OSYieldThread, OSWaitRendezvous,
// the default heap's init), it runs the pump for a current thread (0x0201DB68) when messages wait
// and returns at once otherwise. The system call 0x2C00 it makes before the pump returns at once
// when messages wait, so it is left out. The idle loop, which has no current thread, calls it on
// each pass while the core has no thread ready; that call waits here until something may have
// changed for the core: an ICI, a kernel message, or an interrupt, which it takes as the kernel
// would take it in the idle loop.
extern "C" void host_IdlePoll(PPCContext *c) {
    const IdleLinks &links = get_idle_links(*g_cores);
    if (ld32(core_word(c->core, kWordThread))) {
        if (messages_waiting(links, c->core)) guest_call(c, links.pump_thread_messages);
        return;
    }
    Vehicle *v = self("the idle loop");
    uint32_t resume = c->lr;
    jmp_buf point;
    if (ppc_setjmp(c, point)) return;
    sched_enter();
    Core &core = g_cores->core[c->core];
    bool pump = false;
    for (;;) {
        if (core.woken) {
            core.woken = false;
            core.pending &= ~kSourceIci;
            if (!core.pending) st32(core_word(c->core, kWordPending), 0);
            // Acknowledge before running guest code that might need a lock held by the sender.
            for (Core &sender : g_cores->core) {
                if (!(sender.waking & (1u << c->core))) continue;
                sender.waking &= ~(1u << c->core);
                if (!sender.waking) sched_notify(&sender);
            }
            break;
        }
        if (core.pending && ld32(core_word(c->core, kWordEnabled)))
            deliver(v, resume, &point, (uintptr_t)__builtin_frame_address(0));
        if (messages_waiting(links, c->core)) {
            pump = true;
            break;
        }
        core.sleeping = true;
        sched_wait_until(os_ticks() + kTicksPerSecond / 200, &core);
        core.sleeping = false;
    }
    sched_leave();
    if (pump) guest_call(c, links.pump_kernel_messages);
}

namespace {
// How far a core that goes first has to get after a rendezvous, in host CPU time, and how long another
// waits for it at most, in wall time. The thread that crashed (#280) needed up to 43 us to end.
constexpr uint64_t kRendezvousLead = 500'000, kRendezvousLimit = 20'000'000;

uint64_t clock_ns(clockid_t clock) {
    timespec t;
    return clock_gettime(clock, &t) == 0 ? uint64_t(t.tv_sec) * 1'000'000'000 + t.tv_nsec : UINT64_MAX;
}

// Whether a thread is ready (1) or running (2). One that another thread interrupted stays so until it ends.
bool runnable(uint32_t thread) {
    const uint8_t state = ld8(thread + 0x324);
    return state == 1 || state == 2;
}

// When a thread last got its core (load), or 0 once it lost it (account_time). A core's first thread has
// none until then.
uint64_t start_time(uint32_t thread) { return thread ? ld64(thread + kStartTime) : 0; }

// Holds a core back after a rendezvous until the others in the mask that go first got ahead. A detached
// thread goes first, since no other can wait for its end, and among equals the last to arrive.
void follow_rendezvous(Cores &cores, uint32_t number, uint32_t address, uint32_t mask, uint64_t own_arrival,
                       bool detached, uint64_t limit) {
    const uint64_t start = clock_ns(CLOCK_MONOTONIC);
    for (uint32_t core = 0; core < kCores; core++) {
        if (core == number || !(mask >> core & 1)) continue;
        const auto &other = cores.rendezvous[core];
        const uint64_t arrival = other.arrival;
        uint64_t progress = 0, started = 0, cpu_time = 0;
        for (;;) {
            // The other core went on to another rendezvous, or prepared this one for its next use, which
            // clears the marks.
            if (other.arrival != arrival || other.address != address || !ld32(address + 4 * number)) break;
            if (detached != other.detached ? detached : own_arrival > arrival) break;
            if (other.left == arrival) {
                if (!other.has_clock) {
                    const bool current = ld32(core_word(core, kWordThread)) == other.thread;
                    if (!current && !(other.detached && runnable(other.thread))) break;
                } else {
                    if (!cpu_time) {
                        started = other.started;
                        cpu_time = other.cpu_time;
                    }
                    // The clock of a host thread that ended normally reads as UINT64_MAX.
                    const uint64_t next_started = start_time(other.thread), now = clock_ns(other.clock);
                    const bool current = ld32(core_word(core, kWordThread)) == other.thread;
                    if (!current && !(other.detached && runnable(other.thread))) break;
                    // A thread that interrupted the other one can share its host thread, so only time without an
                    // interrupt is progress. The start time shows one that began and ended since the last pass.
                    if (current && start_time(other.thread) == started && (started || !other.started))
                        progress += now - cpu_time;
                    started = next_started;
                    cpu_time = now;
                    if (progress >= kRendezvousLead) break;
                }
            }
            const uint64_t waited = clock_ns(CLOCK_MONOTONIC) - start;
            if (waited >= limit) return;
            // Sleeping lets the host move the late thread to this CPU, which yielding may not.
            if (waited < 50'000) sched_yield();
            else usleep(50);
        }
    }
}

// The console's cores leave a rendezvous together, and programs rely on it: a thread ends there whose
// stack another core reuses next (#280). The host can pause that thread.
void wait_rendezvous(PPCContext *c) {
    constexpr uint32_t kThreadAttributes = 0x325, kDetached = 8;
    Cores &cores = *g_cores;
    const uint32_t address = c->r[3], mask = c->r[4], number = c->core;
    auto &own = cores.rendezvous[number];
    const uint64_t arrival = ++cores.arrivals;
    const uint32_t thread = ld32(core_word(number, kWordThread));
    const bool detached = thread && (ld8(thread + kThreadAttributes) & kDetached);
    own.address = address;
    own.thread = thread;
    own.detached = detached;
    own.arrival = arrival;
    // A core that sees this one's mark in the rendezvous must also see its arrival.
    std::atomic_thread_fence(std::memory_order_seq_cst);
    cores.wait_rendezvous(c);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    follow_rendezvous(cores, number, address, mask, arrival, detached, kRendezvousLimit);
    // An interrupt inside coreinit's function can move the thread or let another one arrive here.
    if (c->core != number || own.arrival != arrival) return;
    // The wait above is no progress of the thread, so its CPU time counts from here.
    clockid_t clock{};
    const bool has_clock = pthread_getcpuclockid(pthread_self(), &clock) == 0;
    own.clock = clock;
    own.has_clock = has_clock;
    own.started = start_time(thread);
    own.cpu_time = has_clock ? clock_ns(clock) : 0;
    own.left = arrival;
}
} // namespace

ppc_func_t *kernel::bind_rendezvous(ppc_func_t *wait) {
    g_cores->wait_rendezvous = wait;
    return wait_rendezvous;
}

// Describes each module's thread-local block for __tls_get_addr, which copies it for a thread on first
// use. The recompiler numbers the modules that have one in the same order. The records hold only the
// fields that __tls_get_addr reads.
static void publish_tls_modules(PPCContext *c) {
    constexpr uint32_t kSectionTls = 0x04000000, kModuleTls = 8;
    constexpr uint32_t kRecordSize = 0x80, kInfo = 0x58;
    const RecompBundle &bundle = current_bundle();
    uint32_t count = 0, link = bundle_link("ModuleList");
    for (uint32_t module = 0; module < bundle.module_count; module++) {
        uint32_t begin = UINT32_MAX, end = 0;
        for (uint32_t i = 0; i < bundle.section_count; i++) {
            const RecompSection &section = bundle.sections[i];
            if (section.module != module || !(section.flags & kSectionTls) || !section.size) continue;
            begin = std::min(begin, section.addr);
            end = std::max(end, section.addr + section.size);
        }
        if (!end) continue;
        uint32_t record = guest_call(c, bundle_link("OSAllocFromSystem"), kRecordSize, 4);
        if (!record) fatal("no system memory for the thread-local variables of %s", bundle.modules[module].name);
        std::memset(MEM(record), 0, kRecordSize);
        uint32_t info = record + kInfo;
        st32(record + 0x24, info);
        st32(info + 0x10, kModuleTls);
        st16(info + 0x14, uint16_t(count++));
        // The section's own alignment is not in the bundle, but its address has at least that much.
        st16(info + 0x16, uint16_t(std::min(std::countr_zero(begin), 12)));
        st32(info + 0x18, begin);
        st32(info + 0x1C, end - begin);
        st32(link, record);
        link = record + 0x54;
    }
    st32(bundle_link("TlsHeader"), count);
}

// 0x0200EBE4, the loader init: coreinit's default heaps, the program's __preinit_user, the
// libraries' entry points, and the RPX's entry point for coreinit's entry to call (0x0200F27C-
// 0x0200F2F8).
extern "C" void host_LoaderInit(PPCContext *c) {
    uint32_t heaps = bundle_link("DefaultHeaps");
    guest_call(c, bundle_link("CoreInitDefaultHeap"), heaps, heaps + 4, heaps + 8);
    publish_tls_modules(c);
    sched_enter();
    uint32_t preinit = program_export("__preinit_user");
    sched_leave();
    if (preinit) guest_call(c, preinit, heaps, heaps + 4, heaps + 8);
    // MEM1, the foreground bucket and MEM2.
    const uint32_t kinds[3] = {0, 8, 1};
    for (uint32_t n = 0; n < 3; n++)
        if (uint32_t heap = ld32(heaps + 4 * n)) guest_call(c, bundle_link("MEMSetBaseHeapHandle"), kinds[n], heap);
    guest_call(c, bundle_link("StaticInit"));
    sched_enter();
    modules_start_static(c);
    kernel::register_drivers(c);
    sched_leave();
    c->r[3] = current_bundle().entry;
}
