// What the benchmark programs share. Each benchmark prints one JSON object on a line of its own, which
// run_microbench.py turns into statistics. Every sample is in nanoseconds per operation.
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

namespace bench {

inline uint64_t now_ns() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1'000'000'000 + uint64_t(t.tv_nsec);
}

inline bool failed;

// check is what the work produced and expected what it has to produce. They must not depend on time or on the
// number of samples, so that runs can be compared.
inline void report(const std::string &name, const std::string &operation, const std::vector<double> &samples,
                   const std::string &check, const std::string &expected) {
    const bool valid = check == expected;
    failed |= !valid;
    printf("{\"name\":\"%s\",\"operation\":\"%s\",\"valid\":%s,\"check\":\"%s\",\"expected\":\"%s\",\"samples\":[",
           name.c_str(), operation.c_str(), valid ? "true" : "false", check.c_str(), expected.c_str());
    for (size_t i = 0; i < samples.size(); i++) printf("%s%.3f", i ? "," : "", samples[i]);
    puts("]}");
    fflush(stdout);
}

// --quick takes fewer samples of the same work.
inline bool quick(int argc, char **argv) { return argc > 1 && !strcmp(argv[1], "--quick"); }

inline std::string hex(uint64_t value) {
    char text[17];
    snprintf(text, sizeof text, "%016llx", (unsigned long long)value);
    return text;
}

} // namespace bench
