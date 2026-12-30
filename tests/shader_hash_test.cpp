// Translates every case of the generated conformance suites with the direct emitter and compares a hash of its SPIR-V
// with the committed table. It needs no device and no console results, and it does not say whether the output is right.
//   shader_hash_test TABLE SUITE_DIR [--update]
#include "gx2_shader.h"
#include "gx2_vk_resources.h"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <stdexcept>

namespace abi = gx2::abi;

namespace {

struct Reader {
    std::vector<uint8_t> data;
    size_t pos = 0;
    const uint8_t *take(size_t bytes) {
        if (pos + bytes > data.size()) throw std::runtime_error("truncated suite");
        pos += bytes;
        return data.data() + pos - bytes;
    }
    uint32_t next() {
        uint32_t v;
        std::memcpy(&v, take(4), 4);
        return v;
    }
    std::vector<uint32_t> words(size_t n) {
        std::vector<uint32_t> out(n);
        if (n) std::memcpy(out.data(), take(n * 4), n * 4);
        return out;
    }
};

struct Case {
    std::string name;
    // Everything the emitter made of the case: each module's size and words, or why there is none.
    std::vector<uint32_t> output;

    void add(const std::vector<uint32_t> &spirv, const std::string &error) {
        output.push_back(uint32_t(spirv.size()));
        output.insert(output.end(), spirv.begin(), spirv.end());
        output.insert(output.end(), error.begin(), error.end());
    }
};

// For a driver without the optional features the emitter can use, then for one with them.
std::array<abi::StageCompileOptions, 2> option_sets() {
    abi::StageCompileOptions plain;
    plain.emitter = abi::SpirvEmitter::Direct;
    auto full = plain;
    full.use_demote = full.float_controls2 = full.quad_derivatives = true;
    return {plain, full};
}

// The first driver also lacks shaderClipDistance, so the fragment stage discards what the clip distances cut.
template<class Stage, class Reflection>
void compile(Case &out, const Stage &translated, Reflection Stage::*reflection, uint32_t clips) {
    constexpr bool vertex_stage = std::is_same_v<Stage, gx2::TranslatedVs>;
    Reflection plain;
    for (auto options : option_sets()) {
        const bool full = options.float_controls2;
        options.fragment_clip = !full && clips;
        if (vertex_stage || options.fragment_clip) options.clip_distances = clips;
        if (full) {
            const auto &caps = plain.caps;
            options.omit_soft_border = !plain.textures.empty();
            options.inline_blocks = abi::inline_blocks(caps).mask != 0;
            if (caps.alu_vector_count) options.register_binding = abi::RegisterBinding::Push;
            if (!plain.textures.empty() && plain.textures.size() <= abi::kPushTextureCount)
                options.texture_binding = abi::TextureBinding::PushDescriptors;
        }
        Stage stage = translated;
        gx2::compile_stage(stage, options);
        out.add(stage.spirv, stage.error);
        if (!full) plain = stage.*reflection;
    }
}

std::vector<abi::VaryingDesc> vertex(Case &out, const gx2::VsTranslateInput &input) {
    const auto stage = gx2::translate_vs_glsl(input, false);
    compile(out, stage, &gx2::TranslatedVs::reflection, input.clip_distances);
    return stage.reflection.varyings;
}

void pixel(Case &out, const gx2::PsTranslateInput &input) {
    compile(out, gx2::translate_ps_glsl(input, false), &gx2::TranslatedPs::reflection, input.clip_distances);
}

// Vertex and geometry shaders that write guest memory run as compute kernels.
void capture(Case &out, const gx2::VsTranslateInput &input) {
    const auto translated = gx2::translate_stream_capture_glsl(input, false);
    if (!translated.recipe.active_stream_mask && translated.recipe.error.empty()) return;
    for (const auto &options : option_sets()) {
        auto kernel = translated;
        gx2::compile_stage(kernel, options);
        out.add(kernel.recipe.spirv, kernel.recipe.error);
    }
}

// Versions 1 and 2: pixel shaders behind one fixed vertex shader (tests/conformance/latte.py).
std::vector<Case> pixel_suite(Reader &suite, uint32_t version, uint32_t blob_count, uint32_t case_count) {
    std::vector<gx2::Surface> textures;
    for (uint32_t i = 0; i < blob_count; ++i) {
        if (version == 1) {
            const uint32_t format = suite.next(), width = suite.next(), height = suite.next();
            suite.take(size_t(suite.next()) * 4);
            auto &s = textures.emplace_back();
            s.dim = 1;
            s.format = format;
            s.width = width;
            s.height = height;
            continue;
        }
        auto &s = textures.emplace_back();
        s.dim = suite.next();
        s.format = suite.next();
        suite.take(20);
        suite.take((size_t(suite.next()) + 3) & ~size_t(3));
    }

    // The vertex shader of the conformance runner: R1 to POS0 and PARAM0.
    const uint32_t vs_code[] = {0,
                                0x13u << 23,
                                1 << 15 | 2 << 13,
                                0x27u << 23 | 1 << 3 | 2 << 6 | 3 << 9,
                                1 << 15 | 1 << 13 | 60,
                                0x28u << 23 | 1u << 21 | 1 << 3 | 4 << 6 | 5 << 9};
    std::array<uint32_t, 52> vs_regs{};
    vs_regs[4] = 0xffffff8a;
    const auto varyings =
        gx2::translate_vs_glsl({reinterpret_cast<const uint8_t *>(vs_code), sizeof vs_code, vs_regs.data()}, false)
            .reflection.varyings;

    std::vector<Case> out(case_count);
    for (auto &c : out) {
        c.name = reinterpret_cast<const char *>(suite.take(48));
        suite.take(8); // width and height
        const uint32_t target = suite.next();
        const uint32_t used[2] = {suite.next(), suite.next()};
        std::array<uint32_t, 41> regs{};
        for (unsigned i = 0; i < 6; ++i) regs[i] = suite.next();
        for (unsigned i = 37; i < 40; ++i) regs[i] = suite.next();

        std::array<abi::ViewClass, abi::kMaxTextureUnits> views{};
        auto bind = [&](uint32_t unit, uint32_t texture, uint32_t format_override, uint32_t component_map) {
            gx2::Texture t;
            t.surface = textures.at(texture);
            if (format_override) t.surface.format = format_override;
            auto &view = views.at(unit);
            view = gx2::vk::texture_class(t);
            gx2::vk::apply_cube_rules(view, t.surface.format, true, true);
            view.unorm_shadow_rrrr =
                (t.surface.format == 5 || t.surface.format == 0x11) && t.surface.dim == 1 && !component_map;
        };
        for (unsigned i = 0; version == 1 && i < 2; ++i)
            if (used[i] < textures.size()) bind(i, used[i], 0, 0x00010203);
        for (uint32_t i = 0; version == 2 && i < used[0]; ++i) {
            const auto b = suite.words(8);
            bind(b[0], b[1], b[2], b[7]);
        }
        if (version == 2) suite.take(size_t(used[1]) * 32); // samplers
        const uint32_t count = suite.next();
        const auto code = suite.words(count);

        std::array<uint32_t, abi::kMaxTextureUnits> dims{};
        for (size_t i = 0; i < views.size(); ++i) {
            const bool msaa = views[i].msaa;
            switch (views[i].dim) {
            case abi::ViewDim::D2: dims[i] = msaa ? gx2::kSampler2DMSAARead : gx2::kSampler2D; break;
            case abi::ViewDim::D2Array: dims[i] = msaa ? gx2::kSampler2DArrayMSAA : gx2::kSampler2DArray; break;
            case abi::ViewDim::D3: dims[i] = gx2::kSampler3D; break;
            case abi::ViewDim::Cube: dims[i] = gx2::kSamplerCube; break;
            case abi::ViewDim::CubeArray: dims[i] = gx2::kSamplerCubeArray; break;
            }
        }
        std::array<abi::NumericClass, abi::kMaxColorOutputs> colors{};
        colors[0] = gx2::vk::numeric_class_from_guest(target);
        gx2::PsTranslateInput input{reinterpret_cast<const uint8_t *>(code.data()), count * 4, regs.data()};
        input.vs_varyings = varyings;
        input.sampler_dims = dims.data();
        input.texture_classes = views.data();
        input.color_output_classes = colors.data();
        pixel(c, input);
    }
    return out;
}

// Version 3: vertex, geometry and pixel shaders with the draws around them.
std::vector<Case> draw_suite(Reader &suite, uint32_t blob_count, uint32_t case_count) {
    std::vector<std::pair<const uint8_t *, uint32_t>> blobs;
    for (uint32_t i = 0; i < blob_count; ++i) {
        const uint32_t size = suite.next();
        blobs.emplace_back(suite.take((size_t(size) + 3) & ~size_t(3)), size);
    }
    // Argument words of each operation in tests/conformance/latte.py, from OP_ATTRIB on.
    constexpr uint8_t op_args[] = {0, 5, 5, 8, 6, 1, 7, 2, 1, 1, 4, 3, 3, 2, 9, 2, 2, 2, 2, 0, 2, 2, 3, 0, 9};
    std::vector<Case> out(case_count);
    for (auto &c : out) {
        c.name = reinterpret_cast<const char *>(suite.take(48));
        suite.take(8); // width and height
        const uint32_t slot_count = suite.next(), read_count = suite.next();
        const auto slots = suite.words(size_t(slot_count) * 3);
        suite.take(size_t(read_count) * 12 + 12); // readbacks and divisors
        const uint32_t stream_count = suite.next(), fetch_count = suite.next();
        suite.take((size_t(stream_count) * 8 + fetch_count) * 4);
        const auto vs_regs = suite.words(57);
        const uint32_t vs_count = suite.next();
        const auto vs_code = suite.words(vs_count);
        const auto ps_regs = suite.words(41);
        const uint32_t ps_count = suite.next();
        const auto ps_code = suite.words(ps_count);

        uint32_t primitive = 0, target = 0x122, vs_out = vs_regs[14], clip = 0;
        std::vector<uint32_t> geometry;
        for (uint32_t i = 0, end = suite.next(); i < end;) {
            const uint32_t op = suite.next();
            if (op >= std::size(op_args)) throw std::runtime_error(c.name + ": unknown operation");
            const auto args = suite.words(op_args[op]);
            i += 1 + op_args[op];
            if (op >= 2 && op <= 4 && !primitive) primitive = args[0];
            if (op == 15 && args[0] == 0x2881C) vs_out = args[1];
            if (op == 15 && args[0] == 0x28810) clip = args[1];
            if (op == 21) target = args[0];
            if (op == 24) geometry = args;
        }

        gx2::VsTranslateInput vs{reinterpret_cast<const uint8_t *>(vs_code.data()), vs_count * 4, vs_regs.data()};
        vs.vertex_id = true;
        vs.rectangle = primitive == 0x11;
        vs.points = primitive == 1;
        vs.vertex_point_size = primitive == 1 && geometry.empty() && (vs_out & (1u << 16));
        // PA_CL_VS_OUT_CNTL and PA_CL_CLIP_CNTL, as runtime/latte_render.cpp reads them.
        const bool clip_off = clip & (1u << 16);
        if (geometry.empty() && (vs_out & (3u << 22)) && !(vs_out & (15u << 17))) {
            const unsigned vectors = (vs_out >> 21) & 7;
            const unsigned available = ((vectors & 2) ? 15u : 0u) | ((vectors & 4) ? 240u : 0u);
            const unsigned active = clip_off ? 0u : available & ~(clip & 63u);
            vs.clip_exports = {uint8_t(vs_out & active), uint8_t(vectors), uint8_t((vs_out >> 8) & active & ~vs_out)};
        }
        const unsigned user_planes = clip_off ? 0u : clip & ~(vs_out | vs_out >> 8) & 63u;
        vs.clip_distances = vs.clip_exports.count() + std::popcount(user_planes);
        const auto varyings = vertex(c, vs);
        capture(c, vs);

        // The export and geometry shaders write rings, and the copy shader draws what they left there.
        for (unsigned i = 0; !geometry.empty() && i < 3; ++i) {
            const uint32_t blob = slots.at(3 * geometry[i] + 1);
            auto stage = vs;
            stage.rectangle = stage.points = false;
            stage.code = blobs.at(blob).first;
            stage.size = blobs[blob].second;
            stage.ring_stage = std::array{gx2::RingStage::Export, gx2::RingStage::Geometry, gx2::RingStage::Copy}[i];
            if (stage.ring_stage == gx2::RingStage::Copy) {
                stage.copy_stride = geometry[6];
                vertex(c, stage);
                if (geometry[8] != 0) continue;
                // The renderer draws points as quads or as Vulkan points, depending on their size and the device.
                stage.points = true;
                vertex(c, stage);
                stage.points = false;
                stage.native_points = true;
                vertex(c, stage);
            } else capture(c, stage);
        }

        if (!ps_count) continue;
        std::array<abi::NumericClass, abi::kMaxColorOutputs> colors{};
        colors[0] = gx2::vk::numeric_class_from_guest(target);
        gx2::PsTranslateInput ps{reinterpret_cast<const uint8_t *>(ps_code.data()), ps_count * 4, ps_regs.data()};
        ps.vs_varyings = varyings;
        ps.color_output_classes = colors.data();
        ps.clip_distances = vs.clip_distances;
        pixel(c, ps);
    }
    return out;
}

std::vector<Case> translate_suite(const std::filesystem::path &path) {
    std::ifstream file(path, std::ios::binary);
    Reader suite{{std::istreambuf_iterator<char>(file), {}}};
    if (std::memcmp(suite.take(4), "GX2S", 4)) throw std::runtime_error(path.string() + ": not a suite");
    const uint32_t version = suite.next(), blob_count = suite.next(), case_count = suite.next();
    suite.take(32); // name
    if (version == 3) return draw_suite(suite, blob_count, case_count);
    if (version != 1 && version != 2) throw std::runtime_error(path.string() + ": unknown suite version");
    return pixel_suite(suite, version, blob_count, case_count);
}

// The table is a "suite cases" line for each suite, then one hash per case in suite order.
using Table = std::map<std::string, std::vector<std::string>>;

Table read_table(const char *path) {
    std::ifstream file(path);
    Table table;
    std::string line, suite;
    while (std::getline(file, line)) {
        if (line.empty() || line[0] == '#') continue;
        if (const auto space = line.find(' '); space != line.npos) suite = line.substr(0, space);
        else table[suite].push_back(line);
    }
    return table;
}

}

int main(int argc, char **argv) {
    const bool update = argc == 4 && !std::strcmp(argv[3], "--update");
    if (argc != 3 && !update) {
        std::fprintf(stderr, "usage: shader_hash_test TABLE SUITE_DIR [--update]\n");
        return 2;
    }
    // GCC for ARM64, and Clang everywhere, evaluate the arguments of the emitter's nested calls in the other order,
    // which gives the same program other SPIR-V words than the table's.
#if !defined(__x86_64__) || defined(__clang__)
    std::printf("shader_hash_test: skipping, the table holds the SPIR-V that GCC for x86-64 makes\n");
    return update;
#endif
    Table actual;
    std::map<std::string, std::vector<std::string>> names;
    for (const auto &entry : std::filesystem::directory_iterator(argv[2])) {
        if (entry.path().extension() != ".suite") continue;
        const auto suite = entry.path().stem().string();
        for (const auto &c : translate_suite(entry.path())) {
            char hash[9];
            std::snprintf(hash, sizeof hash, "%08x", gx2::hash_spirv_words(c.output)[0]);
            actual[suite].push_back(hash);
            names[suite].push_back(c.name);
        }
    }

    size_t cases = 0;
    for (const auto &[suite, hashes] : actual) cases += hashes.size();
    if (!cases) {
        std::fprintf(stderr, "shader_hash_test: no cases in %s\n", argv[2]);
        return 1;
    }
    if (update) {
        std::ofstream file(argv[1]);
        file
            << "# SPIR-V hashes of the conformance cases. After an intended change: make -C tests update-shader-hashes\n";
        for (const auto &[suite, hashes] : actual) {
            file << suite << ' ' << hashes.size() << '\n';
            for (const auto &hash : hashes) file << hash << '\n';
        }
        if (!file.flush()) {
            std::fprintf(stderr, "shader_hash_test: cannot write %s\n", argv[1]);
            return 1;
        }
        std::printf("shader_hash_test: wrote %zu cases\n", cases);
        return 0;
    }

    const auto expected = read_table(argv[1]);
    size_t differences = 0;
    for (const auto &[suite, hashes] : expected)
        if (!actual.contains(suite)) {
            std::printf("%s: in the table but not generated\n", suite.c_str());
            ++differences;
        }
    for (const auto &[suite, hashes] : actual) {
        const auto found = expected.find(suite);
        const size_t known = found == expected.end() ? 0 : found->second.size();
        if (known != hashes.size()) {
            std::printf("%s: %zu cases, the table has %zu\n", suite.c_str(), hashes.size(), known);
            ++differences;
        }
        size_t changed = 0;
        for (size_t i = 0; i < std::min(known, hashes.size()); ++i) {
            if (hashes[i] == found->second[i]) continue;
            if (++changed <= 10) std::printf("%s %zu %s: changed\n", suite.c_str(), i, names[suite][i].c_str());
        }
        if (changed > 10) std::printf("%s: %zu more changed\n", suite.c_str(), changed - 10);
        differences += changed;
    }
    if (differences) {
        std::printf("shader_hash_test: the translator's output changed (%zu differences). If that is intended, run\n"
                    "make -C tests update-shader-hashes and say why in the pull request.\n",
                    differences);
        return 1;
    }
    std::printf("shader_hash_test: %zu cases unchanged\n", cases);
}
