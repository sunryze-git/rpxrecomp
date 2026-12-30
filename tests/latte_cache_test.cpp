#include "gx2_vk_prewarm.h"
#include "gx2_vk_raster.h"
#include <cassert>
#include <functional>
#include <random>

namespace {
// The vertex and fetch shader and the triangle that main() of latte_gpu_test sets up.
constexpr uint32_t vs = 0x1000, ps = 0x1200, fs = 0x1400, positions = 0x2000;
constexpr uint32_t target = 0x10000, texels = 0x20000;
// A linear 32x32 surface has a pitch of 64.
constexpr uint32_t kSurfaceBytes = 0x2000;
constexpr unsigned kVariants = 24;
constexpr uint32_t kWrap = 0, kEdge = 2 | (2 << 3), kBorder = 6 | (6 << 3) | (3 << 22);

void word(uint32_t address, uint32_t value) { std::memcpy(current_process().mem + address, &value, 4); }
uint32_t bits(float v) { return std::bit_cast<uint32_t>(v); }

gx2::Surface rgba(uint32_t address, uint32_t format = 0x1a) {
    gx2::Surface s{};
    s.image = address;
    s.dim = s.mip_levels = s.depth = s.tile_mode = 1;
    s.width = s.height = 32;
    s.format = format;
    gx2::calc_surface(s);
    return s;
}

// Red is value in the left half and value + 1 in the right one.
void fill(uint32_t address, uint8_t value) {
    const auto s = rgba(address);
    for (uint32_t i = 0; i < s.image_size / 4; ++i) word(address + 4 * i, value + (i % s.pitch >= 16));
}
uint32_t variant(unsigned i) { return texels + kSurfaceBytes * i; }
uint8_t shade(unsigned i) { return uint8_t(10 + 10 * i); }

// Samples textures 0 to count-1 left of the image, so that wrapping reads the right half and clamping the left one.
// The red of texture i goes to channel i%4 of color i/4. The last texture shares its sampler with the one before.
uint32_t sampling_shader(unsigned count) {
    const unsigned colors = (count + 3) / 4;
    std::vector<uint32_t> words{4, (8u << 26) | (2u << 18), 8, (1u << 23) | ((count - 1) << 10)};
    for (unsigned i = 0; i < colors; ++i)
        words.insert(words.end(), {i | ((2 + i) << 15), ((i + 1 == colors ? 0x28u : 0x27u) << 23) |
                                                            (i + 1 == colors ? 1u << 21 : 0) | 0x688u});
    words.resize(8);
    // MOV R1.xy, -0.25
    words.insert(words.end(),
                 {253u | (248u << 13), (0x19u << 7) | (1u << 4) | (1u << 21), 253u | (248u << 13) | (1u << 31),
                  (0x19u << 7) | (1u << 4) | (1u << 21) | (1u << 29), bits(-0.25f), 0});
    words.resize(16);
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t select = (0xfffu & ~(7u << 3 * (i % 4))) << 9, sampler = std::min(i, count - 2);
        words.insert(words.end(), {0x10u | (i << 8) | (1u << 16), (2 + i / 4) | select | (0xfu << 28),
                                   (sampler << 15) | (1u << 23) | (4u << 26) | (4u << 29), 0});
    }
    for (unsigned i = 0; i < words.size(); ++i) word(ps + 4 * i, words[i]);
    return uint32_t(words.size() * 4);
}

struct BindingRig {
    static constexpr unsigned kTextures = 8, kCells = 64;
    using Pixel = std::array<uint8_t, kTextures>;
    gx2::vk::Recorder recorder;
    gx2::vk::Resources resources;
    gx2::vk::Raster raster;
    gx2::ShaderRegisters regs{};
    gx2::State state;
    uint32_t borders[64]{};
    uint64_t gen = 1;
    bool per_slot = true;
    // What each texture reads, unless a case overrides it.
    std::array<uint8_t, kVariants> shades{};
    std::array<unsigned, kTextures> bound{};
    std::vector<std::pair<unsigned, Pixel>> expected;

    // With structures the draws look like those of the GX2 host functions, which have no borders.
    explicit BindingRig(gx2::vk::Device &device, bool structures = false)
        : recorder(device), resources(device, recorder), raster(device, recorder, resources) {
        regs.fs_size = 32;
        regs.vs_size = 16;
        regs.ps_size = sampling_shader(kTextures);
        regs.vs[16] = 1;
        regs.regs_gen = 1;
        regs.ps_borders = borders;
        state.shader_regs = &regs;
        state.vertex_shader = vs;
        state.fetch_shader = fs;
        state.pixel_shader = ps;
        if (structures) {
            constexpr uint32_t vertex = 0x4000, pixel = 0x4100, fetch = 0x4200;
            for (uint32_t i = 0; i < 52; ++i) st32(vertex + 4 * i, regs.vs[i]);
            for (uint32_t i = 0; i < 41; ++i) st32(pixel + 4 * i, regs.ps[i]);
            st32(vertex + 0xd0, regs.vs_size);
            st32(vertex + 0xd4, vs);
            st32(pixel + 0xa4, regs.ps_size);
            st32(pixel + 0xa8, ps);
            st32(fetch + 8, regs.fs_size);
            st32(fetch + 12, fs);
            state.shader_regs = nullptr;
            state.vertex_shader = vertex;
            state.pixel_shader = pixel;
            state.fetch_shader = fetch;
        }
        state.attrib_buffers[0] = {positions, 24, 8};
        for (unsigned i = 0; i < 2; ++i) {
            state.color_set[i] = true;
            state.color_buffers[i].surface = rgba(target + kSurfaceBytes * i);
            state.textures_gen[i] = state.samplers_gen[i] = gen;
            std::ranges::fill(state.texture_slot_gen[i], gen);
            std::ranges::fill(state.sampler_slot_gen[i], gen);
        }
        state.viewport[2] = state.viewport[3] = 32;
        state.targets_gen = state.program_gen = state.draw_state_gen = state.vbs_gen = gen;
        for (unsigned i = 0; i < kVariants; ++i) {
            shades[i] = shade(i);
            fill(variant(i), shades[i]);
        }
        for (unsigned i = 0; i < kTextures; ++i) {
            auto &t = state.pixel_textures[i];
            t.view_num_mips = t.view_num_slices = 1;
            t.component_map = 0x00010203;
            state.pixel_texture_set[i] = true;
            state.pixel_samplers[i][0] = kEdge;
        }
        resources.begin_batch();
        // A first upload ends reuse, so sample every variant once.
        for (unsigned first = 0; first < kVariants; first += kTextures) {
            for (unsigned i = 0; i < kTextures; ++i) texture(i, first + i);
            draw(0);
        }
        for (unsigned i = 0; i < kTextures; ++i) texture(i, i);
        draw(0);
        draw(0);
    }
    void changed(uint64_t (&stage)[2], uint64_t (&slots)[2][16], unsigned slot) {
        stage[1] = ++gen;
        slots[1][slot] = per_slot ? gen : 0;
    }
    void texture_changed(unsigned slot) { changed(state.textures_gen, state.texture_slot_gen, slot); }
    void sampler_changed(unsigned slot) { changed(state.samplers_gen, state.sampler_slot_gen, slot); }
    void texture(unsigned slot, unsigned v) {
        bound[slot] = v;
        state.pixel_textures[slot].surface = rgba(variant(v));
        texture_changed(slot);
    }
    void sampler(unsigned slot, uint32_t mode) {
        state.pixel_samplers[slot][0] = mode;
        sampler_changed(slot);
    }
    void border(unsigned slot, uint8_t red) {
        borders[4 * slot] = bits(red / 255.f);
        for (unsigned i = 0; i < 16; ++i) sampler_changed(i);
    }
    Pixel sampled() const {
        Pixel out{};
        for (unsigned i = 0; i < kTextures; ++i) {
            const unsigned s = std::min(i, kTextures - 2);
            const uint32_t mode = state.pixel_samplers[s][0];
            out[i] = mode == kBorder ? uint8_t(std::lround(std::bit_cast<float>(borders[4 * s]) * 255))
                                     : uint8_t(shades[bound[i]] + (mode == kWrap));
        }
        return out;
    }
    void draw(unsigned cell, const Pixel &pixel) {
        state.scissor[0] = cell % 8 * 4;
        state.scissor[1] = cell / 8 * 4;
        state.scissor[2] = state.scissor[3] = 4;
        state.draw_state_gen = ++gen;
        raster.draw(state, 4, 3, 0, 0, 0, 1);
        std::erase_if(expected, [&](const auto &e) { return e.first == cell; });
        expected.emplace_back(cell, pixel);
    }
    void draw(unsigned cell) { draw(cell, sampled()); }
    std::vector<std::vector<uint8_t>> read() {
        raster.flush();
        std::vector<std::vector<uint8_t>> out;
        for (unsigned i = 0; i < 2; ++i)
            out.push_back(recorder.readback(resources.color(state.color_buffers[i].surface).image));
        return out;
    }
    void check(const char *what) {
        const auto pixels = read();
        for (const auto &[cell, want] : expected)
            for (unsigned y = 0; y < 4; ++y)
                for (unsigned x = 0; x < 4; ++x)
                    for (unsigned i = 0; i < kTextures; ++i) {
                        const uint8_t got = pixels[i / 4][4 * ((cell / 8 * 4 + y) * 32 + cell % 8 * 4 + x) + i % 4];
                        if (got == want[i]) continue;
                        std::fprintf(stderr, "%s: cell %u texture %u read %u, expected %u\n", what, cell, i, got,
                                     want[i]);
                        assert(false);
                    }
        expected.clear();
        resources.end_batch();
        resources.begin_batch();
    }
};

// Moves every binding but reports only some of them. The textures that follow are the ones the draw looked up.
void resolved_uses(gx2::vk::Device &device) {
    BindingRig rig(device);
    const auto count = [&](const std::function<void()> &report, bool samplers) {
        for (unsigned i = 0; i < rig.kTextures; ++i) {
            rig.texture(i, i);
            rig.sampler(i, kEdge);
        }
        rig.draw(0);
        rig.draw(0);
        for (unsigned i = 0; i < rig.kTextures; ++i) {
            if (samplers) rig.state.pixel_samplers[i][0] = kWrap;
            else rig.state.pixel_textures[i].surface.image = variant(i + rig.kTextures);
        }
        report();
        rig.raster.draw(rig.state, 4, 3, 0, 0, 0, 1);
        const auto pixels = rig.read();
        uint32_t fresh = 0;
        for (unsigned i = 0; i < rig.kTextures; ++i) {
            const uint8_t got = pixels[i / 4][i % 4], old = shade(i),
                          next = samplers ? old + 1 : shade(i + rig.kTextures);
            assert(got == old || got == next);
            fresh |= uint32_t(got == next) << i;
        }
        rig.expected.clear();
        return fresh;
    };
    for (unsigned i = 0; i < rig.kTextures; ++i) assert(count([&] { rig.texture_changed(i); }, false) == 1u << i);
    assert(count([&] { rig.sampler_changed(3); }, true) == 1u << 3);
    assert(count([&] { rig.sampler_changed(6); }, true) == 3u << 6);
    // Without slot generations a changed stage looks up all of its textures.
    rig.per_slot = false;
    assert(count([&] { rig.texture_changed(3); }, false) == 0xff);
    assert(count([&] { rig.sampler_changed(3); }, true) == 0xff);
    rig.resources.end_batch();
}

void changed_bindings(gx2::vk::Device &device, bool per_slot) {
    BindingRig rig(device);
    rig.per_slot = per_slot;
    if (!per_slot) {
        std::ranges::fill(rig.state.texture_slot_gen[1], 0);
        std::ranges::fill(rig.state.sampler_slot_gen[1], 0);
    }
    rig.sampler(2, kBorder);
    for (unsigned i = 0; i < 4; ++i) {
        rig.border(2, uint8_t(200 + i));
        rig.draw(i);
        rig.texture(i, 8 + i);
        rig.draw(4 + i);
    }
    rig.sampler(6, kWrap);
    rig.draw(8);
    rig.sampler(6, kBorder);
    rig.border(6, 99);
    rig.draw(9);
    rig.check("samplers");

    std::mt19937 random(83);
    for (unsigned round = 0; round < 8; ++round) {
        for (unsigned cell = 0; cell < rig.kCells; ++cell) {
            const unsigned slot = random() % rig.kTextures, op = random() % 16;
            if (op < 9) rig.texture(slot, random() % kVariants);
            if (op == 9 || op == 10) rig.sampler(slot, std::array{kWrap, kEdge, kBorder}[random() % 3]);
            if (op == 11) rig.border(slot, uint8_t(random() % 256));
            if (op == 12) rig.recorder.flush_descriptors();
            if (op == 13) {
                // New texels under a binding that did not change.
                const unsigned v = rig.bound[slot];
                const auto s = rig.state.pixel_textures[slot].surface;
                rig.shades[v] = uint8_t(10 + (rig.shades[v] + 7) % 240);
                fill(s.image, rig.shades[v]);
                rig.resources.invalidate(s.image, s.image_size);
            }
            if (op == 14) rig.texture(random() % rig.kTextures, random() % kVariants);
            rig.draw(cell);
        }
        rig.check("random bindings");
    }

    // Texture 5 reads the first texel of the color that the draws write, which is what texture 0 last left there.
    // A snapshot only has to hold the texels around the scissor, so these draws stay in that cell.
    for (unsigned i = 0; i < rig.kTextures; ++i) rig.sampler(i, kEdge);
    rig.texture(0, 0);
    rig.draw(0);
    rig.state.pixel_textures[5].surface = rig.state.color_buffers[0].surface;
    rig.texture_changed(5);
    uint8_t first = rig.shades[0];
    for (unsigned i = 1; i < 16; ++i) {
        rig.texture(0, i);
        for (unsigned n = 0; n <= i % 3; ++n) {
            if (n) rig.texture(3, i + n);
            auto pixel = rig.sampled();
            pixel[5] = first;
            rig.draw(0, pixel);
            first = pixel[0];
        }
        rig.check("feedback");
    }

    // Reading the target as RG16 converts it, which submits the queued draws while the draw is being built.
    rig.texture(5, 5);
    for (unsigned i = 1; i < 8; ++i) {
        rig.texture(0, i);
        rig.texture(1, i);
        rig.draw(0);
        rig.draw(2 * i);
        rig.raster.take_counts();
        rig.state.pixel_textures[4].surface = rgba(target, 0x0f);
        rig.texture_changed(4);
        auto pixel = rig.sampled();
        pixel[4] = rig.shades[i];
        rig.draw(2 * i + 1, pixel);
        assert(rig.raster.take_counts().flushes);
        rig.texture(4, i);
    }
    rig.check("submission inside a draw");
    rig.resources.end_batch();
}

// A draw looks for its program only when a texture it reads changes its view class.
void reused_programs(gx2::vk::Device &device, bool structures) {
    BindingRig rig(device, structures);
    unsigned cell = 0;
    const auto draw = [&](unsigned lookups, const BindingRig::Pixel &pixel, const char *what) {
        rig.raster.take_counts();
        rig.draw(cell++, pixel);
        const auto counts = rig.raster.take_counts();
        if (counts.program_lookups != lookups)
            std::fprintf(stderr, "%s: %u program lookups, expected %u\n", what, unsigned(counts.program_lookups),
                         lookups);
        assert(counts.program_lookups == lookups);
        return counts.programs;
    };
    auto &textures = rig.state.pixel_textures;
    for (unsigned i = 0; i < rig.kTextures; ++i) {
        rig.texture(i, 8 + i);
        draw(0, rig.sampled(), "same class");
    }
    // A unit that the shader does not read.
    textures[12].surface = rgba(variant(0), 0x11a);
    rig.state.pixel_texture_set[12] = true;
    rig.texture_changed(12);
    draw(0, rig.sampled(), "unread unit");

    // Another class, which stays while other units change, and back. The shades survive the 3D view.
    textures[3].surface.dim = 2;
    gx2::calc_surface(textures[3].surface);
    rig.texture_changed(3);
    assert(draw(1, rig.sampled(), "3D") == 1);
    rig.texture(4, 1);
    draw(0, rig.sampled(), "next to a 3D view");
    rig.texture(3, 2);
    assert(!draw(1, rig.sampled(), "2D again"));

    // The bits of a small integer are a denormal, which the target stores as zero.
    textures[5].surface = rgba(variant(5), 0x11a);
    rig.texture_changed(5);
    auto pixel = rig.sampled();
    pixel[5] = 0;
    assert(draw(1, pixel, "integer") == 1);
    rig.texture(5, 3);
    draw(1, rig.sampled(), "normalized again");

    // An unbound unit reads zero.
    rig.state.pixel_texture_set[6] = false;
    rig.texture_changed(6);
    pixel = rig.sampled();
    pixel[6] = 0;
    draw(1, pixel, "unbound");
    rig.state.pixel_texture_set[6] = true;
    rig.texture(6, 4);
    draw(1, rig.sampled(), "bound again");

    // The class of a depth format depends on more than its descriptor, so such a draw always looks.
    textures[7].surface = rgba(variant(7), 0x80e);
    rig.texture_changed(7);
    draw(1, rig.sampled(), "depth");
    rig.expected.pop_back();
    rig.texture(0, 5);
    draw(1, rig.sampled(), "next to a depth format");
    rig.expected.pop_back();
    rig.texture(7, 6);
    draw(1, rig.sampled(), "color again");
    rig.texture(7, 7);
    draw(0, rig.sampled(), "same class again");

    // The same draw state with another texture, whether or not the stage data names the textures.
    for (uint32_t mode : {kEdge, kBorder}) {
        if (structures && mode == kBorder) continue;
        rig.sampler(1, mode);
        rig.draw(cell);
        for (unsigned v = 9; v < 12; ++v) {
            rig.texture(0, v);
            rig.raster.draw(rig.state, 4, 3, 0, 0, 0, 1);
            rig.expected.back().second = rig.sampled();
        }
        ++cell;
    }
    rig.check("reused programs");
    rig.resources.end_batch();
}
}

void check_binding_reuse(gx2::vk::Device &device) {
    resolved_uses(device);
    for (bool structures : {false, true}) reused_programs(device, structures);
    for (bool per_slot : {true, false}) changed_bindings(device, per_slot);
}

void check_pipeline_archive(gx2::vk::Device &device) {
    using namespace gx2::vk;
    PipelineArchive archive(device, 1);
    PipelineArchive another_title(device, 2);
    assert(archive.enabled() && another_title.load().recipes.empty());

    WarmPipelineRecipe recipe{};
    recipe.key.vertex[0] = 7;
    recipe.key.fragment[0] = 16;
    recipe.key.state.primitive = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    recipe.key.state.remap_z = true;
    recipe.key.state.samples = VK_SAMPLE_COUNT_4_BIT;
    recipe.key.state.sample_mask = ~5u;
    recipe.vertex.spirv = recipe.fragment.spirv = {0x07230203, 0x00010500, 0, 1, 0};
    const std::vector<std::vector<uint32_t>> captures{{0x07230203, 0x00010500, 0, 2, 0},
                                                      {0x07230203, 0x00010500, 0, 3, 0}};
    assert(archive.store(std::span(&recipe, 1), captures));
    std::vector<WarmPipelineRecipe> overflow(PipelineArchive::limit + 1);
    assert(!archive.store(overflow));
    const std::vector<std::vector<uint32_t>> many_captures(PipelineArchive::capture_limit + 1, captures[0]);
    assert(!archive.store(std::span(&recipe, 1), many_captures));
    const auto contents = archive.load();
    const auto &loaded = contents.recipes;
    assert(contents.captures == captures);
    assert(loaded.size() == 1 && loaded[0].key == recipe.key);
    assert(loaded[0].vertex.spirv == recipe.vertex.spirv && loaded[0].fragment.spirv == recipe.fragment.spirv);
    assert(loaded[0].vertex.has_spirv_hash && loaded[0].fragment.has_spirv_hash);
    // A title can reach stream-out before its first graphics pipeline.
    PipelineArchive captures_only(device, 9);
    assert(captures_only.store({}, captures));
    assert(captures_only.load().captures == captures && captures_only.load().recipes.empty());
    assert(another_title.load().recipes.empty());

    PipelineArchive::prefetch(device, 1);
    auto hit = archive.take_prefetched(device);
    assert(hit && hit->recipes.size() == 1 && hit->recipes.front().key == recipe.key);
    assert(!archive.take_prefetched(device));
    PipelineArchive::prefetch(device, 1);
    assert(!another_title.take_prefetched(device));
    assert(archive.take_prefetched(device));
    PipelineArchive::prefetch(device, 2);
    auto miss = another_title.take_prefetched(device);
    assert(miss && miss->recipes.empty());

    // The deduplicated archive holds many recipes that share a few stages.
    PipelineArchive dedup_archive(device, 3);
    std::vector<WarmPipelineRecipe> many;
    many.reserve(120);
    for (uint32_t i = 0; i < 120; ++i) {
        WarmPipelineRecipe r{};
        const uint32_t vs_id = i % 4u;
        const uint32_t ps_id = (i / 4u) % 4u;
        r.key.vertex[0] = uint8_t(10 + vs_id);
        r.key.fragment[0] = uint8_t(20 + ps_id);
        r.key.state.primitive = (i & 1u) ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST : VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        r.key.state.remap_z = (i & 2u) != 0;
        r.key.state.color_count = 1;
        r.key.state.colors[0].format = VK_FORMAT_R8G8B8A8_UNORM;
        r.key.state.colors[0].mask = uint8_t(1 + (i % 15u));
        r.fragment.reflection.outputs.push_back({0, 0, 0, gx2::abi::NumericClass::Float});
        r.vertex.spirv = {0x07230203u, 0x00010500u, 0u, 1u + vs_id, 0u};
        r.fragment.spirv = {0x07230203u, 0x00010500u, 0u, 100u + ps_id, 0u};
        many.push_back(std::move(r));
    }
    dedup_archive.store(many);
    const auto reloaded = dedup_archive.load().recipes;
    assert(reloaded.size() == many.size());
    for (size_t i = 0; i < many.size(); ++i) {
        assert(reloaded[i].key == many[i].key);
        assert(reloaded[i].vertex.spirv == many[i].vertex.spirv);
        assert(reloaded[i].fragment.spirv == many[i].fragment.spirv);
        assert(reloaded[i].vertex.has_spirv_hash && reloaded[i].fragment.has_spirv_hash);
    }
}

void check_archive_size(gx2::vk::Device &device) {
    using namespace gx2::vk;
    PipelineArchive archive(device, 1);
    // Stages of just under 4 MiB pass 128 MiB with few recipes.
    std::vector<WarmPipelineRecipe> recipes(18);
    for (uint32_t i = 0; i < recipes.size(); ++i) {
        auto &recipe = recipes[i];
        recipe.key.vertex[0] = recipe.key.fragment[0] = i;
        recipe.vertex.spirv.assign((4u << 20) / 4 - 1, i);
        recipe.vertex.spirv[0] = 0x07230203;
        recipe.fragment.spirv = recipe.vertex.spirv;
    }
    assert(archive.store(recipes));
    const auto loaded = archive.load().recipes;
    assert(loaded.size() == recipes.size() && loaded.back().key == recipes.back().key);
    assert(loaded.back().fragment.spirv == recipes.back().fragment.spirv);
}
