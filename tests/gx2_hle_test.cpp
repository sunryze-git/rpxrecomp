// The GX2 host functions in runtime/gx2.cpp against a recording renderer: guest descriptors past the
// hardware's limits, self-calling display lists and oversized fetch shader counts.
#include "gx2.h"
#include "gx2_fetch.h"
#include "gx2_vk_raster.h"
#include "kernel.h"
#include "process_stubs.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <sys/mman.h>
#include <vector>

__thread uint8_t *ppc_mem;
__thread Process *tls_process;
thread_local const char *tls_host_function;

namespace {

std::map<std::string, ppc_func_t *> &functions() {
    static std::map<std::string, ppc_func_t *> all;
    return all;
}

struct Renderer : gx2::Backend {
    unsigned draws = 0, copies = 0, batches = 0;
    uint32_t read_address{}, read_size{};
    // Command batches that run now, and what the last draw got.
    unsigned nested = 0, draw_nested = 0;
    std::vector<uint32_t> draw_args;
    gx2::State last;
    bool color_set = false, depth_set = false, texture_set = false, depth_test = false;
    void run_batch(const std::function<void()> &commands) override {
        ++nested;
        commands();
        --nested;
    }
    void draw(const gx2::State &s, uint32_t mode, uint32_t count, uint32_t type, uint32_t indices, uint32_t offset,
              uint32_t instances, std::span<const uint8_t>) override {
        ++draws;
        draw_nested = nested;
        draw_args = {mode, count, type, indices, offset, instances};
        last = s;
        depth_test = s.depth_test;
        color_set = s.color_set[0];
        depth_set = s.depth_set;
        texture_set = s.pixel_texture_set[0];
    }
    void begin_batch(bool) override { ++batches; }
    void clear_color(uint32_t, const float[4]) override {}
    void clear_depth(uint32_t, float, uint32_t, uint32_t) override {}
    void copy_to_scan(uint32_t, uint32_t) override {}
    void copy_surface(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) override { ++copies; }
    void invalidate(uint32_t, uint32_t, uint32_t) override {}
    void store_color_range(uint32_t address, uint32_t size) override {
        read_address = address;
        read_size = size;
    }
    void swap() override {}
    std::vector<uint8_t> read_image(const display::Image &) override { return {}; }
};
Renderer *recorder;

uint32_t call(const char *name, std::initializer_list<uint32_t> args, std::initializer_list<double> floats = {}) {
    PPCContext c{};
    // The arguments after the eighth are on the stack.
    constexpr uint32_t stack = 0x18000;
    c.r[1] = stack;
    unsigned n = 0;
    for (uint32_t arg : args) {
        if (n < 8) c.r[3 + n] = arg;
        else st32(stack + 8 + 4 * (n - 8), arg);
        ++n;
    }
    n = 1;
    for (double arg : floats) c.f[n++] = arg;
    functions().at(name)(&c);
    return c.r[3];
}

constexpr uint32_t kFrom = 0x10000, kTo = 0x11000, kColor = 0x12000, kDepth = 0x13000, kTexture = 0x14000, kContext = 0x15000;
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

// A command does the same at once, from a list and from a list that a list calls. Recording it does nothing.
void command_arguments() {
    constexpr uint32_t values = 0x16000, outer = kList + 0x1000;
    for (uint32_t n = 0; n < 8; ++n) st32(values + 4 * n, 0x11111111 * (n + 1));
    std::memset(MEM(kTexture), 0, sizeof(gx2::Texture));
    surface(kTexture, kSource);
    const auto commands = [&] {
        call("GX2SetVertexUniformReg", {8, 4, values});
        call("GX2SetPixelUniformReg", {1016, 8, values});
        call("GX2SetPixelTexture", {kTexture, 5});
        call("GX2SetAlphaTest", {1, 4}, {0.25});
        // Stencil and depth, then the back operations, of which five are on the stack.
        call("GX2SetDepthStencilControl", {1, 0, 3, 1, 1, 2, 3, 4, 5, 6, 7, 1, 2});
        call("GX2DrawIndexedEx", {4, 6, 9, kSource, 7, 2});
    };
    const auto check = [&](unsigned nested) {
        const auto &s = recorder->last;
        for (uint32_t n = 0; n < 8; ++n) {
            if (n < 4) assert(std::memcmp(&s.vertex_uniforms[8 + n], MEM(values + 4 * n), 4) == 0);
            assert(std::memcmp(&s.pixel_uniforms[1016 + n], MEM(values + 4 * n), 4) == 0);
        }
        assert(s.pixel_texture_set[5] && s.pixel_textures[5].surface.image == kSource);
        assert(s.alpha_test && s.alpha_func == 4 && s.alpha_ref == 0.25f);
        assert(s.depth_test && !s.depth_write && s.stencil_test && s.back_stencil && s.depth_func == 3);
        const uint32_t front[]{2, 3, 4, 5}, back[]{6, 7, 1, 2};
        assert(std::ranges::equal(s.stencil_front, front) && std::ranges::equal(s.stencil_back, back));
        assert((recorder->draw_args == std::vector<uint32_t>{4, 6, 9, kSource, 7, 2}));
        assert(recorder->draw_nested == nested && !recorder->nested);
    };
    // Each way starts from other values.
    const auto reset = [] {
        call("GX2SetDefaultState", {});
        call("GX2SetPixelTexture", {0, 5});
        std::memset(MEM(kList + 0x2000), 0, 32);
        call("GX2SetVertexUniformReg", {8, 4, kList + 0x2000});
        call("GX2SetPixelUniformReg", {1016, 8, kList + 0x2000});
        call("GX2DrawEx", {0, 0, 0, 0});
        assert(!recorder->last.pixel_texture_set[5] && !recorder->last.alpha_test && !recorder->last.pixel_uniforms[1016]);
    };
    reset();
    commands();
    check(0);
    reset();
    unsigned before = recorder->draws;
    call("GX2BeginDisplayListEx", {kList, 0x800, 0});
    commands();
    const uint32_t size = call("GX2EndDisplayList", {kList});
    assert(recorder->draws == before);
    call("GX2CallDisplayList", {kList, size});
    check(1);
    reset();
    before = recorder->draws;
    const uint32_t outer_size = record(outer, [&] { call("GX2DirectCallDisplayList", {kList, size}); });
    assert(recorder->draws == before);
    call("GX2CallDisplayList", {outer, outer_size});
    assert(recorder->draws == before + 1);
    check(2);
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

// Every generation of the state a draw gets.
std::vector<uint64_t> draw_generations() {
    call("GX2DrawEx", {4, 3, 0, 1});
    const gx2::State &s = recorder->last;
    std::vector<uint64_t> all{s.targets_gen, s.program_gen, s.draw_state_gen, s.vbs_gen};
    for (unsigned stage = 0; stage < 2; stage++) {
        all.push_back(s.textures_gen[stage]);
        all.push_back(s.samplers_gen[stage]);
        all.insert(all.end(), std::begin(s.texture_slot_gen[stage]), std::end(s.texture_slot_gen[stage]));
        all.insert(all.end(), std::begin(s.sampler_slot_gen[stage]), std::end(s.sampler_slot_gen[stage]));
    }
    all.insert(all.end(), std::begin(s.uniforms_gen), std::end(s.uniforms_gen));
    return all;
}

// The renderer reuses what it knows of the last draw as long as these numbers stay the same.
void generations() {
    call("GX2SetDefaultState", {});
    const auto first = draw_generations();
    for (uint64_t gen : first) assert(gen);
    assert(draw_generations() == first);

    enum { kTargets, kProgram, kDrawState, kVertexBuffers, kTextures, kSamplers = kTextures + 1, kSlots,
           kStage = 2 + std::extent_v<decltype(gx2::State::texture_slot_gen), 1> +
                        std::extent_v<decltype(gx2::State::sampler_slot_gen), 1>,
           kSamplerSlots = kSlots + std::extent_v<decltype(gx2::State::texture_slot_gen), 1>,
           kUniforms = kTextures + 2 * kStage };
    // Exactly the named generations grow.
    const auto changes = [&](const char *name, std::initializer_list<uint32_t> args, std::vector<size_t> expected) {
        const auto before = draw_generations();
        call(name, args);
        const auto after = draw_generations();
        std::vector<size_t> changed;
        for (size_t i = 0; i < after.size(); i++) {
            assert(after[i] >= before[i]);
            if (after[i] != before[i]) changed.push_back(i);
        }
        if (changed != expected) {
            std::fprintf(stderr, "%s changed the wrong generations:", name);
            for (size_t i : changed) std::fprintf(stderr, " %zu", i);
            fatal("\n");
        }
    };
    std::memset(MEM(kColor), 0, sizeof(gx2::ColorBuffer));
    std::memset(MEM(kTexture), 0, sizeof(gx2::Texture));
    surface(kColor, kSource);
    surface(kTexture, kSource);
    // The default state keeps the targets.
    call("GX2SetColorBuffer", {0, 0});
    changes("GX2SetColorBuffer", {kColor, 0}, {kTargets, kProgram, kDrawState});
    changes("GX2SetColorBuffer", {kColor, 0}, {});
    changes("GX2SetPixelTexture", {kTexture, 3}, {kTextures + kStage, kSlots + kStage + 3});
    changes("GX2SetPixelTexture", {kTexture, 3}, {});
    host<gx2::Surface>(kTexture)->image = kDest;
    changes("GX2SetPixelTexture", {kTexture, 3}, {kTextures + kStage, kSlots + kStage + 3});
    changes("GX2SetVertexTexture", {kTexture, 1}, {kTextures, kSlots + 1});
    st32(kList, 1);
    changes("GX2SetPixelSampler", {kList, 2}, {kSamplers + kStage, kSamplerSlots + kStage + 2});
    changes("GX2SetPixelSampler", {kList, 2}, {});
    changes("GX2SetVertexSampler", {kList, 0}, {kSamplers, kSamplerSlots});
    changes("GX2SetFetchShader", {kFrom}, {kProgram, kVertexBuffers});
    changes("GX2SetVertexShader", {kFrom}, {kProgram});
    changes("GX2SetPixelShader", {kFrom}, {kProgram});
    changes("GX2SetAttribBuffer", {0, 64, 16, kSource}, {kVertexBuffers});
    changes("GX2SetColorControl", {0xCC, 1, 0, 1}, {kTargets, kProgram, kDrawState});
    changes("GX2SetTargetChannelMasks", {15, 0, 0, 0, 0, 0, 0, 0}, {kTargets, kProgram, kDrawState});
    for (const char *name : {"GX2SetScissor", "GX2SetBlendControl", "GX2SetDepthOnlyControl", "GX2SetCullOnlyControl",
                             "GX2SetPolygonControl", "GX2SetStencilMask", "GX2SetDepthStencilControl", "GX2SetAlphaToMask",
                             "GX2SetPrimitiveRestartIndex", "GX2SetViewport", "GX2SetAlphaTest", "GX2SetBlendConstantColor"})
        changes(name, {0, 0, 16, 16}, {kDrawState});
    for (const char *name : {"GX2SetBlendControlReg", "GX2SetDepthStencilControlReg", "GX2SetPolygonControlReg",
                             "GX2SetPolygonOffsetReg", "GX2SetAlphaTestReg", "GX2SetBlendConstantColorReg"})
        changes(name, {kList}, {kDrawState});
    changes("GX2SetVertexUniformReg", {4, 4, kList}, {kUniforms});
    changes("GX2SetPixelUniformReg", {1020, 4, kList}, {kUniforms + 1});
    // Past the registers.
    changes("GX2SetPixelUniformReg", {1021, 4, kList}, {});
    // Every draw reads the uniform blocks.
    changes("GX2SetVertexUniformBlock", {1, 256, kSource}, {});

    // A context brings back other state, so nothing of the last draw may be reused.
    const auto before = draw_generations();
    call("GX2SetContextState", {kContext});
    const auto after = draw_generations();
    for (size_t i = 0; i < after.size(); i++) assert(after[i] > before[i]);
}

// A batch ends where a guest may have changed memory that a draw read.
void batches() {
    const auto opens = [](const char *name, std::initializer_list<uint32_t> args) {
        call("GX2DrawEx", {4, 3, 0, 1});
        const unsigned before = recorder->batches;
        call(name, args);
        call("GX2DrawEx", {4, 3, 0, 1});
        return recorder->batches - before;
    };
    assert(opens("GX2SetPixelShader", {kFrom}) == 0);
    assert(opens("GX2Invalidate", {0x10, kSource, 0x1000}) == 0);
    assert(opens("GX2Invalidate", {0x40, kSource, 0x1000}) == 1);
    assert(opens("GX2Flush", {}) == 1);
    assert(opens("GX2DrawDone", {}) == 1);
    assert(opens("GX2SwapScanBuffers", {}) == 1);
}

} // namespace

HleFunction::HleFunction(const char *name, ppc_func_t *fn) { functions()[name] = fn; }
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
    call("DCInvalidateRange",{kSource,32});
    assert(!recorder);
    gx2::renderer();
    call("DCInvalidateRange",{kSource+32,64});
    assert(recorder->read_address == kSource+32 && recorder->read_size == 64);
    surface_copies();
    aa_resolves();
    bound_surfaces();
    context_setup();
    display_lists();
    command_arguments();
    fetch_shaders();
    generations();
    batches();
    std::puts("gx2_hle_test: ok");
}
