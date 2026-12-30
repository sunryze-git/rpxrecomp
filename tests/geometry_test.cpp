// display_geometry.h layout maths: single screen centred, two screens side by side.
#include "display_geometry.h"
#include <cstdio>
#include <cstdlib>

static int failures;
#define CHECK(c)                                                    \
    do {                                                            \
        if (!(c)) {                                                 \
            std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); \
            failures++;                                             \
        }                                                           \
    } while (0)

int main() {
    auto tv_only = display::screen_layout({1280, 720}, {0, 0}, 1920, 1200);
    CHECK(tv_only.tv.w == 1920 && tv_only.tv.h == 1080);
    CHECK(tv_only.tv.x == 0 && tv_only.tv.y == 60);

    auto drc_only = display::screen_layout({0, 0}, {854, 480}, 800, 800);
    CHECK(drc_only.drc.w == 800 && drc_only.drc.h == 449);
    CHECK(drc_only.drc.x == 0 && drc_only.drc.y == 175);

    auto both = display::screen_layout({1280, 720}, {854, 480}, 2000, 600);
    CHECK(both.tv.y >= 0 && both.drc.y >= 0);
    CHECK(both.tv.x + both.tv.w + display::kScreenGap == both.drc.x);

    // The GamePad first: left of the TV side by side, above it when stacked.
    auto swapped = display::screen_layout({1280, 720}, {854, 480}, 2000, 600, display::Arrangement::SideBySide, true);
    CHECK(swapped.drc.x + swapped.drc.w + display::kScreenGap == swapped.tv.x);
    auto stacked = display::screen_layout({1280, 720}, {854, 480}, 800, 1200, display::Arrangement::Stacked, true);
    CHECK(stacked.drc.y + stacked.drc.h + display::kScreenGap == stacked.tv.y);
    CHECK(stacked.drc.x >= 0 && stacked.tv.x >= 0 && stacked.tv.x + stacked.tv.w <= 800);

    // A smaller GamePad keeps its aspect ratio, and the pair still fits and fills the window.
    auto small =
        display::screen_layout({1280, 720}, {854, 480}, 2000, 600, display::Arrangement::SideBySide, false, 0.5);
    CHECK(std::abs(small.drc.w * 2 - small.tv.w) <= 2);
    CHECK(std::abs(small.drc.w * 480 - small.drc.h * 854) <= 854);
    CHECK(small.drc.x + small.drc.w <= 2000 && small.tv.h <= 600);
    CHECK(small.tv.x + small.tv.w + display::kScreenGap == small.drc.x);
    CHECK(small.tv.w > both.tv.w); // the TV grows into the room the GamePad gave up
    auto full =
        display::screen_layout({1280, 720}, {854, 480}, 2000, 600, display::Arrangement::SideBySide, false, 1.0);
    CHECK(full.tv.w == both.tv.w && full.drc.w == both.drc.w);

    // RECOMP_OUTPUT_FILTER names, in the order of the setting's values.
    CHECK(display::parse_filter("nearest") == display::Filter::Nearest);
    CHECK(display::parse_filter("sharp-bilinear") == display::Filter::SharpBilinear);
    CHECK(display::parse_filter("fsr") == display::Filter::Fsr && int(display::Filter::Fsr) == 4);
    CHECK(!display::parse_filter("FSR") && !display::parse_filter(""));
    CHECK(display::parse_antialias("off") == display::Antialias::Off);
    CHECK(display::parse_antialias("fxaa") == display::Antialias::Fxaa && !display::parse_antialias("smaa"));
    CHECK(!display::Picture{}.finishes() && display::Picture{.contrast = 1.1f}.finishes());

    std::printf(failures ? "geometry_test: %d failure(s)\n" : "geometry_test: ok\n", failures);
    return failures != 0;
}
