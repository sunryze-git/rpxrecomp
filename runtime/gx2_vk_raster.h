#pragma once
#include "gx2_vk_resources.h"

namespace gx2::vk {
struct SchedLockHooks {
    bool (*unlock_raw)() = nullptr;
    void (*relock_raw)(bool) = nullptr;
};
void set_sched_lock_hooks(SchedLockHooks hooks);
SchedLockHooks sched_lock_hooks();

class Raster {
    struct Impl;
    std::unique_ptr<Impl> impl;
public:
    struct Counts { uint64_t programs{}, pipelines{}, stages{}, deferred{}, flushes{}, flush_ns{}; };
    Raster(Device &, Recorder &, Resources &, uint64_t title = 0);
    ~Raster();
    void draw(const State &, uint32_t mode, uint32_t count, uint32_t type, uint32_t indices,
              uint32_t offset, uint32_t instances);
    void flush();
    void maybe_save_caches();
    std::optional<uint64_t> sample_occlusion(bool begin);
    void reset_occlusion();
    Counts take_counts();
};
}
