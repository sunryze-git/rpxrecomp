// Shared declarations for the host runtime and its Cafe OS library implementations.
#pragma once
#include "clock.h"
#include "latte_pipe.h"
#include "mods.h"
#include "pad_input.h"
#include "platform.h"
#include "recomp_abi.h"
#include "rpx_source.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

// A big-endian integer stored in guest memory.
template<typename T>
struct be {
    T raw;
    operator T() const { return swap(raw); }
    be &operator=(T value) {
        raw = swap(value);
        return *this;
    }
    static T swap(T value) {
        switch (sizeof(T)) {
        case 2: return (T)__builtin_bswap16((uint16_t)value);
        case 4: return (T)__builtin_bswap32((uint32_t)value);
        case 8: return (T)__builtin_bswap64((uint64_t)value);
        default: return value;
        }
    }
};
using be16 = be<uint16_t>;
using be32 = be<uint32_t>;
using be64 = be<uint64_t>;

template<typename T = uint8_t>
T *host(uint32_t addr, const char *caller = __builtin_FUNCTION()) {
    return (T *)(ppc_guest_mem(caller) + addr);
}
// A copy of guest text: up to its first zero, or `limit` characters. Other cores can change the text at
// any time, so the host checks and uses the copy and never reads the text twice.
inline std::string guest_text(const char *text, size_t limit) {
    std::string copy(text, strnlen(text, limit));
    // A zero can have arrived after its length was taken.
    copy.resize(strlen(copy.c_str()));
    return copy;
}
inline std::string guest_string(uint32_t addr, size_t limit = 0x10000) {
    if (!addr) return "(null)";
    return guest_text(host<char>(addr), std::min<uint64_t>(limit, (uint64_t(1) << 32) - addr));
}

// The commit or tag Cafe was built from (host.mk).
extern const char cafe_version[];

[[noreturn]] void fatal(const char *format, ...) __attribute__((format(printf, 1, 2)));
// Crash reports (crash.cpp). crash_init installs the handlers; crash_thread_init gives a host
// thread a signal stack, so a host stack overflow is reported too.
void crash_init();
void crash_thread_init();
// Writes a crash report for a fatal error on this thread.
void crash_report(const char *reason);
void log_line(const char *format, ...) __attribute__((format(printf, 1, 2)));
inline bool fail_on_unimplemented() {
    static const bool enabled = [] {
        const char *v = getenv("RECOMP_FAIL_ON_UNIMPLEMENTED");
        return v && *v && strcmp(v, "0") != 0;
    }();
    return enabled;
}
// The host output volume, 0 to 1, over what the guest mixes. Any thread.
void audio_set_volume(float volume);
// The same for one device's mix before they are summed: 0 the TV, 1 the GamePad. Any thread.
void audio_set_device_volume(int device, float volume);
// How much audio waits in the output queue: 0 low, 1 normal, 2 high. Any thread.
void audio_set_latency(int level);
// How voices are resampled to the output rate: 0 linear, 1 cubic. Any thread.
void audio_set_resampler(int mode);
// Which device's mix is heard: 0 both, 1 the TV, 2 the GamePad. Any thread.
void audio_set_routing(int device);
// Open the selected device before restricting the worker. Release it when all mixers have stopped.
void audio_prepare_output(const char *wanted);
void audio_release_output();
// Releases the calling process's output device. Needs the runtime lock.
void audio_close_stream();
// The PowerPC and IOSU system logs, apart from the runtime's own messages on stderr. RECOMP_PPC_LOG
// and RECOMP_IOSU_LOG name a file for either, or "-" for the terminal. By default the PowerPC log
// is stdout and the IOSU log, crash reports and screenshots go to RECOMP_CRASH_DIR, build/run-output
// (when run from a repo checkout), or ${XDG_STATE_HOME:-$HOME/.local/state}/rpxrecomp/logs
// (%LOCALAPPDATA%/rpxrecomp/logs on Windows).
// RECOMP_SHOT_DIR overrides the directory for screenshots alone.
std::string default_output_dir();
std::string default_shot_dir();
std::string shot_output_path(const std::string &filename);
void ppc_log_write(const char *text, size_t size);
void iosu_log_write(const std::string &text);

void mem_commit(uint32_t addr, uint32_t size);
uint32_t map_codegen_area(uint32_t size);
// Calls generated code at `pc` in the area for its recompiled caller (ppc_interpreter.cpp).
void ppc_interpret(PPCContext *c, uint32_t pc, uint32_t area, uint32_t area_size);
// Returns the host pointer only if the entire guest range is committed.
uint8_t *mapped_memory(uint32_t addr, uint32_t size);
// The largest contiguous committed range as [begin, end), or {0, 0} before any commit. Mappings only grow,
// so a caller may keep an address range it found inside.
struct MappedRange {
    uint64_t begin, end;
};
MappedRange mapped_largest_range();
// Every committed range, in address order.
std::vector<MappedRange> mapped_ranges();
// Restores a module's sections to their initial contents, as loading it would.
void module_load_image(uint32_t module);
// The recompiled module with this library name (path and .rpl extension ignored), or -1.
int module_by_name(const char *name);
// Runs the entry points of the libraries the program imports, dependencies first. Called on the
// main thread, with the runtime lock held, before the program's entry point.
void modules_start_static(PPCContext *c);
// Runs the AutoInit of the OSDrivers registered so far; later registrations report the drivers
// initialized. Needs the runtime lock.
void drivers_auto_init(PPCContext *c);
// A function a loaded recompiled library exports, or 0. Needs the runtime lock.
uint32_t loaded_library_function(const char *library, const char *name);
// A function the program exports, or 0.
uint32_t program_export(const char *name);

// RECOMP_TITLE_ID, or the title ID the program was recompiled with.
uint64_t title_id();
// A renderer reached this frame of its program: RECOMP_TRACE=<frame> starts tracing at it, and
// RECOMP_LAUNCH launches a title. Needs the runtime lock.
void frame_reached(uint32_t frame);

// First-fit allocator over a range of guest memory. The bookkeeping lives on the host.
struct Arena {
    uint32_t base = 0, size = 0;
    std::map<uint32_t, uint32_t> free_blocks, used_blocks;

    void init(uint32_t base, uint32_t size);
    // A negative alignment allocates from the top of the arena.
    uint32_t alloc(uint32_t size, int32_t align = 4);
    bool free(uint32_t addr);
    uint32_t block_size(uint32_t addr) const;
    uint32_t largest_free(int32_t align) const;
    uint32_t total_free() const;
};

struct ImportState {
    ppc_func_t *fn = nullptr;
    uint64_t calls = 0;
};

namespace swkbd {
class Input;
}

// A guest process: its address space, the code and imports of its program, and the state the
// library implementations keep for it (ProcessLocal). Every host thread that runs guest code or
// touches guest memory acts for one process, set with ProcessScope.
struct Process {
    bool recoverable = false; // The library can stop this guest without ending the host.
    static constexpr size_t kMaxLocals = 64;
    // Guest slots and host addresses can both be reused while a reply or a scan frame is pending.
    inline static std::atomic<uint64_t> next_instance{1};
    const uint64_t instance = next_instance.fetch_add(1, std::memory_order_relaxed);
    uint8_t *mem = nullptr;               // host address of guest address 0
    const RecompBundle *bundle = nullptr; // the recompiled program it runs
    std::vector<VerifiedRpx> sources;     // its modules' original files, by module
    uint32_t upid = 15;
    // Guest address to recompiled function, one entry per instruction of the code range.
    ppc_func_t **code_table = nullptr;
    uint32_t code_base = 0, code_size = 0;
    // The code generation area. Calls into it are interpreted.
    uint32_t codegen_base = 0, codegen_size = 0;
    std::vector<ImportState> imports;
    // Import stub addresses to the thunks that dispatch them.
    std::unordered_map<uint32_t, ppc_func_t *> host_functions;
    // Guest memory the runtime allocates for itself.
    Arena system_arena;
    // Set when the process ends: its threads stop for good the next time they enter the runtime.
    // A title can exit long before its address space is reused. Both kernel exit
    // and host shutdown signal this flag while holding the runtime lock.
    struct ExitFlag {
        Process *owner;
        std::atomic<bool> value{false};
        void (*on_exit)(Process &) = nullptr;
        bool load(std::memory_order order = std::memory_order_seq_cst) const { return value.load(order); }
        operator bool() const { return load(); }
        void operator=(bool stop) {
            if (!value.exchange(stop) && stop && on_exit) on_exit(*owner);
        }
    } exiting{this};
    std::shared_ptr<mods::Session> mods;
    std::shared_ptr<swkbd::Input> keyboard;
    std::atomic<uint64_t> mod_frame{0};
    void notify_vblank() {
        if (mods && !exiting) mods->on_vblank(++mod_frame);
    }
    bool reclaiming = false;
    GatherPipe gather[3];
    void *locals[kMaxLocals] = {};
    // An IOSU process to the host's devices (iosu_ipc.cpp): IOSU's memory and no PowerPC code.
    // processes() leaves it out.
    bool iosu = false;

    explicit Process(bool iosu = false);
    ~Process();
    Process(const Process &) = delete;
    Process &operator=(const Process &) = delete;
};

extern __thread Process *tls_process;
inline Process &current_process(const char *caller = __builtin_FUNCTION()) {
    Process *process = tls_process;
    if (__builtin_expect(!process, 0)) ppc_no_process(caller);
    return *process;
}
inline const RecompBundle &current_bundle(const char *caller = __builtin_FUNCTION()) {
    return *current_process(caller).bundle;
}
inline uint64_t *ppc_reservation_table() { return current_bundle().reserve_versions; }

// Runs `write`, one atomic operation on the word at `ea` that returns whether it stored, and cancels the
// reservations on its granule if it did. Writers run side by side and only wait for a claim (stwcx_).
// No guest calls or scheduler waits in `write`: conditional stores to the granule can fail until it ends.
template<class Write>
bool atomic_write(uint32_t ea, Write write) {
    uint64_t *slot = reserve_slot_(ea);
    uint64_t seen = __atomic_fetch_add(slot, PPC_RESERVE_WRITER, __ATOMIC_ACQUIRE);
    while (seen & PPC_RESERVE_CLAIM) {
        ppc_spin_wait();
        seen = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    }
    const bool stored = write();
    __atomic_fetch_add(slot, (stored ? PPC_RESERVE_STORED : 0) - PPC_RESERVE_WRITER, __ATOMIC_RELEASE);
    return stored;
}
// A function address the recompiler named for the host, in the current process's program.
uint32_t bundle_link(const char *name);
// As bundle_link, but 0 when the program has no such address.
uint32_t bundle_link_or_zero(const char *name);
inline Arena &system_arena(const char *caller = __builtin_FUNCTION()) { return current_process(caller).system_arena; }
// Every live process, oldest first.
const std::vector<Process *> &processes();
// Revalidate a process after dropping the runtime lock. Its address may have been reused.
inline Process *process_by_instance(uint64_t instance) {
    for (Process *process : processes())
        if (process->instance == instance) return process;
    return nullptr;
}

// Makes a process the calling thread's until the scope ends.
class ProcessScope {
    Process *previous;

public:
    explicit ProcessScope(Process *process) : previous(tls_process) { enter(process); }
    ~ProcessScope() { enter(previous); }
    ProcessScope(const ProcessScope &) = delete;
    ProcessScope &operator=(const ProcessScope &) = delete;
    static void enter(Process *process) {
        tls_process = process;
        ppc_mem = process ? process->mem : nullptr;
    }
};

// State of type T that each process has its own of, created with the process. Declare one at
// namespace scope where the state would otherwise be a global.
size_t process_local_register(void *(*create)(), void (*destroy)(void *));
template<typename T>
class ProcessLocal {
    const size_t index =
        process_local_register([]() -> void * { return new T(); }, [](void *state) { delete (T *)state; });

public:
    T &of(Process &process) const { return *(T *)process.locals[index]; }
    T &operator*() const { return of(current_process(__PRETTY_FUNCTION__)); }
    T *operator->() const { return &of(current_process(__PRETTY_FUNCTION__)); }
};

// The runtime lock.
void sched_enter();
void sched_leave();
// Temporarily release/reacquire the raw runtime mutex without running exit/suspend
// checks (so C++ RAII guards cannot be skipped by _longjmp). Returns whether the
// calling thread held the lock.
bool sched_unlock_raw();
void sched_relock_raw(bool was_locked);
bool sched_holds_lock();
struct FiberState : PPCFiberState {
    bool in_host_callback = false;
    int32_t socket_error = 0;
};
// Used only by non-suspending helpers. Callers spanning guest code use c->fiber.
inline thread_local FiberState *active_fiber;
// A suspended caller may resume on a different pthread. Keep the TLS address
// inside a separate call, even when the caller has already read it once.
#if defined(__GNUC__) && !defined(__clang__)
#define CARRIER_ACCESS __attribute__((noipa))
#else
#define CARRIER_ACCESS __attribute__((noinline))
#endif
CARRIER_ACCESS inline FiberState *current_fiber() {
    __asm__ volatile("" ::: "memory");
    return active_fiber;
}

// Registers a host implementation of an imported function.
struct HleFunction {
    HleFunction(const char *name, ppc_func_t *fn);
};
// Names of host functions that no library exports. Only the runtime resolves them (hle_address):
// a program that imports one or asks for it by name finds nothing. Inline for the unit tests.
inline std::set<std::string, std::less<>> &hle_internal_names() {
    static std::set<std::string, std::less<>> names;
    return names;
}
struct HleInternal {
    explicit HleInternal(const char *name) { hle_internal_names().emplace(name); }
};
// GamePad input, written by the window's event loop and read by the vpad functions.
struct InputState {
    // Keyboard buttons and controller buttons are kept apart so neither releases the other's.
    std::atomic<uint32_t> buttons{0};
    display::pad::Controller controller;
    display::pad::Rumble rumble;
    std::atomic<bool> touched{false};
    // Touch position in the 1280x720 space the calibrated touch functions report.
    std::atomic<int> touch_x{0}, touch_y{0};
};
extern InputState g_input;

// The host implementation the calling thread runs, or null while it runs guest code (guest_call).
// A thread on the recompiled coreinit that would wait in one stops the program instead: it would
// keep its core from coreinit's other threads.
extern thread_local const char *tls_host_function;

inline const char *&host_function(PPCContext *c) { return c->fiber ? c->fiber->host_function : tls_host_function; }

// Guest threads run in parallel, except that threads pinned to the same core take turns: one
// runs until it blocks, as on the console. A host implementation runs under the runtime lock,
// which the blocking calls below release, together with the core, while they wait.
#define HLE(name)                                              \
    static void impl_##name(PPCContext *c);                    \
    static void hle_##name(PPCContext *c) {                    \
        const char *outer = host_function(c);                  \
        host_function(c) = #name;                              \
        sched_enter();                                         \
        impl_##name(c);                                        \
        sched_leave();                                         \
        host_function(c) = outer;                              \
    }                                                          \
    static HleFunction hle_register_##name(#name, hle_##name); \
    static void impl_##name([[maybe_unused]] PPCContext *c)

// For implementations that touch only guest memory and the calling thread: no lock is taken.
#define HLE_UNLOCKED(name)                                     \
    static void impl_##name(PPCContext *c);                    \
    static void hle_##name(PPCContext *c) {                    \
        const char *outer = host_function(c);                  \
        host_function(c) = #name;                              \
        impl_##name(c);                                        \
        host_function(c) = outer;                              \
    }                                                          \
    static HleFunction hle_register_##name(#name, hle_##name); \
    static void impl_##name([[maybe_unused]] PPCContext *c)

// Registers the initializer of an imported variable. It receives the variable's guest address.
struct HleData {
    HleData(const char *name, void (*init)(uint32_t addr));
};

// Guest address that calls the named host function, for storing in guest function pointers.
uint32_t hle_address(const char *name);
// For a name the guest gave: returns 0 when no library exports a host implementation of it.
uint32_t hle_address_or_zero(const char *name);
// The name of the host function or stub at an address hle_address or hle_stub_address gave out, or
// null. stub says whether it is a stub for an unimplemented export.
const char *hle_name(uint32_t addr, bool &stub);
// Guest address of a stub for a function nothing implements. Calling it logs once and returns 0.
// Returns 0 for a runtime-internal name.
uint32_t hle_stub_address(const char *name);

#define ARG(n) (c->r[3 + (n)])
#define RETURN(value)                \
    do {                             \
        c->r[3] = (uint32_t)(value); \
        return;                      \
    } while (0)
inline void return_u64(PPCContext *c, uint64_t value) {
    c->r[3] = (uint32_t)(value >> 32);
    c->r[4] = (uint32_t)value;
}
inline uint64_t arg_u64(PPCContext *c, int high_reg) { return ((uint64_t)c->r[high_reg] << 32) | c->r[high_reg + 1]; }

// printf-style formatting with arguments taken from the guest's variadic call.
std::string guest_format(PPCContext *c, uint32_t format, int first_reg);

// The hardware registers __OSReadRegister32Ex and __OSWriteRegister32Ex reach, by (bank, index)
// (hle_coreinit.cpp).
uint32_t read_register(uint32_t bank, uint32_t index);
void write_register(uint32_t bank, uint32_t index, uint32_t value);

// This console's hardware version, read from BSP's state: a Latte A5x in a retail Cafe.
constexpr uint32_t kHardwareVersion = 0x25100028;

// Timer ticks since boot, at the Wii U's timer rate.
constexpr uint64_t kTicksPerSecond = 248625000 / 4;
uint64_t os_ticks();
// The console's clock (OSGetTime): timer ticks since 2000-01-01.
uint64_t os_time();
// Moves the clock to `time` in every process until the runtime exits.
void set_os_time(uint64_t time);

struct GuestThread {
    Process *process = nullptr;
    uint32_t addr = 0; // guest OSThread
    PPCContext ctx{};
    uint32_t entry = 0;
    uint32_t specific[16] = {};
    std::string name;
    bool started = false, finished = false;
    uint32_t suspend_count = 0;
    uint32_t error_number = 0;
    // Core this thread is pinned to, or -1 when it may run on any core.
    int core = -1;
    bool on_core = false;
    // 0 is the highest. Threads not made by OSCreateThread use 16, the usual default.
    uint32_t priority = 16;
    // Nesting of OSDisableInterrupts. A thread with interrupts disabled excludes the audio callback.
    uint32_t interrupt_depth = 0;
    // What the thread is blocked in, for crash reports: null while it runs.
    const char *blocked_in = nullptr;
    const void *wait_key = nullptr;
    // The last imports the thread called, for crash reports.
    static constexpr uint32_t kRecentImports = 16;
    struct ImportCall {
        uint32_t index, lr, args[4];
    } recent_imports[kRecentImports] = {};
    uint32_t import_calls = 0;
};
// Calls visit for each guest thread with a description of what it is doing.
void threads_for_each(void (*visit)(GuestThread *thread, const char *state));
// Starts a system thread, host code that calls guest code, on the given core or any at a guest
// priority. On the host coreinit it is a host thread with a guest thread of its own. On the
// recompiled coreinit it is a coreinit thread, created through coreinit on the calling context, whose argument
// registers it keeps. Needs the runtime lock.
void start_system_thread(const char *name, void (*body)(PPCContext *c), int core = -1, uint32_t priority = 16);
// Starts a host worker thread owned by the current process (tracked by wait_threads_stopped) that
// does not occupy an emulated PPC core or run guest code. Returns false in single-threaded tests.
bool start_host_worker(const char *name, void (*body)(Process *), void (*wake)(Process *));
// Puts a system thread to sleep. On the recompiled coreinit it sleeps through OSSleepTicks, so its
// core runs other threads meanwhile.
void system_thread_sleep(PPCContext *c, std::chrono::nanoseconds duration);
// As system_thread_sleep, but the sleep also ends while guest time is held for a shader compile.
void system_thread_sleep_host(PPCContext *c, std::chrono::nanoseconds duration);
// Enter and leave interrupt context: nothing that has interrupts disabled runs meanwhile, nor any
// other thread of the calling thread's core. Threads of that core with a lower priority hand it
// over at their next runtime call. Both need the runtime lock held.
void interrupts_block();
void interrupts_unblock();
GuestThread *current_thread();
// These need the runtime lock held. sched_wait blocks until another thread calls sched_notify
// with the same key, or with none; callers re-check their condition in a loop. A waiter without a
// key is woken only by notifications without one. Keys are the addresses of host-side state.
void sched_wait(const void *key = nullptr);
// As sched_wait, but returns false once the deadline (in os_ticks) has passed.
bool sched_wait_until(uint64_t deadline, const void *key = nullptr);
// Waits on key for at most wait_ticks of host monotonic time. Returns true on timeout. Needs the runtime lock held.
bool sched_wait_host_ticks(uint64_t wait_ticks, const void *key = nullptr);
// Wakes all processes' alarm threads after a virtual clock step. Needs the runtime lock held.
void wake_alarms();
// As sched_wait_until without a key, for HLE functions. On the recompiled coreinit the calling
// thread sleeps through OSSleepTicks instead, so the other threads of its core run meanwhile.
bool hle_wait_until(PPCContext *c, uint64_t deadline);
void sched_notify(const void *key = nullptr);
void wake_threads_for_exit();
void sched_sleep(uint64_t ticks);
// Pauses or resumes guest execution, guest time and audio playback. Called from the display thread.
void guest_set_paused(bool paused);
// The same for the kernel while it waits for the window. The guest runs when neither pauses it. Without
// the runtime lock.
void guest_set_held(bool held);
bool guest_is_paused();
// Incremented each time the guest enters a pause, so host timing loops reset their deadlines.
uint64_t guest_pause_generation();
// Registers a callback invoked on pause transitions. locked runs under the runtime lock; unlocked
// runs outside it.
void guest_on_pause(void (*callback)(bool paused), bool locked = false);
// Marks the calling host thread (such as the kernel timer thread) as one that parks while paused.
void sched_mark_pausable();
// With the runtime lock held: the calling thread stops for good when its process is exiting.
void stop_thread_if_exiting();
[[noreturn]] void recover_guest_fault();
// End the host through its display loop. Called under the runtime lock.
[[noreturn]] void request_host_exit(int status);
// Writes what every process has open to storage, as the host program is about to end without closing it, and logs a
// failure. Needs the runtime lock, which it gives up meanwhile.
void sync_files_at_exit();
// Waits under the runtime lock for all host threads to stop. False if another caller reclaimed the slot.
bool wait_threads_stopped(Process &process);
// Starts a process's main thread, which runs its program.
void start_program(Process *process);
// With the runtime lock held: whether the message queue at a guest address is empty, and a
// sched_wait that ends when a message is sent to it.
bool message_queue_empty(uint32_t queue);
void message_queue_wait(uint32_t queue);
// With the runtime lock held: creates a message queue at a guest address, and sends to one from
// the host as a non-blocking OSSendMessage would, whatever its capacity.
void message_queue_create(uint32_t queue, uint32_t capacity);
void message_queue_post(uint32_t queue, const std::array<uint8_t, 16> &message);
// coreinit's own handling of a message received from the process's system message queue
// (coreinit_proc.cpp). Called by OSReceiveMessage on every queue with the message id (+4).
void system_message_received(PPCContext *c, uint32_t queue, uint32_t id);
// Runs a guest function on the current thread and returns its r3.
uint32_t guest_call(PPCContext *c, uint32_t addr, uint32_t a0 = 0, uint32_t a1 = 0, uint32_t a2 = 0, uint32_t a3 = 0);
