#include "gx2_vk_prewarm.h"
#include <cassert>

void check_pipeline_archive(gx2::vk::Device &device) {
    using namespace gx2::vk;
    PipelineArchive archive(device,1);
    PipelineArchive another_title(device,2);
    assert(archive.enabled() && another_title.load().empty());

    WarmPipelineRecipe recipe{};
    recipe.key.vertex[0] = 7;
    recipe.key.fragment[0] = 16;
    recipe.key.state.primitive = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
    recipe.key.state.remap_z = true;
    recipe.key.state.samples = VK_SAMPLE_COUNT_4_BIT;
    recipe.key.state.sample_mask = ~5u;
    recipe.vertex.spirv = recipe.fragment.spirv = {0x07230203,0x00010500,0,1,0};
    archive.store(std::span(&recipe,1));
    std::vector<WarmPipelineRecipe> overflow(PipelineArchive::limit+1);
    archive.store(overflow);
    const auto loaded = archive.load();
    assert(loaded.size() == 1 && loaded[0].key == recipe.key);
    assert(loaded[0].vertex.spirv == recipe.vertex.spirv && loaded[0].fragment.spirv == recipe.fragment.spirv);
    assert(loaded[0].vertex.has_spirv_hash && loaded[0].fragment.has_spirv_hash);
    assert(another_title.load().empty());

    PipelineArchive::prefetch(device,1);
    auto hit = archive.take_prefetched(device);
    assert(hit && hit->size() == 1 && hit->front().key == recipe.key);
    assert(!archive.take_prefetched(device));
    PipelineArchive::prefetch(device,1);
    assert(!another_title.take_prefetched(device));
    assert(!archive.take_prefetched(device));
    PipelineArchive::prefetch(device,2);
    auto miss = another_title.take_prefetched(device);
    assert(miss && miss->empty());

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
    const auto reloaded = dedup_archive.load();
    assert(reloaded.size() == many.size());
    for (size_t i = 0; i < many.size(); ++i) {
        assert(reloaded[i].key == many[i].key);
        assert(reloaded[i].vertex.spirv == many[i].vertex.spirv);
        assert(reloaded[i].fragment.spirv == many[i].fragment.spirv);
        assert(reloaded[i].vertex.has_spirv_hash && reloaded[i].fragment.has_spirv_hash);
    }
}
