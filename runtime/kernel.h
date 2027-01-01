// Host stand-in for the Cafe OS PowerPC kernel's process and foreground management: the system
// calls that the recompiled coreinit makes for its process, title-switch and driver code. Nintendo's kernel is not
// available as code, so what each call does is inferred from coreinit's callers and the console's logs; the handlers in
// kernel.cpp name the code they rely on.
//
// One process owns the foreground, which here means the 64 MiB foreground bucket. A switch request
// posts the release message to the owner; when all three of its cores have released, the kernel
// hands the foreground to the target and posts it the acquire message. Kernel messages wait in a
// mailbox per process until coreinit pulls them (system call 0x2E00) into its system message queue.
// A program on the host coreinit makes the same requests through the functions below, and its
// messages go straight to its system message queue (coreinit_proc.cpp).
//
// RECOMP_KERNEL_LOG logs every system call with its arguments and results.
// RECOMP_COLD_BOOT=1 reports a cold boot to root instead of a warm one.
#pragma once
#include <cstdint>
#include <string_view>
#include <utility>

struct PPCContext;
typedef void ppc_func_t(PPCContext *c);
struct Process;

namespace kernel {

// Installed before a library session starts. Called with the scheduler lock held.
inline void (*crash_process)(const char *message, const char *path) = nullptr;

// The foreground bucket (coreinit's region table at 0x1003B00C): region 0, the program's free
// area, is the first 40 MiB; copy data, transition audio, saved frames and a control page follow.
constexpr uint32_t kBucketBase = 0xE0000000, kBucketSize = 0x04000000;
constexpr uint32_t kBucketFreeAreaSize = 0x02800000;
constexpr uint32_t kOverlayBase = 0xA0000000, kOverlaySize = 0x1C000000;

// The console type word (OSGetConsoleType). __OSDeviceInit (0x02008B8C) accepts only 3 in the ASIC
// nibble (mask 0x0F000000) and panics otherwise. The other bits are not known and stay 0.
constexpr uint32_t kConsoleType = 0x03000000;

// Kernel message codes, as coreinit's fn_0201CAE8 translates them.
constexpr uint32_t kRelease = 0xFACEBACC, kAcquire = 0xFACEF000, kExit = 0xD1E0D1E0, kNoMessage = 0x0BADBEEF;
constexpr uint32_t kReleaseShutdown = 0xFACEBACD;

// A bit per core: all three.
constexpr uint32_t kAllCores = 7;

// Switch targets of OSSendAppSwitchRequest. The HOME Menu returns to the Menu that opened it for
// Notifications with target 2.
constexpr int32_t kTargetMaster = 0, kTargetRoot = 1, kTargetMenu = 2, kTargetHomeMenu = 5, kTargetErrorDisplay = 6;

// UPIDs coreinit tells apart (OSReleaseForeground 0x0201D760, __OSRecycle). The HOME Menu's is
// sysapp's for its title (SYSGetUPIDFromTitleID, table at sysapp.rpl rodata +0x51B).
constexpr uint32_t kUpidRoot = 1, kUpidMenu = 2, kUpidHomeMenu = 5, kUpidGame = 15;

// Adds a process to the kernel. The first one owns the foreground. A delayed-start process waits
// in coreinit's driver acquire thread until it is given the foreground. Needs the runtime lock.
// False if the console refused the launch and the library is taking over.
bool create_process(Process *process, uint32_t upid, uint64_t title_id, bool delayed_start);

// Completes the start of the calling thread's process before its program runs, when the program
// was built with the recompiled coreinit: the words coreinit's own OS init would take from the
// kernel, coreinit's foreground bucket and driver setup, then the host drivers' registration.
// Called on the main thread with the runtime lock held, after the static libraries' entry points.
void start_process(PPCContext *c);

// A system call from recompiled code (ppc_syscall). addr is the address of the sc instruction.
void syscall(PPCContext *c, uint32_t addr);

// The foreground bucket's address and size for a process that owns the foreground, (0, 0) for
// one in the background. Needs the runtime lock.
std::pair<uint32_t, uint32_t> foreground_bucket(Process &process);

// Blocks until the calling process has a kernel message waiting or the message queue at queue
// (its system message queue) is not empty.
void wait_system_message(uint32_t queue);

// A host library's driver. coreinit's driver loops call it, on the core of the process's main
// thread, when the process gives up and regains the foreground. Both run with the runtime lock.
struct HostDriver {
    const char *name;
    void (*acquired_foreground)();
    void (*released_foreground)();
};

// Registers a host driver at namespace scope, for every process built with the recompiled coreinit.
struct HostDriverRegistration {
    explicit HostDriverRegistration(const HostDriver &driver);
};

// The whole system: root runs as UPID 1 and starts the other titles. Without it the host runs one
// program alone, which ends the host process when it exits.
// The host side of the system, called with the runtime lock held. load creates a title's process
// without starting it (null when the title has no program) and start runs its main thread. The
// coldboot title is the one root starts first. show gives a process the screen from its next frame.
// default_title is the configured title HOME returns to when it closes the application. missing says
// that the running program opened a title without a program and got the foreground back. When that is the
// HOME Menu, wanted is the app it was to open, or 0 when the request names none. compile gets a
// program for a title that the running one launches. It is called without the runtime lock, and returns
// when has_title knows the program or none will come. leave ends the run.
enum class Compiled {
    Yes,
    No,         // canceled or failed
    NotOffered, // nobody can compile this title here
    Stopped,    // the run ends
};
struct TitleLoader {
    Process *(*load)(uint64_t title_id);
    void (*start)(Process *process);
    uint64_t (*coldboot_title)();
    void (*show)(Process *owner);
    bool (*has_title)(uint64_t title_id) = nullptr;
    uint64_t (*default_title)() = nullptr;
    void (*missing)(uint64_t title_id, uint64_t wanted) = nullptr;
    void (*leave)() = nullptr;
    Compiled (*compile)(uint64_t title_id) = nullptr;
    void (*uncompiled)(uint64_t title_id) = nullptr;
};
// The digit of a system title's ID that differs between the regions.
constexpr uint64_t kRegionDigit = 0xF00;
constexpr bool is_home_menu(uint64_t title) { return (title & ~kRegionDigit) == 0x000500301001000Aull; }
// The HOME Menu of the console's region.
uint64_t home_menu_title();
void boot_system(const TitleLoader &loader);
bool system_mode();
// Whether the HOME button has a HOME Menu to open.
bool has_home_menu();

// With the runtime lock held, request EXIT and wait on the returned process until it is exiting.
// Returns null if a switch is in progress or no foreground title can be asked to exit.
Process *request_power_off();
// After all PPC cores and workers have stopped, close the session's handles. IOSU stays up.
void reset_session();

// The calling process ends (exit, or its main thread returned). During power-off this wakes
// the host. Otherwise the kernel hands control back to root or returns false for a standalone title.
// Needs the runtime lock.
bool exit_process();

// The system calls' equivalents for a program on the host coreinit (coreinit_proc.cpp), for the
// calling process. All need the runtime lock.
// OSLaunchTitlel (system call 0x2B00): prepares the title (0 or the default-title sentinel picks the
// configured default title) and tells the master to exit. A missing title returns a negative error.
constexpr uint32_t kLaunchArgsSize = 0x1000, kMaxLaunchArgs = 32;
int32_t launch_title(uint64_t title_id, std::string_view args = {});
int32_t launch_title_by_path(uint32_t path, uint32_t length, std::string_view args);
// OSSendAppSwitchRequest (0x2A00): 0 accepted, 2 no such process, negative refused.
int32_t send_switch_request(int32_t target, const uint8_t *args, uint32_t size);
// OSReleaseForeground on one core (0x2800).
void release_foreground(uint32_t core);
// OSGetCallArgs (0x2F00): reports the caller's UPID even if the destination is refused.
bool get_call_args(uint32_t buffer, uint32_t size, uint32_t &caller);
bool in_foreground();
// The title the master process (the Menu or the application) runs, 0 when there is none.
uint64_t master_title();
// The host drivers' callbacks (HostDriver) for a program on the host coreinit, which has no
// OSDriver loop to run them.
void run_host_drivers(bool acquired);

// The host coreinit's side, which the kernel calls with the process's scope entered
// (coreinit_proc.cpp). deliver_message queues a kernel message on the process's system message
// queue as coreinit's message pump does.
void deliver_message(uint32_t code);

// A process on the recompiled coreinit starts at coreinit's own entry point and switches its contexts through the
// kernel's system calls (contexts.cpp). runs_coreinit says whether the calling process's program is one.
bool runs_coreinit();
// Maps the data area coreinit's heaps take, from `start` to the end of the process's data area,
// and MEM1. Called at process creation in place of the host heaps.
void map_coreinit_memory(uint32_t start);
// Starts the calling process at coreinit's entry point on core 1. Needs the runtime lock.
void start_cores();
// __KernelGetInfo's other types, for a process on the recompiled coreinit: false for unknown ones.
// Needs the runtime lock.
bool kernel_info(uint32_t type, uint32_t buffer, uint32_t size);
// Handles the system calls that switch contexts, take timers and interrupts and start cores;
// false for the others. Takes the runtime lock itself, and may not return.
bool context_syscall(PPCContext *c, uint32_t addr);
// The context the calling host thread runs for a process on the recompiled coreinit, or null.
PPCContext *running_context();
// Wraps coreinit's OSWaitRendezvous so that no core runs ahead of one that has to go first.
ppc_func_t *bind_rendezvous(ppc_func_t *wait);
// A kernel message waits for the process: its idle cores look again. Needs the runtime lock.
void wake_cores(Process &process);
// Wakes the kernel timer thread (when started) after a virtual clock step. Needs the runtime lock.
void wake_timers();
// The process exits: each of its contexts stops when it next enters the kernel or the runtime, a
// running one at its next loop back-edge. Needs the runtime lock.
void end_contexts(Process &process);
// With the runtime lock held: the calling vehicle stops for good when its process is exiting.
void stop_context_if_exiting();
// Waits under the runtime lock for all vehicles to stop. False if another caller reclaimed the slot.
bool wait_contexts_stopped(Process &process);
// Registers the host drivers with the calling process's coreinit. Needs the runtime lock.
void register_drivers(PPCContext *c);
// An answer to an IPC message of the calling process's core waits for the core's IPC callback as an
// interrupt; dropped once the core's IPC driver has closed. Needs the runtime lock.
void complete_ipc(uint32_t core, uint32_t message);
// With the runtime lock held, park a guest thread until a host worker signals its key.
// As with sched_wait, the caller rechecks its predicate after every return.
void wait_event(PPCContext *c, const void *key, uint64_t ticks = UINT64_MAX);
void signal_event(const void *key);

// RECOMP_KERNEL_LOG
bool log_enabled();
void log(const char *format, ...) __attribute__((format(printf, 1, 2)));

} // namespace kernel
