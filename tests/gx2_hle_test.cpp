// The GX2 host functions in runtime/gx2.cpp against a recording renderer: guest descriptors past the
// hardware's limits, self-calling display lists and oversized fetch shader counts.
#include "gx2.h"
#include "gx2_fetch.h"
#include "gx2_vk_raster.h"
#include "kernel.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <sys/mman.h>
#include <vector>

__thread uint8_t *ppc_mem;
void ppc_no_process(const char *) { abort(); }
__thread Process *tls_process;
thread_local const char *tls_host_function;

namespace {

std::map<std::string, ppc_func_t *> &functions() {
    static std::map<std::string, ppc_func_t *> all;
    return all;
}

struct Local {
    void *(*create)();
    void (*destroy)(void *);
};
std::vector<Local> &local_types() {
    static std::vector<Local> all;
    return all;
}

struct Renderer : gx2::Backend {
    unsigned draws = 0, copies = 0;
    bool color_set = false, depth_set = false, texture_set = false, depth_test = false;
    void draw(const gx2::State &s, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
              std::span<const uint8_t>) override {
        ++draws;
        depth_test = s.depth_test;
        color_set = s.color_set[0];
        depth_set = s.depth_set;
        texture_set = s.pixel_texture_set[0];
    }
    void clear_color(uint32_t, const float[4]) override {}
    void clear_depth(uint32_t, float, uint32_t, uint32_t) override {}
    void copy_to_scan(uint32_t, uint32_t) override {}
    void copy_surface(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) override { ++copies; }
    void invalidate(uint32_t, uint32_t, uint32_t) override {}
    void swap() override {}
    std::vector<uint8_t> read_image(const display::Image &) override { return {}; }
};
Renderer *recorder;

uint32_t call(const char *name, std::initializer_list<uint32_t> args) {
    PPCContext c{};
    unsigned n = 3;
    for (uint32_t arg : args) c.r[n++] = arg;
    functions().at(name)(&c);
    return c.r[3];
}

constexpr uint32_t kFrom = 0x10000, kTo = 0x11000, kColor = 0x12000, kDepth = 0x13000, kTexture = 0x14000;
constexpr uint32_t kList = 0x20000, kListBytes = 0x100;
constexpr uint32_t kSource = 0x100000, kDest = 0x200000;

gx2::Surface &surface(uint32_t address, uint32_t image) {
    auto &s = *host<gx2::Surface>(address);
    std::memset(&s, 0, sizeof s);
    s.dim = 1;
    s.width = 16;
    s.height = 16;
    s.depth = 1;
    s.mip_levels = 1;
    s.format = 0x1a;
    s.tile_mode = 1;
    gx2::calc_surface(s);
    s.image = image;
    return s;
}

void surface_copies() {
    std::memset(MEM(kSource), 0x5a, 0x1000);
    std::memset(MEM(kDest), 0, 0x1000);
    surface(kFrom, kSource);
    surface(kTo, kDest);
    call("GX2CopySurface", {kFrom, 0, 0, kTo, 0, 0});
    assert(*MEM(kDest) == 0x5a && recorder->copies == 1);

    // width * height * 16 bytes wraps to 32.
    for (uint32_t mode : {2u, 16u}) {
        std::memset(MEM(kDest), 0, 0x1000);
        for (auto *s : {&surface(kFrom, kSource), &surface(kTo, kDest)}) {
            s->format = 0x22;
            s->tile_mode = mode;
        }
        auto &from = *host<gx2::Surface>(kFrom);
        from.width = 0x6CC31C19;
        from.height = 0x25A90052;
        call("GX2CopySurface", {kFrom, 0, 0, kTo, 0, 0});
        assert(*MEM(kDest) == 0 && recorder->copies == 1);
    }

    // A level past the mip offsets.
    surface(kFrom, kSource);
    surface(kTo, kDest);
    std::memset(MEM(kDest), 0x11, 0x1000);
    call("GX2CopySurface", {kFrom, 40, 0, kTo, 0, 0});
    assert(*MEM(kDest) == 0x11);
}

void aa_resolves() {
    auto &source = *host<gx2::ColorBuffer>(kColor);
    std::memset(&source, 0, sizeof source);
    source.surface = surface(kFrom, kSource);
    source.view_num_slices = 2;
    surface(kTo, kDest);
    recorder->copies = 0;
    call("GX2ResolveAAColorBuffer", {kColor, kTo, 0, 0});
    assert(recorder->copies == 2);
    source.view_num_slices = 0x10000;
    call("GX2ResolveAAColorBuffer", {kColor, kTo, 0, 0});
    assert(recorder->copies == 2);
}

// Targets and textures past the limits stay unbound, so no draw sizes an image from them.
void bound_surfaces() {
    auto &color = *host<gx2::ColorBuffer>(kColor);
    auto &depth = *host<gx2::DepthBuffer>(kDepth);
    auto &texture = *host<gx2::Texture>(kTexture);
    std::memset(&color, 0, sizeof color);
    std::memset(&depth, 0, sizeof depth);
    std::memset(&texture, 0, sizeof texture);
    color.surface = depth.surface = texture.surface = surface(kFrom, kSource);
    auto bind = [&] {
        call("GX2SetColorBuffer", {kColor, 0});
        call("GX2SetDepthBuffer", {kDepth});
        call("GX2SetPixelTexture", {kTexture, 0});
        call("GX2DrawEx", {0, 0, 0, 0});
    };
    bind();
    assert(recorder->color_set && recorder->depth_set && recorder->texture_set);
    color.surface.width = depth.surface.height = texture.surface.depth = 0x10000;
    bind();
    assert(!recorder->color_set && !recorder->depth_set && !recorder->texture_set);
    color.surface.width = 16;
    color.view_mip = 14;
    bind();
    assert(!recorder->color_set);
}

// Setting up a context resets it, also when it is already active, and leaves the others alone.
void context_setup() {
    constexpr uint32_t first = 0x40000, second = 0x50000;
    auto depth_test = [](const char *name, uint32_t context) {
        call(name, {context});
        call("GX2DrawEx", {0, 0, 0, 0});
        return recorder->depth_test;
    };
    call("GX2SetupContextStateEx", {first, 0});
    call("GX2SetDepthOnlyControl", {1, 1, 7});
    assert(depth_test("GX2SetContextState", first));
    assert(!depth_test("GX2SetupContextStateEx", second));
    assert(depth_test("GX2SetContextState", first));
    assert(!depth_test("GX2SetupContextStateEx", first));
    call("GX2SetContextState", {0});
}

// Records a list that runs one command and returns its size.
template <typename Command> uint32_t record(uint32_t list, Command command) {
    call("GX2BeginDisplayListEx", {list, kListBytes, 0});
    command();
    return call("GX2EndDisplayList", {list});
}

void display_lists() {
    const uint32_t self = record(kList, [] { call("GX2CallDisplayList", {kList, kListBytes}); });
    call("GX2CallDisplayList", {kList, self});

    // Eight nested lists run; the ninth does not.
    uint32_t size = record(kList, [] { call("GX2DrawEx", {0, 0, 0, 0}); });
    uint32_t list = kList;
    for (unsigned depth = 1; depth <= 9; ++depth) {
        const unsigned before = recorder->draws;
        call("GX2CallDisplayList", {list, size});
        assert(recorder->draws - before == (depth <= 8 ? 1u : 0u));
        size = record(list + kListBytes, [&] { call("GX2CallDisplayList", {list, size}); });
        list += kListBytes;
    }
}

void fetch_shaders() {
    constexpr uint32_t shader = 0x30000, buffer = 0x31000, attribs = 0x32000;
    std::memset(MEM(attribs), 0, 0x400);
    st32(attribs + 0x0C, 0x13);
    call("GX2InitFetchShaderEx", {shader, buffer, 1, attribs, 0});
    std::vector<gx2::Stream> streams;
    gx2::read_own_streams(shader, streams);
    assert(streams.size() == 1);

    st32(shader + 0x10, 0xFFFFFFFF);
    streams.clear();
    gx2::read_own_streams(shader, streams);
    assert(streams.empty());

    // The descriptions would run past the end of the guest's memory.
    st32(shader + 0x10, 0);
    call("GX2InitFetchShaderEx", {shader, 0xFFFFF000, 0x100000, attribs, 0});
    assert(ld32(shader + 0x10) == 0);

    // A program the guest built: its size bounds the reads.
    bool unsupported = false;
    gx2::State state;
    state.fetch_shader = shader;
    st32(shader + 0x04, 0);
    st32(shader + 0x08, 0x1000);
    st32(shader + 0x0C, 0xFFFFFFF0);
    assert(gx2::read_streams(state, unsupported).empty());
}

} // namespace

HleFunction::HleFunction(const char *name, ppc_func_t *fn) { functions()[name] = fn; }
size_t process_local_register(void *(*create)(), void (*destroy)(void *)) {
    local_types().push_back({create, destroy});
    return local_types().size() - 1;
}
Process::Process(bool iosu) : iosu(iosu) {
    for (size_t i = 0; i < local_types().size(); ++i) locals[i] = local_types()[i].create();
}
Process::~Process() {
    for (size_t i = 0; i < local_types().size(); ++i) local_types()[i].destroy(locals[i]);
}
gx2::Backend *gx2::create_gpu_backend() { return recorder = new Renderer; }
void gx2::vk::set_sched_lock_hooks(SchedLockHooks) {}
void sched_enter() {}
void sched_leave() {}
void sched_wait(const void *) {}
void sched_notify(const void *) {}
bool sched_unlock_raw() { return false; }
void sched_relock_raw(bool) {}
bool hle_wait_until(PPCContext *, uint64_t) { return false; }
uint32_t guest_call(PPCContext *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) { return 0; }
uint32_t bundle_link(const char *) { return 0; }
uint64_t os_ticks() { return 0; }
void log_line(const char *, ...) {}
void fatal(const char *format, ...) {
    fputs(format, stderr);
    abort();
}
uint32_t Arena::alloc(uint32_t, int32_t) { return 0; }
void mods::Session::on_vblank(uint64_t) {}
bool kernel::in_foreground() { return true; }
bool kernel::runs_coreinit() { return false; }
int32_t kernel::switch_target() { return 0; }
kernel::HostDriverRegistration::HostDriverRegistration(const HostDriver &) {}
bool display::save_frame(Process *, Output, SavedSet, uint32_t, uint32_t) { return false; }
display::Image display::saved_frame(Output, SavedSet) { return {}; }
void display::reset_saved_frame(Output, SavedSet) {}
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
    gx2::renderer();
    surface_copies();
    aa_resolves();
    bound_surfaces();
    context_setup();
    display_lists();
    fetch_shaders();
    std::puts("gx2_hle_test: ok");
}
