#pragma once

#include <atomic>
#include <cstdlib>
#include <cstdint>
#ifdef __linux__
#include <mutex>
#include <pthread.h>
#include <set>
#endif

namespace frame_timeline {
inline const bool enabled = std::getenv("RECOMP_LATTE_FRAME_STATS");
inline std::atomic<uint64_t> present_ns{}, vsync_ns{}, wakes{}, handovers{};

#ifdef __linux__
inline uint64_t process_cpu() {
    timespec t{};
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
}

// Sample host threads that execute guest contexts, including their HLE work.
// Keep exited threads in the cumulative total without retaining their clock IDs.
struct Guest {
    clockid_t clock{};
    static inline std::mutex lock;
    static inline std::set<Guest *> live;
    static inline uint64_t exited{};

    uint64_t cpu() const {
        timespec t{};
        if (clock_gettime(clock, &t)) return 0;
        return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
    }
    Guest() {
        if (enabled && !pthread_getcpuclockid(pthread_self(), &clock)) {
            std::lock_guard guard(lock);
            live.insert(this);
        }
    }
    ~Guest() {
        if (!enabled) return;
        std::lock_guard guard(lock);
        if (live.erase(this)) exited += cpu();
    }
    static uint64_t total() {
        std::lock_guard guard(lock);
        auto sum = exited;
        for (auto *thread : live) sum += thread->cpu();
        return sum;
    }
};
#else
inline uint64_t process_cpu() { return 0; }
struct Guest {
    static uint64_t total() { return 0; }
};
#endif
}
