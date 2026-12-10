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
    recipe.vertex.spirv = recipe.fragment.spirv = {0x07230203,0x00010500,0,1,0};
    archive.store(std::span(&recipe,1));
    std::vector<WarmPipelineRecipe> overflow(PipelineArchive::limit+1);
    archive.store(overflow);
    const auto loaded = archive.load();
    assert(loaded.size() == 1 && loaded[0].key == recipe.key);
    assert(loaded[0].vertex.spirv == recipe.vertex.spirv && loaded[0].fragment.spirv == recipe.fragment.spirv);
    assert(another_title.load().empty());
}
