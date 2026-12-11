// Host side of the recompiled TCL hardware exports. AddrLib runs in the bundle.
#include "latte_cp.h"
#include "latte_render.h"
#include "runtime.h"
#include <algorithm>

namespace {

constexpr unsigned kInvalid = 3, kNotReady = 5, kFull = 6, kTimeout = 22;
// TCL's fallback on the emulated BSP and reset PLL.
constexpr uint32_t kRevision = 0x47, kClockHz = 27000000;
bool const trace = getenv("RECOMP_LATTE_LOG") != nullptr;
uint64_t gpu_clock() {
    uint64_t t = os_ticks();
    return (t / kTicksPerSecond) * kClockHz + (t % kTicksPerSecond) * kClockHz / kTicksPerSecond;
}

struct Handler {
    uint32_t function = 0, context = 0;
};

struct Interrupt {
    std::array<Handler, 4> slots{};
    bool enabled = false;
};

bool const render = latte::render_enabled();

struct Driver {
    static latte::Processor make_processor() {
        return {mapped_memory, gpu_clock, render ? latte::render_draw : nullptr,
                render ? latte::invalidate_textures : nullptr, render ? latte::wait_work : nullptr,
                render ? latte::sample_occlusion : nullptr, render ? latte::submit_work : nullptr,
                render ? latte::completed_work : nullptr, render ? latte::invalidate_texture_cache : nullptr};
    }
    latte::Processor cp = make_processor();
    std::array<Interrupt, 256> handlers{};
    struct Retirement {
        uint64_t stamp, work;
        std::vector<uint32_t> interrupts;
    };
    uint64_t retired{};
    std::deque<Retirement> retirements;
    std::deque<uint32_t> ready_interrupts;
    uint32_t addr_lib = 0;
    bool creating = false;
    bool started = false;
    bool registered_publisher = false;
    bool pumping = false;
    Driver() { handlers[177].enabled = true; } // GX2 registers its IB interrupt at startup.
    void collect() {
        if (retirements.empty()) {
            cp.publish_completed_writes();
            return;
        }
        const auto done = retirements.front().work ? latte::completed_work() : 0;
        cp.publish_completed_writes(done);
        while (!retirements.empty() && retirements.front().work <= done) {
            const auto &next = retirements.front();
            retired = next.stamp;
            ready_interrupts.insert(ready_interrupts.end(),next.interrupts.begin(),next.interrupts.end());
            retirements.pop_front();
        }
    }
};
ProcessLocal<Driver> driver;

// TCL supplies the callbacks from its own slot allocator. The rest of its
// hardware bring-up is represented by the processor's initial registers.
uint32_t addr_lib(PPCContext *c) {
    if (driver->addr_lib || driver->creating) return driver->addr_lib;
    driver->creating = true;
    uint32_t old_sp = c->r[1], sp = old_sp - 0x80, input = sp + 0x20, output = sp + 0x68;
    st32(sp, old_sp);
    c->r[1] = sp;
    memset(host(input), 0, 0x50);
    st32(input, 0x44);
    st32(input + 4, 6);
    st32(input + 8, 0x51);
    st32(input + 12, kRevision);
    st32(input + 16, bundle_link("AddrAlloc"));
    st32(input + 20, bundle_link("AddrFree"));
    st32(input + 24, bundle_link("AddrDebug"));
    st32(input + 32, driver->cp.read(0x98F0));
    st32(input + 36, driver->cp.read(0x98F4) & 0xFF);
    st32(output, 8);
    uint32_t create = bundle_link("AddrCreate");
    sched_leave();
    uint32_t status = guest_call(c, create, input, output);
    sched_enter();
    if (!status) driver->addr_lib = ld32(output + 4);
    c->r[1] = old_sp;
    driver->creating = false;
    if (trace) log_line("TCL AddrCreate status=%u handle=%08X", status, driver->addr_lib);
    return driver->addr_lib;
}

void service(PPCContext *c) {
    for (;;) {
        sched_enter();
        auto &cp = driver->cp;
        uint64_t before = cp.retired;
        driver->pumping = true;
        auto state = cp.pump(65536);
        driver->pumping = false;
        if (trace && cp.retired != before)
            log_line("Latte retired %llu draws=%llu", (unsigned long long)cp.retired,
                     (unsigned long long)cp.draws);
        if (state == latte::Result::Fault)
            fatal("Latte CP %s at %08X, header %08X, retired %llu", cp.error, cp.fault_address,
                  cp.fault_header, (unsigned long long)cp.retired);
        if (render) latte::present();
        if (render && !driver->registered_publisher && (cp.draws || cp.has_pending_writes())) {
            latte::set_work_publisher([] { driver->cp.publish_completed_writes(); });
            driver->registered_publisher = true;
        }
        driver->collect();
        std::vector<uint32_t> interrupts;
        while (uint32_t source = cp.take_interrupt()) interrupts.push_back(source);
        if (cp.retired != before || !interrupts.empty()) {
            const uint64_t work = render ? latte::submit_work() : 0;
            driver->retirements.push_back({cp.retired,work,std::move(interrupts)});
        }
        driver->collect();
        auto &ready = driver->ready_interrupts;
        while (!ready.empty()) {
            const uint32_t source = ready.front();
            ready.pop_front();
            if (!driver->handlers[source].enabled) continue;
            uint32_t old_sp = c->r[1], sp = old_sp - 0x40, entry = sp + 0x20;
            st32(sp, old_sp);
            c->r[1] = sp;
            st32(entry, source);
            memset(host(entry + 4), 0, 12);
            for (Handler handler : driver->handlers[source].slots) {
                if (!handler.function) continue;
                sched_leave();
                guest_call(c, handler.function, entry, handler.context);
                sched_enter();
            }
            c->r[1] = old_sp;
        }
        sched_leave();
        system_thread_sleep(c, std::chrono::microseconds(state == latte::Result::Busy ? 1 : 100));
    }
}

// Only the real TCL's recompiled bodies reference these symbols.
#define TCL(name) \
    static void impl_##name(PPCContext *); \
    extern "C" void host_##name(PPCContext *c) { \
        sched_enter(); \
        impl_##name(c); \
        sched_leave(); \
    } \
    static void impl_##name(PPCContext *c)
}

extern "C" void host_TCLEntry(PPCContext *c) { RETURN(0); }
extern "C" void host_TCLUnsupported(PPCContext *c) { RETURN(kInvalid); }

namespace {
TCL(TCLSubmitToRing) {
    uint32_t words = ARG(1);
    if (!words || words > 65536) RETURN(kInvalid);
    uint8_t *ring = mapped_memory(ARG(0), words * 4);
    if (!ring || !mapped_memory(ARG(2), 4) || (ARG(3) && !mapped_memory(ARG(3), 8))) RETURN(kInvalid);
    uint64_t stamp;
    if (!driver->cp.submit({ring, words * 4u}, ld32(ARG(2)), stamp)) RETURN(kTimeout);
    if (ARG(3)) st64(ARG(3), stamp);
    if (trace) log_line("Latte submit %llu words=%u retired=%llu draws=%llu", (unsigned long long)stamp,
                        words, (unsigned long long)driver->cp.retired, (unsigned long long)driver->cp.draws);
    if (!driver->started) {
        driver->started = true;
        start_system_thread("Latte CP", service);
    }
    RETURN(0);
}
TCL(TCLReadTimestamp) {
    if (ARG(0) != 1 || !mapped_memory(ARG(1), 8)) RETURN(kInvalid);
    driver->collect();
    st64(ARG(1), driver->retired);
    RETURN(0);
}
TCL(TCLWaitTimestamp) {
    if (ARG(0) != 1) RETURN(kInvalid);
    uint64_t goal = arg_u64(c, 5), start = os_ticks(), timeout = arg_u64(c, 7);
    const uint64_t deadline = timeout > UINT64_MAX - start ? UINT64_MAX : start + timeout;
    driver->collect();
    while (driver->retired < goal) {
        uint64_t now = os_ticks();
        if (now >= deadline) RETURN(kTimeout);
        hle_wait_until(c, now + std::min<uint64_t>(deadline - now, kTicksPerSecond / 2000));
        driver->collect();
    }
    RETURN(0);
}
TCL(TCLReadRegister) {
    if (trace) log_line("TCLReadRegister %08X %08X", ARG(0), ARG(1));
    if (ARG(0) >= 0x10000 || !mapped_memory(ARG(1), 4)) RETURN(kInvalid);
    st32(ARG(1), driver->cp.read(ARG(0) * 4));
    RETURN(0);
}
TCL(TCLWriteRegister) {
    if (ARG(0) >= 0x10000) RETURN(kInvalid);
    RETURN(driver->cp.write(ARG(0) * 4, ARG(1)) ? 0 : kInvalid);
}
TCL(TCLGetInfo) {
    uint32_t info = ARG(0);
    if (!info || !mapped_memory(info, 0x20)) RETURN(kInvalid);
    uint32_t handle = addr_lib(c);
    if (!handle) RETURN(kNotReady);
    if (render) latte::prepare_renderer();
    uint32_t words[] = {5, kRevision, 16, 4, 16, 2, handle, kClockHz};
    for (unsigned i = 0; i < 8; i++) st32(info + i * 4, words[i]);
    RETURN(0);
}
TCL(TCLIHRegister) {
    if (ARG(0) >= driver->handlers.size() || !ARG(1)) RETURN(kInvalid);
    for (auto &slot : driver->handlers[ARG(0)].slots) {
        if (!slot.function) {
            slot = {ARG(1), ARG(2)};
            RETURN(0);
        }
    }
    RETURN(kFull);
}
TCL(TCLIHUnregister) {
    if (ARG(0) >= driver->handlers.size() || !ARG(1)) RETURN(kInvalid);
    for (auto &slot : driver->handlers[ARG(0)].slots) {
        if (slot.function == ARG(1) && slot.context == ARG(2)) {
            slot = {};
            RETURN(0);
        }
    }
    RETURN(kInvalid);
}
TCL(TCLIHEnableInterrupt) {
    if (ARG(0) >= driver->handlers.size()) RETURN(kInvalid);
    driver->handlers[ARG(0)].enabled = ARG(1);
    RETURN(0);
}
TCL(TCLReset) {
    while (driver->pumping) hle_wait_until(c, os_ticks() + kTicksPerSecond / 2000);
    if (render) {
        latte::wait_work();
        driver->cp.publish_completed_writes();
        latte::reset_occlusion();
    }
    driver->cp = Driver::make_processor();
    driver->retired = 0;
    driver->retirements.clear();
    driver->ready_interrupts.clear();
    RETURN(0);
}
TCL(TCLSetTimeout) { RETURN(0); }
TCL(TCLSetHangWait) { RETURN(0); }
TCL(TCLSetIHThreadPriority) { RETURN(0); }
}
