// gx2_vk_plan.h: crops move ahead of draws they do not depend on, and the draws around them merge.
// Dead attachment stores and inline resolves follow from what runs after each scope.
#include "gx2_vk_plan.h"
#include <cstdio>
#include <random>

using namespace gx2::vk;
using Kind = PlanStep::Kind;

static int failures;
#define CHECK(c)                                                    \
    do {                                                            \
        if (!(c)) {                                                 \
            std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); \
            failures++;                                             \
        }                                                           \
    } while (0)

static int images[8];
static const void *const target = &images[0], *const source = &images[1], *const copy = &images[2],
                         *const other = &images[3], *const texture = &images[4], *const depth = &images[5],
                         *const msaa = &images[6], *const resolved = &images[7];
static const PlanAccess writes_target[] = {target}, writes_source[] = {source}, writes_copy[] = {copy},
                        reads_copy[] = {copy}, reads_texture[] = {texture}, writes_depth[] = {target, depth},
                        reads_depth[] = {depth}, writes_msaa[] = {msaa, depth}, reads_resolved[] = {resolved};
using Op = PlanCrop::Kind;
static const auto inline_all = [](uint16_t, size_t) { return true; };

static bool step(const Plan &plan, size_t i, Kind kind, size_t first, size_t count) {
    return i < plan.steps.size() && plan.steps[i].kind == kind && plan.steps[i].first == first &&
           plan.steps[i].count == count;
}

// The rule for a boundary, checked against every earlier crop and draw.
static size_t expected_boundary(std::span<const PlanDraw> draws, std::span<const PlanCrop> crops, const Plan &plan,
                                size_t i) {
    size_t lowest = 0;
    for (size_t p = 0; p < i; ++p)
        if (plan_detail::after(crops[p], crops[i])) lowest = std::max(lowest, plan.boundary[p]);
    size_t at = std::min(crops[i].before_draw, draws.size());
    while (at > lowest && !plan_detail::after(draws[at - 1], crops[i])) --at;
    return at;
}

// Random batches, from a few images that depend on each other a lot to more images than the planner tells apart.
static void random_batches() {
    static int pool[2000];
    std::mt19937 random(1);
    const auto below = [&](unsigned n) { return unsigned(random() % n); };
    size_t moved = 0, pinned = 0;
    for (unsigned round = 0; round < 3000; ++round) {
        const unsigned count = std::array{3u, 12u, 60u, 2000u}[round % 4];
        const auto access = [&]() -> PlanAccess {
            if (!below(12)) return nullptr;
            const void *image = &pool[below(count)];
            if (below(2)) return image;
            return {image, 1u << below(3), below(4), below(3), 1 + below(3), 1 + below(2)};
        };
        std::vector<PlanAccess> accesses(400);
        for (auto &a : accesses) a = access();
        const auto some = [&](unsigned most) {
            const unsigned n = below(most + 1);
            return std::span<const PlanAccess>(accesses).subspan(below(unsigned(accesses.size()) - n), n);
        };
        std::vector<PlanDraw> draws(below(40));
        for (size_t d = 0; d < draws.size(); ++d) {
            const bool same = d && below(2);
            draws[d] = {uint16_t(below(3)), same ? draws[d - 1].writes : some(3),
                        same && below(2) ? draws[d - 1].reads : some(5)};
        }
        std::vector<PlanCrop> crops(below(20));
        for (auto &op : crops) {
            // One past the last draw is clamped to it.
            op = {below(unsigned(draws.size()) + 2), access(), access(), Op(below(4)), {}, {}};
            if (!below(3)) op.reads = some(3);
            if (!below(3)) op.writes = some(3);
        }
        std::ranges::stable_sort(crops, {}, &PlanCrop::before_draw);
        Plan plan;
        plan_submission(draws, crops, plan);
        std::vector<size_t> order(crops.size());
        for (size_t i = 0; i < crops.size(); ++i) {
            order[i] = i;
            const size_t want = expected_boundary(draws, crops, plan, i);
            CHECK(plan.boundary[i] == want);
            ++(want < std::min(crops[i].before_draw, draws.size()) ? moved : pinned);
        }
        std::ranges::stable_sort(order, {}, [&](size_t i) { return plan.boundary[i]; });
        CHECK(plan.crop_order == order);
        if (failures) return;
    }
    CHECK(moved > 1000 && pinned > 1000);
}

int main() {
    random_batches();
    Plan plan;

    // An independent dispatch runs before both draws. Any input/output can pin it in place.
    {
        const PlanDraw draws[] = {{0, writes_target, reads_texture}, {0, writes_target, reads_copy}};
        PlanCrop ops[] = {{1, source, other, Op::Compute, reads_depth, writes_copy}};
        plan_submission(draws, ops, plan);
        CHECK(plan.boundary[0] == 0 && step(plan, 1, Kind::Draws, 0, 2));
        ops[0].reads = writes_target;
        plan_submission(draws, ops, plan);
        CHECK(plan.boundary[0] == 1);
        ops[0].reads = {};
        for (auto output : {target, texture}) {
            ops[0].to = output;
            plan_submission(draws, ops, plan);
            CHECK(plan.boundary[0] == 1);
        }
        const PlanCrop chain[] = {{1, target, source},
                                  {1, nullptr, nullptr, Op::Compute, writes_source, writes_copy},
                                  {1, copy, other},
                                  {1, nullptr, source, Op::Clear}};
        plan_submission(draws, chain, plan);
        CHECK(std::ranges::all_of(plan.boundary, [](size_t b) { return b == 1; }));
        CHECK(step(plan, 1, Kind::Crops, 0, 4));
    }
    {
        const PlanAccess ds[] = {{depth, 6, 1, 0}};
        const PlanAccess z{depth, 2, 1, 0}, stencil{depth, 4, 1, 0};
        const PlanDraw draws[] = {{0, ds, {}}, {0, ds, {}}};
        const PlanCrop ops[] = {{1, nullptr, {depth, 6, 1, 1}, Op::Clear},
                                {1, nullptr, {depth, 6, 0, 0}, Op::Clear},
                                {1, nullptr, z, Op::Clear}};
        plan_submission(draws, ops, plan);
        CHECK(plan.boundary[0] == 0 && plan.boundary[1] == 0 && plan.boundary[2] == 1);
        CHECK(plan_discards(plan, draws, ops, 1, z));
        CHECK(!plan_discards(plan, draws, ops, 1, stencil));
        CHECK(!plan_discards(plan, draws, ops, 1, ds[0]));
        CHECK(!plan_discards(plan, draws, ops, 1, {depth, 2, 0, 0}));
        CHECK(!plan_discards(plan, draws, ops, 1, {depth, 2, 1, 1}));
        const PlanCrop read[] = {{1, z, copy, Op::Compute}, {1, nullptr, ds[0], Op::Clear}};
        plan_submission(draws, read, plan);
        CHECK(!plan_discards(plan, draws, read, 0, z));
        CHECK(plan_discards(plan, draws, read, 0, stencil));
    }
    // An attachment and its scaled copy are two names for the same contents.
    {
        const PlanAccess both[] = {target, copy};
        const PlanDraw draws[] = {{0, both, {}}, {1, writes_source, reads_copy}};
        const PlanCrop clear[] = {{2, nullptr, target, Op::Clear, {}, writes_copy}};
        plan_submission(draws, clear, plan);
        CHECK(plan.boundary[0] == 2);
        CHECK(!plan_discards(plan, draws, clear, 0, copy));
        const PlanCrop ops[] = {{1, copy, source}, {1, nullptr, target, Op::Clear, {}, writes_copy}};
        plan_submission(draws, ops, plan);
        CHECK(plan.boundary[0] == 1 && plan.boundary[1] == 1);
        CHECK(!plan_discards(plan, draws, ops, 0, copy));
    }

    // A crop between two draws to one attachment, from an image neither draw touches.
    {
        const PlanDraw draws[] = {{0, writes_target, reads_texture}, {0, writes_target, reads_copy}};
        const PlanCrop crops[] = {{1, source, copy}};
        plan_submission(draws, crops, plan);
        CHECK(plan.steps.size() == 2);
        CHECK(step(plan, 0, Kind::Crops, 0, 1));
        CHECK(step(plan, 1, Kind::Draws, 0, 2));
        CHECK(plan.crop_order.size() == 1 && plan.crop_order[0] == 0);
    }
    // Draw 0 writes the crop's source.
    {
        const PlanDraw draws[] = {{0, writes_source, {}}, {0, writes_source, reads_copy}};
        const PlanCrop crops[] = {{1, source, copy}};
        plan_submission(draws, crops, plan);
        CHECK(plan.steps.size() == 3);
        CHECK(step(plan, 0, Kind::Draws, 0, 1));
        CHECK(step(plan, 1, Kind::Crops, 0, 1));
        CHECK(step(plan, 2, Kind::Draws, 1, 1));
    }
    // Draw 0 samples the crop's destination before the crop replaces it.
    {
        const PlanDraw draws[] = {{0, writes_target, reads_copy}, {0, writes_target, reads_copy}};
        const PlanCrop crops[] = {{1, source, copy}};
        plan_submission(draws, crops, plan);
        CHECK(plan.steps.size() == 3);
        CHECK(step(plan, 1, Kind::Crops, 0, 1));
    }
    // Draw 0 writes the crop's destination.
    {
        const PlanDraw draws[] = {{0, writes_copy, {}}, {0, writes_copy, {}}};
        const PlanCrop crops[] = {{1, source, copy}};
        plan_submission(draws, crops, plan);
        CHECK(plan.steps.size() == 3);
        CHECK(step(plan, 1, Kind::Crops, 0, 1));
    }
    // The second crop copies the first one's result; only the first is free to move.
    {
        const PlanDraw draws[] = {{0, writes_target, {}}, {0, writes_target, {}}, {0, writes_target, {}}};
        const PlanCrop crops[] = {{2, other, source}, {2, source, copy}};
        plan_submission(draws, crops, plan);
        CHECK(plan.steps.size() == 2);
        CHECK(step(plan, 0, Kind::Crops, 0, 2));
        CHECK(plan.crop_order.size() == 2 && plan.crop_order[0] == 0 && plan.crop_order[1] == 1);
        // A draw writing the second crop's source pins both after it, still in order.
        const PlanDraw pinned[] = {{0, writes_target, {}}, {0, writes_source, {}}, {0, writes_target, {}}};
        const PlanCrop reversed[] = {{2, source, copy}, {2, other, source}};
        plan_submission(pinned, reversed, plan);
        CHECK(plan.boundary[0] == 2 && plan.boundary[1] == 2);
        CHECK(plan.crop_order[0] == 0 && plan.crop_order[1] == 1);
    }
    // Independent crops queued at different draws run together before the first draw.
    {
        static int more[2];
        const PlanDraw draws[] = {{0, writes_target, {}}, {0, writes_target, {}}, {0, writes_target, {}}};
        const PlanCrop crops[] = {{1, source, copy}, {2, other, &more[0]}, {2, texture, &more[1]}};
        plan_submission(draws, crops, plan);
        CHECK(plan.steps.size() == 2);
        CHECK(step(plan, 0, Kind::Crops, 0, 3));
        CHECK(step(plan, 1, Kind::Draws, 0, 3));
        CHECK(plan.crop_order[0] == 0 && plan.crop_order[1] == 1 && plan.crop_order[2] == 2);
    }
    // Draws to different attachments stay apart, and a crop after the last draw still runs.
    {
        const PlanDraw draws[] = {
            {0, writes_target, {}}, {1, writes_copy, {}}, {1, writes_copy, {}}, {0, writes_copy, {}}};
        plan_submission(draws, {}, plan);
        CHECK(plan.steps.size() == 3);
        CHECK(step(plan, 0, Kind::Draws, 0, 1) && plan.steps[0].attachment_idx == 0);
        CHECK(step(plan, 1, Kind::Draws, 1, 2) && plan.steps[1].attachment_idx == 1);
        CHECK(step(plan, 2, Kind::Draws, 3, 1) && plan.steps[2].attachment_idx == 0);
        const PlanCrop late[] = {{4, copy, source}};
        plan_submission(draws, late, plan);
        CHECK(plan.steps.size() == 4 && step(plan, 3, Kind::Crops, 0, 1));
    }

    // Draw, clear depth, draw: the first scope's depth is never read again, the last one's is.
    {
        const PlanDraw draws[] = {{0, writes_depth, {}}, {0, writes_depth, {}}};
        const PlanCrop ops[] = {{1, nullptr, depth, Op::Clear}};
        plan_submission(draws, ops, plan);
        CHECK(plan.steps.size() == 3);
        CHECK(step(plan, 0, Kind::Draws, 0, 1) && step(plan, 1, Kind::Crops, 0, 1) && step(plan, 2, Kind::Draws, 1, 1));
        CHECK(plan_discards(plan, draws, ops, 0, depth));
        CHECK(!plan_discards(plan, draws, ops, 0, target));
        CHECK(!plan_discards(plan, draws, ops, 2, depth));
    }
    // A copy of the depth before the clear needs the stored depth.
    {
        const PlanDraw draws[] = {{0, writes_depth, {}}, {0, writes_depth, {}}};
        const PlanCrop ops[] = {{1, depth, copy}, {1, nullptr, depth, Op::Clear}};
        plan_submission(draws, ops, plan);
        CHECK(plan.boundary[0] == 1 && plan.boundary[1] == 1);
        CHECK(plan.crop_order[0] == 0 && plan.crop_order[1] == 1);
        CHECK(!plan_discards(plan, draws, ops, 0, depth));
        // Queued after the clear, the same copy reads the cleared depth instead.
        const PlanCrop later[] = {{1, nullptr, depth, Op::Clear}, {1, depth, copy}};
        plan_submission(draws, later, plan);
        CHECK(plan.crop_order[0] == 0 && plan.crop_order[1] == 1);
        CHECK(plan_discards(plan, draws, later, 0, depth));
    }
    // A scope sampling the depth between the first scope and the clear needs it stored.
    {
        const PlanDraw draws[] = {{0, writes_depth, {}}, {1, writes_copy, reads_depth}, {0, writes_depth, {}}};
        const PlanCrop ops[] = {{2, nullptr, depth, Op::Clear}};
        plan_submission(draws, ops, plan);
        CHECK(plan.boundary[0] == 2);
        CHECK(plan.steps.size() == 4);
        CHECK(step(plan, 1, Kind::Draws, 1, 1));
        CHECK(!plan_discards(plan, draws, ops, 0, depth));
        // The same scopes without the sample can drop the store.
        const PlanDraw unread[] = {{0, writes_depth, {}}, {1, writes_copy, {}}, {0, writes_depth, {}}};
        plan_submission(unread, ops, plan);
        CHECK(plan.boundary[0] == 1);
        CHECK(plan_discards(plan, unread, ops, 0, depth));
    }
    // A clear of an image no draw touches moves to the front and leaves the scope whole.
    {
        const PlanDraw draws[] = {{0, writes_target, {}}, {0, writes_target, {}}};
        const PlanCrop ops[] = {{1, nullptr, other, Op::Clear}};
        plan_submission(draws, ops, plan);
        CHECK(plan.steps.size() == 2 && step(plan, 0, Kind::Crops, 0, 1) && step(plan, 1, Kind::Draws, 0, 2));
    }
    // A multisampled scope resolved, cleared and drawn again: the resolve runs inside the scope.
    {
        const PlanDraw draws[] = {{0, writes_msaa, {}}, {0, writes_msaa, {}}};
        const PlanCrop ops[] = {
            {1, msaa, resolved, Op::Resolve}, {1, nullptr, msaa, Op::Clear}, {1, nullptr, depth, Op::Clear}};
        plan_submission(draws, ops, plan, inline_all);
        CHECK(plan.steps.size() == 3);
        CHECK(plan.inlined[0] && !plan.inlined[1] && !plan.inlined[2]);
        CHECK(plan_discards(plan, draws, ops, 0, msaa));
        CHECK(plan_discards(plan, draws, ops, 0, depth));
        // A resolve the attachments cannot take reads the stored samples.
        plan_submission(draws, ops, plan);
        CHECK(!plan.inlined[0]);
        CHECK(!plan_discards(plan, draws, ops, 0, msaa));
        CHECK(plan_discards(plan, draws, ops, 0, depth));
    }
    // A scope sampling the resolve destination, or a crop before the resolve touching it, keeps it apart.
    {
        const PlanDraw draws[] = {{0, writes_msaa, reads_resolved}, {0, writes_msaa, {}}};
        const PlanCrop ops[] = {{1, msaa, resolved, Op::Resolve}};
        plan_submission(draws, ops, plan, inline_all);
        CHECK(plan.boundary[0] == 1 && !plan.inlined[0]);
        const PlanDraw plain[] = {{0, writes_msaa, {}}, {0, writes_msaa, {}}};
        const PlanCrop copied[] = {{1, msaa, other}, {1, msaa, resolved, Op::Resolve}};
        plan_submission(plain, copied, plan, inline_all);
        CHECK(plan.boundary[1] == 1 && !plan.inlined[1]);
        // can_inline decides whether this resolve is inlined into the scope that draws its source.
        const PlanDraw unrelated[] = {{0, writes_target, {}}, {0, writes_msaa, {}}};
        const PlanCrop resolve[] = {{2, msaa, resolved, Op::Resolve}};
        plan_submission(unrelated, resolve, plan, inline_all);
        CHECK(plan.steps.size() == 2 && plan.inlined[0]);
        plan_submission(unrelated, resolve, plan, [](uint16_t, size_t) { return false; });
        CHECK(!plan.inlined[0]);
    }

    if (failures) return 1;
    std::printf("gx2_vk_plan_test: ok\n");
}
