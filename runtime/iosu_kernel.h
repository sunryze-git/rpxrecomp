// The IOSU kernel stand-in's shared state (iosu.cpp, iosu_ipc.cpp): threads and the scheduler,
// and the calls between the two files. Structures and numbers follow the retail kernel.
#pragma once
#include "arm.h"
#include <atomic>
#include <condition_variable>
#include <csetjmp>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace iosu {

// IOSU error codes.
constexpr int32_t kOk = 0, kAccess = -1, kInvalid = -4, kMax = -5, kNotFound = -6, kEmpty = -7, kFull = -8,
                  kDestroyed = -3, kNoRequest = -22, kSemaphoreFull = -26, kSemaphoreEmpty = -27,
                  kInvalidArgument = -29, kTimerStopped = -36;

constexpr uint32_t kProcessCount = 14;
// The address a thread's entry returns to: the kernel's stub that ends the thread with the
// returned value (0x08134000).
constexpr uint32_t kThreadExit = 0x08134000;

enum class State { Free, Ready, Running, Suspended, Waiting, Exited };

struct Thread;
// Threads waiting on something, highest priority first and in arrival order within a priority.
using WaitList = std::vector<Thread *>;

struct Thread {
    ARMContext c{};
    uint32_t id = 0, pid = 0, priority = 0, base_priority = 0, flags = 0;
    uint32_t entry = 0, tls = 0, exit_value = 0;
    State state = State::Free;
    // The list the thread waits in, kept while it is suspended (StartThread puts it back).
    WaitList *list = nullptr;
    Thread *ready_prev = nullptr, *ready_next = nullptr;
    uint32_t ready_priority = 0;
    bool in_ready = false;
    WaitList joiners;
    // Where it waits for the reply to its synchronous IPC request (the console's per-thread queue).
    WaitList reply;
    int32_t wake_result = 0;
    std::atomic<bool> cancelled{false};
    // Signalled when the thread becomes the running one, or is cancelled.
    std::condition_variable turn;
    jmp_buf exit_point;
};

// The kernel lock: held for any change to kernel state, never while ARM code runs. Only the
// current thread runs ARM code; the others wait for their turn.
extern std::mutex &g_kernel;
using Lock = std::unique_lock<std::mutex>;
Thread *current();
// Blocks the current thread in `list` (or nowhere) until another thread wakes it; returns the
// result it was woken with.
int32_t wait(Lock &lock, WaitList *list);
// Makes a waiting thread ready with `result`.
void wake(Thread *thread, int32_t result);
// iosu_ipc.cpp: a thread that ends no longer waits for the replies to its requests.
void ipc_forget_waiter(Thread *thread);
// A manager queue or the IPC request pool has space again. Needs the IOSU lock.
void ipc_retry_closes();
// Runs `body` without the kernel lock, under the runtime lock, as the current thread: for
// calls into the host's devices and into the PowerPC side.
template <typename Body> auto outside(Lock &lock, Body body);

// The arguments of a system call: r0 to r3, then the caller's stack.
uint32_t arg(const ARMContext *c, uint32_t n);
const char *process_name(uint32_t pid);
// Nonblocking send to a message queue by handle, as timers and IPC completion do.
int32_t send_message(uint32_t queue, uint32_t message);
// Blocks of IOSU memory for the buffers of PowerPC requests, in a range the PowerPC windows of
// system call 0x5E include; 0 when none is free.
uint32_t bridge_alloc(uint32_t size);
void bridge_free(uint32_t address);

// iosu_ipc.cpp. ipc_syscall returns true and sets the result when it handles the system call.
bool ipc_syscall(Lock &lock, ARMContext *c, uint32_t number, int32_t &result);
// The kernel's client policies, set up before the processes start; `recompiled` has a bit for the
// PID of each process the bundle has, and the host stands in for the others' services.
void ipc_init(uint32_t recompiled);
// Writes a line of IOSU log output for a process.
void log_line_for(uint32_t pid, const std::string &text);
// The PowerPC kernel's startup wait (KiInitKernelFinish, 0xfff18c68): ioctl 0xB0 to /dev/ppc_app,
// which MCP answers as it resumes the service, the last of its start. `done` gets the answer.
void request_ppc_startup(std::function<void(int32_t)> done);

} // namespace iosu

// Runtime lock helpers declared in runtime.h; outside() needs them here.
void sched_enter();
void sched_leave();

template <typename Body> auto iosu::outside(Lock &lock, Body body) {
    lock.unlock();
    sched_enter();
    struct Relock {
        Lock &lock;
        ~Relock() {
            sched_leave();
            lock.lock();
        }
    } relock{lock};
    return body();
}
