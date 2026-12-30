#include "gx2_vk_prewarm.h"
#include "host_cores.h"
#include "platform.h"
#include <bit>
#include <cstdio>
#include <fstream>
#include <future>
#include <unistd.h>

namespace gx2::vk {
namespace {
constexpr uint32_t magic = 0x47585037; // GXP7 adds the capture kernels
constexpr size_t max_words = (512u << 20) / sizeof(uint32_t);
constexpr size_t max_stage_words = (4u << 20) / sizeof(uint32_t);

template<typename S, typename F>
bool transfer_state(S &state, F &io) {
    io(state.color_count, state.logic, state.depth, state.stencil, state.samples, state.primitive, state.remap_z,
       state.clamp_z, state.provoking_last, state.sample_shading, state.alpha_test, state.sample_mask,
       state.alpha_to_coverage, state.vs_soft_border, state.ps_textures);
    for (auto &color : state.colors) {
        io(color.format, color.mask, color.blend_enable);
        for (auto &value : color.blend) io(value);
    }
    return io.good();
}

template<typename D, typename V, typename F>
bool transfer_vs_stage(D &digest, V &vertex, F &io) {
    for (auto &value : digest) io(value);
    auto &v = vertex.reflection;
    io(v.caps.built_in_components, v.caps.declared_varying_components, v.caps.uses_clip_distance);
    io.vector(v.varyings, 32, [&](auto &item) { io(item.param, item.semantic, item.location); });
    io.vector(vertex.spirv, max_stage_words, [&](auto &item) { io(item); });
    return io.good();
}

template<typename D, typename P, typename F>
bool transfer_ps_stage(D &digest, P &fragment, F &io) {
    for (auto &value : digest) io(value);
    auto &p = fragment.reflection;
    io(p.caps.built_in_components, p.caps.declared_varying_components, p.caps.uses_dual_source_blend,
       p.caps.uses_sample_shading, p.caps.uses_alpha_test);
    io.vector(p.inputs, 32, [&](auto &item) { io(item.semantic, item.location, item.numeric, item.interpolation); });
    io.vector(p.outputs, 16, [&](auto &item) { io(item.guest_cb_slot, item.location, item.index, item.numeric); });
    io.vector(fragment.spirv, max_stage_words, [&](auto &item) { io(item); });
    return io.good();
}

struct Encoder {
    std::vector<uint32_t> words;
    bool valid = true;
    template<typename... T>
    void operator()(const T &...values) {
        (words.push_back(uint32_t(values)), ...);
    }
    template<typename T, typename F>
    void vector(const T &values, size_t limit, F fields) {
        if (values.size() > limit) {
            valid = false;
            return;
        }
        (*this)(values.size());
        for (const auto &value : values) fields(value);
    }
    bool good() const { return valid; }
};

struct Decoder {
    std::span<const uint32_t> words;
    bool valid = true;
    template<typename T>
    void read(T &value) {
        if (words.empty()) {
            valid = false;
            return;
        }
        if constexpr (std::is_same_v<T, bool>) valid &= words.front() <= 1;
        value = T(words.front());
        words = words.subspan(1);
    }
    template<typename... T>
    void operator()(T &...values) {
        (read(values), ...);
    }
    template<typename T, typename F>
    void vector(T &values, size_t limit, F fields) {
        uint32_t count = 0;
        read(count);
        if (count > limit || count > words.size()) {
            valid = false;
            return;
        }
        values.resize(count);
        for (auto &value : values) fields(value);
    }
    bool good() const { return valid; }
};

bool valid_spirv(const std::vector<uint32_t> &words) { return words.size() >= 5 && words.front() == 0x07230203; }

bool valid_recipe(const WarmPipelineRecipe &recipe) {
    const auto &s = recipe.key.state;
    if (s.ps_textures > PsTextureMode::MinorAxis || s.color_count > s.colors.size() || s.logic > 255 ||
        s.primitive > VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP || !std::has_single_bit(uint32_t(s.samples)) ||
        s.samples > VK_SAMPLE_COUNT_8_BIT ||
        (s.stencil != VK_FORMAT_UNDEFINED && (s.stencil != s.depth || s.depth == VK_FORMAT_D16_UNORM)))
        return false;
    if (s.color_count != recipe.fragment.reflection.attachment_count()) return false;
    for (unsigned i = 0; i < s.color_count; ++i) {
        const auto &c = s.colors[i];
        if (c.mask > 15 || c.blend[2] > 4 || c.blend[5] > 4) return false;
        for (unsigned j : {0, 1, 3, 4})
            if (c.blend[j] > 20) return false;
    }
    return valid_spirv(recipe.vertex.spirv) && valid_spirv(recipe.fragment.spirv);
}
}

PipelineArchive::PipelineArchive(const Device &device, uint64_t title) {
    std::filesystem::path base = latte_cache_directory();
    if (base.empty()) return;
    std::string id = pipeline_cache_uuid_hex(device.properties);
    id += "-" + std::to_string(device.properties.vendorID) + "-" + std::to_string(device.properties.deviceID);
    id += "-" GX2_EMITTER_ID;
    id += device.fast_pipeline_link ? "-gpl" : "-mono";
    if (device.eds3_mask()) id += "-d" + std::to_string(device.eds3_mask());
    if (device.shader_demote) id += "-dm";
    if (device.float_controls2) id += "-fc";
    if (device.cmd_push_descriptor_set) id += "-pd";
    id += device.push_registers ? "-rp" : "-rs";
    if (fast_shader_math()) id += "-fm";
    if (exact_multiply_add()) id += "-em";
    id += "-" + std::to_string(title);
    path = base / "vulkan" / (id + ".recipes");
}

class PipelinePrefetch {
public:
    std::filesystem::path path;
    std::future<ArchiveContents> contents;
};

void PipelineArchive::prefetch(Device &device, uint64_t title) {
    try {
        PipelineArchive archive(device, title);
        if (!archive.enabled()) return;
        auto job = std::make_shared<PipelinePrefetch>();
        job->path = archive.path;
        // The worker owns only the resolved path. Destroying an unused future
        // joins it even when device construction fails or no raster is created.
        job->contents = std::async(std::launch::async, [archive = std::move(archive)] {
            host_cores::use_all();
            auto contents = archive.load();
            contents.prepared = archive.load_prepared();
            return contents;
        });
        device.prefetch.store(std::move(job));
    } catch (const std::exception &) {
        // Prefetch is optional. The raster can still load synchronously.
    }
}

std::optional<ArchiveContents> PipelineArchive::take_prefetched(Device &device) const {
    // The system's root process starts its renderer before the title does, and leaves the title's archive.
    auto job = device.prefetch.load();
    if (job && job->path == path && device.prefetch.compare_exchange_strong(job, nullptr)) {
        try {
            return job->contents.get();
        } catch (const std::exception &) {
            // Retry on the caller with the normal loader's error handling.
        }
    }
    return std::nullopt;
}

ArchiveContents PipelineArchive::load() const {
    if (!enabled()) return {};
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file) return {};
    const auto bytes = file.tellg();
    if (bytes < 56 || bytes > std::streamoff(max_words * sizeof(uint32_t)) || bytes % 4) return {};
    std::vector<uint32_t> words(bytes / 4);
    file.seekg(0);
    if (!file.read(reinterpret_cast<char *>(words.data()), bytes)) return {};
    const auto payload = std::span(words).subspan(8);
    const auto digest = hash_spirv_words(payload);
    if (!std::equal(digest.begin(), digest.end(), words.begin())) return {};
    Decoder reader{payload};
    uint32_t version, abi_version, vs_count, ps_count, recipe_count, capture_count;
    reader(version, abi_version, vs_count, ps_count, recipe_count, capture_count);
    if (!reader.good() || version != magic || abi_version != abi::kShaderAbiVersion || vs_count > limit ||
        ps_count > limit || recipe_count > limit || capture_count > capture_limit)
        return {};
    std::vector<std::pair<StageDigest, TranslatedVs>> vs_table(vs_count);
    for (auto &[stage_digest, vs] : vs_table) {
        if (!transfer_vs_stage(stage_digest, vs, reader) || !valid_spirv(vs.spirv)) return {};
        vs.spirv_hash = hash_spirv_words(vs.spirv);
        vs.has_spirv_hash = true;
    }
    std::vector<std::pair<StageDigest, TranslatedPs>> ps_table(ps_count);
    for (auto &[stage_digest, ps] : ps_table) {
        if (!transfer_ps_stage(stage_digest, ps, reader) || !valid_spirv(ps.spirv)) return {};
        ps.spirv_hash = hash_spirv_words(ps.spirv);
        ps.has_spirv_hash = true;
    }
    ArchiveContents result;
    result.recipes.resize(recipe_count);
    for (auto &recipe : result.recipes) {
        uint32_t vs_idx = 0, ps_idx = 0;
        reader(vs_idx, ps_idx);
        if (!reader.good() || vs_idx >= vs_count || ps_idx >= ps_count) return {};
        if (!transfer_state(recipe.key.state, reader)) return {};
        recipe.key.vertex = vs_table[vs_idx].first;
        recipe.key.fragment = ps_table[ps_idx].first;
        recipe.vertex = vs_table[vs_idx].second;
        recipe.fragment = ps_table[ps_idx].second;
        if (!valid_recipe(recipe)) return {};
    }
    result.captures.resize(capture_count);
    for (auto &spirv : result.captures) {
        reader.vector(spirv, max_stage_words, [&](auto &item) { reader(item); });
        if (!reader.good() || !valid_spirv(spirv)) return {};
    }
    if (!reader.words.empty()) return {};
    return result;
}

bool PipelineArchive::store(std::span<const WarmPipelineRecipe> recipes,
                            std::span<const std::vector<uint32_t>> captures) const {
    if (!enabled() || (recipes.empty() && captures.empty())) return true;
    if (recipes.size() > limit || captures.size() > capture_limit) return false;
    std::vector<const WarmPipelineRecipe *> vs_table, ps_table;
    std::map<StageDigest, std::vector<uint32_t>> vs_map, ps_map;
    std::vector<std::pair<uint32_t, uint32_t>> indices;
    indices.reserve(recipes.size());
    for (const auto &recipe : recipes) {
        uint32_t vi = UINT32_MAX;
        auto &v_bucket = vs_map[recipe.key.vertex];
        for (uint32_t cand : v_bucket) {
            if (vs_table[cand]->vertex.spirv == recipe.vertex.spirv &&
                vs_table[cand]->vertex.reflection == recipe.vertex.reflection) {
                vi = cand;
                break;
            }
        }
        if (vi == UINT32_MAX) {
            vi = static_cast<uint32_t>(vs_table.size());
            vs_table.push_back(&recipe);
            v_bucket.push_back(vi);
        }
        uint32_t pi = UINT32_MAX;
        auto &p_bucket = ps_map[recipe.key.fragment];
        for (uint32_t cand : p_bucket) {
            if (ps_table[cand]->fragment.spirv == recipe.fragment.spirv &&
                ps_table[cand]->fragment.reflection == recipe.fragment.reflection) {
                pi = cand;
                break;
            }
        }
        if (pi == UINT32_MAX) {
            pi = static_cast<uint32_t>(ps_table.size());
            ps_table.push_back(&recipe);
            p_bucket.push_back(pi);
        }
        indices.emplace_back(vi, pi);
    }
    Encoder writer;
    writer(magic, abi::kShaderAbiVersion, vs_table.size(), ps_table.size(), recipes.size(), captures.size());
    for (const auto *recipe : vs_table) {
        if (!transfer_vs_stage(recipe->key.vertex, recipe->vertex, writer) || writer.words.size() > max_words - 8)
            return false;
    }
    for (const auto *recipe : ps_table) {
        if (!transfer_ps_stage(recipe->key.fragment, recipe->fragment, writer) || writer.words.size() > max_words - 8)
            return false;
    }
    for (size_t i = 0; i < recipes.size(); ++i) {
        writer(indices[i].first, indices[i].second);
        if (!transfer_state(recipes[i].key.state, writer) || writer.words.size() > max_words - 8) return false;
    }
    for (const auto &spirv : captures) {
        writer.vector(spirv, max_stage_words, [&](auto &item) { writer(item); });
        if (!writer.good() || writer.words.size() > max_words - 8) return false;
    }
    const auto digest = hash_spirv_words(writer.words);
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) return false;
    std::string tmp = path.string() + ".XXXXXX";
    int fd = mkstemp(tmp.data());
    if (fd < 0) return false;
    if (auto *file = fdopen(fd, "wb")) {
        const bool wrote =
            fwrite(digest.data(), sizeof(uint32_t), digest.size(), file) == digest.size() &&
            fwrite(writer.words.data(), sizeof(uint32_t), writer.words.size(), file) == writer.words.size();
        if (fclose(file) == 0 && wrote && platform::replace_file(tmp.c_str(), path.string().c_str())) return true;
    } else close(fd);
    std::remove(tmp.c_str());
    return false;
}
}

void gx2::prefetch_shaders(vk::Device &device, uint64_t title) { vk::PipelineArchive::prefetch(device, title); }
