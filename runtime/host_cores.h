#pragma once
// Keeps a busy thread on the fastest host cores of a machine whose cores differ in speed. The scheduler
// moves a thread that often sleeps between all of them, and a slow core stretches every frame.
#include <algorithm>
#include <span>
#include <vector>
#ifdef __linux__
#include <atomic>
#include <cstdio>
#include <sched.h>
#endif

namespace host_cores {

struct Core {
    int id;
    int capacity; // Relative speed; the fastest core of the machine has 1024.
};

// The cores within a tenth of the fastest one, or none when that is all of them.
inline std::vector<int> fastest(std::span<const Core> cores) {
    int best = 0;
    for (const auto &core : cores) best = std::max(best, core.capacity);
    std::vector<int> ids;
    for (const auto &core : cores)
        if (core.capacity * 10 >= best * 9) ids.push_back(core.id);
    if (ids.size() == cores.size()) ids.clear();
    return ids;
}

// The cores at least half as fast as the fastest one, or none when that is all of them or fewer than `needed`.
inline std::vector<int> without_slow(std::span<const Core> cores, size_t needed) {
    int best = 0;
    for (const auto &core : cores) best = std::max(best, core.capacity);
    std::vector<int> ids;
    for (const auto &core : cores)
        if (core.capacity * 2 >= best) ids.push_back(core.id);
    if (ids.size() == cores.size() || ids.size() < needed) ids.clear();
    return ids;
}

#ifdef __linux__
namespace detail {
struct Allowed {
    cpu_set_t set;
    bool known;
    Allowed() : known(sched_getaffinity(0, sizeof set, &set) == 0) {}
};
// What the first thread that changed its cores could use before.
inline const Allowed &allowed() {
    static const Allowed cores;
    return cores;
}
inline std::atomic<bool> narrowed{false};

// The allowed cores and their speeds, or none when the system does not tell.
inline std::vector<Core> cores() {
    std::vector<Core> cores;
    const auto &allowed = detail::allowed();
    if (!allowed.known) return cores;
    for (int id = 0; id < CPU_SETSIZE; ++id) {
        if (!CPU_ISSET(id, &allowed.set)) continue;
        char path[64];
        std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpu_capacity", id);
        FILE *file = std::fopen(path, "r");
        if (!file) return {};
        int capacity = 0;
        const bool read = std::fscanf(file, "%d", &capacity) == 1;
        std::fclose(file);
        if (!read) return {};
        cores.push_back({id, capacity});
    }
    return cores;
}

inline void use_only(const std::vector<int> &ids) {
    if (ids.empty()) return;
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int id : ids) CPU_SET(id, &set);
    if (sched_setaffinity(0, sizeof set, &set) == 0) narrowed = true;
}
} // namespace detail

inline void prefer_fastest() { detail::use_only(fastest(detail::cores())); }

// For the threads that run the guest's cores: a core several times slower makes the guest miss a vsync.
inline void avoid_slow() {
    constexpr size_t kGuestCoresAndRenderer = 4;
    detail::use_only(without_slow(detail::cores(), kGuestCoresAndRenderer));
}

// A thread inherits its creator's cores. Helpers a preferring thread may start call this first.
inline void use_all() {
    if (detail::narrowed) sched_setaffinity(0, sizeof(cpu_set_t), &detail::allowed().set);
}
#else
inline void prefer_fastest() {}
inline void avoid_slow() {}
inline void use_all() {}
#endif

} // namespace host_cores
