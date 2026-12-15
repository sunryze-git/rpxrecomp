#pragma once
// Orders a flushed batch: sample copies (crops) move to the earliest draw boundary their images allow, so
// draws to the same attachments that only a crop separated record in one rendering scope.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace gx2::vk {

// Images are compared by address only.
struct PlanDraw {
    uint16_t attachment_idx{};
    std::span<const void *const> writes, reads;
};

// A copy from one image to another, queued while recording draw before_draw.
struct PlanCrop {
    size_t before_draw{};
    const void *from{}, *to{};
};

struct PlanStep {
    enum class Kind : uint8_t { Crops, Draws } kind{};
    // Crops index crop_order; Draws index the draws.
    size_t first{}, count{};
    uint16_t attachment_idx{};
};

struct Plan {
    std::vector<PlanStep> steps;
    // Indices into the crops, in execution order.
    std::vector<size_t> crop_order;
    // The draw boundary each crop runs at.
    std::vector<size_t> boundary;
};

namespace plan_detail {
inline bool holds(std::span<const void *const> images, const void *image) {
    return std::ranges::find(images, image) != images.end();
}
// Whether a crop has to stay after the draw.
inline bool after(const PlanDraw &draw, const PlanCrop &crop) {
    return holds(draw.writes, crop.from) || holds(draw.writes, crop.to) || holds(draw.reads, crop.to);
}
// Whether a crop has to stay after an earlier one.
inline bool after(const PlanCrop &earlier, const PlanCrop &crop) {
    return earlier.to == crop.from || earlier.to == crop.to || earlier.from == crop.to;
}
} // namespace plan_detail

// Crops must come in recording order, with before_draw not decreasing. Reuses plan's storage.
inline void plan_submission(std::span<const PlanDraw> draws, std::span<const PlanCrop> crops, Plan &plan) {
    plan.steps.clear();
    plan.crop_order.clear();
    plan.boundary.assign(crops.size(), 0);
    for (size_t i = 0; i < crops.size(); ++i) {
        const auto &crop = crops[i];
        size_t lowest = 0;
        for (size_t p = 0; p < i; ++p)
            if (plan_detail::after(crops[p], crop)) lowest = std::max(lowest, plan.boundary[p]);
        size_t at = std::min(crop.before_draw, draws.size());
        while (at > lowest && !plan_detail::after(draws[at - 1], crop)) --at;
        plan.boundary[i] = at;
        // Insertion keeps recording order among crops at one boundary.
        auto pos = plan.crop_order.end();
        while (pos != plan.crop_order.begin() && plan.boundary[*(pos - 1)] > at) --pos;
        plan.crop_order.insert(pos, i);
    }
    size_t next_crop = 0;
    for (size_t draw = 0; draw <= draws.size(); ++draw) {
        const size_t first = next_crop;
        while (next_crop < crops.size() && plan.boundary[plan.crop_order[next_crop]] == draw) ++next_crop;
        if (next_crop != first) plan.steps.push_back({PlanStep::Kind::Crops, first, next_crop - first, 0});
        if (draw == draws.size()) break;
        const uint16_t att = draws[draw].attachment_idx;
        auto *last = plan.steps.empty() ? nullptr : &plan.steps.back();
        if (last && last->kind == PlanStep::Kind::Draws && last->attachment_idx == att) ++last->count;
        else plan.steps.push_back({PlanStep::Kind::Draws, draw, 1, att});
    }
}

} // namespace gx2::vk
