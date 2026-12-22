#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

// Totals since the last poll. Times are nanoseconds, transfers are bytes.
struct CafeUiFrameTotals {
    uint64_t frames{}, elapsed{}, longest{}, draws{}, draw_cpu{}, draw_time{};
    uint64_t waits{}, readback{}, submits{}, flushes{}, stages{}, pipelines{}, deferred{};
    uint64_t uploaded{}, downloaded{}, cached{}, gpu_time{};
};

struct CafeUiPerformance : CafeUiFrameTotals {
    static constexpr uint32_t capacity = 120;
    uint32_t count{};
    uint64_t intervals[capacity]{}; // oldest first, across polls

    // The interval that `percent` of the last flips did not exceed (nearest rank), or 0 with none.
    uint64_t percentile(double percent) const {
        if (!count) return 0;
        uint64_t sorted[capacity];
        std::copy(intervals, intervals + count, sorted);
        const uint32_t rank = std::clamp<uint32_t>(uint32_t(std::ceil(percent * count / 100 - 1e-9)), 1, count);
        std::nth_element(sorted, sorted + rank - 1, sorted + count);
        return sorted[rank - 1];
    }
};
