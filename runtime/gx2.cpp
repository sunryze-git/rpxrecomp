// gx2: the renderer that the graphics driver (latte_tcl.cpp) draws with.
#include "gx2.h"
#include "gx2_vk_raster.h"
#include <memory>

using namespace gx2;

namespace {

std::unique_ptr<Backend> g_backend;

} // namespace

Backend &gx2::renderer() {
    if (!g_backend) {
        gx2::vk::set_sched_lock_hooks({sched_unlock_raw, sched_relock_raw});
        g_backend.reset(create_gpu_backend());
    }
    return *g_backend;
}
void gx2::reset_renderer() {
    shutdown_renderer(g_backend);
}
bool gx2::finish_renderer() {
    reset_renderer();
    display::close();
    return display::validation_results().clean();
}
void gx2::release_process(Process &process) {
    if (g_backend) g_backend->release_process(process);
}

// A CPU cache invalidation can make a drawn image visible without another GPU consumer.
// Cache operations before graphics startup must not create a renderer.
HLE(DCInvalidateRange) {
    if (g_backend && ARG(1)) g_backend->store_color_range(ARG(0),ARG(1));
}
