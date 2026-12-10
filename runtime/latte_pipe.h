// Per-core write-gather destinations. Bounds are guest effective byte addresses.
#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>

struct alignas(64) GatherPipe {
    uint32_t base = 0, end = 0, next = 0;
    uint8_t *data = nullptr;
    bool enabled = false;
    std::atomic<bool> overflow{false};
};
