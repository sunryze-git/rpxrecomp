// The renderer's owner in runtime/gx2.cpp, and fetch programs that would run past guest memory.
#include "gx2.h"
#include "gx2_fetch.h"
#include "gx2_vk_raster.h"
#include "process_stubs.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <sys/mman.h>
#include <vector>

__thread uint8_t *ppc_mem;
__thread Process *tls_process;
thread_local const char *tls_host_function;

namespace {

ppc_func_t *invalidate_range;
unsigned destroyed, closed;

struct Renderer : gx2::Backend {
    ~Renderer() override { ++destroyed; }
    unsigned stores = 0;
    uint32_t address = 0, size = 0;
    void draw(const gx2::State &, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
              std::span<const uint8_t>) override {}
    void clear_color(uint32_t, const float[4]) override {}
    void clear_depth(uint32_t, float, uint32_t, uint32_t) override {}
    void invalidate(uint32_t, uint32_t, uint32_t) override {}
    void store_color_range(uint32_t at, uint32_t bytes) override {
        ++stores;
        address = at;
        size = bytes;
    }
    void swap() override {}
    std::vector<uint8_t> read_image(const display::Image &) override { return {}; }
};
Renderer *recorder;

void invalidate(uint32_t address, uint32_t size) {
    PPCContext c{};
    c.r[3] = address;
    c.r[4] = size;
    invalidate_range(&c);
}

void cache_invalidation() {
    invalidate(0x100000, 32);
    assert(!recorder);
    gx2::renderer();
    invalidate(0x100020, 64);
    assert(recorder->stores == 1 && recorder->address == 0x100020 && recorder->size == 64);
    invalidate(0x100020, 0);
    assert(recorder->stores == 1);
}

void fetch_program_size() {
    constexpr uint32_t shader = 0x30000;
    gx2::State state;
    state.fetch_shader = shader;
    st32(shader + 0x08, 0x1000);
    st32(shader + 0x0C, 0xFFFFFFF0);
    bool unsupported = false;
    assert(gx2::read_streams(state, unsupported).empty());
}

} // namespace

HleFunction::HleFunction(const char *name, ppc_func_t *fn) {
    if (!strcmp(name, "DCInvalidateRange")) invalidate_range = fn;
}
gx2::Backend *gx2::create_gpu_backend() { return recorder = new Renderer; }
void gx2::vk::set_sched_lock_hooks(SchedLockHooks) {}
void sched_enter() {}
void sched_leave() {}
bool sched_unlock_raw() { return false; }
void sched_relock_raw(bool) {}
void log_line(const char *, ...) {}
void fatal(const char *format, ...) {
    fputs(format, stderr);
    abort();
}
void display::close() { ++closed; }
const gx2::vk::Diagnostics &display::validation_results() {
    static const gx2::vk::Diagnostics clean;
    return clean;
}

int main() {
    // The guard past the window turns a host access beyond guest memory into a crash.
    constexpr size_t window = size_t{1} << 32, guard = 1 << 20;
    void *map = mmap(nullptr, window + guard, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (map == MAP_FAILED || mprotect(map, window, PROT_READ | PROT_WRITE)) return 1;
    Process process;
    process.mem = static_cast<uint8_t *>(map);
    ProcessScope scope(&process);
    cache_invalidation();
    gx2::reset_renderer();
    assert(destroyed == 1 && !closed);
    gx2::renderer();
    assert(!recorder->stores);
    assert(gx2::finish_renderer());
    assert(destroyed == 2 && closed == 1);
    fetch_program_size();
    std::puts("gx2_renderer_test: ok");
}
