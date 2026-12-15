#pragma once
// Orders a flushed batch: copies, clears and resolves queued between draws move to the earliest draw
// boundary their images allow, so draws to the same attachments that only they separated record in one
// rendering scope. The plan also tells which attachment stores are dead and which resolves can run as
// resolve attachments of the scope before them.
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

// An operation queued while recording draw before_draw. A copy reads from and writes to, a clear
// replaces every texel of to and has no from, and a resolve reads multisampled from into to.
struct PlanCrop {
    enum class Kind : uint8_t { Copy, Clear, Resolve };
    size_t before_draw{};
    const void *from{}, *to{};
    Kind kind{};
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
    // Per crop: a resolve that runs as a resolve attachment of the Draws step right before it.
    std::vector<uint8_t> inlined;
};

namespace plan_detail {
inline bool holds(std::span<const void *const> images, const void *image) {
    return std::ranges::find(images, image) != images.end();
}
inline bool touches(const PlanCrop &crop, const void *image) {
    return image && (crop.from == image || crop.to == image);
}
// Whether a crop has to stay after the draw.
inline bool after(const PlanDraw &draw, const PlanCrop &crop) {
    return (crop.from && holds(draw.writes, crop.from)) || holds(draw.writes, crop.to) || holds(draw.reads, crop.to);
}
// Whether a crop has to stay after an earlier one.
inline bool after(const PlanCrop &earlier, const PlanCrop &crop) {
    return (crop.from && earlier.to == crop.from) || earlier.to == crop.to || (earlier.from && earlier.from == crop.to);
}
} // namespace plan_detail

// Crops must come in recording order, with before_draw not decreasing. can_inline(attachment_idx, crop)
// says whether the attachments of a Draws step can resolve that crop. Reuses plan's storage.
template <class CanInline>
void plan_submission(std::span<const PlanDraw> draws, std::span<const PlanCrop> crops, Plan &plan,
                     CanInline &&can_inline) {
    using namespace plan_detail;
    plan.steps.clear();
    plan.crop_order.clear();
    plan.boundary.assign(crops.size(), 0);
    plan.inlined.assign(crops.size(), 0);
    for (size_t i = 0; i < crops.size(); ++i) {
        const auto &crop = crops[i];
        size_t lowest = 0;
        for (size_t p = 0; p < i; ++p)
            if (after(crops[p], crop)) lowest = std::max(lowest, plan.boundary[p]);
        size_t at = std::min(crop.before_draw, draws.size());
        while (at > lowest && !after(draws[at - 1], crop)) --at;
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
    // A resolve right after the scope that draws its source can run inside that scope, when the scope
    // leaves its destination alone and no crop before it at that boundary needs either image first.
    for (size_t s = 1; s < plan.steps.size(); ++s) {
        const auto &ops = plan.steps[s], &pass = plan.steps[s - 1];
        if (ops.kind != PlanStep::Kind::Crops || pass.kind != PlanStep::Kind::Draws) continue;
        const size_t end = pass.first + pass.count;
        for (size_t k = ops.first; k < ops.first + ops.count; ++k) {
            const size_t i = plan.crop_order[k];
            const auto &op = crops[i];
            if (op.kind != PlanCrop::Kind::Resolve || !holds(draws[end - 1].writes, op.from)) continue;
            bool ok = true;
            for (size_t d = pass.first; ok && d < end; ++d)
                ok = !holds(draws[d].writes, op.to) && !holds(draws[d].reads, op.to);
            for (size_t j = ops.first; ok && j < k; ++j)
                ok = !touches(crops[plan.crop_order[j]], op.from) && !touches(crops[plan.crop_order[j]], op.to);
            plan.inlined[i] = ok && can_inline(pass.attachment_idx, i);
        }
    }
}

inline void plan_submission(std::span<const PlanDraw> draws, std::span<const PlanCrop> crops, Plan &plan) {
    plan_submission(draws, crops, plan, [](uint16_t, size_t) { return false; });
}

// Whether what Draws step `step` leaves in `image` is never read: the next use of the image in the plan
// is a clear, and only resolves running inside the step read it before that.
inline bool plan_discards(const Plan &plan, std::span<const PlanDraw> draws, std::span<const PlanCrop> crops,
                          size_t step, const void *image) {
    using namespace plan_detail;
    if (!image || std::ranges::none_of(crops, [image](const PlanCrop &crop) {
            return crop.kind == PlanCrop::Kind::Clear && crop.to == image;
        })) return false;
    for (size_t s = step + 1; s < plan.steps.size(); ++s) {
        const auto &next = plan.steps[s];
        if (next.kind == PlanStep::Kind::Draws) {
            for (size_t d = next.first; d < next.first + next.count; ++d)
                if (holds(draws[d].writes, image) || holds(draws[d].reads, image)) return false;
            continue;
        }
        for (size_t k = next.first; k < next.first + next.count; ++k) {
            const size_t i = plan.crop_order[k];
            const auto &op = crops[i];
            if (op.kind == PlanCrop::Kind::Clear && op.to == image) return true;
            if (s == step + 1 && plan.inlined[i]) continue;
            if (touches(op, image)) return false;
        }
    }
    return false;
}

} // namespace gx2::vk
