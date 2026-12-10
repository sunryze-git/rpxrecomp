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

struct FeatureStats {
    std::mutex lock;
    std::map<std::pair<std::string, uint32_t>, uint64_t> features;
    std::atomic<uint64_t> registers[0x10000]{};
    std::atomic<uint64_t> context_bits[0x400][32]{};

    void print(FILE *file) const {
        fprintf(file, "Latte unsupported feature totals\n");
        for (const auto &[key, count] : features)
            fprintf(file, "  %s %X %llu\n", key.first.c_str(), key.second, (unsigned long long)count);
        for (unsigned i = 0; i < 0x10000; i++)
            if (uint64_t n = registers[i].load(std::memory_order_relaxed))
                fprintf(file, "  register %05X %llu\n", i * 4, (unsigned long long)n);
        for (unsigned i = 0; i < 0x400; i++)
            for (unsigned bit = 0; bit < 32; bit++)
                if (uint64_t n = context_bits[i][bit].load(std::memory_order_relaxed))
                    fprintf(file, "  register %05X bit %u %llu\n", 0x28000 + i * 4, bit, (unsigned long long)n);
    }

    void dump() {
        std::lock_guard guard(lock);
        print(stderr);
        const char *path = getenv("RECOMP_LATTE_STATS");
        if (!path || !*path || !strcmp(path, "1")) return;
        if (FILE *file = fopen(path, "w")) {
            print(file);
            fclose(file);
        } else perror(path);
    }
};

inline FeatureStats &feature_stats() {
    static FeatureStats stats;
    static const bool registered = [] { std::atexit([] { feature_stats().dump(); }); return true; }();
    (void)registered;
    return stats;
}

inline uint64_t count_feature(const std::string &name, uint32_t value = 0) {
    auto &stats = feature_stats();
    std::lock_guard guard(stats.lock);
    return ++stats.features[{name, value}];
}
}
