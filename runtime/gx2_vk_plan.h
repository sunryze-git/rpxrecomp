#pragma once
// Orders a flushed batch: independent operations between draws move to the earliest draw
// boundary their images allow, so draws to the same attachments that only they separated record in one
// rendering scope. The plan also tells which attachment stores are dead and which resolves can run as
// resolve attachments of the scope before them.
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace gx2::vk {

// A bare resource denotes all its subresources, including buffers used by compute.
struct PlanAccess {
    const void *image;
    uint32_t aspects, mip, layer, levels, layers;
    constexpr PlanAccess(const void *image = nullptr) : PlanAccess(image, ~0u, 0, 0, ~0u, ~0u) {}
    constexpr PlanAccess(const void *image, uint32_t aspects, uint32_t mip, uint32_t layer, uint32_t levels = 1,
                         uint32_t layers = 1)
        : image(image), aspects(aspects), mip(mip), layer(layer), levels(levels), layers(layers) {}
    bool overlaps(const PlanAccess &b) const {
        return image && image == b.image && (aspects & b.aspects) && mip < uint64_t(b.mip) + b.levels &&
               b.mip < uint64_t(mip) + levels && layer < uint64_t(b.layer) + b.layers &&
               b.layer < uint64_t(layer) + layers;
    }
    bool covers(const PlanAccess &b) const {
        return image && image == b.image && !(b.aspects & ~aspects) && mip <= b.mip &&
               uint64_t(mip) + levels >= uint64_t(b.mip) + b.levels && layer <= b.layer &&
               uint64_t(layer) + layers >= uint64_t(b.layer) + b.layers;
    }
};

struct PlanDraw {
    uint16_t attachment_idx{};
    std::span<const PlanAccess> writes, reads;
};

// An operation queued while recording draw before_draw. A copy reads from and writes to, a clear
// replaces every texel of to and has no from, and a resolve reads multisampled from into to.
struct PlanCrop {
    enum class Kind : uint8_t { Copy, Clear, Resolve, Compute };
    size_t before_draw{};
    PlanAccess from{}, to{};
    Kind kind{};
    // Additional dispatch resources or aliases of the destination.
    std::span<const PlanAccess> reads{}, writes{};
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
inline bool holds(std::span<const PlanAccess> images, const PlanAccess &image) {
    return image.image && std::ranges::any_of(images, [&](const auto &a) { return a.overlaps(image); });
}
inline bool writes(const PlanCrop &op, const PlanAccess &a) { return op.to.overlaps(a) || holds(op.writes, a); }
inline bool touches(const PlanCrop &op, const PlanAccess &a) {
    return writes(op, a) || op.from.overlaps(a) || holds(op.reads, a);
}
inline bool replaces(const PlanCrop &op, const PlanAccess &a) {
    return op.kind == PlanCrop::Kind::Clear &&
           (op.to.covers(a) || std::ranges::any_of(op.writes, [&](const auto &out) { return out.covers(a); }));
}
inline bool after(const PlanDraw &earlier, const PlanCrop &op) {
    return std::ranges::any_of(earlier.writes, [&](const auto &a) { return touches(op, a); }) ||
           std::ranges::any_of(earlier.reads, [&](const auto &a) { return writes(op, a); });
}
inline bool after(const PlanCrop &earlier, const PlanCrop &op) {
    return touches(op, earlier.to) || writes(op, earlier.from) || after({0, earlier.writes, earlier.reads}, op);
}

// The latest position that wrote or read each image. Images can share an entry and subresources always do,
// so an entry only bounds where a dependency can be.
class LastUses {
    std::array<uint32_t, 256> written{}, read{};
    static size_t entry(const PlanAccess &a) {
        return size_t(uint64_t(reinterpret_cast<uintptr_t>(a.image)) * 0x9E3779B97F4A7C15ull >> 56);
    }
    static void note(std::array<uint32_t, 256> &uses, const PlanAccess &a, size_t position) {
        if (a.image) uses[entry(a)] = std::max(uses[entry(a)], uint32_t(position));
    }

public:
    void note_writes(std::span<const PlanAccess> images, size_t position) {
        for (const auto &a : images) note(written, a, position);
    }
    void note_reads(std::span<const PlanAccess> images, size_t position) {
        for (const auto &a : images) note(read, a, position);
    }
    void add(const PlanCrop &op, size_t position) {
        note(written, op.to, position);
        note(read, op.from, position);
        note_writes(op.writes, position);
        note_reads(op.reads, position);
    }
    // No use after this position can order op.
    size_t bound(const PlanCrop &op) const {
        uint32_t last = 0;
        const auto reads = [&](const PlanAccess &a) {
            if (a.image) last = std::max(last, written[entry(a)]);
        };
        const auto writes = [&](const PlanAccess &a) {
            if (a.image) last = std::max({last, written[entry(a)], read[entry(a)]});
        };
        reads(op.from);
        writes(op.to);
        std::ranges::for_each(op.reads, reads);
        std::ranges::for_each(op.writes, writes);
        return last;
    }
};

inline bool same_span(std::span<const PlanAccess> a, std::span<const PlanAccess> b) {
    return a.data() == b.data() && a.size() == b.size();
}

// The boundary of each crop: right after the last draw it depends on, but not before an earlier crop it
// depends on.
inline void place_crops(std::span<const PlanDraw> draws, std::span<const PlanCrop> crops, Plan &plan) {
    LastUses draw_uses, crop_uses;
    size_t noted = 0;
    for (size_t i = 0; i < crops.size(); ++i) {
        const auto &crop = crops[i];
        const size_t end = std::min(crop.before_draw, draws.size());
        size_t at = end;
        if (at && !after(draws[at - 1], crop)) {
            // Draws often share their spans. Only the last of a run counts.
            for (; noted < end; ++noted) {
                const auto &draw = draws[noted];
                const bool last = noted + 1 == end;
                if (last || !same_span(draw.writes, draws[noted + 1].writes))
                    draw_uses.note_writes(draw.writes, noted + 1);
                if (last || !same_span(draw.reads, draws[noted + 1].reads)) draw_uses.note_reads(draw.reads, noted + 1);
            }
            at = std::min(at - 1, draw_uses.bound(crop));
            while (at && !after(draws[at - 1], crop)) --at;
        }
        const size_t latest = crop_uses.bound(crop);
        for (size_t p = i; p-- && at < latest;)
            if (plan.boundary[p] > at && after(crops[p], crop)) at = plan.boundary[p];
        plan.boundary[i] = at;
        crop_uses.add(crop, at);
        // Insertion keeps recording order among crops at one boundary.
        auto pos = plan.crop_order.end();
        while (pos != plan.crop_order.begin() && plan.boundary[*(pos - 1)] > at) --pos;
        plan.crop_order.insert(pos, i);
    }
}
} // namespace plan_detail

// Crops must come in recording order, with before_draw not decreasing. can_inline(attachment_idx, crop)
// says whether the attachments of a Draws step can resolve that crop. Reuses plan's storage.
template<class CanInline>
void plan_submission(std::span<const PlanDraw> draws, std::span<const PlanCrop> crops, Plan &plan,
                     CanInline &&can_inline) {
    using namespace plan_detail;
    plan.steps.clear();
    plan.crop_order.clear();
    plan.boundary.resize(crops.size());
    plan.inlined.resize(crops.size());
    std::ranges::fill(plan.inlined, 0);
    if (!crops.empty()) place_crops(draws, crops, plan);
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
                          size_t step, const PlanAccess &image) {
    using namespace plan_detail;
    if (!image.image || std::ranges::none_of(crops, [&](const auto &op) { return replaces(op, image); })) return false;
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
            if (replaces(op, image)) return true;
            if (s == step + 1 && plan.inlined[i]) continue;
            if (touches(op, image)) return false;
        }
    }
    return false;
}

} // namespace gx2::vk
