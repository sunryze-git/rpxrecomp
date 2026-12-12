#pragma once
#include <cstdint>

// Totals since the last poll. Times are nanoseconds, transfers are bytes.
struct CafeUiFrameTotals {
    uint64_t frames{}, elapsed{}, longest{}, draws{}, draw_cpu{}, draw_time{};
    uint64_t waits{}, readback{}, submits{}, stages{}, pipelines{}, deferred{};
    uint64_t uploaded{}, downloaded{}, cached{};
};

struct CafeUiPerformance : CafeUiFrameTotals {
    static constexpr uint32_t capacity = 120;
    uint32_t count{};
    uint64_t intervals[capacity]{}; // oldest first, across polls
};
