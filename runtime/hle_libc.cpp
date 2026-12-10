// The C library state coreinit exports (GHS libc). Locks are no-ops in this runtime, so every file
// has no lock object. Addresses are in the 0x02000000 coreinit image.
#include "runtime.h"
#include <atomic>
#include <cstring>

namespace {

constexpr uint32_t kStdioFileSize = 0x10, kStdioFlagsOffset = 0xC, kStdioHandleShift = 18;
constexpr uint32_t kFopenMax = 20;
constexpr uint32_t kThreadErrnoOffset = 0x300;

// The standard streams as __gh_iob_init (0x02000A88) leaves them: stdin read, stdout and stderr
// write, each tagged with its descriptor number in the top 14 bits of the flags word.
void init_iob(uint32_t addr) {
    constexpr uint32_t kRead = 4, kWrite = 2;
    constexpr uint32_t flags[3] = {kRead, kWrite | 1u << kStdioHandleShift, kWrite | 2u << kStdioHandleShift};
    memset(MEM(addr), 0, 3 * kStdioFileSize);
    for (uint32_t n = 0; n < 3; n++) st32(addr + n * kStdioFileSize + kStdioFlagsOffset, flags[n]);
}

// The process's file lock slot, allocated on first use.
ProcessLocal<std::atomic<uint32_t>> g_lock_slot;

} // namespace

static HleData data_iob("_iob", init_iob);
// A 16-bit variable (read with lhz at 0x02000A64); the value is the initializer at 0x1001226C.
static HleData data_fopen_max("__gh_FOPEN_MAX", [](uint32_t addr) { st16(addr, kFopenMax); });
static HleData data_stdio_cleanup("__stdio_cleanup", [](uint32_t addr) { st32(addr, 0); });
static HleData data_environ("environ", [](uint32_t addr) { st32(addr, 0); });

// 0x02000A54 returns the address of a file's lock slot, and callers lock only when the slot holds
// a lock object. Every file of a process shares one slot that stays empty.
HLE_UNLOCKED(__ghs_flock_ptr) {
    std::atomic<uint32_t> &slot = *g_lock_slot;
    if (!slot) {
        sched_enter();
        if (!slot) {
            uint32_t addr = system_arena().alloc(4, 4);
            st32(addr, 0);
            slot = addr;
        }
        sched_leave();
    }
    RETURN(slot);
}
// 0x02000714 releases a lock slot; there are none.
HLE_UNLOCKED(__ghs_flock_destroy) {}

// 0x02024500 returns the OSThread at 0xFFFFFFE0 plus 0x300.
HLE_UNLOCKED(__gh_errno_ptr) { RETURN(current_thread()->addr + kThreadErrnoOffset); }
