// coreinit's process functions (OSProc and OSDrivers on the console) for programs on the host
// coreinit: the system message queue the kernel's messages arrive in, the release and acquire of
// the foreground with the OSDriver callbacks, switch requests and call arguments, launches, and the
// copy data. The kernel stand-in (kernel.cpp) keeps the processes and the foreground. Root runs
// coreinit's own code for all of this instead (rpxrecomp --coreinit). The coreinit addresses named
// here are where that code does the same.
#include "kernel.h"
#include "runtime.h"
#include <cstring>

namespace {

constexpr uint32_t kSystemQueueEntries = 16; // {SystemMQ}, coreinit 0x10098D28
constexpr uint32_t kQueueStructSize = 0x40;
constexpr uint32_t kMainCore = 1;
// Region 7 starts with the byte count (coreinit 0x1003B018, __OSGetCopyDataPtr).
constexpr uint32_t kCopyDataSize = kernel::kBucketBase + kernel::kBucketFreeAreaSize;
constexpr uint32_t kCopyData = kCopyDataSize + 4, kCopyDataCapacity = 0x400000 - 4;
// An OSDriver's functions: Name, AutoInit, OnAcquiredForeground, OnReleaseForeground, AutoDone.
constexpr uint32_t kAutoInit = 1, kOnAcquiredForeground = 2, kOnReleaseForeground = 3, kDriverFunctions = 5;

struct Driver {
    uint32_t module, context;
    std::array<uint32_t, kDriverFunctions> functions;
};

struct ProcState {
    uint32_t system_queue = 0;
    // The process holds the foreground (0x10098CDC); cleared when a release message arrives.
    bool foreground = true;
    // Set when the process starts (0x0201C9F8).
    bool home_button_menu = true;
    // OSEnableForegroundExit (0x10098E68).
    bool foreground_exit = false;
    // An EXIT that arrived in the foreground, held until the release (0x10098D18).
    bool exit_held = false;
    std::vector<Driver> drivers;
    // The drivers registered while the static modules started have run AutoInit (0x1003AFA4).
    bool drivers_initialized = false;
    // The three cores' OSReleaseForeground: arrived, done with the drivers, left.
    uint32_t release_arrived = 0, release_left = 0;
    bool drivers_released = false;
};
ProcessLocal<ProcState> g_proc;

uint32_t system_queue() {
    ProcState &state = *g_proc;
    if (!state.system_queue) {
        state.system_queue = system_arena().alloc(kQueueStructSize, 4);
        if (!state.system_queue) fatal("no memory for the system message queue");
        message_queue_create(state.system_queue, kSystemQueueEntries);
    }
    return state.system_queue;
}

std::array<uint8_t, 16> make_message(uint32_t id) {
    std::array<uint8_t, 16> message{};
    if (id == kernel::kReleaseShutdown) {
        id = kernel::kRelease;
        message[11] = 1;
    }
    for (int n = 0; n < 4; n++) message[4 + n] = (uint8_t)(id >> (24 - 8 * n));
    return message;
}

// The drivers' callbacks run in the order they registered, with their context.
void run_drivers(PPCContext *c, uint32_t index) {
    std::vector<Driver> drivers = g_proc->drivers;
    for (const Driver &driver : drivers) {
        uint32_t function = driver.functions[index];
        if (!function) continue;
        sched_leave();
        guest_call(c, function, driver.context);
        sched_enter();
    }
}

} // namespace

// coreinit runs AutoInit for the drivers the static modules registered and marks drivers initialized
// so any driver registered during or after AutoInit reports *r9 == 1 and runs its own AutoInit.
void drivers_auto_init(PPCContext *c) {
    uint32_t saved[4] = {c->r[3], c->r[4], c->r[5], c->r[6]};
    g_proc->drivers_initialized = true;
    run_drivers(c, kAutoInit);
    memcpy(&c->r[3], saved, sizeof saved);
}

// The pump's translation (fn_0201CAE8) turns a shutdown release into a release with argument 1. An
// EXIT that arrives in the foreground waits for the release, which coreinit asks for by switching
// to root (fn_0201CFE4).
void kernel::deliver_message(uint32_t code) {
    ProcState &state = *g_proc;
    if (code == kExit && state.foreground && !state.foreground_exit) {
        if (state.exit_held) return;
        state.exit_held = true;
        if (send_switch_request(kTargetRoot, nullptr, 0) != 0)
            fatal("Could not switch to root for deferred exit!");
        return;
    }
    message_queue_post(system_queue(), make_message(code));
}

// fn_0201DC84, run after a receive from the system queue.
void system_message_received(PPCContext *c, uint32_t queue, uint32_t id) {
    ProcState &state = *g_proc;
    if (queue != state.system_queue) return;
    if (id == kernel::kAcquire) {
        run_drivers(c, kOnAcquiredForeground);
        kernel::run_host_drivers(true);
        state.foreground = true;
    } else if (id == kernel::kRelease) {
        state.foreground = false;
    } else if (id == kernel::kExit) {
        log_line("EXIT message retrieved from system queue. main() should exit.");
    }
}

HLE(OSGetSystemMessageQueue) { RETURN(system_queue()); }

// (target, args, size). The kernel creates a process when it is asked for, so a target it does not
// find never appears, and the request fails instead of waiting as coreinit does.
HLE(OSSendAppSwitchRequest) {
    uint32_t args = ARG(1), size = args ? ARG(2) : 0;
    int32_t result = kernel::send_switch_request((int32_t)ARG(0), mapped_memory(args, size), size);
    if (result != 0) log_line("OSSendAppSwitchRequest(%d) refused: %d", (int32_t)ARG(0), result);
    RETURN(result == 0);
}

// Each of the three cores calls it (0x0201D5BC). They meet; core 1 runs the drivers' release
// callbacks and queues a held EXIT; then each core tells the kernel, which hands the foreground on
// once all three have.
HLE(OSReleaseForeground) {
    ProcState &state = *g_proc;
    uint32_t core = c->core;
    state.release_arrived |= 1u << core;
    sched_notify(&state.release_arrived);
    while (state.release_arrived != kernel::kAllCores) sched_wait(&state.release_arrived);
    if (core == kMainCore) {
        run_drivers(c, kOnReleaseForeground);
        kernel::run_host_drivers(false);
        if (state.exit_held) {
            log_line("Deferred Exit Process %u - pushing exit message on release", current_process().upid);
            state.exit_held = false;
            message_queue_post(system_queue(), make_message(kernel::kExit));
        }
        state.drivers_released = true;
        sched_notify(&state.release_arrived);
    }
    while (!state.drivers_released) sched_wait(&state.release_arrived);
    kernel::release_foreground(core);
    state.release_left |= 1u << core;
    if (state.release_left == kernel::kAllCores) {
        state.release_arrived = state.release_left = 0;
        state.drivers_released = false;
    }
}

HLE(OSSavesDone_ReadyToRelease) {}
HLE(OSEnableForegroundExit) { g_proc->foreground_exit = true; }

// 0x0201E194 refuses to disable the HOME Menu once a release message has arrived.
HLE(OSEnableHomeButtonMenu) {
    ProcState &state = *g_proc;
    if (!ARG(0) && !state.foreground) RETURN(0);
    state.home_button_menu = ARG(0) != 0;
    RETURN(1);
}
HLE(OSIsHomeButtonMenuEnabled) { RETURN(g_proc->home_button_menu); }

// (module, order, functions, context, three words out). The functions are copied: the HOME Menu
// passes them on its stack (hbm 0x022A40B4). The first two words are what the kernel keeps for a
// driver across a process's life; a new process has none. The last is whether the drivers have
// been initialized (0x02009FEC): nn_acp runs its AutoInit itself only then.
HLE(OSDriver_Register) {
    Driver driver{ARG(0), ARG(3), {}};
    for (uint32_t n = 0; n < kDriverFunctions; n++) driver.functions[n] = ld32(ARG(2) + 4 * n);
    g_proc->drivers.push_back(driver);
    for (uint32_t out : {c->r[7], c->r[8]})
        if (out) st32(out, 0);
    if (c->r[9]) st32(c->r[9], g_proc->drivers_initialized);
    RETURN(0);
}
// (module, context)
HLE(OSDriver_Deregister) {
    std::erase_if(g_proc->drivers, [&](const Driver &driver) { return driver.module == ARG(0) && driver.context == ARG(1); });
    RETURN(0);
}

// (process *, buffer, size): what the process that switched to this one passed. Without such a
// process the call reports nothing (inferred; the kernel's answer then is unknown).
HLE(OSGetCallArgs) {
    uint32_t buffer = ARG(1), size = buffer ? ARG(2) : 0;
    if (size) memset(MEM(buffer), 0, size);
    uint32_t caller = kernel::get_call_args(MEM(buffer), size);
    if (ARG(0)) st32(ARG(0), caller);
    RETURN(caller != 0);
}

// The kernel prepares the title and tells the master to exit; root then starts the title. A program
// run alone ends instead.
namespace {
enum class LaunchTarget { Title, Path, Restart };

int32_t launch(PPCContext *c, LaunchTarget target, bool list) {
    if (!kernel::system_mode()) request_host_exit(0);
    uint32_t count = target == LaunchTarget::Restart ? ARG(0) : ARG(2);
    uint32_t argv = target == LaunchTarget::Restart ? ARG(1) : ARG(3);
    if (count > kernel::kMaxLaunchArgs) return -1;
    if (!list && count && !mapped_memory(argv, count * 4)) return -1;
    std::string args;
    for (uint32_t i = 0; i < count; i++) {
        // The list forms take five pointers in r6-r10, then the caller's stack.
        uint32_t address;
        if (!list) address = ld32(argv + i * 4);
        else if (i < 5) address = c->r[6 + i];
        else {
            uint32_t slot = c->r[1] + 8 + (i - 5) * 4;
            if (!mapped_memory(slot, 4)) return -1;
            address = ld32(slot);
        }
        if (!address) break;
        for (;;) {
            if (args.size() >= kernel::kLaunchArgsSize - 1 || !mapped_memory(address, 1)) return -1;
            args += (char)ld8(address++);
            if (!args.back()) break;
        }
    }
    if (!args.empty()) args += '\0';
    if (target == LaunchTarget::Path) return kernel::launch_title_by_path(ARG(0), ARG(1), args);
    return kernel::launch_title(target == LaunchTarget::Restart ? title_id() : arg_u64(c, 3), args);
}
} // namespace

HLE(OSLaunchTitlev) { RETURN(launch(c, LaunchTarget::Title, false)); }
HLE(OSLaunchTitlel) { RETURN(launch(c, LaunchTarget::Title, true)); }
HLE(OSLaunchTitleByPathv) { RETURN(launch(c, LaunchTarget::Path, false)); }
HLE(OSLaunchTitleByPathl) { RETURN(launch(c, LaunchTarget::Path, true)); }
HLE(OSRestartGame) { RETURN(launch(c, LaunchTarget::Restart, false)); }

HLE(__OSGetCopyDataPtr) { RETURN(kernel::in_foreground() ? kCopyData : 0); }
HLE(__OSGetCopyDataSize) { RETURN(kernel::in_foreground() ? ld32(kCopyDataSize) : 0); }
HLE(__OSClearCopyData) {
    if (kernel::in_foreground()) st32(kCopyDataSize, 0);
}
// (data, size): false when it does not fit.
HLE(__OSAppendCopyData) {
    uint32_t size = ARG(1);
    if (!kernel::in_foreground() || !ARG(0)) RETURN(0);
    uint32_t used = ld32(kCopyDataSize);
    if (used > kCopyDataCapacity || size > kCopyDataCapacity - used) RETURN(0);
    memmove(MEM(kCopyData + used), MEM(ARG(0)), size);
    st32(kCopyDataSize, used + size);
    RETURN(1);
}
// __OSResizeCopyData (0x02015FB8) only accepts a strict shrink.
HLE(__OSResizeCopyData) {
    if (!kernel::in_foreground() || ARG(0) >= ld32(kCopyDataSize)) RETURN(0);
    st32(kCopyDataSize, ARG(0));
    RETURN(1);
}
