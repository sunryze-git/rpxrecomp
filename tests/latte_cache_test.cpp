#include "gx2_vk_prewarm.h"
#include <cassert>

void check_pipeline_archive(gx2::vk::Device &device) {
    using namespace gx2::vk;
    PipelineArchive archive(device,1);
    PipelineArchive another_title(device,2);
    assert(archive.enabled() && another_title.load().recipes.empty());

    WarmPipelineRecipe recipe{};
    recipe.key.vertex[0] = 7;
    recipe.key.fragment[0] = 16;
    recipe.key.state.primitive = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    recipe.key.state.remap_z = true;
    recipe.key.state.samples = VK_SAMPLE_COUNT_4_BIT;
    recipe.key.state.sample_mask = ~5u;
    recipe.vertex.spirv = recipe.fragment.spirv = {0x07230203,0x00010500,0,1,0};
    const std::vector<std::vector<uint32_t>> captures{{0x07230203,0x00010500,0,2,0},{0x07230203,0x00010500,0,3,0}};
    assert(archive.store(std::span(&recipe,1),captures));
    std::vector<WarmPipelineRecipe> overflow(PipelineArchive::limit+1);
    assert(!archive.store(overflow));
    const std::vector<std::vector<uint32_t>> many_captures(PipelineArchive::capture_limit+1,captures[0]);
    assert(!archive.store(std::span(&recipe,1),many_captures));
    const auto contents = archive.load();
    const auto &loaded = contents.recipes;
    assert(contents.captures == captures);
    assert(loaded.size() == 1 && loaded[0].key == recipe.key);
    assert(loaded[0].vertex.spirv == recipe.vertex.spirv && loaded[0].fragment.spirv == recipe.fragment.spirv);
    assert(loaded[0].vertex.has_spirv_hash && loaded[0].fragment.has_spirv_hash);
    // A title can reach stream-out before its first graphics pipeline.
    PipelineArchive captures_only(device,9);
    assert(captures_only.store({},captures));
    assert(captures_only.load().captures == captures && captures_only.load().recipes.empty());
    assert(another_title.load().recipes.empty());

    PipelineArchive::prefetch(device,1);
    auto hit = archive.take_prefetched(device);
    assert(hit && hit->recipes.size() == 1 && hit->recipes.front().key == recipe.key);
    assert(!archive.take_prefetched(device));
    PipelineArchive::prefetch(device,1);
    assert(!another_title.take_prefetched(device));
    assert(!archive.take_prefetched(device));
    PipelineArchive::prefetch(device,2);
    auto miss = another_title.take_prefetched(device);
    assert(miss && miss->recipes.empty());

    // Deduplicated GXP2 archive supports well over 96 recipes sharing stages.
    PipelineArchive dedup_archive(device,3);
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
    PipelineArchive archive(device,1);
    // Stages of just under 4 MiB pass 128 MiB with few recipes.
    std::vector<WarmPipelineRecipe> recipes(18);
    for (uint32_t i = 0; i < recipes.size(); ++i) {
        auto &recipe = recipes[i];
        recipe.key.vertex[0] = recipe.key.fragment[0] = i;
        recipe.vertex.spirv.assign((4u << 20) / 4 - 1,i);
        recipe.vertex.spirv[0] = 0x07230203;
        recipe.fragment.spirv = recipe.vertex.spirv;
    }
    assert(archive.store(recipes));
    const auto loaded = archive.load().recipes;
    assert(loaded.size() == recipes.size() && loaded.back().key == recipes.back().key);
    assert(loaded.back().fragment.spirv == recipes.back().fragment.spirv);
}
