#include "gx2_vk_prewarm.h"
#include <bit>
#include <cstdio>
#include <fstream>
#include <unistd.h>

namespace gx2::vk {
namespace {
constexpr uint32_t magic = 0x47585031;
constexpr size_t max_words = (32u << 20) / sizeof(uint32_t);
constexpr size_t max_stage_words = (2u << 20) / sizeof(uint32_t);

template<typename R, typename F>
bool transfer(R &recipe, F &io) {
    auto &key = recipe.key;
    for (auto &value : key.vertex) io(value);
    for (auto &value : key.fragment) io(value);
    auto &state = key.state;
    io(state.color_count,state.logic,state.depth,state.stencil,state.samples,state.primitive,
       state.remap_z,state.clamp_z,state.provoking_last,state.sample_shading);
    for (auto &color : state.colors) {
        io(color.format,color.mask,color.blend_enable);
        for (auto &value : color.blend) io(value);
    }
    auto &v = recipe.vertex.reflection;
    auto &p = recipe.fragment.reflection;
    io(v.caps.built_in_components,v.caps.declared_varying_components,v.caps.uses_clip_distance,
       p.caps.built_in_components,p.caps.declared_varying_components,p.caps.uses_dual_source_blend,p.caps.uses_sample_shading);
    io.vector(v.varyings,32,[&](auto &item) { io(item.param,item.semantic,item.location); });
    io.vector(p.inputs,32,[&](auto &item) { io(item.semantic,item.location,item.numeric,item.interpolation); });
    io.vector(p.outputs,16,[&](auto &item) { io(item.guest_cb_slot,item.location,item.index,item.numeric); });
    io.vector(recipe.vertex.spirv,max_stage_words,[&](auto &item) { io(item); });
    io.vector(recipe.fragment.spirv,max_stage_words,[&](auto &item) { io(item); });
    return io.good();
}

struct Encoder {
    std::vector<uint32_t> words;
    bool valid = true;
    template<typename... T> void operator()(const T &...values) { (words.push_back(uint32_t(values)), ...); }
    template<typename T, typename F> void vector(const T &values, size_t limit, F fields) {
        if (values.size() > limit) { valid = false; return; }
        (*this)(values.size());
        for (const auto &value : values) fields(value);
    }
    bool good() const { return valid; }
};

struct Decoder {
    std::span<const uint32_t> words;
    bool valid = true;
    template<typename T> void read(T &value) {
        if (words.empty()) { valid = false; return; }
        if constexpr (std::is_same_v<T,bool>) valid &= words.front() <= 1;
        value = T(words.front());
        words = words.subspan(1);
    }
    template<typename... T> void operator()(T &...values) { (read(values),...); }
    template<typename T, typename F> void vector(T &values, size_t limit, F fields) {
        uint32_t count = 0;
        read(count);
        if (count > limit || count > words.size()) { valid = false; return; }
        values.resize(count);
        for (auto &value : values) fields(value);
    }
    bool good() const { return valid; }
};

bool valid_recipe(const WarmPipelineRecipe &recipe) {
    const auto &s = recipe.key.state;
    if (s.color_count > s.colors.size() || s.logic > 255 || s.primitive > VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP ||
        !std::has_single_bit(uint32_t(s.samples)) || s.samples > VK_SAMPLE_COUNT_8_BIT) return false;
    if (s.color_count != recipe.fragment.reflection.attachment_count()) return false;
    for (unsigned i = 0; i < s.color_count; ++i) {
        const auto &c = s.colors[i];
        if (c.mask > 15 || c.blend[2] > 4 || c.blend[5] > 4) return false;
        for (unsigned j : {0,1,3,4}) if (c.blend[j] > 20) return false;
    }
    for (const auto *words : {&recipe.vertex.spirv,&recipe.fragment.spirv})
        if (words->size() < 5 || words->front() != 0x07230203) return false;
    return true;
}
}

PipelineArchive::PipelineArchive(const Device &device, uint64_t title) {
    std::filesystem::path base;
    if (const char *override_dir = std::getenv("RECOMP_LATTE_CACHE_DIR")) base = override_dir;
    else if (const char *xdg = std::getenv("XDG_CACHE_HOME"); xdg && *xdg == '/')
        base = std::filesystem::path(xdg)/"rpxrecomp"/"latte";
    else if (const char *home = std::getenv("HOME"); home && *home)
        base = std::filesystem::path(home)/".cache"/"rpxrecomp"/"latte";
    if (base.empty()) return;
    std::string id;
    constexpr char hex[] = "0123456789abcdef";
    for (auto byte : device.properties.pipelineCacheUUID) {
        id += hex[byte >> 4];
        id += hex[byte & 15];
    }
    id += "-" GX2_EMITTER_ID;
    id += device.fast_pipeline_link ? "-gpl-" : "-mono-";
    id += std::to_string(title);
    path = base/"vulkan"/(id+".recipes");
}

std::vector<WarmPipelineRecipe> PipelineArchive::load() const {
    if (!enabled()) return {};
    std::ifstream file(path,std::ios::binary|std::ios::ate);
    if (!file) return {};
    const auto bytes = file.tellg();
    if (bytes < 44 || bytes > std::streamoff(max_words*sizeof(uint32_t)) || bytes%4) return {};
    std::vector<uint32_t> words(bytes/4);
    file.seekg(0);
    if (!file.read(reinterpret_cast<char *>(words.data()),bytes)) return {};
    const auto payload = std::span(words).subspan(8);
    const auto digest = hash_spirv_words(payload);
    if (!std::equal(digest.begin(),digest.end(),words.begin())) return {};
    Decoder reader{payload};
    uint32_t version, abi_version, count;
    reader(version,abi_version,count);
    if (!reader.good() || version != magic || abi_version != abi::kShaderAbiVersion || count > limit) return {};
    std::vector<WarmPipelineRecipe> result(count);
    for (auto &recipe : result)
        if (!transfer(recipe,reader) || !valid_recipe(recipe)) return {};
    if (!reader.words.empty()) return {};
    return result;
}

void PipelineArchive::store(std::span<const WarmPipelineRecipe> recipes) const {
    if (!enabled() || recipes.empty() || recipes.size() > limit) return;
    Encoder writer;
    writer(magic,abi::kShaderAbiVersion,recipes.size());
    for (const auto &recipe : recipes)
        if (!transfer(recipe,writer) || writer.words.size() > max_words-8) return;
    const auto digest = hash_spirv_words(writer.words);
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(),ec);
    if (ec) return;
    std::string tmp = path.string()+".XXXXXX";
    int fd = mkstemp(tmp.data());
    if (fd < 0) return;
    if (auto *file = fdopen(fd,"wb")) {
        const bool wrote = fwrite(digest.data(),sizeof(uint32_t),digest.size(),file) == digest.size() &&
            fwrite(writer.words.data(),sizeof(uint32_t),writer.words.size(),file) == writer.words.size();
        if (fclose(file) == 0 && wrote && std::rename(tmp.c_str(),path.c_str()) == 0) return;
    } else close(fd);
    std::remove(tmp.c_str());
}
}
