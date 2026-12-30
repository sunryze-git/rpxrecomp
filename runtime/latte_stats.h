#pragma once
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

namespace latte {

// Hardware-internal setup registers (SQ resource partitioning, FIFO/cache/reuse
// tuning, shader GPR/stack allocations, scratch ring setup, guard bands, and
// HiZ/HTILE/CMASK/FMASK metadata) that GX2 writes routinely without implying
// missing rendering semantics.
constexpr bool is_benign_setup_register(uint32_t r) {
    if (r & 3u) return false;
    if ((r >= 0x8730 && r <= 0x8744) || (r >= 0x8C00 && r <= 0x8C38) || (r >= 0x8C50 && r <= 0x8C7C) ||
        (r >= 0x280C0 && r <= 0x2811C) || // CB_COLOR0..7_TILE / FRAG / MASK
        (r >= 0x288B0 && r <= 0x288C4) || // SQ_*_RING_ITEMSIZE (temp/fbuf/reduc)
        (r >= 0x28C0C && r <= 0x28C18))   // PA_CL_GB_VERT/HORZ_CLIP/DISC_ADJ
        return true;
    switch (r) {
    // Config bank: sync, CP status/perfmon, VGT/PA/SPI/TA hardware tuning.
    case 0x8040:
    case 0x85FC:
    case 0x867C:
    case 0x8680:
    case 0x8700:
    case 0x87FC:
    case 0x88C4:
    case 0x88C8:
    case 0x88CC:
    case 0x88D4:
    case 0x88E8:
    case 0x8A14:
    case 0x8B20:
    case 0x8B24:
    case 0x8BCC:
    case 0x8BF0:
    case 0x913C:
    case 0x9508:
    // Context bank: HiZ/HTILE, SQ_PGM_RESOURCES_*, VGT reuse/dealloc, DB preload/prefetch.
    case 0x28014:
    case 0x28850:
    case 0x28868:
    case 0x2887C:
    case 0x28890:
    case 0x288A4:
    case 0x28AB4:
    case 0x28C58:
    case 0x28C5C:
    case 0x28D24:
    case 0x28D28:
    case 0x28D2C:
    case 0x28D30:
    case 0x28D34: return true;
    default: return false;
    }
}

struct FeatureStats {
    std::mutex lock;
    std::map<std::pair<std::string, uint32_t>, uint64_t> features;
    std::atomic<uint64_t> registers[0x10000]{};
    std::atomic<uint64_t> context_bits[0x400][32]{};

    void print(FILE *file, bool verbose = false) const {
        fprintf(file, "Latte unsupported feature totals\n");
        for (const auto &[key, count] : features)
            fprintf(file, "  %s %X %llu\n", key.first.c_str(), key.second, (unsigned long long)count);
        unsigned benign_regs = 0;
        uint64_t benign_writes = 0;
        for (unsigned i = 0; i < 0x10000; i++) {
            uint64_t n = registers[i].load(std::memory_order_relaxed);
            if (!n) continue;
            if (is_benign_setup_register(i * 4)) {
                ++benign_regs;
                benign_writes += n;
            } else {
                fprintf(file, "  register %05X %llu\n", i * 4, (unsigned long long)n);
            }
        }
        for (unsigned i = 0; i < 0x400; i++)
            for (unsigned bit = 0; bit < 32; bit++)
                if (uint64_t n = context_bits[i][bit].load(std::memory_order_relaxed))
                    fprintf(file, "  register %05X bit %u %llu\n", 0x28000 + i * 4, bit, (unsigned long long)n);
        if (benign_regs) {
            if (verbose) {
                fprintf(file, "  benign setup registers: %u registers, %llu writes\n", benign_regs,
                        (unsigned long long)benign_writes);
                for (unsigned i = 0; i < 0x10000; i++) {
                    if (!is_benign_setup_register(i * 4)) continue;
                    if (uint64_t n = registers[i].load(std::memory_order_relaxed))
                        fprintf(file, "    register %05X %llu\n", i * 4, (unsigned long long)n);
                }
            } else {
                fprintf(
                    file,
                    "  benign setup registers: %u registers, %llu writes (set RECOMP_LATTE_STATS_VERBOSE=1 to list)\n",
                    benign_regs, (unsigned long long)benign_writes);
            }
        }
    }

    void dump() {
        std::lock_guard guard(lock);
        const char *verbose_env = getenv("RECOMP_LATTE_STATS_VERBOSE");
        const bool verbose = verbose_env && *verbose_env && strcmp(verbose_env, "0") != 0;
        print(stderr, verbose);
        const char *path = getenv("RECOMP_LATTE_STATS");
        if (!path || !*path || !strcmp(path, "1")) return;
        if (FILE *file = fopen(path, "w")) {
            print(file, verbose);
            fclose(file);
        } else perror(path);
    }
};

inline std::atomic<bool> track_registers{std::getenv("RECOMP_LATTE_STATS") != nullptr};

inline bool feature_stats_enabled() { return track_registers.load(std::memory_order_relaxed); }

inline FeatureStats &feature_counters() {
    static FeatureStats stats;
    static const bool registered = [] {
        std::atexit([] { feature_counters().dump(); });
        return true;
    }();
    (void)registered;
    return stats;
}

// Explicit inspection opts in to register counters even without a stats file.
inline FeatureStats &feature_stats() {
    track_registers.store(true, std::memory_order_relaxed);
    return feature_counters();
}

inline uint64_t count_feature(const std::string &name, uint32_t value = 0) {
    auto &stats = feature_counters();
    std::lock_guard guard(stats.lock);
    return ++stats.features[{name, value}];
}
}
