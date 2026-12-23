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

struct ArchiveContents {
    std::vector<WarmPipelineRecipe> recipes;
    // SPIR-V of the stream-out capture kernels. Their compute pipelines need nothing else.
    std::vector<std::vector<uint32_t>> captures;
};

class PipelineArchive {
    std::filesystem::path path;
public:
    static constexpr size_t limit = 4096, capture_limit = 256;
    PipelineArchive(const Device &, uint64_t title);
    static void prefetch(Device &, uint64_t title);
    std::optional<ArchiveContents> take_prefetched(Device &) const;
    bool enabled() const { return !path.empty(); }
    ArchiveContents load() const;
    // False when the contents could not be saved.
    bool store(std::span<const WarmPipelineRecipe>, std::span<const std::vector<uint32_t>> captures = {}) const;
};
}
