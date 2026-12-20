#pragma once
#include "gx2_vk_pipeline.h"
#include <filesystem>
#include <optional>

namespace gx2::vk {
using StageDigest = std::array<uint32_t,8>;

struct WarmPipelineKey {
    StageDigest vertex, fragment;
    PipelineState state;
    auto operator<=>(const WarmPipelineKey &) const = default;
};

struct WarmPipelineRecipe {
    WarmPipelineKey key;
    TranslatedVs vertex;
    TranslatedPs fragment;
};

class PipelineArchive {
    std::filesystem::path path;
public:
    static constexpr size_t limit = 4096;
    PipelineArchive(const Device &, uint64_t title);
    static void prefetch(Device &, uint64_t title);
    std::optional<std::vector<WarmPipelineRecipe>> take_prefetched(Device &) const;
    bool enabled() const { return !path.empty(); }
    std::vector<WarmPipelineRecipe> load() const;
    void store(std::span<const WarmPipelineRecipe>) const;
};
}
