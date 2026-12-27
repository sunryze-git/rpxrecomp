// gx2: surface layout, frame pacing, and the state and draw commands with their display lists.
#include "gx2.h"
#include "display.h"
#include "gx2_vk_raster.h"
#include "kernel.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

using namespace gx2;

namespace {

uint64_t vblank_period() { return guest_clock::ticks_per_frame(); }

// A process's swap timing, GPU registers and context states.
struct Gx2 {
    uint64_t swap_count = 0, flip_count = 0, last_flip = 0;
    uint32_t swap_interval = 1;
    // On all of coreinit, an OSMutex that each swap holds until its flip, so that another swap and
    // GX2WaitForFlip wait for it through coreinit.
    uint32_t swap_mutex = 0;
    // The GPU's registers. While a context state is active, the GPU also records them into it, and
    // making a context active loads what it recorded. Context 0 means none: registers stay as they are.
    State registers;
    std::unordered_map<uint32_t, State> contexts;
    uint32_t active_context = 0;
    // The renderer may assume that guest memory a draw read stays the same until the batch ends.
    bool batch_open = false;
    // The thread or fiber that first used the renderer, which draws the process's frames.
    std::thread::id render_thread;
    const void *render_fiber = nullptr;
    // GX2Init ran: GX2's driver takes part in the process's foreground releases.
    bool initialized = false;
    // By display::Output: GX2SetTVEnable and GX2SetDRCEnable, and GX2ProtectLastFrame.
    bool output_enabled[2] = {}, protect_last_frame[2] = {};
    // The guest images GX2GetLastFrame describes, by saved set and output, and their sizes.
    uint32_t last_frame_images[2][2] = {}, last_frame_sizes[2][2] = {};
};
ProcessLocal<Gx2> g_gx2;
Backend &backend();
void end_batch();

// OSInitMutex (0x0201B920) fills it through +0x23; decaf's OSMutex is 0x2C bytes.
constexpr uint32_t kMutexSize = 0x2C;

// Calls one of coreinit's mutex functions outside the runtime lock.
void call_on_mutex(PPCContext *c, const char *function, uint32_t mutex) {
    sched_leave();
    guest_call(c, bundle_link(function), mutex);
    sched_enter();
}

uint64_t vblank_at_or_before(uint64_t ticks) {
    const uint64_t period = vblank_period();
    return ticks - ticks % period;
}

// Diagnostics, read once: RECOMP_GX2_LOG prints every command, RECOMP_GX2_LISTS the display lists.
const bool g_log = getenv("RECOMP_GX2_LOG") != nullptr;
const bool g_log_lists = getenv("RECOMP_GX2_LISTS") != nullptr;

// The saved set a process writes as it gives up the foreground for a switch target, as coreinit
// picks it (0x020156B4): B when the process or the target is one of UPIDs 3, 4, 8 to 12 and 31, or
// when they are the HOME Menu (5) and one of UPIDs 7, 16 and 17.
display::SavedSet saved_set_for_write(uint32_t upid, uint32_t target) {
    auto uses_set_b = [](uint32_t id) { return id == 3 || id == 4 || (id >= 8 && id <= 12) || id == 31; };
    auto pairs_with_home_menu = [](uint32_t id) { return id == 7 || id == 16 || id == 17; };
    constexpr uint32_t kHomeMenu = 5;
    bool b = uses_set_b(upid) || uses_set_b(target) || (pairs_with_home_menu(upid) && target == kHomeMenu) ||
             (upid == kHomeMenu && pairs_with_home_menu(target));
    return b ? display::kSavedB : display::kSavedA;
}

// GX2's foreground release (GX2Driver_OnReleaseForeground, gx2.rpl 0x02006DE4), which GX2Shutdown
// also runs while the process is in the foreground: an output that is enabled and has shown a frame
// saves it for the next process, at most 1280x720 (0x02003710), and is disabled; another output
// resets the saved frame unless the process protects it.
void release_outputs() {
    Gx2 &gx2 = *g_gx2;
    if (!gx2.initialized) return;
    Process &process = current_process();
    display::SavedSet set = saved_set_for_write(process.upid, (uint32_t)kernel::switch_target());
    for (display::Output output : {display::kTv, display::kDrc}) {
        if (gx2.output_enabled[output] && display::save_frame(&process, output, set, 1280, 720))
            gx2.output_enabled[output] = false;
        else if (!gx2.protect_last_frame[output])
            display::reset_saved_frame(output, set);
    }
}

kernel::HostDriverRegistration g_driver({"GX2", [] {}, release_outputs});

} // namespace

HLE(GX2Shutdown) {
    if (kernel::in_foreground()) release_outputs();
    g_gx2->initialized = false;
}
HLE(GX2ProtectLastFrame) {
    display::Output output;
    if (scan_target_output(ARG(0), output)) g_gx2->protect_last_frame[output] = ARG(1) != 0;
}
HLE(GX2TempGetGPUVersion) { RETURN(2); }

HLE(GX2CalcTVSize) {
    static const uint32_t sizes[][2] = {{0, 0}, {640, 480}, {854, 480}, {1280, 720}, {1280, 720}, {1920, 1080}};
    const uint32_t *size = sizes[std::min<uint32_t>(ARG(0), 5)];
    st32(ARG(3), size[0] * size[1] * 4 * std::max<uint32_t>(ARG(2), 1));
    st32(c->r[7], 0);
}
HLE(GX2CalcDRCSize) {
    st32(ARG(3), 864 * 480 * 4 * std::max<uint32_t>(ARG(2), 1));
    st32(c->r[7], 0);
}

HLE(GX2CalcSurfaceSizeAndAlignment) {
    Surface &surface = *host<Surface>(ARG(0));
    calc_surface(surface);
    if (g_log)
        log_line("surface dim=%u %ux%ux%u mips=%u format=%03X use=%08X tile=%u size=%X pitch=%u align=%X mipsize=%X",
                 (uint32_t)surface.dim, (uint32_t)surface.width, (uint32_t)surface.height, (uint32_t)surface.depth,
                 (uint32_t)surface.mip_levels, (uint32_t)surface.format, (uint32_t)surface.use,
                 (uint32_t)surface.tile_mode, (uint32_t)surface.image_size, (uint32_t)surface.pitch,
                 (uint32_t)surface.alignment, (uint32_t)surface.mipmap_size);
}
HLE(GX2CalcColorBufferAuxInfo) {
    st32(ARG(1), 0x1000);
    st32(ARG(2), 0x100);
}
HLE(GX2CalcDepthBufferHiZInfo) {
    st32(ARG(1), 0x1000);
    st32(ARG(2), 0x100);
}

HLE(GX2DrawDone) {
    end_batch();
    if (g_gx2->render_thread != std::thread::id()) backend().submit_work(true);
    RETURN(1);
}
HLE(GX2WaitForVsync) {
    const uint64_t next_vblank = vblank_at_or_before(os_ticks()) + vblank_period();
    while (hle_wait_until(c, next_vblank)) {}
    sched_leave();
    current_process().notify_vblank();
    sched_enter();
}
HLE(GX2WaitForFlip) {
    if (uint32_t mutex = g_gx2->swap_mutex) {
        call_on_mutex(c, "OSLockMutex", mutex);
        call_on_mutex(c, "OSUnlockMutex", mutex);
        return;
    }
    const uint64_t requested = g_gx2->swap_count;
    while (g_gx2->flip_count < requested) sched_wait();
}
HLE(GX2GetSwapStatus) {
    if (ARG(0)) st32(ARG(0), (uint32_t)g_gx2->swap_count);
    if (ARG(1)) st32(ARG(1), (uint32_t)g_gx2->flip_count);
    if (ARG(2)) st64(ARG(2), g_gx2->last_flip);
    if (ARG(3)) st64(ARG(3), vblank_at_or_before(os_ticks()));
}
HLE(GX2GetSwapInterval) { RETURN(g_gx2->swap_interval); }

HLE(GX2CalcGeometryShaderInputRingBufferSize) { RETURN(ARG(0) * 0x4000); }
HLE(GX2CalcGeometryShaderOutputRingBufferSize) { RETURN(ARG(0) * 0x4000); }

// A fetch shader's buffer holds a copy of its attribute stream descriptions.
constexpr uint32_t kAttribStreamSize = 0x20;
HLE(GX2CalcFetchShaderSizeEx) { RETURN(ARG(0) * kAttribStreamSize + 0x10); }
HLE(GX2InitFetchShaderEx) {
    uint32_t shader = ARG(0), buffer = ARG(1), count = ARG(2), attribs = ARG(3);
    if (count > abi::kMaxAttributes) return;
    memset(MEM(shader), 0, 0x20);
    st32(shader + 0x00, ARG(4));
    st32(shader + 0x04, kOwnFetchShader);
    st32(shader + 0x08, count * kAttribStreamSize + 0x10);
    st32(shader + 0x0C, buffer);
    st32(shader + 0x10, count);
    memcpy(MEM(buffer), MEM(attribs), count * kAttribStreamSize);
}

// --- Commands -------------------------------------------------------------------------------
//
// A state or draw call is a command: it runs now, or is written into the display list being
// recorded. A recorded command is one header word (id << 16 | words) followed by its integer
// arguments, its float arguments and any inline data.

namespace {

struct Args {
    uint32_t i[16];
    float f[8];
    const uint8_t *data; // inline data of the uniform register commands
    uint32_t depth; // display lists this command runs in
};

struct Command {
    const char *name;
    uint32_t ints, floats;
    void (*run)(const Args &);
};

std::vector<Command> &commands() {
    static std::vector<Command> list{{"nop", 0, 0, nullptr}};
    return list;
}

uint32_t add_command(const char *name, uint32_t ints, uint32_t floats, void (*run)(const Args &)) {
    commands().push_back({name, ints, floats, run});
    return (uint32_t)commands().size() - 1;
}

DisplayListRecording &recording() {
    static thread_local DisplayListRecording local;
    auto *fiber = current_fiber();
    return fiber ? fiber->recording : local;
}

// The registers kept for a context. A title has a few; each takes about 16 KiB, so past the limit
// another one is forgotten.
State &context_state(uint32_t context) {
    constexpr size_t kMaxContexts = 1024;
    auto &contexts = g_gx2->contexts;
    if (contexts.size() >= kMaxContexts && !contexts.contains(context)) contexts.erase(contexts.begin());
    return contexts[context];
}

// The generations that tell the renderer which state changed since the last draw. Never zero, which
// leaves a draw uncached. Uniform blocks have none: every draw reads them.
uint64_t next_generation() {
    static uint64_t last;
    return ++last;
}
void draw_state_changed(State &s) { s.draw_state_gen = next_generation(); }
void program_changed(State &s) { s.program_gen = next_generation(); }
void targets_changed(State &s) { s.targets_gen = s.draw_state_gen = s.program_gen = next_generation(); }
void fetch_changed(State &s) { s.program_gen = s.vbs_gen = next_generation(); }
void all_changed(State &s) {
    const uint64_t gen = next_generation();
    s.targets_gen = s.program_gen = s.draw_state_gen = s.vbs_gen = gen;
    for (unsigned stage = 0; stage < 2; stage++) {
        s.textures_gen[stage] = s.samplers_gen[stage] = s.uniforms_gen[stage] = gen;
        std::ranges::fill(s.texture_slot_gen[stage], gen);
        std::ranges::fill(s.sampler_slot_gen[stage], gen);
    }
}

void switch_context(uint32_t context) {
    Gx2 &gx2 = *g_gx2;
    if (gx2.active_context) context_state(gx2.active_context) = gx2.registers;
    if (context) {
        gx2.registers = context_state(context);
        // Its generations are older than the ones the renderer last drew with.
        all_changed(gx2.registers);
    }
    gx2.active_context = context;
}
std::unique_ptr<Backend> g_backend;

Backend &backend() {
    if (!g_backend) {
        gx2::vk::set_sched_lock_hooks({sched_unlock_raw, sched_relock_raw});
        g_backend.reset(create_gpu_backend());
    }
    Gx2 &gx2 = *g_gx2;
    if (!gx2.render_fiber && gx2.render_thread == std::thread::id()) {
        if (const void *fiber = current_fiber()) gx2.render_fiber = fiber;
        else gx2.render_thread = std::this_thread::get_id();
    }
    return *g_backend;
}

// The renderer mirrors surface copies only for the drawing thread: the copy in guest memory
// already happens on every thread.
bool on_render_thread() {
    const Gx2 &gx2 = *g_gx2;
    if (const void *fiber = current_fiber()) return gx2.render_fiber == fiber;
    return !gx2.render_fiber && gx2.render_thread == std::this_thread::get_id();
}

// The registers for a draw, in a batch.
const State &draw_registers() {
    Gx2 &gx2 = *g_gx2;
    if (!gx2.registers.program_gen) all_changed(gx2.registers);
    if (!std::exchange(gx2.batch_open, true)) backend().begin_batch();
    return gx2.registers;
}
void end_batch() { g_gx2->batch_open = false; }

void run_command(uint32_t id, const Args &args) {
    if (g_log) {
        const Command &command = commands()[id];
        std::string line = command.name;
        for (uint32_t n = 0; n < command.ints; n++) line += (n ? ", " : "(") + std::to_string(args.i[n]);
        for (uint32_t n = 0; n < command.floats; n++)
            line += (n || command.ints ? ", " : "(") + std::to_string(args.f[n]);
        log_line("gx2 %s%s", line.c_str(), command.ints || command.floats ? ")" : "");
    }
    commands()[id].run(args);
}

void submit(PPCContext *c, uint32_t id, const uint8_t *data = nullptr, uint32_t data_words = 0) {
    const Command &command = commands()[id];
    Args args{};
    for (uint32_t n = 0; n < command.ints; n++) args.i[n] = n < 8 ? c->r[3 + n] : ld32(c->r[1] + 8 + 4 * (n - 8));
    for (uint32_t n = 0; n < command.floats; n++) args.f[n] = (float)c->f[1 + n];
    args.data = data;

    DisplayListRecording &list = recording();
    if (!list.start) {
        backend();
        run_command(id, args);
        return;
    }
    uint32_t words = 1 + command.ints + command.floats + data_words;
    if (list.used + words * 4 > list.size) fatal("display list at %08X is too small for %s", list.start, command.name);
    uint32_t at = list.start + list.used;
    st32(at, id << 16 | words);
    for (uint32_t n = 0; n < command.ints; n++) st32(at + 4 + 4 * n, args.i[n]);
    memcpy(MEM(at + 4 + 4 * command.ints), args.f, 4 * command.floats);
    if (data_words) memcpy(MEM(at + 4 + 4 * (command.ints + command.floats)), data, 4 * data_words);
    list.used += words * 4;
}

// submit() for a command whose function is known here, which most calls can run at once.
template <void (*run)(const Args &), uint32_t ints, uint32_t floats>
void submit_command(PPCContext *c, uint32_t id, const uint8_t *data = nullptr, uint32_t data_words = 0) {
    if (g_log || recording().start) [[unlikely]] return submit(c, id, data, data_words);
    Args args{};
    for (uint32_t n = 0; n < ints; n++) args.i[n] = n < 8 ? c->r[3 + n] : ld32(c->r[1] + 8 + 4 * (n - 8));
    for (uint32_t n = 0; n < floats; n++) args.f[n] = (float)c->f[1 + n];
    args.data = data;
    backend();
    run(args);
}

// As deep as the command processor follows indirect buffers. A list can call itself.
constexpr uint32_t kMaxListDepth = 8;

void replay(uint32_t list, uint32_t size, uint32_t depth) {
    if (depth >= kMaxListDepth) return;
    if (g_log_lists) {
        std::string words;
        char text[16];
        for (uint32_t n = 0; n < std::min(size / 4, 24u); n++) {
            snprintf(text, sizeof text, " %08X", ld32(list + 4 * n));
            words += text;
        }
        log_line("list %08X size %X:%s", list, size, words.c_str());
    }
    backend().run_batch([&] {
        for (uint32_t offset = 0; offset + 4 <= size;) {
            uint32_t header = ld32(list + offset);
            uint32_t id = header >> 16, words = header & 0xFFFF;
            if (id == 0 || id >= commands().size() || words == 0) {
                offset += 4;
                continue;
            }
            const Command &command = commands()[id];
            Args args{};
            args.depth = depth + 1;
            for (uint32_t n = 0; n < command.ints; n++) args.i[n] = ld32(list + offset + 4 + 4 * n);
            memcpy(args.f, MEM(list + offset + 4 + 4 * command.ints), 4 * command.floats);
            args.data = MEM(list + offset + 4 + 4 * (command.ints + command.floats));
            run_command(id, args);
            offset += words * 4;
        }
    });
}

void set_blend_reg(uint32_t target, uint32_t reg) {
    State &s = g_gx2->registers;
    Blend &blend = s.blend[target & 7];
    blend.color_src = reg & 31;
    blend.color_op = (reg >> 5) & 7;
    blend.color_dst = (reg >> 8) & 31;
    blend.alpha_src = (reg >> 16) & 31;
    blend.alpha_op = (reg >> 21) & 7;
    blend.alpha_dst = (reg >> 24) & 31;
    blend.separate_alpha = (reg >> 29) & 1;
    draw_state_changed(s);
}

void set_depth_stencil_reg(uint32_t reg) {
    State &s = g_gx2->registers;
    s.stencil_test = reg & 1;
    s.depth_test = (reg >> 1) & 1;
    s.depth_write = (reg >> 2) & 1;
    s.depth_func = (reg >> 4) & 7;
    s.back_stencil = (reg >> 7) & 1;
    uint32_t front[4] = {(reg >> 8) & 7, (reg >> 14) & 7, (reg >> 17) & 7, (reg >> 11) & 7};
    uint32_t back[4] = {(reg >> 20) & 7, (reg >> 26) & 7, (reg >> 29) & 7, (reg >> 23) & 7};
    memcpy(s.stencil_front, front, sizeof front);
    memcpy(s.stencil_back, back, sizeof back);
    draw_state_changed(s);
}

void set_polygon_reg(uint32_t reg) {
    State &s = g_gx2->registers;
    s.cull_front = reg & 1;
    s.cull_back = (reg >> 1) & 1;
    s.front_face_cw = (reg >> 2) & 1;
    s.polygon_offset_front = (reg >> 11) & 1;
    s.polygon_offset_back = (reg >> 12) & 1;
    draw_state_changed(s);
}

} // namespace

Backend &gx2::renderer() { return backend(); }
bool gx2::finish_renderer() {
    shutdown_renderer(g_backend);
    return display::validation_results().clean();
}
void gx2::release_process(Process &process) {
    if (g_backend) g_backend->release_process(process);
}

#define GX2_COMMAND(name, ints, floats)                                              \
    static void run_##name(const Args &a);                                           \
    static const uint32_t id_##name = add_command(#name, ints, floats, run_##name);  \
    HLE(name) { submit_command<run_##name, ints, floats>(c, id_##name); }            \
    static void run_##name([[maybe_unused]] const Args &a)

// Commands that take a structure carry a copy of it, so a display list does not depend on the
// caller keeping the structure alive.
#define GX2_STRUCT_COMMAND(name, ints, type)                                             \
    static void run_##name(const Args &a);                                               \
    static const uint32_t id_##name = add_command(#name, ints, 0, run_##name);           \
    HLE(name) {                                                                          \
        submit_command<run_##name, ints, 0>(c, id_##name, ARG(0) ? MEM(ARG(0)) : nullptr, \
                                            ARG(0) ? sizeof(type) / 4 : 0);              \
    }                                                                                    \
    static void run_##name([[maybe_unused]] const Args &a)

// The register structures of the *Reg calls, as the program fills them in.
struct Words1 { be32 w[1]; };
struct Words2 { be32 w[2]; };
struct Words4 { be32 w[4]; };
struct Words5 { be32 w[5]; };
static float word_float(be32 word) { return std::bit_cast<float>(uint32_t(word)); }

GX2_COMMAND(GX2SetContextState, 1, 0) { switch_context(a.i[0]); }
// The default state leaves the render targets alone.
static State default_state() {
    const State &registers = g_gx2->registers;
    State fresh;
    memcpy(fresh.color_buffers, registers.color_buffers, sizeof fresh.color_buffers);
    memcpy(fresh.color_set, registers.color_set, sizeof fresh.color_set);
    fresh.depth_buffer = registers.depth_buffer;
    fresh.depth_set = registers.depth_set;
    return fresh;
}
GX2_COMMAND(GX2SetDefaultState, 0, 0) {
    g_gx2->registers = default_state();
    all_changed(g_gx2->registers);
}
HLE(GX2SetupContextStateEx) {
    // The context starts from the default state and becomes active. Leaving the active one first keeps
    // the switch from saving the old registers over it.
    switch_context(0);
    context_state(ARG(0)) = default_state();
    switch_context(ARG(0));
}

GX2_COMMAND(GX2DrawEx, 4, 0) { backend().draw(draw_registers(), a.i[0], a.i[1], 0, 0, a.i[2], a.i[3]); }
GX2_COMMAND(GX2DrawIndexedEx, 6, 0) { backend().draw(draw_registers(), a.i[0], a.i[1], a.i[2], a.i[3], a.i[4], a.i[5]); }
GX2_COMMAND(GX2ClearColor, 1, 4) { backend().clear_color(a.i[0], a.f); }
GX2_COMMAND(GX2ClearDepthStencilEx, 3, 1) { backend().clear_depth(a.i[0], a.f[0], a.i[1], a.i[2]); }
GX2_COMMAND(GX2ClearBuffersEx, 4, 5) {
    backend().clear_color(a.i[0], a.f);
    backend().clear_depth(a.i[1], a.f[4], a.i[2], a.i[3]);
}
GX2_COMMAND(GX2SetClearDepthStencil, 2, 1) {}
GX2_COMMAND(GX2CopySurface, 6, 0) {
    // Programs use this to move loaded textures into their final tiled layout, so the copy
    // happens in guest memory; the renderer also copies when the source was drawn into.
    Surface from, to;
    if (!load_surface(a.i[0], from) || !load_surface(a.i[3], to)) return;
    // The console only queues this command, so a surface without an image never faults the CPU.
    if (!from.image || !to.image) return;
    const uint32_t bpp = format_bits(from.format);
    const bool triple = bpp == 24 || bpp == 48 || bpp == 96;
    const bool skip_cpu = triple && (from.tile_mode == 16 || to.tile_mode == 16);
    if (bpp == format_bits(to.format) && !skip_cpu) {
        uint32_t width, height;
        write_level(to, a.i[4], a.i[5], read_level(from, a.i[1], a.i[2], width, height));
    }
    if (on_render_thread()) backend().copy_surface(a.i[0], a.i[1], a.i[2], a.i[3], a.i[4], a.i[5]);
    else if (!a.i[4]) backend().invalidate(kInvalidateTexture, to.image, to.image_size);
    else if (to.mipmaps && to.mipmap_size) backend().invalidate(kInvalidateTexture, to.mipmaps, to.mipmap_size);
}
GX2_COMMAND(GX2CopyColorBufferToScanBuffer, 2, 0) { backend().copy_to_scan(a.i[0], a.i[1]); }
GX2_COMMAND(GX2ResolveAAColorBuffer, 4, 0) {
    if (!a.i[0] || !a.i[1]) return;
    ColorBuffer source;
    Surface destination;
    if (!load_surface(a.i[0], source) || !load_surface(a.i[1], destination)) return;
    if (!source.surface.image || !destination.image) return;
    // The renderer already draws into single-sample textures.
    backend().invalidate(kInvalidateTexture, destination.image, destination.image_size);
    if (!on_render_thread() || source.view_num_slices > kMaxSurfaceDepth) return;
    for (uint32_t i = 0; i < source.view_num_slices; ++i)
        backend().copy_surface(a.i[0], source.view_mip, source.view_first_slice + i,
                               a.i[1], a.i[2], a.i[3] + i);
}
GX2_COMMAND(GX2ExpandAAColorBuffer, 1, 0) {}
GX2_COMMAND(GX2ExpandDepthBuffer, 1, 0) {}
GX2_COMMAND(GX2CallDisplayList, 2, 0) { replay(a.i[0], a.i[1], a.depth); }
GX2_COMMAND(GX2DirectCallDisplayList, 2, 0) { replay(a.i[0], a.i[1], a.depth); }
GX2_COMMAND(GX2QueryBeginConditionalRender, 4, 0) {}
GX2_COMMAND(GX2QueryEndConditionalRender, 0, 0) {}

// Returns whether the binding changed. A surface past the limits stays unbound, so no draw sizes an
// image from it.
template <typename T> static bool update_binding(T &bound, bool &set, const Args &a) {
    const bool changed = a.i[0] && memcmp(&bound, a.data, sizeof bound);
    if (changed) memcpy(&bound, a.data, sizeof bound);
    const bool was_set = std::exchange(set, a.i[0] && in_limits(bound));
    return changed || was_set != set;
}
GX2_STRUCT_COMMAND(GX2SetColorBuffer, 2, ColorBuffer) {
    State &s = g_gx2->registers;
    const uint32_t slot = a.i[1] & 7;
    if (update_binding(s.color_buffers[slot], s.color_set[slot], a)) targets_changed(s);
}
GX2_STRUCT_COMMAND(GX2SetDepthBuffer, 1, DepthBuffer) {
    State &s = g_gx2->registers;
    if (update_binding(s.depth_buffer, s.depth_set, a)) targets_changed(s);
}
GX2_COMMAND(GX2SetViewport, 0, 6) {
    memcpy(g_gx2->registers.viewport, a.f, sizeof g_gx2->registers.viewport);
    draw_state_changed(g_gx2->registers);
}
GX2_COMMAND(GX2SetScissor, 4, 0) {
    memcpy(g_gx2->registers.scissor, a.i, sizeof g_gx2->registers.scissor);
    draw_state_changed(g_gx2->registers);
}
GX2_COMMAND(GX2SetLineWidth, 0, 1) {
    g_gx2->registers.line_width = a.f[0];
    draw_state_changed(g_gx2->registers);
}
GX2_COMMAND(GX2SetPrimitiveRestartIndex, 1, 0) {
    g_gx2->registers.primitive_restart = a.i[0];
    draw_state_changed(g_gx2->registers);
}
GX2_COMMAND(GX2SetRasterizerClipControl, 2, 0) {}
GX2_COMMAND(GX2SetShaderModeEx, 7, 0) {}
GX2_COMMAND(GX2SetTargetChannelMasks, 8, 0) {
    memcpy(g_gx2->registers.channel_masks, a.i, sizeof g_gx2->registers.channel_masks);
    targets_changed(g_gx2->registers);
}

GX2_COMMAND(GX2SetAlphaTest, 2, 1) {
    g_gx2->registers.alpha_test = a.i[0];
    g_gx2->registers.alpha_func = a.i[1];
    g_gx2->registers.alpha_ref = a.f[0];
    draw_state_changed(g_gx2->registers);
}
GX2_STRUCT_COMMAND(GX2SetAlphaTestReg, 1, Words2) {
    const Words2 &reg = *(const Words2 *)a.data;
    g_gx2->registers.alpha_func = reg.w[0] & 7;
    g_gx2->registers.alpha_test = (reg.w[0] >> 3) & 1;
    g_gx2->registers.alpha_ref = word_float(reg.w[1]);
    draw_state_changed(g_gx2->registers);
}
GX2_COMMAND(GX2SetAlphaToMask, 2, 0) {
    // DB_ALPHA_TO_MASK offsets of NON_DITHERED and DITHER_0, 90, 180 and 270.
    static constexpr uint8_t offsets[5] = {0xAA, 0x78, 0xC6, 0x2D, 0x93};
    g_gx2->registers.alpha_to_mask = (a.i[0] ? 1u : 0u) | uint32_t(offsets[a.i[1] < 5 ? a.i[1] : 0]) << 8;
    draw_state_changed(g_gx2->registers);
}
GX2_COMMAND(GX2SetBlendConstantColor, 0, 4) {
    memcpy(g_gx2->registers.blend_constant, a.f, sizeof g_gx2->registers.blend_constant);
    draw_state_changed(g_gx2->registers);
}
GX2_STRUCT_COMMAND(GX2SetBlendConstantColorReg, 1, Words4) {
    for (int n = 0; n < 4; n++) g_gx2->registers.blend_constant[n] = word_float(((const Words4 *)a.data)->w[n]);
    draw_state_changed(g_gx2->registers);
}
GX2_COMMAND(GX2SetBlendControl, 8, 0) {
    g_gx2->registers.blend[a.i[0] & 7] = Blend{a.i[1], a.i[2], a.i[3], a.i[5], a.i[6], a.i[7], a.i[4] != 0};
    draw_state_changed(g_gx2->registers);
}
GX2_STRUCT_COMMAND(GX2SetBlendControlReg, 1, Words2) {
    const Words2 &reg = *(const Words2 *)a.data;
    set_blend_reg(reg.w[0], reg.w[1]);
}
GX2_COMMAND(GX2SetColorControl, 4, 0) {
    g_gx2->registers.logic_op = a.i[0];
    g_gx2->registers.blend_enable_mask = a.i[1];
    g_gx2->registers.color_write = a.i[3];
    targets_changed(g_gx2->registers);
}
GX2_STRUCT_COMMAND(GX2SetColorControlReg, 1, Words1) {
    uint32_t reg = ((const Words1 *)a.data)->w[0];
    g_gx2->registers.blend_enable_mask = (reg >> 8) & 0xFF;
    g_gx2->registers.logic_op = (reg >> 16) & 0xFF;
    g_gx2->registers.color_write = ((reg >> 4) & 7) != 1;
    targets_changed(g_gx2->registers);
}
GX2_COMMAND(GX2SetDepthOnlyControl, 3, 0) {
    g_gx2->registers.depth_test = a.i[0];
    g_gx2->registers.depth_write = a.i[1];
    g_gx2->registers.depth_func = a.i[2];
    draw_state_changed(g_gx2->registers);
}
GX2_COMMAND(GX2SetDepthStencilControl, 13, 0) {
    State &s = g_gx2->registers;
    s.depth_test = a.i[0];
    s.depth_write = a.i[1];
    s.depth_func = a.i[2];
    s.stencil_test = a.i[3];
    s.back_stencil = a.i[4];
    memcpy(s.stencil_front, &a.i[5], sizeof s.stencil_front);
    memcpy(s.stencil_back, &a.i[9], sizeof s.stencil_back);
    draw_state_changed(g_gx2->registers);
}
GX2_STRUCT_COMMAND(GX2SetDepthStencilControlReg, 1, Words1) { set_depth_stencil_reg(((const Words1 *)a.data)->w[0]); }
GX2_COMMAND(GX2SetStencilMask, 6, 0) {
    memcpy(g_gx2->registers.stencil_front_mask, &a.i[0], sizeof g_gx2->registers.stencil_front_mask);
    memcpy(g_gx2->registers.stencil_back_mask, &a.i[3], sizeof g_gx2->registers.stencil_back_mask);
    draw_state_changed(g_gx2->registers);
}
GX2_COMMAND(GX2SetPolygonControl, 9, 0) {
    State &s = g_gx2->registers;
    s.front_face_cw = a.i[0];
    s.cull_front = a.i[1];
    s.cull_back = a.i[2];
    s.polygon_offset_front = a.i[6];
    s.polygon_offset_back = a.i[7];
    draw_state_changed(g_gx2->registers);
}
GX2_STRUCT_COMMAND(GX2SetPolygonControlReg, 1, Words1) { set_polygon_reg(((const Words1 *)a.data)->w[0]); }
GX2_COMMAND(GX2SetCullOnlyControl, 3, 0) {
    g_gx2->registers.front_face_cw = a.i[0];
    g_gx2->registers.cull_front = a.i[1];
    g_gx2->registers.cull_back = a.i[2];
    draw_state_changed(g_gx2->registers);
}
GX2_STRUCT_COMMAND(GX2SetPolygonOffsetReg, 1, Words5) {
    for (int n = 0; n < 5; n++) g_gx2->registers.polygon_offset[n] = word_float(((const Words5 *)a.data)->w[n]);
    draw_state_changed(g_gx2->registers);
}

GX2_COMMAND(GX2SetFetchShader, 1, 0) {
    g_gx2->registers.fetch_shader = a.i[0];
    fetch_changed(g_gx2->registers);
}
GX2_COMMAND(GX2SetVertexShader, 1, 0) {
    g_gx2->registers.vertex_shader = a.i[0];
    program_changed(g_gx2->registers);
}
GX2_COMMAND(GX2SetPixelShader, 1, 0) {
    g_gx2->registers.pixel_shader = a.i[0];
    program_changed(g_gx2->registers);
}
GX2_COMMAND(GX2SetGeometryShader, 1, 0) {
    g_gx2->registers.geometry_shader = a.i[0];
    program_changed(g_gx2->registers);
}
GX2_COMMAND(GX2SetGeometryShaderInputRingBuffer, 2, 0) {}
GX2_COMMAND(GX2SetGeometryShaderOutputRingBuffer, 2, 0) {}
GX2_COMMAND(GX2SetAttribBuffer, 4, 0) {
    g_gx2->registers.attrib_buffers[a.i[0] & 15] = {a.i[3], a.i[1], a.i[2]};
    g_gx2->registers.vbs_gen = next_generation();
}
GX2_COMMAND(GX2SetVertexUniformBlock, 3, 0) { g_gx2->registers.vertex_blocks[a.i[0] & 15] = {a.i[2], a.i[1], 0}; }
GX2_COMMAND(GX2SetPixelUniformBlock, 3, 0) { g_gx2->registers.pixel_blocks[a.i[0] & 15] = {a.i[2], a.i[1], 0}; }
GX2_COMMAND(GX2SetGeometryUniformBlock, 3, 0) {}
// The renderer numbers the stages VS, PS.
static void set_texture(unsigned stage, const Args &a) {
    State &s = g_gx2->registers;
    const uint32_t slot = a.i[1] & 15;
    auto &textures = stage ? s.pixel_textures : s.vertex_textures;
    auto &set = stage ? s.pixel_texture_set : s.vertex_texture_set;
    if (update_binding(textures[slot], set[slot], a))
        s.texture_slot_gen[stage][slot] = s.textures_gen[stage] = next_generation();
}
GX2_STRUCT_COMMAND(GX2SetPixelTexture, 2, Texture) { set_texture(1, a); }
GX2_STRUCT_COMMAND(GX2SetVertexTexture, 2, Texture) { set_texture(0, a); }
GX2_COMMAND(GX2SetGeometryTexture, 2, 0) {}
struct SamplerWords {
    be32 words[3];
};
static void set_sampler(unsigned stage, const Args &a) {
    State &s = g_gx2->registers;
    const uint32_t slot = a.i[1] & 15;
    const SamplerWords *sampler = (const SamplerWords *)a.data;
    auto &words = (stage ? s.pixel_samplers : s.vertex_samplers)[slot];
    bool changed = false;
    for (int n = 0; n < 3; n++) {
        const uint32_t word = a.i[0] ? (uint32_t)sampler->words[n] : 0;
        changed |= std::exchange(words[n], word) != word;
    }
    if (changed) s.sampler_slot_gen[stage][slot] = s.samplers_gen[stage] = next_generation();
}
GX2_STRUCT_COMMAND(GX2SetPixelSampler, 2, SamplerWords) { set_sampler(1, a); }
GX2_STRUCT_COMMAND(GX2SetVertexSampler, 2, SamplerWords) { set_sampler(0, a); }
GX2_COMMAND(GX2SetGeometrySampler, 2, 0) {}
GX2_COMMAND(GX2SetPixelSamplerBorderColor, 1, 4) {}
GX2_COMMAND(GX2SetVertexSamplerBorderColor, 1, 4) {}
GX2_COMMAND(GX2SetGeometrySamplerBorderColor, 1, 4) {}

// The uniform register commands carry their values inline: (offset, word count), then the words.
static bool uniforms_fit(uint32_t offset, uint32_t count) {
    return (uint64_t)offset + count <= 256 * 4;
}
static void set_uniforms(unsigned stage, const Args &a) {
    if (!uniforms_fit(a.i[0], a.i[1])) return;
    State &s = g_gx2->registers;
    memcpy((stage ? s.pixel_uniforms : s.vertex_uniforms) + a.i[0], a.data, 4 * a.i[1]);
    s.uniforms_gen[stage] = next_generation();
}
static void run_vertex_uniforms(const Args &a) { set_uniforms(0, a); }
static void run_pixel_uniforms(const Args &a) { set_uniforms(1, a); }
static const uint32_t id_vertex_uniforms = add_command("GX2SetVertexUniformReg", 2, 0, run_vertex_uniforms);
static const uint32_t id_pixel_uniforms = add_command("GX2SetPixelUniformReg", 2, 0, run_pixel_uniforms);
HLE(GX2SetVertexUniformReg) {
    if (uniforms_fit(ARG(0), ARG(1))) submit_command<run_vertex_uniforms, 2, 0>(c, id_vertex_uniforms, MEM(ARG(2)), ARG(1));
}
HLE(GX2SetPixelUniformReg) {
    if (uniforms_fit(ARG(0), ARG(1))) submit_command<run_pixel_uniforms, 2, 0>(c, id_pixel_uniforms, MEM(ARG(2)), ARG(1));
}

HLE(GX2BeginDisplayListEx) {
    if (g_log_lists) log_line("begin list %08X size %X", ARG(0), ARG(1));
    recording() = DisplayListRecording{ARG(0), ARG(1), 0};
}
HLE(GX2EndDisplayList) {
    uint32_t used = recording().used;
    if (g_log_lists) log_line("end list %08X used %X", recording().start, used);
    uint32_t padded = std::min((used + 31) & ~31u, recording().size);
    memset(MEM(recording().start + used), 0, padded - used);
    recording() = DisplayListRecording{};
    RETURN(padded);
}
HLE(GX2GetDisplayListWriteStatus) { RETURN(recording().start != 0); }
HLE(GX2GetCurrentDisplayList) {
    if (!recording().start) RETURN(0);
    if (ARG(0)) st32(ARG(0), recording().start);
    if (ARG(1)) st32(ARG(1), recording().size);
    RETURN(1);
}

HLE(GX2SwapScanBuffers) {
    // Use guest vblank timing even when SDL presents immediately or runs without a window.
    Gx2 &gx2 = *g_gx2;
    uint32_t mutex = gx2.swap_mutex;
    if (mutex) call_on_mutex(c, "OSLockMutex", mutex);
    while (!mutex && gx2.flip_count != gx2.swap_count) sched_wait();
    gx2.swap_count++;
    const uint64_t previous_vblank = vblank_at_or_before(gx2.last_flip);
    const uint64_t period = vblank_period();
    while (gx2.last_flip && gx2.swap_interval &&
           hle_wait_until(c, previous_vblank + period * gx2.swap_interval)) {}
    end_batch();
    backend().swap();
    gx2.last_flip = os_ticks();
    gx2.flip_count++;
    sched_notify();
    if (mutex) call_on_mutex(c, "OSUnlockMutex", mutex);
    sched_leave();
    current_process().notify_vblank();
    sched_enter();
}
// A CPU cache invalidation can make a drawn image visible without another GPU consumer.
// Cache operations before graphics startup must not create a renderer.
HLE(DCInvalidateRange) {
    if (g_backend && ARG(1)) g_backend->store_color_range(ARG(0),ARG(1));
}

HLE(GX2Invalidate) {
    // Flushing only the color and depth buffers leaves what a draw reads alone.
    constexpr uint32_t kTargets = 0x30;
    if (ARG(0) & ~kTargets) end_batch();
    backend().invalidate(ARG(0), ARG(1), ARG(2));
}
HLE(GX2Flush) { end_batch(); }
HLE(GX2SetSwapInterval) {
    g_gx2->swap_interval = ARG(0);
    sched_notify();
}
namespace {

// GX2GetLastFrame and _GX2GetLastFrameB (gx2.rpl 0x020038D0, 0x020039A8): the saved frame of the
// set as a texture of the process's own, linear sRGB RGBA8 where GX2 describes the frame in the
// bucket. False when nothing is saved.
bool describe_last_frame(uint32_t target, uint32_t texture_addr, display::SavedSet set) {
    display::Output output;
    if (!scan_target_output(target, output) || !texture_addr) return false;
    display::Image frame = display::saved_frame(output, set);
    std::vector<uint8_t> pixels = backend().read_image(frame);
    if (pixels.empty()) return false;
    // Built in host memory: write_level must not see another core's changes to it.
    Texture texture{};
    Surface &surface = texture.surface;
    surface.dim = 1;
    surface.width = frame.width;
    surface.height = frame.height;
    surface.depth = 1;
    surface.mip_levels = 1;
    surface.format = 0x41A;
    surface.use = 1;
    surface.tile_mode = 1;
    calc_surface(surface);
    Gx2 &gx2 = *g_gx2;
    uint32_t &image = gx2.last_frame_images[set][output], &size = gx2.last_frame_sizes[set][output];
    if (size < surface.image_size) {
        image = system_arena().alloc(surface.image_size, surface.alignment);
        size = image ? (uint32_t)surface.image_size : 0;
    }
    if (image) {
        surface.image = image;
        write_level(surface, 0, 0, pixels);
        texture.view_num_mips = 1;
        texture.view_num_slices = 1;
        texture.component_map = 0x00010203;
    }
    std::memcpy(host(texture_addr), &texture, sizeof texture);
    return image != 0;
}

} // namespace

HLE(GX2GetLastFrame) { RETURN(describe_last_frame(ARG(0), ARG(1), display::kSavedA)); }
HLE(_GX2GetLastFrameB) { RETURN(describe_last_frame(ARG(0), ARG(1), display::kSavedB)); }
HLE(GX2SetTVEnable) { g_gx2->output_enabled[display::kTv] = ARG(0) != 0; }
HLE(GX2SetDRCEnable) { g_gx2->output_enabled[display::kDrc] = ARG(0) != 0; }
HLE(GX2SetTVBuffer) {}
HLE(GX2SetDRCBuffer) {}
template <size_t N>
void log_gx2_stub_once(std::atomic<bool> &logged, const char (&name)[N]) {
    if (!logged.exchange(true, std::memory_order_relaxed))
        log_line("unimplemented gx2::%s (no-op in HLE)", name);
    if (fail_on_unimplemented())
        fatal("unimplemented gx2::%s (RECOMP_FAIL_ON_UNIMPLEMENTED=1)", name);
}

HLE(GX2SetTVScale) {
    static std::atomic<bool> logged;
    log_gx2_stub_once(logged, "GX2SetTVScale");
}
HLE(GX2SetDRCScale) {
    static std::atomic<bool> logged;
    log_gx2_stub_once(logged, "GX2SetDRCScale");
}
HLE(GX2SetTVGamma) {
    static std::atomic<bool> logged;
    log_gx2_stub_once(logged, "GX2SetTVGamma");
}
HLE(GX2SetDRCGamma) {
    static std::atomic<bool> logged;
    log_gx2_stub_once(logged, "GX2SetDRCGamma");
}
HLE(GX2InitColorBufferRegs) {}
HLE(GX2InitDepthBufferRegs) {}
HLE(GX2InitDepthBufferHiZEnable) {}
HLE(GX2InitTextureRegs) {}
HLE(GX2SetSurfaceSwizzle) {
    Surface &surface = *host<Surface>(ARG(0));
    surface.swizzle = (surface.swizzle & ~0xFF00u) | (ARG(1) << 8);
}

// A context state carries a display list that restores it. Ours is one command inside the
// guest structure, at the offset the real list occupies.
HLE(GX2GetContextStateDisplayList) {
    constexpr uint32_t list_offset = 0x9E00, list_size = 32;
    uint32_t list = ARG(0) + list_offset;
    memset(MEM(list), 0, list_size);
    st32(list, id_GX2SetContextState << 16 | 2);
    st32(list + 4, ARG(0));
    if (ARG(1)) st32(ARG(1), list);
    if (ARG(2)) st32(ARG(2), list_size);
}

// Samplers hold the GPU's three sampler registers, as GX2 builds them: programs also load
// prebuilt ones from model files. Word 0: clamp X, Y, Z (3 bits each), magnification and
// minification filters (3 bits each), Z filter, mip filter (2 bits each), anisotropy ratio
// (3 bits), border type (2 bits) and, at bit 26, the depth compare function. Word 1: minimum and
// maximum LOD (10 bits each, in 64ths) and the LOD bias (signed 12 bits, in 64ths).
constexpr uint32_t kSamplerMaxLod = 0x3FF << 10, kSamplerType = 1u << 31;
static void set_sampler_bits(uint32_t sampler, uint32_t word, uint32_t shift, uint32_t width, uint32_t value) {
    uint32_t mask = ((1u << width) - 1) << shift;
    st32(sampler + 4 * word, (ld32(sampler + 4 * word) & ~mask) | ((value << shift) & mask));
}
HLE(GX2InitSampler) {
    uint32_t clamp = ARG(1) & 7, filter = ARG(2) & 7;
    st32(ARG(0), clamp | clamp << 3 | clamp << 6 | filter << 9 | filter << 12);
    st32(ARG(0) + 4, kSamplerMaxLod);
    st32(ARG(0) + 8, kSamplerType);
}
HLE(GX2InitSamplerClamping) {
    set_sampler_bits(ARG(0), 0, 0, 3, ARG(1));
    set_sampler_bits(ARG(0), 0, 3, 3, ARG(2));
    set_sampler_bits(ARG(0), 0, 6, 3, ARG(3));
}
HLE(GX2InitSamplerBorderType) { set_sampler_bits(ARG(0), 0, 22, 2, ARG(1)); }
// (sampler, magnification, minification, anisotropy ratio)
HLE(GX2InitSamplerXYFilter) {
    set_sampler_bits(ARG(0), 0, 9, 3, ARG(1));
    set_sampler_bits(ARG(0), 0, 12, 3, ARG(2));
    set_sampler_bits(ARG(0), 0, 19, 3, ARG(3));
}
HLE(GX2InitSamplerZMFilter) {
    set_sampler_bits(ARG(0), 0, 15, 2, ARG(1));
    set_sampler_bits(ARG(0), 0, 17, 2, ARG(2));
}
HLE(GX2InitSamplerDepthCompare) { set_sampler_bits(ARG(0), 0, 26, 3, ARG(1)); }
// (sampler, min LOD, max LOD, LOD bias): the floats arrive in f1 to f3.
HLE(GX2InitSamplerLOD) {
    auto fixed = [](double value, double low, double high) { return (int32_t)std::lround(std::clamp(value, low, high) * 64); };
    uint32_t min_lod = fixed(c->f[1], 0, 15.984375), max_lod = fixed(c->f[2], 0, 15.984375);
    uint32_t bias = (uint32_t)fixed(c->f[3], -32, 31.984375) & 0xFFF;
    st32(ARG(0) + 4, min_lod | max_lod << 10 | bias << 20);
}

// Register counts come from the first register word of each shader structure.
HLE(GX2GetVertexShaderGPRs) { RETURN(ld32(ARG(0)) & 0xFF); }
HLE(GX2GetVertexShaderStackEntries) { RETURN((ld32(ARG(0)) >> 8) & 0xFF); }
HLE(GX2GetPixelShaderGPRs) { RETURN(ld32(ARG(0)) & 0xFF); }
HLE(GX2GetPixelShaderStackEntries) { RETURN((ld32(ARG(0)) >> 8) & 0xFF); }
HLE(GX2GetGeometryShaderGPRs) { RETURN(ld32(ARG(0)) & 0xFF); }
HLE(GX2GetGeometryShaderStackEntries) { RETURN((ld32(ARG(0)) >> 8) & 0xFF); }

// The thread that initializes GX2 draws the process's frames; the window belongs to the main thread.
HLE(GX2Init) {
    backend().prepare_startup();
    Gx2 &gx2 = *g_gx2;
    gx2.initialized = true;
    if (kernel::runs_coreinit() && !gx2.swap_mutex) {
        gx2.swap_mutex = system_arena().alloc(kMutexSize, 4);
        call_on_mutex(c, "OSInitMutex", gx2.swap_mutex);
    }
}
