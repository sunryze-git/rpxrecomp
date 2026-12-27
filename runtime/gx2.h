// GX2 state shared between the command layer and the renderer.
#pragma once
#include <optional>
#include <span>
#include "display.h"
#include "gx2_shader.h"
#include "latte_render.h"
#include "runtime.h"
#include <cstring>
#include <filesystem>
#include <functional>
#include <vector>

namespace gx2 {

struct DisplayListTracker;

struct Surface {
    be32 dim, width, height, depth, mip_levels, format, aa, use;
    be32 image_size, image, mipmap_size, mipmaps;
    be32 tile_mode, swizzle, alignment, pitch;
    be32 mip_offsets[13];
};
static_assert(sizeof(Surface) == 0x74);

struct Texture {
    Surface surface;
    be32 view_first_mip, view_num_mips, view_first_slice, view_num_slices, component_map;
    be32 regs[5];
};
static_assert(sizeof(Texture) == 0x9C);

struct ColorBuffer {
    Surface surface;
    be32 view_mip, view_first_slice, view_num_slices, aa_buffer, aa_size;
    be32 regs[5];
};

struct DepthBuffer {
    Surface surface;
    be32 view_mip, view_first_slice, view_num_slices, hiz, hiz_size;
    be32 depth_clear, stencil_clear;
    be32 regs[7];
};
static_assert(sizeof(ColorBuffer) == 0x9C && sizeof(DepthBuffer) == 0xAC);

// The largest surface the GPU addresses. A guest descriptor past these is refused.
constexpr uint32_t kMaxSurfaceSize = 8192, kMaxSurfaceDepth = 2048, kMaxSurfacePitch = 16384, kMaxMipLevels = 14;
inline bool in_limits(const Surface &s) {
    return s.width <= kMaxSurfaceSize && s.height <= kMaxSurfaceSize && s.depth <= kMaxSurfaceDepth &&
           s.pitch <= kMaxSurfacePitch && s.mip_levels <= kMaxMipLevels;
}
inline bool in_limits(const ColorBuffer &b) { return in_limits(b.surface) && b.view_mip < kMaxMipLevels; }
inline bool in_limits(const DepthBuffer &b) { return in_limits(b.surface); }
inline bool in_limits(const Texture &t) { return in_limits(t.surface); }
// Copies a guest descriptor, so that another core cannot change it after this check.
template <typename T> bool load_surface(uint32_t address, T &out) {
    std::memcpy(&out, host(address), sizeof out);
    return in_limits(out);
}

struct Blend {
    uint32_t color_src = 1, color_dst = 0, color_op = 0;
    uint32_t alpha_src = 1, alpha_dst = 0, alpha_op = 0;
    bool separate_alpha = false;
};

struct Binding {
    uint32_t addr = 0, size = 0, stride = 0;
};

struct StreamOut {
    Binding buffers[4]{}; // remaining byte range, stride in dwords
    uint32_t written[4]{}; // dwords appended by this draw
    uint32_t primitives_needed = 0, primitives_written = 0;
    bool rasterize = true;
    std::vector<uint32_t> *emit_flags = nullptr;
};

struct Geometry {
    uint32_t es = 0, es_size = 0, gs = 0, gs_size = 0;
    Binding input, output; // item strides in dwords
    uint32_t vertex_stride = 0, primitive = 0;
    Binding blocks[32]{};
    Texture textures[16]{};
    bool texture_set[16]{};
    uint32_t samplers[16][3]{};
    const uint32_t *borders = nullptr;
};

// Register-driven draws supply shader program addresses directly and use the
// same shader translator and pipeline cache as the GX2 command path.
struct ShaderRegisters {
    uint32_t fs_size = 0, vs_size = 0, ps_size = 0;
    bool rectangle = false, window_xy = false, zero_to_one = false;
    // PA_CL_VTE_CNTL without all four XY enables: window = scale * xy + offset, per axis, with
    // window[0..1] the X/Y scales and window[2..3] the X/Y offsets (1 and 0 for a disabled bit).
    bool window_map = false;
    float window[4]{};
    // Bit 0: the near Z plane is not clipped, bit 1: the far plane (CLIP_DISABLE sets both).
    uint8_t depth_unclipped = 0;
    // Enabled PA_CL_UCP planes, packed in plane order, in guest clip space.
    uint8_t clip_planes = 0;
    ClipExports clip_exports{};
    float ucp[6][4]{};
    bool provoking_last = false;
    bool points = false;
    uint32_t point_size = 0;
    float native_point_size = 0;
    bool vertex_point_size = false;
    uint32_t point_limits = 0;
    uint32_t sample_log2 = 0;
    uint32_t sample_mask = ~0u;
    uint32_t base_vertex = 0, start_instance = 0, step_rates[2]{};
    std::array<uint16_t,16> attrib_formats{};
    StreamOut *stream_out = nullptr;
    const Geometry *geometry = nullptr;
    RingStage ring_stage = RingStage::None;
    uint32_t primitive_vertices = 0;
    uint32_t primitive_base = 0;
    Binding ring_tail{}; // Wrapped portion of the ES input for GS resource 159.
    uint32_t vs[52]{}, ps[41]{};
    const uint32_t *vs_constants = nullptr, *ps_constants = nullptr;
    const uint32_t *vs_loops = nullptr, *ps_loops = nullptr;
    uint32_t vs_bools = 0, ps_bools = 0;
    const uint32_t *vs_borders = nullptr, *ps_borders = nullptr;
    uint64_t regs_gen = 0, vs_alu_gen = 0, ps_alu_gen = 0;
    // Hashes of the registers the program cache keys on (VS words 4..11, 16 and 17..; PS words 2..4 and 5..).
    // Zero leaves a draw to regs_gen.
    uint64_t vs_regs_hash = 0, ps_regs_hash = 0;
    // Per stage (VS, PS), bit i is set when sampler i clamps to a border (or half border) in X or Y, or
    // flips the minor axis. Valid once every sampler has been written.
    uint16_t sampler_border_mask[2]{}, sampler_minor_mask[2]{};
    bool sampler_masks_valid = false;
};

struct State {
    // Zero leaves standalone and HLE draws uncached. Texture stages are VS, PS.
    uint64_t targets_gen{}, program_gen{}, draw_state_gen{}, textures_gen[2]{}, samplers_gen[2]{}, vbs_gen{};
    // The value of textures_gen or samplers_gen that last set each slot, so a draw can tell which bindings of a changed
    // stage are new. These only grow.
    // A border color change counts for every sampler of its stage. Zero leaves the binding uncached.
    uint64_t texture_slot_gen[2][16]{}, sampler_slot_gen[2][16]{};
    // For vertex_uniforms and pixel_uniforms. Zero compares the values. Command processor draws have vs_alu_gen and
    // ps_alu_gen instead.
    uint64_t uniforms_gen[2]{};
    const ShaderRegisters *shader_regs = nullptr;
    // Buffers, textures and samplers are copied when they are set: programs pass temporaries.
    ColorBuffer color_buffers[8] = {};
    DepthBuffer depth_buffer = {};
    bool color_set[8] = {}, depth_set = false;
    // x, y, width, height, near, far. NDC (-1, 1) lands on (x, y) and (1, -1) on (x + width, y + height):
    // a negative width mirrors X, and a negative height flips Y to the guest's positive Y scale.
    float viewport[6] = {0, 0, 1280, 720, 0, 1};
    uint32_t scissor[4] = {0, 0, 8192, 8192};

    Blend blend[8];
    float blend_constant[4] = {};
    uint32_t blend_enable_mask = 0, logic_op = 0xCC;
    bool color_write = true;
    uint32_t channel_masks[8] = {15, 15, 15, 15, 15, 15, 15, 15};

    bool depth_test = false, depth_write = false, stencil_test = false, back_stencil = false;
    uint32_t depth_func = 1;
    // func, z pass, z fail, fail
    uint32_t stencil_front[4] = {7, 0, 0, 0}, stencil_back[4] = {7, 0, 0, 0};
    // compare mask, write mask, reference
    uint32_t stencil_front_mask[3] = {0xFF, 0xFF, 0}, stencil_back_mask[3] = {0xFF, 0xFF, 0};

    bool front_face_cw = false, cull_front = false, cull_back = false;
    bool polygon_offset_front = false, polygon_offset_back = false;
    float polygon_offset[5] = {};
    // PA_SU_POLY_OFFSET_DB_FMT_CNTL: negated depth bits, and whether the buffer is float.
    int polygon_offset_exponent = 0;
    bool polygon_offset_float = false;
    bool alpha_test = false;
    uint32_t alpha_func = 7;
    float alpha_ref = 0;
    // DB_ALPHA_TO_MASK.
    uint32_t alpha_to_mask = 0;
    float line_width = 1;
    bool primitive_restart_enable = true;
    uint32_t primitive_restart = 0xFFFFFFFF;

    uint32_t fetch_shader = 0, vertex_shader = 0, pixel_shader = 0, geometry_shader = 0;
    Binding attrib_buffers[16];
    // Uniform registers hold raw big-endian words, four per register.
    uint32_t vertex_uniforms[256 * 4] = {}, pixel_uniforms[256 * 4] = {};
    // The first 16 bindings are ALU constant caches. The next 16 are the
    // independent buffer resource descriptors used by register-driven VTX_FETCH.
    Binding vertex_blocks[32], pixel_blocks[32];
    Texture pixel_textures[16] = {};
    bool pixel_texture_set[16] = {};
    // Sampler words: clamp modes, filters, unused.
    uint32_t pixel_samplers[16][3] = {};
    Texture vertex_textures[16] = {};
    bool vertex_texture_set[16] = {};
    uint32_t vertex_samplers[16][3] = {};
};

// The GX2Invalidate mode bit for texture memory.
constexpr uint32_t kInvalidateTexture = 2;
constexpr uint32_t kInvalidateCpu = 0x40;

// Marks a fetch shader whose buffer holds attribute stream descriptions written by
// GX2InitFetchShaderEx here. Without it the buffer holds GPU fetch bytecode the program built.
constexpr uint32_t kOwnFetchShader = 0x52454350;

// Layout of one mip level in guest memory, as the console's GPU address rules define it.
struct LevelInfo {
    uint32_t tile_mode, bpp, element_bpp;
    // Pitch and height are in elements: pixels, RGB components or 4x4 blocks for block-compressed formats.
    uint32_t pitch, height, depth, size;
    uint32_t base_align, pitch_align, height_align;
};
bool is_block_compressed(uint32_t format);
uint32_t format_bits(uint32_t format);
LevelInfo surface_level_info(const Surface &surface, uint32_t level);
// The slices whose bytes, at pitch * height elements each, hold one slice's elements. A thin slice has its own.
// Slices of a thick tile share theirs.
struct SliceGroup {
    uint32_t first, count;
};
SliceGroup slice_group(uint32_t tile_mode, uint32_t bpp, uint32_t slice);
// Fills in the tile mode, sizes, alignment, pitch and mip offsets of a surface.
void calc_surface(Surface &surface);
// Reads one slice of one mip level out of its tiled layout into rows of elements.
// Width and height are returned in elements.
std::vector<uint8_t> read_level(const Surface &surface, uint32_t level, uint32_t slice, uint32_t &width, uint32_t &height);
struct LevelRows {
    uint32_t first = 0, end = UINT32_MAX;
};
// Rows of a slice touched by a byte range relative to the start of the level.
LevelRows level_rows(const Surface &surface, uint32_t level, uint32_t slice, uint32_t offset, uint32_t size);
std::vector<uint8_t> read_level(const Surface &surface, uint32_t level, uint32_t slice, uint32_t &width, uint32_t &height,
                                bool depth_order, LevelRows rows = {});
void read_level_into(std::vector<uint8_t> &out, const Surface &surface, uint32_t level, uint32_t slice,
                     uint32_t &width, uint32_t &height, bool depth_order = false, LevelRows rows = {});
// The reverse: stores rows of elements into the surface's tiled layout.
void write_level(const Surface &surface, uint32_t level, uint32_t slice, const std::vector<uint8_t> &data);
void write_level(const Surface &surface, uint32_t level, uint32_t slice, const std::vector<uint8_t> &data, bool depth_order);

// The output of one of GX2's scan targets (1 TV, 4 DRC), as GX2CopyColorBufferToScanBuffer,
// GX2ProtectLastFrame and GX2GetLastFrame number them. False for any other target.
inline bool scan_target_output(uint32_t target, display::Output &output) {
    if (target != 1 && target != 4) return false;
    output = target == 1 ? display::kTv : display::kDrc;
    return true;
}

struct OcclusionSample {
    uint64_t work = 0;
    uint64_t samples = 0;
    std::shared_ptr<void> state;
    uint64_t (*resolve)(const std::shared_ptr<void> &) = nullptr;
};

// Implemented by the renderer.
struct Backend {
    virtual ~Backend() = default;
    virtual void prepare_shutdown() {}
    virtual void prepare_startup() {}
    virtual std::weak_ptr<DisplayListTracker> display_list_tracker() { return {}; }
    // Runs commands without letting another thread's renderer calls in between. They must not wait for the guest.
    virtual void run_batch(const std::function<void()> &commands) { commands(); }
    virtual void draw(const State &state, uint32_t mode, uint32_t count, uint32_t index_type, uint32_t indices,
                      uint32_t offset, uint32_t instances, std::span<const uint8_t> immediate = {}) = 0;
    virtual void clear_color(uint32_t buffer, const float rgba[4]) = 0;
    virtual void clear_depth(uint32_t buffer, float depth, uint32_t stencil, uint32_t mode) = 0;
    virtual void copy_to_scan(uint32_t buffer, uint32_t target) = 0;
    virtual void copy_surface(uint32_t src, uint32_t src_level, uint32_t src_slice, uint32_t dst,
                              uint32_t dst_level, uint32_t dst_slice) = 0;
    virtual void invalidate(uint32_t mode, uint32_t addr, uint32_t size) = 0;
    virtual void invalidate_texture_cache() { invalidate(kInvalidateTexture,0,UINT32_MAX); }
    // A bounded flush of guest memory for caches that are not textures or render targets.
    virtual void invalidate_host_range(uint32_t, uint32_t) {}
    virtual void begin_batch(bool = false) {}
    virtual void end_batch() {}
    virtual void bump_batch() {}
    // The command processor's current submission draws for the first time.
    virtual void submission_draw() {}
    virtual void swap() = 0;
    virtual void scan_surface(const Surface &, display::Output, uint32_t, uint32_t, bool = false) {}
    virtual bool resolve_color(const Surface &, const Surface &, uint32_t, uint32_t) { return false; }
    virtual bool copy_depth(const Surface &, uint32_t, const Surface &, uint32_t, uint32_t,
                            const std::array<uint32_t, 4> &) { return false; }
    virtual void store_color_range(uint32_t, uint32_t) {}
    virtual void store_surface(const Surface &) {}
    virtual void store_surfaces(uint32_t, uint32_t) {}
    // Stores every render target in guest memory and keeps the images. Returns how many it could not store.
    virtual unsigned store_targets(std::vector<latte::SavedTarget> &) { return 0; }
    // Replaces every render target. Returns how many of these it could not load.
    virtual unsigned load_targets(std::span<const latte::SavedTarget>) { return 0; }
    virtual uint64_t submit_work(bool) { return 0; }
    virtual uint64_t completed_work() { return 0; }
    virtual uint64_t submitted_work() { return 0; }
    virtual std::unique_ptr<latte::WorkWait> make_work_wait() { return {}; }
    virtual void request_stream_publish() {}
    virtual bool has_pending_stream_publishes() { return false; }
    virtual void publish_completed_stream_outputs(uint64_t) {}
    virtual void reset_occlusion() {}
    virtual std::optional<uint64_t> sample_occlusion(bool) { return {}; }
    virtual std::optional<OcclusionSample> queue_occlusion(bool) { return {}; }
    virtual void set_work_publisher(void (*)()) {}
    virtual void clear_depth_words(const Surface &, uint32_t, uint32_t layer = 0) {}
    virtual bool clear_depth_surface(const Surface &, uint32_t, float, uint32_t, uint32_t) { return false; }
    virtual void discard_surfaces(uint32_t, uint32_t) {}
    virtual std::vector<Surface> acquire_surfaces(uint32_t address, uint32_t size) {
        discard_surfaces(address,size);
        return {};
    }
    virtual void release_process(Process &) {}
    // A display texture's pixels as rows of RGBA8, or none when the renderer draws nothing.
    virtual std::vector<uint8_t> read_image(const display::Image &image) = 0;
};
inline void shutdown_renderer(std::unique_ptr<Backend> &owner) {
    if (owner) owner->prepare_shutdown();
    owner.reset();
}
// The host creates one Vulkan renderer.
Backend &renderer();
bool finish_renderer();
// Starts loading a title's shader archive on a device that opens before the title's renderer.
std::function<void(vk::Device &)> prefetch_shaders(uint64_t title);
// Compiles the shaders in a title's files before it runs, with progress on stdout. A signal stops it, and
// running it again continues. Returns the exit code.
int prepare_shaders(uint64_t title, const std::vector<std::filesystem::path> &directories, unsigned workers);
void release_process(Process &process);
Backend *create_gpu_backend();

} // namespace gx2
