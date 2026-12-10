// Host side of the coreinit overrides (src/overrides.rs). With rpxrecomp --coreinit, the
// real coreinit's OSProc, OSDrivers and launch code runs recompiled, and the functions it calls
// for scheduling, synchronization, IPC and logging come here. Most use the host implementation of
// the export of the same name, so recompiled and host callers share one state.
#include "kernel.h"
#include "runtime.h"
#include <cstring>

namespace {

ppc_func_t *host_function(const char *name) {
    sched_enter();
    ppc_func_t *fn = ppc_lookup(hle_address(name));
    sched_leave();
    return fn;
}

} // namespace

#define FORWARD_AS(name, host)                                                                       \
    extern "C" void host_##name(PPCContext *c) {                                                     \
        static ppc_func_t *const fn = host_function(host);                                           \
        fn(c);                                                                                       \
    }
#define FORWARD(name) FORWARD_AS(name, #name)

FORWARD(_Exit)
FORWARD(OSGetSystemInfo)
FORWARD(OSAllocFromSystem)
FORWARD(OSFreeToSystem)
FORWARD(OSDynLoad_Release)
FORWARD(COSWarn)
FORWARD(COSInfo)
FORWARD(OSPanic)
FORWARD(OSInitEventEx)
FORWARD(OSSignalEvent)
FORWARD(OSWaitEvent)
FORWARD(OSResetEvent)
FORWARD(OSDisableInterrupts)
FORWARD(OSRestoreInterrupts)
FORWARD(OSInitMessageQueueEx)
FORWARD(OSSendMessage)
FORWARD(OSInitRendezvous)
FORWARD(OSWaitRendezvous)
FORWARD(OSResumeThread)
FORWARD(OSSetThreadPriority)
FORWARD(OSGetThreadPriority)
FORWARD(OSSleepTicks)
FORWARD(OSSetThreadName)
FORWARD(OSGetCurrentThread)
FORWARD(OSLogPrintf)
// The thread type (the ninth argument) only matters to the console's scheduler.
FORWARD_AS(__OSCreateThreadType, "OSCreateThread")
// The PPC side of the IOSU boundary. Until the host IOS layer registers these, calling one stops
// with "no host implementation".
FORWARD(IPCBufPoolAllocate)
FORWARD(IPCBufPoolFree)
FORWARD(IOS_Open)
FORWARD(IOS_Close)
FORWARD(IOS_Ioctl)
// The further exports that stay on the host with rpxrecomp --coreinit all.
FORWARD(IOS_Ioctlv)
FORWARD(IOS_IoctlAsync)
FORWARD(IOS_IoctlvAsync)
FORWARD(IPCBufPoolCreate)
FORWARD(IPCBufPoolGetAttributes)
FORWARD(OSDynLoad_Acquire)
FORWARD(OSDynLoad_IsModuleLoaded)
FORWARD(OSDynLoad_FindExport)
FORWARD(OSDynLoad_SetAllocator)
FORWARD(OSReport)
FORWARD(OSReportVerbose)
FORWARD(OSReportInfo)
FORWARD(OSReportWarn)
FORWARD(COSError)
FORWARD(COSVerbose)
FORWARD(OSReadRegister16)
FORWARD(OSWriteRegister16)

// Recompiled modules are never unloaded, so there is no reference to take: handle 0, success.
extern "C" void host_OSDynLoad_AcquireContainingModule(PPCContext *c) {
    st32(ARG(2), 0);
    RETURN(0);
}

// As in coreinit: the lock word holds the owning thread, +8 the recursion count and +0xC the
// interrupt state to restore. A waiter yields, so that a holder on the same core can run.
extern "C" void host_OSUninterruptibleSpinLock_Acquire(PPCContext *c) {
    static ppc_func_t *const current = host_function("OSGetCurrentThread");
    static ppc_func_t *const yield = host_function("OSYieldThread");
    static ppc_func_t *const disable = host_function("OSDisableInterrupts");
    uint32_t lock = ARG(0);
    current(c);
    uint32_t self = c->r[3];
    if (ld32(lock) == self) {
        st32(lock + 8, ld32(lock + 8) + 1);
        RETURN(1);
    }
    uint32_t *owner = (uint32_t *)MEM(lock), expected = 0;
    while (!__atomic_compare_exchange_n(owner, &expected, __builtin_bswap32(self), false, __ATOMIC_ACQUIRE,
                                        __ATOMIC_RELAXED)) {
        expected = 0;
        yield(c);
    }
    disable(c);
    st32(lock + 0xC, c->r[3]);
    RETURN(1);
}

extern "C" void host_OSUninterruptibleSpinLock_Release(PPCContext *c) {
    static ppc_func_t *const current = host_function("OSGetCurrentThread");
    static ppc_func_t *const restore = host_function("OSRestoreInterrupts");
    uint32_t lock = ARG(0);
    current(c);
    if (ld32(lock) != c->r[3]) RETURN(0);
    if (uint32_t count = ld32(lock + 8)) {
        st32(lock + 8, count - 1);
        RETURN(1);
    }
    c->r[3] = ld32(lock + 0xC);
    __atomic_store_n((uint32_t *)MEM(lock), 0, __ATOMIC_RELEASE);
    restore(c);
    RETURN(1);
}

// The host queue is the primitive. For the system queue, every receive attempt first runs
// coreinit's __OSCheckSystemMessages (the kernel message pump), and every received message then
// goes through coreinit's own handler, as the real OSReceiveMessage does: a non-blocking receive
// pumps before it looks (0x0201B6C8), a blocking one in its wait (0x0201B6E8), and the handler runs
// at 0x0201B824. On the console the kernel's notification makes a waiting thread check again; here
// the wait ends when the kernel posts a message. The real one also skips the check while interrupts
// are disabled.
extern "C" void host_OSReceiveMessage(PPCContext *c) {
    static ppc_func_t *const receive = host_function("OSReceiveMessage");
    uint32_t queue = ARG(0), message = ARG(1), flags = ARG(2);
    static const uint32_t system_queue = guest_call(c, bundle_link("OSGetSystemMessageQueue"));
    if (queue != system_queue) {
        c->r[3] = queue, c->r[4] = message, c->r[5] = flags;
        receive(c);
        return;
    }
    // The handler needs the message even when the caller passed none: keep a copy on the stack.
    uint32_t sp = c->r[1];
    c->r[1] = sp - 0x20;
    st32(c->r[1], sp);
    uint32_t local = c->r[1] + 8;
    uint32_t received;
    for (;;) {
        guest_call(c, bundle_link("CheckSystemMessages"));
        c->r[3] = queue, c->r[4] = local, c->r[5] = 0;
        receive(c);
        received = c->r[3];
        if (received || !(flags & 1)) break;
        kernel::wait_system_message(queue);
    }
    if (received) {
        if (message) memcpy(MEM(message), MEM(local), 16);
        guest_call(c, bundle_link("HandleSystemMessage"), local);
    }
    c->r[1] = sp;
    c->r[3] = received;
}
