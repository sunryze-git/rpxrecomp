// Five fixed GX2 workloads, timed over 60 frames each. Every case prints
//   GX2BENCH <case> frames=60 draws_per_frame=<n> wall_ms=<ms per frame> us_per_draw=<us> crc=<main target>
// tests/bench/vk_native_bench.cpp draws the same frames with plain Vulkan.
//
// The program first shows a few frames of every case, one for each flip, and only then times them.
// Flip 5*case + 3 shows the main target of the last such frame, and the next one all offscreen
// targets. RECOMP_GX2_SHOT can capture them, for the host renderer keeps render targets on the GPU:
// the CRC of guest memory is only known on a console ("none" otherwise).
#include <coreinit/cache.h>
#include <coreinit/memdefaultheap.h>
#include <coreinit/time.h>
#include <gx2/clear.h>
#include <gx2/context.h>
#include <gx2/display.h>
#include <gx2/displaylist.h>
#include <gx2/draw.h>
#include <gx2/event.h>
#include <gx2/mem.h>
#include <gx2/registers.h>
#include <gx2/sampler.h>
#include <gx2/shaders.h>
#include <gx2/state.h>
#include <gx2/surface.h>
#include <gx2/swap.h>
#include <gx2/texture.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <whb/gfx.h>
#include <whb/log.h>
#include <whb/log_cafe.h>
#include <whb/proc.h>

enum {
    kShown = 4,
    kWarmup = 10,
    kFrames = 60,
    kWidth = 1280,
    kHeight = 720,
    kTargets = 20,
    kTargetSize = 256,
    kTextures = 16,
    kTextureSize = 32,
    kUnits = 8,
    kColumns = 40,
    kRows = 24,
    kDraws = 1000,
    kLists = 20,
    kListDraws = kDraws / kLists,
    kListBytes = 0x4000,
};

typedef struct {
    float pos[4], uv[2];
} Vertex;

static GX2ContextState *ctx;
static GX2FetchShader fetch;
static GX2VertexShader vs;
static GX2PixelShader ps;
static Vertex *verts;
static uint16_t *indices;
static GX2ColorBuffer main_target, targets[kTargets];
static GX2Texture target_textures[kTargets], textures[kTextures];
static GX2Sampler samplers[kUnits];
static void *lists[kLists];
static uint32_t list_bytes[kLists];
static float offsets[kColumns * kRows][2], tints[256];

// R700 code, in host order. CALL_FS; POS0 = R1.xy + C0.xy; PARAM0 = R2 (uv); PARAM1 = (C0.zw, 1, 1).
static const uint32_t vs_words[] = {
    0x00000000, 0x89800000, 0x00000006, 0xa0140000, 0xc000a03c, 0x94000688, 0xc0014000, 0x93800688,
    0xc001c001, 0x94200688, 0x00000000, 0x00000000, 0x00200001, 0x00200010, 0x80a00401, 0x20200010,
    0x001f0900, 0x00600c90, 0x001f0d00, 0x20600c90, 0x001f00f9, 0x40600c90, 0x801f00f9, 0x60600c90,
};
// Averages samples of textures 0 to 7 at PARAM0 and multiplies by PARAM1.
static const uint32_t ps_words[] = {
    0x00000004, 0x80801c00, 0x00000014, 0xa0900000, 0x00000000, 0x94200688, 0x00000000, 0x00000000, 0x00000010,
    0xf00d1002, 0x90800000, 0x00000000, 0x00000110, 0xf00d1003, 0x90808000, 0x00000000, 0x00000210, 0xf00d1004,
    0x90810000, 0x00000000, 0x00000310, 0xf00d1005, 0x90818000, 0x00000000, 0x00000410, 0xf00d1006, 0x90820000,
    0x00000000, 0x00000510, 0xf00d1007, 0x90828000, 0x00000000, 0x00000610, 0xf00d1008, 0x90830000, 0x00000000,
    0x00000710, 0xf00d1009, 0x90838000, 0x00000000, 0x00006002, 0x00400010, 0x00806402, 0x20400010, 0x01006802,
    0x40400010, 0x81806c02, 0x60400010, 0x0000a004, 0x00800010, 0x0080a404, 0x20800010, 0x0100a804, 0x40800010,
    0x8180ac04, 0x60800010, 0x0000e006, 0x00c00010, 0x0080e406, 0x20c00010, 0x0100e806, 0x40c00010, 0x8180ec06,
    0x60c00010, 0x00012008, 0x01000010, 0x00812408, 0x21000010, 0x01012808, 0x41000010, 0x81812c08, 0x61000010,
    0x00008002, 0x00400010, 0x00808402, 0x20400010, 0x01008802, 0x40400010, 0x81808c02, 0x60400010, 0x00010006,
    0x00c00010, 0x00810406, 0x20c00010, 0x01010806, 0x40c00010, 0x81810c06, 0x60c00010, 0x0000c002, 0x00400010,
    0x0080c402, 0x20400010, 0x0100c802, 0x40400010, 0x8180cc02, 0x60400010, 0x001fa002, 0x00400090, 0x001fa402,
    0x20400090, 0x001fa802, 0x40400090, 0x801fac02, 0x60400090, 0x3e000000, 0x00000000, 0x00002002, 0x00000090,
    0x00802402, 0x20000090, 0x01002802, 0x40000090, 0x81802c02, 0x60000090,
};

static void *gpu_alloc(uint32_t size, uint32_t align) {
    void *p = MEMAllocFromDefaultHeapEx(size, align);
    if (p) memset(p, 0, size);
    return p;
}

static void *upload_program(const uint32_t *words, uint32_t bytes, uint32_t *size) {
    *size = (bytes + 63) & ~63u;
    uint32_t *p = gpu_alloc(*size, GX2_SHADER_PROGRAM_ALIGNMENT);
    for (uint32_t i = 0; i < bytes / 4; i++) p[i] = __builtin_bswap32(words[i]);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, p, *size);
    return p;
}

static void make_shaders(void) {
    vs.regs.sq_pgm_resources_vs = 4 | (1 << 8);
    vs.regs.spi_vs_out_config = 1 << 1;
    vs.regs.num_spi_vs_out_id = 1;
    for (int i = 0; i < 10; i++) vs.regs.spi_vs_out_id[i] = 0xffffffff;
    vs.regs.spi_vs_out_id[0] = 0xffff8b8a;
    vs.regs.sq_vtx_semantic_clear = 0xfffffffc;
    vs.regs.num_sq_vtx_semantic = 2;
    for (int i = 0; i < 32; i++) vs.regs.sq_vtx_semantic[i] = i < 2 ? i : 0xff;
    vs.regs.vgt_vertex_reuse_block_cntl = 0xe;
    vs.regs.vgt_hos_reuse_depth = 0x10;
    vs.program = upload_program(vs_words, sizeof vs_words, &vs.size);
    vs.mode = GX2_SHADER_MODE_UNIFORM_REGISTER;

    ps.regs.sq_pgm_resources_ps = 10 | (1 << 8) | (1 << 21);
    ps.regs.sq_pgm_exports_ps = 2;
    ps.regs.spi_ps_in_control_0 = 2 | (1 << 28);
    ps.regs.num_spi_ps_input_cntl = 2;
    ps.regs.spi_ps_input_cntls[0] = 0x8a;
    ps.regs.spi_ps_input_cntls[1] = 0x8b;
    ps.regs.cb_shader_mask = 0xf;
    ps.regs.cb_shader_control = 1;
    ps.regs.db_shader_control = 0x10;
    ps.program = upload_program(ps_words, sizeof ps_words, &ps.size);
    ps.mode = GX2_SHADER_MODE_UNIFORM_REGISTER;

    const GX2AttribStream attribs[2] = {
        {0, 0, 0, GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32, GX2_ATTRIB_INDEX_PER_VERTEX, 0, 0x00010203,
         GX2_ENDIAN_SWAP_DEFAULT},
        {1, 0, 16, GX2_ATTRIB_FORMAT_FLOAT_32_32, GX2_ATTRIB_INDEX_PER_VERTEX, 0, 0x00010405, GX2_ENDIAN_SWAP_DEFAULT},
    };
    const uint32_t size =
        GX2CalcFetchShaderSizeEx(2, GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
    void *mem = gpu_alloc(size, GX2_SHADER_PROGRAM_ALIGNMENT);
    GX2InitFetchShaderEx(&fetch, mem, 2, attribs, GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, mem, size);
}

static void make_surface(GX2Surface *s, uint32_t width, uint32_t height, GX2SurfaceUse use, GX2TileMode tile) {
    s->dim = GX2_SURFACE_DIM_TEXTURE_2D;
    s->width = width;
    s->height = height;
    s->depth = 1;
    s->mipLevels = 1;
    s->format = GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8;
    s->use = use;
    s->tileMode = tile;
    GX2CalcSurfaceSizeAndAlignment(s);
    s->image = gpu_alloc(s->imageSize, s->alignment);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU | GX2_INVALIDATE_MODE_TEXTURE, s->image, s->imageSize);
}

static void make_target(GX2ColorBuffer *cb, uint32_t width, uint32_t height) {
    make_surface(&cb->surface, width, height, GX2_SURFACE_USE_TEXTURE | GX2_SURFACE_USE_COLOR_BUFFER,
                 GX2_TILE_MODE_DEFAULT);
    cb->viewNumSlices = 1;
    GX2InitColorBufferRegs(cb);
}

static void view_surface(GX2Texture *t, const GX2Surface *s) {
    t->surface = *s;
    t->viewNumMips = 1;
    t->viewNumSlices = 1;
    t->compMap = 0x00010203;
    GX2InitTextureRegs(t);
}

static void make_resources(void) {
    // One cell of a 40x24 grid over the target. Every draw moves it with C0.xy.
    verts = gpu_alloc(4 * sizeof(Vertex), GX2_VERTEX_BUFFER_ALIGNMENT);
    for (int i = 0; i < 4; i++) {
        const float x = i & 1, y = i >> 1;
        verts[i] = (Vertex){{-1 + x * 2 / kColumns, 1 - y * 2 / kRows, 0, 1}, {x, y}};
    }
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, verts, 4 * sizeof(Vertex));
    indices = gpu_alloc(6 * sizeof(uint16_t), GX2_INDEX_BUFFER_ALIGNMENT);
    static const uint16_t quad[6] = {0, 1, 2, 2, 1, 3};
    memcpy(indices, quad, sizeof quad);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, indices, sizeof quad);
    for (int i = 0; i < kColumns * kRows; i++) {
        offsets[i][0] = (float)(i % kColumns) * 2 / kColumns;
        offsets[i][1] = (float)(i / kColumns) * -2 / kRows;
    }
    for (int i = 0; i < 256; i++) tints[i] = (float)i / 255;

    for (int t = 0; t < kTextures; t++) {
        GX2Surface s = {0};
        make_surface(&s, kTextureSize, kTextureSize, GX2_SURFACE_USE_TEXTURE, GX2_TILE_MODE_LINEAR_ALIGNED);
        uint8_t *image = s.image;
        for (uint32_t y = 0; y < kTextureSize; y++)
            for (uint32_t x = 0; x < kTextureSize; x++) {
                const uint8_t light = ((x / 4 + y / 4) & 1) * 40;
                uint8_t *texel = image + (y * s.pitch + x) * 4;
                texel[0] = 40 + t * 11 + light;
                texel[1] = 215 - t * 9 - light;
                texel[2] = (t * 67 & 0x7f) + light + x;
                texel[3] = 255;
            }
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU | GX2_INVALIDATE_MODE_TEXTURE, s.image, s.imageSize);
        view_surface(&textures[t], &s);
    }
    make_target(&main_target, kWidth, kHeight);
    for (int i = 0; i < kTargets; i++) {
        make_target(&targets[i], kTargetSize, kTargetSize);
        view_surface(&target_textures[i], &targets[i].surface);
    }
    for (int i = 0; i < kUnits; i++)
        GX2InitSampler(&samplers[i], GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_POINT);
}

static void bind_target(GX2ColorBuffer *cb) {
    const uint32_t width = cb->surface.width, height = cb->surface.height;
    GX2SetColorBuffer(cb, GX2_RENDER_TARGET_0);
    GX2SetViewport(0, 0, width, height, 0, 1);
    GX2SetScissor(0, 0, width, height);
}

static void bind_textures(void) {
    for (int i = 0; i < kUnits; i++) GX2SetPixelTexture(&textures[i], i);
}

static void set_fixed_state(void) {
    GX2SetShaderMode(GX2_SHADER_MODE_UNIFORM_REGISTER);
    GX2SetDepthOnlyControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS);
    GX2SetColorControl(GX2_LOGIC_OP_COPY, 0, FALSE, TRUE);
    GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, FALSE, FALSE);
    GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0);
    GX2SetTargetChannelMasks(GX2_CHANNEL_MASK_RGBA, 0, 0, 0, 0, 0, 0, 0);
    GX2SetFetchShader(&fetch);
    GX2SetVertexShader(&vs);
    GX2SetPixelShader(&ps);
    GX2SetAttribBuffer(0, 4 * sizeof(Vertex), sizeof(Vertex), verts);
    for (int i = 0; i < kUnits; i++) GX2SetPixelSampler(&samplers[i], i);
    bind_textures();
    bind_target(&main_target);
}

static void draw_cell(uint32_t cell, float red, float green) {
    const float *offset = offsets[cell % (kColumns * kRows)];
    const float c0[4] = {offset[0], offset[1], red, green};
    GX2SetVertexUniformReg(0, 4, c0);
    GX2DrawIndexedEx(GX2_PRIMITIVE_MODE_TRIANGLES, 6, GX2_INDEX_TYPE_U16, indices, 0, 1);
}

static void draw(uint32_t n, uint32_t frame) { draw_cell(n, tints[(n * 7 + frame) & 255], tints[(n + 128) & 255]); }
static void draw_new_texture(uint32_t n, uint32_t frame) {
    GX2SetPixelTexture(&textures[(n / kUnits + n) % kTextures], n % kUnits);
    draw(n, frame);
}

// Clears a target and binds it. GX2ClearColor draws with its own state, which the context restores.
static void begin_target(int i, uint32_t frame) {
    GX2ClearColor(&targets[i], tints[(i * 12 + frame) & 255], 0.25f, 0.5f, 1);
    GX2SetContextState(ctx);
    bind_target(&targets[i]);
}
static void end_target(int i) {
    GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER | GX2_INVALIDATE_MODE_TEXTURE, targets[i].surface.image,
                  targets[i].surface.imageSize);
}

static void steady_draws(uint32_t frame) {
    for (uint32_t n = 0; n < kDraws; n++) draw(n, frame);
}

static void tex_1of8(uint32_t frame) {
    for (uint32_t n = 0; n < kDraws; n++) draw_new_texture(n, frame);
}

static void target_switches(uint32_t frame) {
    for (int i = 0; i < kTargets; i++) {
        begin_target(i, frame);
        GX2SetPixelTexture(&target_textures[(i + kTargets - 1) % kTargets], 0);
        for (uint32_t n = 0; n < 10; n++) draw(i * 10 + n * 41, frame);
        end_target(i);
    }
}

static void display_lists(uint32_t frame) {
    (void)frame;
    for (int i = 0; i < kLists; i++) GX2CallDisplayList(lists[i], list_bytes[i]);
}

static void mixed_frame(uint32_t frame) {
    for (int i = 0; i < 5; i++) {
        begin_target(i, frame);
        for (uint32_t n = 0; n < 40; n++) draw_new_texture(i * 40 + n, frame);
        end_target(i);
    }
    bind_target(&main_target);
    GX2SetPixelTexture(&target_textures[4], 0);
    for (uint32_t n = 0; n < 300; n++) draw(n, frame);
    for (int i = 0; i < 4; i++) GX2CallDisplayList(lists[i * 5], list_bytes[i * 5]);
    for (uint32_t n = 300; n < 600; n++) draw_new_texture(n, frame);
}

static void record_lists(void) {
    for (uint32_t i = 0; i < kLists; i++) {
        lists[i] = gpu_alloc(kListBytes, 0x20);
        GX2BeginDisplayListEx(lists[i], kListBytes, TRUE);
        for (uint32_t n = 0; n < kListDraws; n++) draw(i * kListDraws + n, 0);
        list_bytes[i] = GX2EndDisplayList(lists[i]);
    }
}

static uint32_t crc32(const uint8_t *p, uint32_t n) {
    uint32_t crc = 0xffffffff;
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xedb88320 & -(crc & 1));
    }
    return ~crc;
}

typedef struct {
    const char *name;
    uint32_t draws;
    void (*work)(uint32_t frame);
} Case;

static const Case cases[] = {
    {"steady_draws", kDraws, steady_draws},
    {"tex_1of8", kDraws, tex_1of8},
    {"target_switches", kTargets * 10, target_switches},
    {"display_lists", kDraws, display_lists},
    {"mixed_frame", kDraws, mixed_frame},
};

// GX2 copies to the scan buffer with its own state, which the context restores.
static void end_frame(void) {
    GX2CopyColorBufferToScanBuffer(&main_target, GX2_SCAN_TARGET_TV);
    GX2SetContextState(ctx);
    GX2SwapScanBuffers();
    GX2Flush();
}

static void show_frame(void) {
    // Captures take both screens.
    GX2CopyColorBufferToScanBuffer(&main_target, GX2_SCAN_TARGET_DRC);
    end_frame();
    GX2DrawDone();
    GX2WaitForFlip();
}

static void show_case(const Case *c) {
    set_fixed_state();
    for (uint32_t frame = 0; frame < kShown; frame++) {
        c->work(frame);
        show_frame();
    }
    // Every cell shows one offscreen target.
    bind_target(&main_target);
    for (int i = 0; i < kTargets; i++) {
        for (int unit = 0; unit < kUnits; unit++) GX2SetPixelTexture(&target_textures[i], unit);
        for (uint32_t n = i; n < kColumns * kRows; n += kTargets) draw_cell(n, 1, 1);
    }
    show_frame();
}

// Finishes the frames so far and flips. The host's frame statistics (RECOMP_LATTE_FRAME_STATS) for the
// frames between two of these then have a line of their own.
static void settle(void) {
    end_frame();
    GX2DrawDone();
    GX2WaitForFlip();
    GX2WaitForVsync();
}

// Timed frames are flushed but never swapped: a flip waits for a vsync, and at swap interval 0 GX2
// itself reports a hang and drops queued commands.
static void time_case(const Case *c) {
    OSTime start = 0;
    set_fixed_state();
    for (uint32_t frame = 0; frame < kWarmup + kFrames; frame++) {
        if (frame == kWarmup) {
            settle();
            start = OSGetTime();
        }
        c->work(frame);
        GX2Flush();
    }
    GX2DrawDone();
    const float ms = (float)OSTicksToMicroseconds(OSGetTime() - start) / 1000 / kFrames;
    settle();

    // The image was zero until the GPU wrote it.
    const GX2Surface *s = &main_target.surface;
    GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER, s->image, s->imageSize);
    GX2DrawDone();
    DCInvalidateRange(s->image, s->imageSize);
    char crc[16] = "none";
    const uint32_t *words = s->image;
    for (uint32_t i = 0; i < s->imageSize / 4; i++)
        if (words[i]) {
            snprintf(crc, sizeof crc, "0x%08x", (unsigned)crc32(s->image, s->imageSize));
            break;
        }
    WHBLogPrintf("GX2BENCH %s frames=%d draws_per_frame=%u wall_ms=%.4f us_per_draw=%.4f crc=%s", c->name, kFrames,
                 (unsigned)c->draws, ms, ms * 1000 / c->draws, crc);
}

int main(void) {
    WHBProcInit();
    WHBLogCafeInit();
    if (!WHBGfxInit()) {
        WHBLogPrint("GX2BENCH WHBGfxInit failed");
        WHBProcShutdown();
        return 1;
    }
    // WHBGfxInit follows the console's video setting. Here the scan buffer is as large as the target.
    uint32_t size, unused;
    GX2CalcTVSize(GX2_TV_RENDER_MODE_WIDE_720P, GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8, GX2_BUFFERING_MODE_DOUBLE, &size,
                  &unused);
    void *scan = gpu_alloc(size, GX2_SCAN_BUFFER_ALIGNMENT);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU, scan, size);
    GX2SetTVBuffer(scan, size, GX2_TV_RENDER_MODE_WIDE_720P, GX2_SURFACE_FORMAT_UNORM_R8_G8_B8_A8,
                   GX2_BUFFERING_MODE_DOUBLE);
    GX2SetTVScale(kWidth, kHeight);
    GX2SetSwapInterval(1);
    make_shaders();
    make_resources();
    ctx = gpu_alloc(sizeof *ctx, GX2_CONTEXT_STATE_ALIGNMENT);
    GX2SetupContextStateEx(ctx, TRUE);
    GX2SetContextState(ctx);
    set_fixed_state();
    record_lists();
    for (int i = 0; i < kTargets; i++) GX2ClearColor(&targets[i], 0, 0, 0, 1);

    GX2SetContextState(ctx);

    const uint32_t count = sizeof cases / sizeof cases[0];
    for (uint32_t i = 0; i < count; i++) show_case(&cases[i]);
    for (uint32_t i = 0; i < count; i++) time_case(&cases[i]);
    WHBLogPrint("GX2BENCH DONE");

    GX2DrawDone();
    WHBGfxShutdown();
    WHBProcShutdown();
    return 0;
}
