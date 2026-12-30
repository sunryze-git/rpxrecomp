// Runs the GX2 conformance suites listed in /vol/external01/gx2conf/run.txt on the console and
// writes the raw render target bits of every case to <suite>.result next to them.
// tests/conformance/README.md describes the file formats and the workflow.
#include <coreinit/cache.h>
#include <coreinit/memdefaultheap.h>
#include <coreinit/memorymap.h>
#include <coreinit/thread.h>
#include <coreinit/time.h>
#include <gx2/clear.h>
#include <gx2/context.h>
#include <gx2/displaylist.h>
#include <gx2/draw.h>
#include <gx2/event.h>
#include <gx2/mem.h>
#include <gx2/registers.h>
#include <gx2/sampler.h>
#include <gx2/shaders.h>
#include <gx2/state.h>
#include <gx2/surface.h>
#include <gx2/texture.h>
#include <gx2r/buffer.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sysapp/launch.h>
#include <whb/gfx.h>
#include <whb/log.h>
#include <whb/log_udp.h>
#include <whb/proc.h>

#define DIR "fs:/vol/external01/gx2conf/"
#define LOG(...) WHBLogPrintf("GX2CONF " __VA_ARGS__)
#define MAX_BLOBS 64
#define MAX_TEXTURES 512
#define MAX_UNITS 16

#define MAX_SLOTS 32
#define LIST_BYTES 0x40000
#define RAW_BYTES 0x4000

// Not declared by wut, exported by gx2.rpl.
void GX2SetPixelSamplerBorderColor(uint32_t sampler, float red, float green, float blue, float alpha);

typedef struct {
    uint32_t size;
    void *buffer;
    uint32_t stride;
    GX2RBuffer gx2r;
    void *context;
} GX2OutputStream;
WUT_CHECK_SIZE(GX2OutputStream, 0x20);
void GX2SetStreamOutBuffer(uint32_t index, const GX2OutputStream *stream);
void GX2SetStreamOutContext(uint32_t index, const GX2OutputStream *stream, BOOL reset);
void GX2SaveStreamOutContext(uint32_t index, const GX2OutputStream *stream);
void GX2DrawStreamOut(GX2PrimitiveMode mode, const GX2OutputStream *stream);
void GX2QueryBegin(uint32_t type, void *data);
void GX2QueryEnd(uint32_t type, void *data);

typedef struct {
    float pos[4];
    float uv[4];
} Vertex;

static GX2FetchShader fetch;
static GX2VertexShader vs;
static Vertex *verts;
static GX2ContextState *ctx;
static GX2Sampler sampler;

// Suite files are little endian, like the GPU's view of memory.
static uint32_t le32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = v;
    p[1] = v >> 8;
    p[2] = v >> 16;
    p[3] = v >> 24;
}

static void *gpu_alloc(uint32_t size, uint32_t align) {
    void *p = MEMAllocFromDefaultHeapEx(size, align);
    if (p) memset(p, 0, size);
    return p;
}

// Shader words in host order, swapped to the GPU's little endian.
static void *upload_host_words(const uint32_t *words, uint32_t count, uint32_t *size) {
    *size = (count * 4 + 63) & ~63u;
    uint32_t *p = gpu_alloc(*size, GX2_SHADER_PROGRAM_ALIGNMENT);
    for (uint32_t i = 0; i < count; i++) p[i] = __builtin_bswap32(words[i]);
    DCFlushRange(p, *size);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, p, *size);
    return p;
}

static void make_vs(void) {
    // CALL_FS, then export the position in R1 as PARAM0 and POS0.
    const uint32_t words[] = {
        0,
        0x89800000,
        (2u << 13) | (1u << 15) | (3u << 30),
        0x688 | (0x28u << 23) | (1u << 31),
        60 | (1u << 13) | (1u << 15) | (3u << 30),
        0x688 | (1u << 21) | (0x28u << 23) | (1u << 31),
    };
    memset(&vs, 0, sizeof vs);
    vs.regs.sq_pgm_resources_vs = 4 | (1 << 8);
    vs.regs.num_spi_vs_out_id = 1;
    for (int i = 0; i < 10; i++) vs.regs.spi_vs_out_id[i] = 0xffffffff;
    vs.regs.spi_vs_out_id[0] = 0xffffff8a;
    vs.regs.sq_vtx_semantic_clear = 0xffffffff;
    vs.regs.num_sq_vtx_semantic = 2;
    for (int i = 0; i < 32; i++) vs.regs.sq_vtx_semantic[i] = 0xff;
    vs.regs.sq_vtx_semantic[0] = 0;
    vs.regs.sq_vtx_semantic[1] = 1;
    vs.regs.vgt_vertex_reuse_block_cntl = 0xe;
    vs.regs.vgt_hos_reuse_depth = 0x10;
    vs.program = upload_host_words(words, sizeof words / 4, &vs.size);
    vs.mode = GX2_SHADER_MODE_UNIFORM_REGISTER;
}

static void make_fetch(void) {
    GX2AttribStream attribs[2] = {
        {0, 0, 0, GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32, GX2_ATTRIB_INDEX_PER_VERTEX, 0, 0x00010203,
         GX2_ENDIAN_SWAP_DEFAULT},
        {1, 0, 16, GX2_ATTRIB_FORMAT_FLOAT_32_32_32_32, GX2_ATTRIB_INDEX_PER_VERTEX, 0, 0x00010203,
         GX2_ENDIAN_SWAP_DEFAULT},
    };
    uint32_t size = GX2CalcFetchShaderSizeEx(2, GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
    void *mem = gpu_alloc(size, GX2_SHADER_PROGRAM_ALIGNMENT);
    GX2InitFetchShaderEx(&fetch, mem, 2, attribs, GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
    DCFlushRange(mem, size);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, mem, size);
}

static void init_surface(GX2Surface *s, uint32_t w, uint32_t h, uint32_t format, GX2SurfaceUse use, GX2TileMode tile) {
    memset(s, 0, sizeof *s);
    s->dim = GX2_SURFACE_DIM_TEXTURE_2D;
    s->width = w;
    s->height = h;
    s->depth = 1;
    s->mipLevels = 1;
    s->format = format;
    s->aa = GX2_AA_MODE1X;
    s->use = use;
    s->tileMode = tile;
    GX2CalcSurfaceSizeAndAlignment(s);
    s->image = gpu_alloc(s->imageSize, s->alignment);
}

static uint32_t bytes_per_texel(uint32_t format) { return (format & 0x3f) == 0x22 || (format & 0x3f) == 0x23 ? 16 : 0; }

// Copies tightly packed rows of the file into a surface with its pitch, or back.
static void copy_rows(GX2Surface *s, uint8_t *packed, int to_surface) {
    uint32_t row = s->width * bytes_per_texel(s->format), pitch = s->pitch * bytes_per_texel(s->format);
    for (uint32_t y = 0; y < s->height; y++) {
        uint8_t *line = (uint8_t *)s->image + y * pitch;
        if (to_surface) memcpy(line, packed + y * row, row);
        else memcpy(packed + y * row, line, row);
    }
}

typedef struct {
    uint8_t *data;
    uint32_t size, pos;
    int bad;
} Reader;

static uint32_t next(Reader *r) {
    if (r->pos + 4 > r->size) {
        r->bad = 1;
        return 0;
    }
    uint32_t v = le32(r->data + r->pos);
    r->pos += 4;
    return v;
}

static uint8_t *take(Reader *r, uint32_t bytes) {
    if (bytes > r->size - r->pos) {
        r->bad = 1;
        return NULL;
    }
    uint8_t *p = r->data + r->pos;
    r->pos += bytes;
    return p;
}

static uint8_t *take_words(Reader *r, uint32_t words) {
    if (words > (r->size - r->pos) / 4) {
        r->bad = 1;
        return NULL;
    }
    return take(r, words * 4);
}

static uint8_t *read_file(const char *path, uint32_t *size) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *data = malloc(n > 0 ? n : 1);
    if (data && fread(data, 1, n, f) != (size_t)n) {
        free(data);
        data = NULL;
    }
    fclose(f);
    *size = n;
    return data;
}

static uint32_t crc32(const uint8_t *p, uint32_t n) {
    uint32_t crc = 0xffffffff;
    for (uint32_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xedb88320 & -(crc & 1));
    }
    return ~crc;
}

static void set_fixed_state(void) {
    GX2SetShaderMode(GX2_SHADER_MODE_UNIFORM_REGISTER);
    GX2SetDepthOnlyControl(FALSE, FALSE, GX2_COMPARE_FUNC_ALWAYS);
    GX2SetColorControl(GX2_LOGIC_OP_COPY, 0, FALSE, TRUE);
    GX2SetCullOnlyControl(GX2_FRONT_FACE_CCW, FALSE, FALSE);
    GX2SetAlphaTest(FALSE, GX2_COMPARE_FUNC_ALWAYS, 0.0f);
    GX2SetTargetChannelMasks(GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA,
                             GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA, GX2_CHANNEL_MASK_RGBA,
                             GX2_CHANNEL_MASK_RGBA);
}

// Returns 0 when the draw finished, 2 when GX2DrawDone timed out. Textures and samplers are bound.
// Once a draw times out the GPU stays hung, so later cases are reported as timeouts without drawing.
static uint32_t draw_case(GX2ColorBuffer *cb, GX2PixelShader *ps) {
    static int hung;
    memset(cb->surface.image, 0xCD, cb->surface.imageSize);
    if (hung) return 2;
    DCFlushRange(cb->surface.image, cb->surface.imageSize);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU | GX2_INVALIDATE_MODE_COLOR_BUFFER, cb->surface.image, cb->surface.imageSize);
    GX2SetColorBuffer(cb, GX2_RENDER_TARGET_0);
    GX2SetViewport(0, 0, cb->surface.width, cb->surface.height, 0, 1);
    GX2SetScissor(0, 0, cb->surface.width, cb->surface.height);
    GX2SetFetchShader(&fetch);
    GX2SetVertexShader(&vs);
    GX2SetPixelShader(ps);
    GX2SetAttribBuffer(0, 4 * sizeof(Vertex), sizeof(Vertex), verts);
    GX2DrawEx(GX2_PRIMITIVE_MODE_TRIANGLE_STRIP, 4, 0, 1);
    GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER, cb->surface.image, cb->surface.imageSize);
    const BOOL done = GX2DrawDone();
    DCInvalidateRange(cb->surface.image, cb->surface.imageSize);
    if (!done) LOG("GX2DrawDone timed out, skipping the remaining draws");
    hung = !done;
    return done ? 0 : 2;
}

static FILE *open_result(const char *name, uint32_t version, uint32_t ncases, uint32_t crc) {
    char path[256];
    snprintf(path, sizeof path, DIR "%s.result", name);
    FILE *out = fopen(path, "wb");
    if (!out) {
        LOG("cannot write %s", path);
        return NULL;
    }
    uint8_t header[16];
    memcpy(header, "GX2R", 4);
    put_le32(header + 4, version);
    put_le32(header + 8, ncases);
    put_le32(header + 12, crc);
    fwrite(header, 1, sizeof header, out);
    LOG("suite %s: %u cases, crc %08x", name, ncases, crc);
    return out;
}

// Reuse a matching render target across cases.
static int ensure_target(GX2ColorBuffer *cb, uint8_t **packed, uint32_t w, uint32_t h, uint32_t format,
                         GX2TileMode tile) {
    if (cb->surface.image && cb->surface.width == w && cb->surface.height == h && cb->surface.format == format &&
        cb->surface.tileMode == tile && *packed)
        return 1;
    if (cb->surface.image) MEMFreeToDefaultHeap(cb->surface.image);
    free(*packed);
    memset(cb, 0, sizeof *cb);
    init_surface(&cb->surface, w, h, format, GX2_SURFACE_USE_TEXTURE | GX2_SURFACE_USE_COLOR_BUFFER, tile);
    cb->viewNumSlices = 1;
    GX2InitColorBufferRegs(cb);
    *packed = malloc(w * h * 16);
    return *packed && cb->surface.image;
}

static void free_target(GX2ColorBuffer *cb, uint8_t *packed) {
    if (cb->surface.image) MEMFreeToDefaultHeap(cb->surface.image);
    free(packed);
}

static int make_ps(GX2PixelShader *ps, const uint32_t *regs, const uint8_t *code, uint32_t nwords) {
    memset(ps, 0, sizeof *ps);
    ps->regs.sq_pgm_resources_ps = regs[0];
    ps->regs.sq_pgm_exports_ps = regs[1];
    ps->regs.spi_ps_in_control_0 = regs[2];
    ps->regs.spi_ps_in_control_1 = regs[3];
    ps->regs.num_spi_ps_input_cntl = regs[4];
    ps->regs.spi_ps_input_cntls[0] = regs[5];
    ps->regs.cb_shader_mask = regs[6];
    ps->regs.cb_shader_control = regs[7];
    ps->regs.db_shader_control = regs[8];
    ps->size = (nwords * 4 + 63) & ~63u;
    ps->program = gpu_alloc(ps->size, GX2_SHADER_PROGRAM_ALIGNMENT);
    if (!ps->program) return 0;
    memcpy(ps->program, code, nwords * 4);
    DCFlushRange(ps->program, ps->size);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, ps->program, ps->size);
    ps->mode = GX2_SHADER_MODE_UNIFORM_REGISTER;
    return 1;
}

static int write_case(FILE *out, uint32_t status, GX2ColorBuffer *cb, uint8_t *packed) {
    const uint32_t w = cb->surface.width, h = cb->surface.height;
    copy_rows(&cb->surface, packed, 0);
    uint8_t head[12];
    put_le32(head, status);
    put_le32(head + 4, w);
    put_le32(head + 8, h);
    return fwrite(head, 1, sizeof head, out) == sizeof head && fwrite(packed, 1, w * h * 16, out) == w * h * 16;
}

static uint32_t format_bits(uint32_t format) {
    const uint32_t base = format & 0x3f;
    if (base >= 0x01 && base <= 0x03) return 8;
    if (base >= 0x05 && base <= 0x0c) return 16;
    if ((base >= 0x1c && base <= 0x20) || base == 0x31 || base == 0x34) return 64;
    if (base == 0x22 || base == 0x23 || base == 0x32 || base == 0x33 || base == 0x35) return 128;
    return 32;
}

static uint32_t next_pow2(uint32_t v) {
    uint32_t r = 1;
    while (r < v) r <<= 1;
    return r;
}

// Copies tightly packed levels, slices and rows into a LINEAR_ALIGNED surface. Levels above 0 are
// padded to powers of two and every row to the pitch alignment, as GX2's address library lays them out.
static int upload_levels(GX2Surface *s, const uint8_t *data, uint32_t size) {
    const uint32_t bits = format_bits(s->format), bytes = bits / 8;
    const uint32_t align = 2048 / bits > 64 ? 2048 / bits : 64;
    const int bc = (s->format & 0x3f) >= 0x31 && (s->format & 0x3f) <= 0x35;
    const int one_row = s->dim == GX2_SURFACE_DIM_TEXTURE_1D || s->dim == GX2_SURFACE_DIM_TEXTURE_1D_ARRAY;
    uint32_t pos = 0;
    for (uint32_t level = 0; level < s->mipLevels; level++) {
        uint32_t w = s->width >> level, h = one_row ? 1 : s->height >> level;
        uint32_t slices = s->dim == GX2_SURFACE_DIM_TEXTURE_3D ? s->depth >> level : s->depth;
        if (!w) w = 1;
        if (!h) h = 1;
        if (!slices) slices = 1;
        if (bc) {
            w = (w + 3) / 4;
            h = (h + 3) / 4;
        }
        const uint32_t padded_h = level ? next_pow2(h) : h;
        const uint32_t pitch = ((level ? next_pow2(w) : w) + align - 1) / align * align;
        if (!level && pitch != s->pitch) {
            LOG("pitch %u, GX2 computed %u", pitch, s->pitch);
            return 0;
        }
        uint8_t *base = level == 0 ? s->image : (uint8_t *)s->mipmaps + (level == 1 ? 0 : s->mipLevelOffset[level - 1]);
        for (uint32_t slice = 0; slice < slices; slice++)
            for (uint32_t y = 0; y < h; y++) {
                if (w * bytes > size - pos) return 0;
                memcpy(base + ((slice * padded_h + y) * pitch) * bytes, data + pos, w * bytes);
                pos += w * bytes;
            }
    }
    return pos == size;
}

// Sizes the surface, with its mip chain right after the base level.
static uint32_t alloc_surface(GX2Surface *s) {
    GX2CalcSurfaceSizeAndAlignment(s);
    const uint32_t total = s->mipLevels > 1 ? s->mipLevelOffset[0] + s->mipmapSize : s->imageSize;
    s->image = gpu_alloc(total, s->alignment);
    if (s->image && s->mipLevels > 1) s->mipmaps = (uint8_t *)s->image + s->mipLevelOffset[0];
    return s->image ? total : 0;
}

// Stores in every element its own byte offset >> shift, little endian. The sampler then shows the tiling.
static void fill_offsets(uint8_t *image, uint32_t total, uint32_t element, uint32_t shift) {
    if (element == 1)
        for (uint32_t i = 0; i < total; i++) image[i] = i >> shift;
    else if (element == 2)
        for (uint32_t i = 0; i < total / 2; i++) ((uint16_t *)image)[i] = __builtin_bswap16(i * 2 >> shift);
    else
        for (uint32_t i = 0; i < total / 4; i++) ((uint32_t *)image)[i] = __builtin_bswap32(i * 4 >> shift);
}

// Tiled textures are uploaded to a linear copy, which GX2CopySurface tiles level by level.
static int load_texture(Reader *r, GX2Texture *t) {
    memset(t, 0, sizeof *t);
    GX2Surface *s = &t->surface;
    s->dim = next(r);
    s->format = next(r);
    s->width = next(r);
    s->height = next(r);
    s->depth = next(r);
    s->mipLevels = next(r);
    const uint32_t word = next(r), size = next(r), offsets = word & 0x100;
    const uint32_t tile = offsets ? word & 0xff : word;
    const uint8_t *data = take(r, (size + 3) & ~3u);
    if (!data || !tile || tile >= GX2_TILE_MODE_LINEAR_SPECIAL || !s->mipLevels || s->mipLevels > 14) return 0;
    s->aa = GX2_AA_MODE1X;
    s->use = GX2_SURFACE_USE_TEXTURE;
    if (offsets) {
        s->tileMode = tile;
        s->swizzle = (word >> 16) << 8;
        const uint32_t total = alloc_surface(s);
        if (!total || size) return 0;
        // The result would describe another mode than the suite says.
        if (s->tileMode != tile) {
            LOG("tile mode %u became %u", tile, s->tileMode);
            return 0;
        }
        fill_offsets(s->image, total, format_bits(s->format) / 8, word >> 9 & 31);
        DCFlushRange(s->image, total);
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, s->image, total);
        t->viewNumMips = s->mipLevels;
        t->viewNumSlices = 1;
        t->compMap = 0x00010203;
        return 1;
    }
    s->tileMode = GX2_TILE_MODE_LINEAR_ALIGNED;
    GX2Surface linear = *s;
    const uint32_t linear_total = alloc_surface(&linear);
    if (!linear_total) return 0;
    if (!upload_levels(&linear, data, size)) {
        MEMFreeToDefaultHeap(linear.image);
        return 0;
    }
    DCFlushRange(linear.image, linear_total);
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, linear.image, linear_total);
    if (tile == GX2_TILE_MODE_LINEAR_ALIGNED) *s = linear;
    else {
        s->tileMode = tile;
        const uint32_t total = alloc_surface(s);
        if (s->tileMode != tile) LOG("tile mode %u became %u", tile, s->tileMode);
        if (!total) {
            MEMFreeToDefaultHeap(linear.image);
            return 0;
        }
        DCFlushRange(s->image, total);
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, s->image, total);
        for (uint32_t level = 0; level < s->mipLevels; level++) {
            uint32_t slices = s->dim == GX2_SURFACE_DIM_TEXTURE_3D ? s->depth >> level : s->depth;
            for (uint32_t slice = 0; slice < (slices ? slices : 1); slice++)
                GX2CopySurface(&linear, level, slice, s, level, slice);
        }
        GX2DrawDone();
        MEMFreeToDefaultHeap(linear.image);
        GX2SetContextState(ctx);
        set_fixed_state();
    }
    t->viewNumMips = s->mipLevels;
    t->viewNumSlices = s->dim == GX2_SURFACE_DIM_TEXTURE_3D ? 1 : s->depth;
    t->compMap = 0x00010203;
    return 1;
}

static float bits_float(uint32_t bits) {
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

// Version 2: textures with levels and slices, then cases with their own texture views and samplers.
static int run_tex_suite(const char *name, Reader *r, uint32_t crc) {
    const uint32_t ntex = next(r), ncases = next(r);
    take(r, 32);
    if (ntex > MAX_TEXTURES) {
        LOG("%s: %u textures", name, ntex);
        return 0;
    }
    static GX2Texture textures[MAX_TEXTURES];
    uint32_t loaded = 0;
    while (loaded < ntex && load_texture(r, &textures[loaded])) loaded++;
    if (loaded < ntex) LOG("%s: bad texture %u", name, loaded);
    int ok = loaded == ntex;
    FILE *out = ok ? open_result(name, 1, ncases, crc) : NULL;
    GX2ColorBuffer cb;
    memset(&cb, 0, sizeof cb);
    uint8_t *packed = NULL;
    uint32_t timeouts = 0;
    for (uint32_t n = 0; out && n < ncases && !r->bad; n++) {
        char case_name[49] = {0};
        memcpy(case_name, take(r, 48), 48);
        const uint32_t w = next(r), h = next(r), format = next(r), nbind = next(r), nsamp = next(r);
        uint32_t regs[9];
        for (int i = 0; i < 9; i++) regs[i] = next(r);
        const uint8_t *bind = take_words(r, nbind * 8), *samp = take_words(r, nsamp * 8);
        const uint32_t nwords = next(r);
        const uint8_t *code = take_words(r, nwords);
        if (!code || !bind || !samp || !bytes_per_texel(format) || nbind > MAX_UNITS || nsamp > MAX_UNITS) {
            r->bad = 1;
            break;
        }
        GX2PixelShader ps;
        if (!ensure_target(&cb, &packed, w, h, format, GX2_TILE_MODE_LINEAR_ALIGNED) ||
            !make_ps(&ps, regs, code, nwords)) {
            LOG("%s: out of memory at case %u", name, n);
            r->bad = 1;
            break;
        }
        for (uint32_t i = 0; i < nbind; i++) {
            const uint8_t *b = bind + 32 * i;
            const uint32_t unit = le32(b), index = le32(b + 4);
            if (unit >= MAX_UNITS || index >= ntex) {
                r->bad = 1;
                break;
            }
            GX2Texture t = textures[index];
            if (le32(b + 8)) t.surface.format = le32(b + 8);
            t.viewFirstMip = le32(b + 12);
            t.viewNumMips = le32(b + 16) ? le32(b + 16) : t.surface.mipLevels - t.viewFirstMip;
            t.viewFirstSlice = le32(b + 20);
            if (le32(b + 24)) t.viewNumSlices = le32(b + 24);
            else if (t.surface.dim != GX2_SURFACE_DIM_TEXTURE_3D) t.viewNumSlices = t.surface.depth - t.viewFirstSlice;
            t.compMap = le32(b + 28);
            GX2InitTextureRegs(&t);
            GX2SetPixelTexture(&t, unit);
            GX2SetPixelSampler(&sampler, unit);
        }
        for (uint32_t i = 0; i < nsamp && !r->bad; i++) {
            const uint8_t *p = samp + 32 * i;
            const uint32_t unit = le32(p);
            if (unit >= MAX_UNITS) {
                r->bad = 1;
                break;
            }
            GX2Sampler sm;
            for (int k = 0; k < 3; k++) sm.regs[k] = le32(p + 4 + 4 * k);
            GX2SetPixelSampler(&sm, unit);
            GX2SetPixelSamplerBorderColor(unit, bits_float(le32(p + 16)), bits_float(le32(p + 20)),
                                          bits_float(le32(p + 24)), bits_float(le32(p + 28)));
        }
        if (r->bad) {
            MEMFreeToDefaultHeap(ps.program);
            break;
        }
        const uint32_t status = draw_case(&cb, &ps);
        MEMFreeToDefaultHeap(ps.program);
        if (!write_case(out, status, &cb, packed)) {
            LOG("%s: write failed at case %u", name, n);
            r->bad = 1;
        }
        if (status && !timeouts++) LOG("%s %u %s: first GPU timeout", name, n, case_name);
        if (n % 16 == 0) fflush(out);
        if (n % 64 == 0) {
            LOG("%s %u/%u %s", name, n, ncases, case_name);
        }
    }
    if (out && fclose(out)) ok = 0;
    free_target(&cb, packed);
    for (uint32_t i = 0; i < loaded; i++) MEMFreeToDefaultHeap(textures[i].surface.image);
    return ok && out && !r->bad;
}

// Version 1: RGBA32 input blobs read with LD on units 0 and 1.
static int run_alu_suite(const char *name, Reader *r, uint32_t crc) {
    const uint32_t nblobs = next(r), ncases = next(r);
    take(r, 32);
    static GX2Texture textures[MAX_BLOBS];
    if (nblobs > MAX_BLOBS) {
        LOG("%s: %u blobs", name, nblobs);
        return 0;
    }
    for (uint32_t i = 0; i < nblobs; i++) {
        GX2Texture *t = &textures[i];
        memset(t, 0, sizeof *t);
        const uint32_t format = next(r), w = next(r), h = next(r), words = next(r);
        uint8_t *data = take_words(r, words);
        if (!data || !bytes_per_texel(format) || words * 4 != w * h * bytes_per_texel(format)) {
            LOG("%s: bad blob %u", name, i);
            for (uint32_t j = 0; j < i; j++) MEMFreeToDefaultHeap(textures[j].surface.image);
            return 0;
        }
        init_surface(&t->surface, w, h, format, GX2_SURFACE_USE_TEXTURE, GX2_TILE_MODE_LINEAR_ALIGNED);
        t->viewNumMips = 1;
        t->viewNumSlices = 1;
        t->compMap = 0x00010203;
        GX2InitTextureRegs(t);
        copy_rows(&t->surface, data, 1);
        DCFlushRange(t->surface.image, t->surface.imageSize);
        GX2Invalidate(GX2_INVALIDATE_MODE_CPU_TEXTURE, t->surface.image, t->surface.imageSize);
    }

    FILE *out = open_result(name, 1, ncases, crc);
    GX2ColorBuffer cb;
    memset(&cb, 0, sizeof cb);
    uint8_t *packed = NULL;
    uint32_t timeouts = 0;
    for (uint32_t n = 0; out && n < ncases && !r->bad; n++) {
        char case_name[49] = {0};
        const uint8_t *raw_name = take(r, 48);
        const uint32_t w = next(r), h = next(r), format = next(r);
        const uint32_t blob[2] = {next(r), next(r)};
        uint32_t regs[9];
        for (int i = 0; i < 9; i++) regs[i] = next(r);
        const uint32_t nwords = next(r);
        uint8_t *code = take_words(r, nwords);
        if (!code || !bytes_per_texel(format)) {
            r->bad = 1;
            break;
        }
        memcpy(case_name, raw_name, 48);
        GX2PixelShader ps;
        if (!ensure_target(&cb, &packed, w, h, format, GX2_TILE_MODE_LINEAR_ALIGNED) ||
            !make_ps(&ps, regs, code, nwords)) {
            LOG("%s: out of memory at case %u", name, n);
            r->bad = 1;
            break;
        }
        for (uint32_t i = 0, unit = 0; i < 2; i++)
            if (blob[i] < nblobs) {
                GX2SetPixelTexture(&textures[blob[i]], unit);
                GX2SetPixelSampler(&sampler, unit++);
            }
        const uint32_t status = draw_case(&cb, &ps);
        MEMFreeToDefaultHeap(ps.program);
        if (!write_case(out, status, &cb, packed)) {
            LOG("%s: write failed at case %u", name, n);
            r->bad = 1;
        }
        if (status && !timeouts++) LOG("%s %u %s: first GPU timeout", name, n, case_name);
        if (n % 32 == 0) {
            fflush(out);
            LOG("%s %u/%u %s", name, n, ncases, case_name);
        }
    }
    const int closed = out && fclose(out) == 0;
    free_target(&cb, packed);
    for (uint32_t i = 0; i < nblobs; i++) MEMFreeToDefaultHeap(textures[i].surface.image);
    return !r->bad && closed;
}

// Version 3: vertex fetch, vertex shader and stream-out cases. Each case records its shaders and ops
// into a display list, runs it and reads back the target and the slots it names.
typedef struct {
    uint8_t *mem[MAX_SLOTS];
    uint32_t size[MAX_SLOTS];
    uint32_t count;
    GX2OutputStream streams[4];
    uint32_t *raw;
    uint32_t raw_words;
    GX2ColorBuffer *target;
    GX2ColorBuffer msaa;
    GX2VertexShader *vs;
    int geometry;
} VtxCase;

static const uint32_t op_args[] = {0, 5, 5, 8, 6, 1, 7, 2, 1, 1, 4, 3, 3, 2, 9, 2, 2, 2, 2, 0, 2, 2, 3, 0, 9};
#define OP_SYNC 19
#define OP_TARGET 21

static uint32_t color_bytes(uint32_t format) {
    switch (format) {
    case 0x1A:
    case 0x21A:
    case 0x41A:
    case 0x19:
    case 0x1B:
    case 0x816: return 4;
    case 0x1F:
    case 0x820: return 8;
    case 0x122:
    case 0x823: return 16;
    default: return 0;
    }
}

// Version 3 always carries 16 bytes per pixel. Preserve the raw packed bits.
static void copy_color(GX2Surface *s, uint8_t *out) {
    const uint32_t size = color_bytes(s->format);
    if (size == 16) {
        copy_rows(s, out, 0);
        return;
    }
    for (uint32_t y = 0; y < s->height; ++y) {
        const uint8_t *row = (const uint8_t *)s->image + y * s->pitch * size;
        for (uint32_t x = 0; x < s->width; ++x, out += 16) {
            memcpy(out, row + x * size, size);
            memset(out + size, 0, 16 - size);
        }
    }
}

static uint8_t *slot_ptr(VtxCase *c, uint32_t slot, uint32_t offset) {
    return slot < c->count && offset <= c->size[slot] ? c->mem[slot] + offset : NULL;
}

// Raw packets run as their own display list, called from the case's list.
static int call_raw(VtxCase *c, const uint32_t *words, uint32_t n) {
    uint32_t padded = (n + 7) & ~7u;
    if (c->raw_words + padded > RAW_BYTES / 4) return 0;
    uint32_t *p = c->raw + c->raw_words;
    for (uint32_t i = 0; i < padded; i++) p[i] = i < n ? words[i] : 0x80000000;
    DCFlushRange(p, padded * 4);
    c->raw_words += padded;
    // Inline: an INDIRECT_BUFFER inside the called case list hangs the GPU.
    GX2CopyDisplayList(p, padded * 4);
    return 1;
}

static int bind_geometry(VtxCase *c, const uint32_t *a) {
    for (int i = 0; i < 5; ++i) {
        if (a[i] >= c->count || !c->size[a[i]]) return 0;
        for (int j = 0; j < i; ++j)
            if (a[j] == a[i]) return 0;
    }
    if (!a[5] || a[5] > 64 || !a[6] || a[6] > 64 || !a[7] || a[7] > 64 || a[8] > 2) return 0;
    const uint32_t input = GX2CalcGeometryShaderInputRingBufferSize(a[5]);
    const uint32_t output = GX2CalcGeometryShaderOutputRingBufferSize(a[6] * a[7]);
    if (!input || !output || input > c->size[a[3]] || output > c->size[a[4]]) return 0;
    for (int i = 0; i < 3; ++i) GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, c->mem[a[i]], c->size[a[i]]);
    GX2VertexShader es = *c->vs;
    es.mode = GX2_SHADER_MODE_GEOMETRY_SHADER;
    es.program = c->mem[a[0]];
    es.size = c->size[a[0]];
    es.ringItemsize = a[5];
    GX2GeometryShader gs = {0};
    gs.mode = GX2_SHADER_MODE_GEOMETRY_SHADER;
    gs.program = c->mem[a[1]];
    gs.size = c->size[a[1]];
    gs.vertexProgram = c->mem[a[2]];
    gs.vertexProgramSize = c->size[a[2]];
    gs.ringItemSize = a[6] * a[7];
    gs.regs.sq_pgm_resources_gs = 8 | (1 << 8);
    gs.regs.sq_pgm_resources_vs = 8 | (1 << 8);
    gs.regs.vgt_gs_mode = 3;
    gs.regs.vgt_gs_out_prim_type = a[8];
    gs.regs.sq_gs_vert_itemsize = a[6];
    gs.regs.num_spi_vs_out_id = 1;
    gs.regs.spi_vs_out_id[0] = 0xFFFFFF00;
    GX2SetShaderMode(GX2_SHADER_MODE_GEOMETRY_SHADER);
    GX2SetGeometryShaderInputRingBuffer(c->mem[a[3]], input);
    GX2SetGeometryShaderOutputRingBuffer(c->mem[a[4]], output);
    GX2SetVertexShader(&es);
    GX2SetGeometryShader(&gs);
    c->geometry = 1;
    return 1;
}

static int run_op(VtxCase *c, const uint8_t *op, uint32_t *used, uint32_t left) {
    const uint32_t code = le32(op);
    if (code == 0 || code >= sizeof op_args / sizeof op_args[0] || op_args[code] + 1 > left) return 0;
    uint32_t a[9];
    for (uint32_t i = 0; i < op_args[code]; i++) a[i] = le32(op + 4 + 4 * i);
    *used = op_args[code] + 1;
    switch (code) {
    case 1: {
        uint8_t *p = slot_ptr(c, a[1], a[2]);
        if (!p) return 0;
        GX2SetAttribBuffer(a[0], a[3], a[4], p);
        return 1;
    }
    case 2:
        if (a[4]) GX2DrawEx2(a[0], a[1], a[2], a[3], a[4]);
        else GX2DrawEx(a[0], a[1], a[2], a[3]);
        return 1;
    case 3: {
        uint8_t *p = slot_ptr(c, a[3], a[4]);
        if (!p) return 0;
        if (a[7]) GX2DrawIndexedEx2(a[0], a[1], a[2], p, a[5], a[6], a[7]);
        else GX2DrawIndexedEx(a[0], a[1], a[2], p, a[5], a[6]);
        return 1;
    }
    case 4: {
        uint8_t *p = slot_ptr(c, a[3], a[4]);
        if (!p) return 0;
        GX2DrawIndexedImmediateEx(a[0], a[1], a[2], p, 0, a[5]);
        return 1;
    }
    case 5: GX2SetPrimitiveRestartIndex(a[0]); return 1;
    case 6: {
        uint8_t *p = slot_ptr(c, a[1], a[2]), *ctx_mem = slot_ptr(c, a[5], a[6]);
        if (a[0] >= 4 || !p || !ctx_mem) return 0;
        GX2OutputStream *s = &c->streams[a[0]];
        memset(s, 0, sizeof *s);
        s->size = a[3];
        s->buffer = p;
        s->stride = a[4];
        s->context = ctx_mem;
        GX2SetStreamOutBuffer(a[0], s);
        return 1;
    }
    case 7:
        if (a[0] >= 4) return 0;
        GX2SetStreamOutContext(a[0], &c->streams[a[0]], a[1]);
        return 1;
    case 8:
        if (a[0] >= 4) return 0;
        GX2SaveStreamOutContext(a[0], &c->streams[a[0]]);
        return 1;
    case 9: GX2SetStreamOutEnable(a[0]); return 1;
    case 10: {
        uint8_t *p = slot_ptr(c, a[1], 0), *ctx_mem = slot_ptr(c, a[2], 0);
        if (!p || !ctx_mem) return 0;
        GX2OutputStream s;
        memset(&s, 0, sizeof s);
        s.size = c->size[a[1]];
        s.buffer = p;
        s.stride = a[3];
        s.context = ctx_mem;
        GX2DrawStreamOut(a[0], &s);
        return 1;
    }
    case 11:
    case 12: {
        uint8_t *p = slot_ptr(c, a[1], a[2]);
        if (!p) return 0;
        if (code == 11) GX2QueryBegin(a[0], p);
        else GX2QueryEnd(a[0], p);
        return 1;
    }
    case 13: GX2SetRasterizerClipControl(a[0], a[1]); return 1;
    case 14: {
        uint8_t *p = slot_ptr(c, a[1], a[2]);
        if (!p) return 0;
        uint32_t words[9] = {0xC0076D00, a[0] * 7, OSEffectiveToPhysical((uint32_t)p)};
        for (int i = 0; i < 6; i++) words[3 + i] = a[3 + i];
        return call_raw(c, words, 9);
    }
    case 15: {
        const uint32_t words[3] = {0xC0016900, (a[0] - 0x28000) >> 2, a[1]};
        return a[0] >= 0x28000 && a[0] < 0x29000 && call_raw(c, words, 3);
    }
    case 16: GX2SetPointSize(bits_float(a[0]), bits_float(a[1])); return 1;
    case 17: GX2SetPointLimits(bits_float(a[0]), bits_float(a[1])); return 1;
    case 18:
        if (a[1] >= c->count) return 0;
        GX2Invalidate(a[0], c->mem[a[1]], c->size[a[1]]);
        return 1;
    case 20: {
        if (a[0] >= c->count || (a[1] != 0x11 && a[1] != 0x80E)) return 0;
        GX2DepthBuffer db = {0};
        db.surface = c->target->surface;
        db.surface.format = a[1];
        db.surface.use = GX2_SURFACE_USE_DEPTH_BUFFER;
        db.surface.tileMode = GX2_TILE_MODE_TILED_1D_THIN1;
        GX2CalcSurfaceSizeAndAlignment(&db.surface);
        db.surface.image = c->mem[a[0]];
        if (!db.surface.alignment || db.surface.imageSize > c->size[a[0]] ||
            (uintptr_t)db.surface.image % db.surface.alignment)
            return 0;
        db.viewNumSlices = 1;
        GX2InitDepthBufferRegs(&db);
        GX2InitDepthBufferHiZEnable(&db, FALSE);
        GX2Invalidate(GX2_INVALIDATE_MODE_DEPTH_BUFFER, db.surface.image, db.surface.imageSize);
        GX2SetDepthBuffer(&db);
        return 1;
    }
    case OP_TARGET: return c->target->surface.format == a[0] && c->target->surface.tileMode == a[1];
    case 22: {
        if (a[0] >= c->count || a[1] >= c->count || a[0] == a[1] || a[2] < 1 || a[2] > 2) return 0;
        GX2ColorBuffer *ms = &c->msaa;
        ms->surface = c->target->surface;
        ms->surface.dim = GX2_SURFACE_DIM_TEXTURE_2D_MSAA;
        ms->surface.aa = a[2];
        ms->surface.tileMode = GX2_TILE_MODE_TILED_2D_THIN1;
        GX2CalcSurfaceSizeAndAlignment(&ms->surface);
        ms->surface.image = c->mem[a[0]];
        ms->viewNumSlices = 1;
        uint32_t alignment;
        GX2CalcColorBufferAuxInfo(ms, &ms->aaSize, &alignment);
        ms->aaBuffer = c->mem[a[1]];
        if (ms->surface.imageSize > c->size[a[0]] || ms->aaSize > c->size[a[1]] || !ms->surface.alignment ||
            !alignment || (uintptr_t)ms->surface.image % ms->surface.alignment || (uintptr_t)ms->aaBuffer % alignment)
            return 0;
        GX2InitColorBufferRegs(ms);
        GX2SetColorBuffer(ms, GX2_RENDER_TARGET_0);
        return 1;
    }
    case 23:
        if (!c->msaa.surface.image || c->target->surface.tileMode == GX2_TILE_MODE_LINEAR_ALIGNED) return 0;
        GX2ResolveAAColorBuffer(&c->msaa, &c->target->surface, 0, 0);
        return 1;
    case 24: return bind_geometry(c, a);
    }
    return 0;
}

static void write_words(FILE *out, const uint32_t *words, uint32_t n, int host_order) {
    uint8_t buf[4];
    put_le32(buf, n);
    fwrite(buf, 1, 4, out);
    for (uint32_t i = 0; i < n; i++) {
        put_le32(buf, host_order ? words[i] : le32((const uint8_t *)&words[i]));
        fwrite(buf, 1, 4, out);
    }
}

static int run_vtx_suite(const char *name, Reader *r, uint32_t crc) {
    const uint32_t nblobs = next(r), ncases = next(r);
    take(r, 32);
    static const uint8_t *blob_data[256];
    static uint32_t blob_size[256];
    if (nblobs > 256) return 0;
    for (uint32_t i = 0; i < nblobs; i++) {
        blob_size[i] = next(r);
        blob_data[i] = take(r, (blob_size[i] + 3) & ~3u);
        if (!blob_data[i]) return 0;
    }
    FILE *out = open_result(name, 3, ncases, crc);
    if (!out) return 0;
    // Every vtx suite starts from GX2's default context registers; the result records them. The
    // GPU keeps its register shadow in its own byte order.
    GX2SetupContextStateEx(ctx, TRUE);
    GX2SetContextState(ctx);
    set_fixed_state();
    GX2DrawDone();
    DCInvalidateRange(ctx->shadowState.context, sizeof ctx->shadowState.context);
    write_words(out, ctx->shadowState.context, 0x400, 0);
    uint32_t *list = gpu_alloc(LIST_BYTES, 256);
    VtxCase c;
    memset(&c, 0, sizeof c);
    c.raw = gpu_alloc(RAW_BYTES, 256);
    GX2ColorBuffer cb;
    memset(&cb, 0, sizeof cb);
    uint8_t *packed = NULL;
    uint32_t timeouts = 0;
    for (uint32_t n = 0; n < ncases && !r->bad && list && c.raw; n++) {
        char case_name[49] = {0};
        memcpy(case_name, take(r, 48), 48);
        const uint32_t w = next(r), h = next(r), nslots = next(r), nread = next(r);
        const uint8_t *slots = take_words(r, nslots * 3), *reads = take_words(r, nread * 3);
        const uint32_t ndiv = next(r), div0 = next(r), div1 = next(r), nstreams = next(r), nfs = next(r);
        const uint8_t *streams = take_words(r, nstreams * 8), *fs_code = take_words(r, nfs);
        const uint8_t *vs_regs = take_words(r, 57);
        const uint32_t nvs = next(r);
        const uint8_t *vs_code = take_words(r, nvs), *ps_regs = take_words(r, 41);
        const uint32_t nps = next(r);
        const uint8_t *ps_code = take_words(r, nps);
        const uint32_t nops = next(r);
        const uint8_t *ops = take_words(r, nops);
        if (!ops || nslots > MAX_SLOTS || nstreams > 32 || ndiv > 2 || !nps) {
            r->bad = 1;
            break;
        }
        const int custom = nops >= 3 && le32(ops) == OP_TARGET;
        const uint32_t format = custom ? le32(ops + 4) : 0x122;
        const GX2TileMode tile = custom ? le32(ops + 8) : GX2_TILE_MODE_LINEAR_ALIGNED;
        c.count = nslots;
        c.raw_words = 0;
        int ok = 1;
        for (uint32_t i = 0; i < nslots; i++) {
            const uint8_t *s = slots + 12 * i;
            const uint32_t size = le32(s), blob = le32(s + 4), fill = le32(s + 8);
            // Whole cache lines, so invalidating a slot cannot drop the heap's next block header.
            c.size[i] = size;
            c.mem[i] = gpu_alloc((size + 63) & ~63u, custom && size >= 65536 ? 65536 : 256);
            if (!c.mem[i] || (blob != 0xFFFFFFFF && (blob >= nblobs || blob_size[blob] > size))) {
                ok = 0;
                continue;
            }
            for (uint32_t k = 0; k + 4 <= size; k += 4) put_le32(c.mem[i] + k, fill);
            if (blob != 0xFFFFFFFF) memcpy(c.mem[i], blob_data[blob], blob_size[blob]);
            DCFlushRange(c.mem[i], (size + 63) & ~63u);
            GX2Invalidate(GX2_INVALIDATE_MODE_CPU | GX2_INVALIDATE_MODE_ATTRIBUTE_BUFFER |
                              GX2_INVALIDATE_MODE_STREAM_OUT_BUFFER | GX2_INVALIDATE_MODE_TEXTURE,
                          c.mem[i], size);
        }
        for (uint32_t i = 0; i < nread && ok; i++) {
            const uint32_t slot = le32(reads + 12 * i), off = le32(reads + 12 * i + 4),
                           bytes = le32(reads + 12 * i + 8);
            ok = slot < nslots && off <= c.size[slot] && bytes <= c.size[slot] - off;
        }

        GX2FetchShader fs;
        memset(&fs, 0, sizeof fs);
        uint32_t gx2_fetch_words = 0;
        if (ok && nstreams) {
            GX2AttribStream attribs[32];
            for (uint32_t i = 0; i < nstreams; i++) {
                const uint8_t *a = streams + 32 * i;
                attribs[i].location = le32(a);
                attribs[i].buffer = le32(a + 4);
                attribs[i].offset = le32(a + 8);
                attribs[i].format = le32(a + 12);
                attribs[i].type = le32(a + 16);
                attribs[i].aluDivisor = le32(a + 20);
                attribs[i].mask = le32(a + 24);
                attribs[i].endianSwap = le32(a + 28);
            }
            const uint32_t size =
                GX2CalcFetchShaderSizeEx(nstreams, GX2_FETCH_SHADER_TESSELLATION_NONE, GX2_TESSELLATION_MODE_DISCRETE);
            void *mem = gpu_alloc(size, GX2_SHADER_PROGRAM_ALIGNMENT);
            if (mem) {
                GX2InitFetchShaderEx(&fs, mem, nstreams, attribs, GX2_FETCH_SHADER_TESSELLATION_NONE,
                                     GX2_TESSELLATION_MODE_DISCRETE);
                DCFlushRange(mem, size);
                GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, mem, size);
                gx2_fetch_words = fs.size / 4;
            } else ok = 0;
        } else if (ok) {
            fs.size = (nfs * 4 + 63) & ~63u;
            fs.program = gpu_alloc(fs.size, GX2_SHADER_PROGRAM_ALIGNMENT);
            if (fs.program) {
                memcpy(fs.program, fs_code, nfs * 4);
                DCFlushRange(fs.program, fs.size);
                GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, fs.program, fs.size);
            } else ok = 0;
            fs.numDivisors = ndiv;
            fs.divisors[0] = div0;
            fs.divisors[1] = div1;
        }

        GX2VertexShader vs;
        memset(&vs, 0, sizeof vs);
        uint32_t *regs = (uint32_t *)&vs.regs;
        for (int i = 0; i < 52; i++) regs[i] = le32(vs_regs + 4 * i);
        vs.hasStreamOut = le32(vs_regs + 52 * 4);
        for (int i = 0; i < 4; i++) vs.streamOutStride[i] = le32(vs_regs + 53 * 4 + 4 * i);
        vs.size = (nvs * 4 + 63) & ~63u;
        vs.program = gpu_alloc(vs.size, GX2_SHADER_PROGRAM_ALIGNMENT);
        vs.mode = GX2_SHADER_MODE_UNIFORM_REGISTER;
        GX2PixelShader ps;
        memset(&ps, 0, sizeof ps);
        uint32_t *pregs = (uint32_t *)&ps.regs;
        for (int i = 0; i < 41; i++) pregs[i] = le32(ps_regs + 4 * i);
        ps.size = (nps * 4 + 63) & ~63u;
        ps.program = gpu_alloc(ps.size, GX2_SHADER_PROGRAM_ALIGNMENT);
        ps.mode = GX2_SHADER_MODE_UNIFORM_REGISTER;
        if (!vs.program || !ps.program) ok = 0;
        else {
            memcpy(vs.program, vs_code, nvs * 4);
            memcpy(ps.program, ps_code, nps * 4);
            DCFlushRange(vs.program, vs.size);
            DCFlushRange(ps.program, ps.size);
            GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, vs.program, vs.size);
            GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, ps.program, ps.size);
        }
        // Without a target of its own a case draws into an 8x8 one that is not read back.
        if ((custom && (!w || !h)) || !color_bytes(format) ||
            (tile != GX2_TILE_MODE_LINEAR_ALIGNED && tile != GX2_TILE_MODE_TILED_1D_THIN1 &&
             tile != GX2_TILE_MODE_TILED_2D_THIN1))
            ok = 0;
        if (ok && !ensure_target(&cb, &packed, w ? w : 8, h ? h : 8, format, tile)) ok = 0;
        c.target = &cb;
        c.vs = &vs;
        c.geometry = 0;
        memset(&c.msaa, 0, sizeof c.msaa);

        // The ops run in display lists, split at each OP_SYNC. dump keeps their words for the result.
        static int hung;
        static uint32_t dump[LIST_BYTES / 4], segments[64];
        uint32_t status = ok ? hung ? 2 : 0 : 3, dumped = 0, nsegments = 0;
        if (ok && !hung) {
            memset(cb.surface.image, 0xCD, cb.surface.imageSize);
            DCFlushRange(cb.surface.image, cb.surface.imageSize);
            GX2Invalidate(GX2_INVALIDATE_MODE_CPU | GX2_INVALIDATE_MODE_COLOR_BUFFER, cb.surface.image,
                          cb.surface.imageSize);
            for (uint32_t pos = 0, used = 0, first = 1; ok && !hung && (first || pos < nops); pos += used, first = 0) {
                // GX2 writes display lists through the write-gather pipe: drop cached lines, never flush them.
                DCInvalidateRange(list, LIST_BYTES);
                GX2BeginDisplayListEx(list, LIST_BYTES, FALSE);
                used = 0;
                if (first) {
                    GX2SetColorBuffer(&cb, GX2_RENDER_TARGET_0);
                    GX2SetViewport(0, 0, cb.surface.width, cb.surface.height, 0, 1);
                    GX2SetScissor(0, 0, cb.surface.width, cb.surface.height);
                    GX2SetFetchShader(&fs);
                    GX2SetVertexShader(&vs);
                    GX2SetPixelShader(&ps);
                }
                for (; ok && pos + used < nops && le32(ops + 4 * (pos + used)) != OP_SYNC;) {
                    uint32_t step = 0;
                    ok = run_op(&c, ops + 4 * (pos + used), &step, nops - pos - used);
                    used += step;
                }
                if (pos + used < nops) used++;
                const int last = pos + used >= nops;
                if (last) {
                    GX2SetStreamOutEnable(FALSE);
                    GX2SetRasterizerClipControl(TRUE, TRUE);
                    GX2SetPrimitiveRestartIndex(0xFFFFFFFF);
                    GX2Invalidate(GX2_INVALIDATE_MODE_COLOR_BUFFER, cb.surface.image, cb.surface.imageSize);
                }
                const uint32_t bytes = GX2EndDisplayList(list);
                DCInvalidateRange(list, LIST_BYTES);
                const uint32_t start = dumped;
                for (uint32_t i = 0; i < bytes / 4 && dumped < LIST_BYTES / 4; i++) dump[dumped++] = list[i];
                if (nsegments < 64) segments[nsegments++] = dumped - start;
                if (!ok) {
                    LOG("%s %u %s: bad op", name, n, case_name);
                    status = 3;
                    break;
                }
                GX2CallDisplayList(list, bytes);
                const BOOL done = GX2DrawDone();
                hung = !done;
                if (!done) {
                    status = 2;
                    LOG("GX2DrawDone timed out, skipping the remaining draws");
                }
            }
        }
        GX2Surface linear = {0};
        if (ok && !hung && tile != GX2_TILE_MODE_LINEAR_ALIGNED) {
            // GX2 resolves require tiled targets. Read them through a separate linear copy.
            init_surface(&linear, w, h, format, GX2_SURFACE_USE_TEXTURE, GX2_TILE_MODE_LINEAR_ALIGNED);
            if (!linear.image) {
                status = 3;
                ok = 0;
            } else {
                DCInvalidateRange(linear.image, linear.imageSize);
                GX2CopySurface(&cb.surface, 0, 0, &linear, 0, 0);
                if (!GX2DrawDone()) {
                    hung = 1;
                    status = 2;
                }
            }
        }
        // Resolves, copies and geometry draws replace the application's render state.
        if (!hung && (tile != GX2_TILE_MODE_LINEAR_ALIGNED || c.geometry)) {
            GX2SetupContextStateEx(ctx, TRUE);
            GX2SetContextState(ctx);
            set_fixed_state();
            if (!GX2DrawDone()) {
                hung = 1;
                status = 2;
            }
        }
        GX2Surface *output = linear.image ? &linear : &cb.surface;
        if (ok) DCInvalidateRange(output->image, output->imageSize);
        for (uint32_t i = 0; i < nslots; i++)
            if (c.mem[i]) DCInvalidateRange(c.mem[i], (c.size[i] + 63) & ~63u);

        static const uint8_t zero_pixel[16];
        uint8_t head[12];
        put_le32(head, status);
        put_le32(head + 4, w);
        put_le32(head + 8, h);
        int written = fwrite(head, 1, 12, out) == 12;
        // A failed case may have no target of its size, so it writes zeros.
        if (w && h && ok && !hung) {
            copy_color(output, packed);
            written &= fwrite(packed, 1, w * h * 16, out) == w * h * 16;
        } else if (w && h) {
            for (uint32_t i = 0; i < w * h; i++) written &= fwrite(zero_pixel, 1, 16, out) == 16;
        }
        uint32_t total = 0;
        for (uint32_t i = 0; i < nread && ok; i++) total += le32(reads + 12 * i + 8);
        put_le32(head, total);
        fwrite(head, 1, 4, out);
        for (uint32_t i = 0; i < nread && ok; i++) {
            const uint32_t slot = le32(reads + 12 * i), off = le32(reads + 12 * i + 4),
                           bytes = le32(reads + 12 * i + 8);
            fwrite(c.mem[slot] + off, 1, bytes, out);
        }
        static const uint8_t zeros[4];
        fwrite(zeros, 1, -total & 3, out);
        write_words(out, fs.program, gx2_fetch_words, 0);
        write_words(out, dump, dumped, 1);
        write_words(out, segments, nsegments, 1);
        // The slots, then the fetch, vertex and pixel programs and the target.
        uint32_t addresses[MAX_SLOTS + 4];
        void *objects[4] = {fs.program, vs.program, ps.program, cb.surface.image};
        for (uint32_t i = 0; i < nslots + 4; i++) {
            void *p = i < nslots ? c.mem[i] : objects[i - nslots];
            addresses[i] = p ? OSEffectiveToPhysical((uint32_t)p) : 0;
        }
        write_words(out, addresses, nslots + 4, 1);
        if (!written) {
            LOG("%s: write failed at case %u", name, n);
            r->bad = 1;
        }

        if (linear.image) MEMFreeToDefaultHeap(linear.image);
        if (fs.program) MEMFreeToDefaultHeap(fs.program);
        if (vs.program) MEMFreeToDefaultHeap(vs.program);
        if (ps.program) MEMFreeToDefaultHeap(ps.program);
        for (uint32_t i = 0; i < nslots; i++)
            if (c.mem[i]) MEMFreeToDefaultHeap(c.mem[i]);
        memset(c.mem, 0, sizeof c.mem);
        if (status == 2 && !timeouts++) LOG("%s %u %s: first GPU timeout", name, n, case_name);
        if (n % 16 == 0) {
            fflush(out);
            LOG("%s %u/%u %s", name, n, ncases, case_name);
        }
    }
    const int closed = fclose(out) == 0;
    free_target(&cb, packed);
    if (list) MEMFreeToDefaultHeap(list);
    if (c.raw) MEMFreeToDefaultHeap(c.raw);
    return closed && !r->bad;
}

static int run_suite(const char *name) {
    char path[256];
    snprintf(path, sizeof path, DIR "%s.suite", name);
    Reader r = {0};
    r.data = read_file(path, &r.size);
    if (!r.data) {
        LOG("cannot read %s", path);
        return 0;
    }
    const uint32_t crc = crc32(r.data, r.size);
    const uint8_t *magic = take(&r, 4);
    const uint32_t version = next(&r);
    int ok = 0;
    if (!magic || memcmp(magic, "GX2S", 4)) LOG("%s: bad header", name);
    else if (version == 1) ok = run_alu_suite(name, &r, crc);
    else if (version == 2) ok = run_tex_suite(name, &r, crc);
    else if (version == 3) ok = run_vtx_suite(name, &r, crc);
    else LOG("%s: suite version %u", name, version);
    free(r.data);
    LOG("suite %s %s", name, ok ? "written" : "truncated");
    return ok;
}

int main(void) {
    WHBProcInit();
    WHBLogUdpInit();
    if (!WHBGfxInit()) {
        LOG("WHBGfxInit failed");
        LOG("DONE");
        WHBProcShutdown();
        return 1;
    }
    ctx = gpu_alloc(sizeof(GX2ContextState), GX2_CONTEXT_STATE_ALIGNMENT);
    GX2SetupContextStateEx(ctx, TRUE);
    GX2SetContextState(ctx);
    set_fixed_state();
    GX2InitSampler(&sampler, GX2_TEX_CLAMP_MODE_CLAMP, GX2_TEX_XY_FILTER_MODE_POINT);

    verts = gpu_alloc(4 * sizeof(Vertex), 256);
    static const float corners[4][2] = {{-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
    for (int i = 0; i < 4; i++) {
        Vertex v = {{corners[i][0], corners[i][1], 0, 1}, {(corners[i][0] + 1) / 2, (corners[i][1] + 1) / 2, 0, 0}};
        verts[i] = v;
    }
    DCFlushRange(verts, 4 * sizeof(Vertex));
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_ATTRIBUTE_BUFFER, verts, 4 * sizeof(Vertex));
    make_vs();
    make_fetch();

    uint32_t size;
    char *list = (char *)read_file(DIR "run.txt", &size);
    if (!list) LOG("cannot read " DIR "run.txt");
    else {
        list = realloc(list, size + 1);
        list[size] = 0;
        for (char *line = strtok(list, "\r\n"); line; line = strtok(NULL, "\r\n"))
            if (*line) run_suite(line);
        free(list);
    }
    LOG("DONE");

    SYSLaunchMenu();
    while (WHBProcIsRunning()) OSSleepTicks(OSMillisecondsToTicks(16));
    WHBGfxShutdown();
    WHBProcShutdown();
    return 0;
}
