// A recovery point belongs to the host thread that installed it. A carrier can
// run several guest stacks, so eligibility is checked again at the fault.
#pragma once
#include "ppc.h"
#include <atomic>
#include <string>

namespace guest_fault {

struct Boundary {
#ifdef _WIN32
    jmp_buf point;
#define GUEST_FAULT_SETJMP(boundary) _setjmp((boundary).point)
#else
    sigjmp_buf point;
#define GUEST_FAULT_SETJMP(boundary) sigsetjmp((boundary).point, 1)
#endif
#ifdef PPC_FIBERS
    void (*return_to_carrier)(jmp_buf *) = nullptr;
#endif
    uintptr_t memory;
    uintptr_t begin, end;
};

struct Report {
    std::string message, path;
};

// Installed before guest threads start. Standalone scheduler and loader tests
// have no crash reporter, so leave their boundaries disabled.
inline bool (*eligible)() = nullptr;
inline void (*prepare)(Boundary &, const void *, const uint8_t *) = nullptr;
inline Report (*write_report)() = nullptr;
inline Report (*write_error)(const char *) = nullptr;
inline void (*trap)(const char *) = nullptr;
inline thread_local std::atomic<Boundary *> active{};
static_assert(decltype(active)::is_always_lock_free);

inline void arm(Boundary &boundary, const void *bundle, const uint8_t *mem) {
    if (!prepare) return;
    prepare(boundary, bundle, mem);
    active.store(&boundary, std::memory_order_release);
}

inline void disarm() { active.store(nullptr, std::memory_order_release); }

[[noreturn]] inline void recover(Boundary &boundary) {
    disarm();
#ifdef PPC_FIBERS
    if (boundary.return_to_carrier) boundary.return_to_carrier(&boundary.point);
#endif
#ifdef _WIN32
    _longjmp(boundary.point, 1);
#else
    siglongjmp(boundary.point, 1);
#endif
}

// The scheduler lock keeps thread and process tables stable during reporting.
inline Report report() { return write_report(); }
inline Report report_error(const char *reason) {
    return write_error ? write_error(reason) : Report{reason, {}};
}
inline void raise(const char *reason) {
    if (trap && active.load(std::memory_order_acquire) && (!eligible || eligible())) trap(reason);
}

} // namespace guest_fault
