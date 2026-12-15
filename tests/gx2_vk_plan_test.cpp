// gx2_vk_plan.h: crops move ahead of draws they do not depend on, and the draws around them merge.
#include "gx2_vk_plan.h"
#include <cstdio>

using namespace gx2::vk;
using Kind = PlanStep::Kind;

static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static int images[8];
static const void *const target = &images[0], *const source = &images[1], *const copy = &images[2],
                         *const other = &images[3], *const texture = &images[4];
static const void *const writes_target[] = {target}, *const writes_source[] = {source},
                         *const writes_copy[] = {copy}, *const reads_copy[] = {copy},
                         *const reads_texture[] = {texture};

static bool step(const Plan &plan, size_t i, Kind kind, size_t first, size_t count) {
    return i < plan.steps.size() && plan.steps[i].kind == kind && plan.steps[i].first == first &&
           plan.steps[i].count == count;
}

int main() {
    Plan plan;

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
        const PlanDraw draws[] = {{0, writes_target, {}}, {1, writes_copy, {}}, {1, writes_copy, {}}, {0, writes_copy, {}}};
        plan_submission(draws, {}, plan);
        CHECK(plan.steps.size() == 3);
        CHECK(step(plan, 0, Kind::Draws, 0, 1) && plan.steps[0].attachment_idx == 0);
        CHECK(step(plan, 1, Kind::Draws, 1, 2) && plan.steps[1].attachment_idx == 1);
        CHECK(step(plan, 2, Kind::Draws, 3, 1) && plan.steps[2].attachment_idx == 0);
        const PlanCrop late[] = {{4, copy, source}};
        plan_submission(draws, late, plan);
        CHECK(plan.steps.size() == 4 && step(plan, 3, Kind::Crops, 0, 1));
    }

    if (failures) return 1;
    std::printf("gx2_vk_plan_test: ok\n");
}
