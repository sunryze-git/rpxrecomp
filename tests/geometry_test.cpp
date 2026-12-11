// display_geometry.h layout maths: single screen centred, two screens side by side.
#include "display_geometry.h"
#include <cstdio>

static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

int main() {
    auto tv_only = display::screen_layout({1280, 720}, {0, 0}, 1920, 1200, 1.0f);
    CHECK(tv_only.tv.w == 1920 && tv_only.tv.h == 1080);
    CHECK(tv_only.tv.x == 0 && tv_only.tv.y == 60);

    auto drc_only = display::screen_layout({0, 0}, {854, 480}, 800, 800, 1.0f);
    CHECK(drc_only.drc.w == 800 && drc_only.drc.h == 449);
    CHECK(drc_only.drc.x == 0 && drc_only.drc.y == 175);

    auto both = display::screen_layout({1280, 720}, {854, 480}, 2000, 600, 1.0f);
    CHECK(both.tv.y >= 0 && both.drc.y >= 0);
    CHECK(both.tv.x + both.tv.w + display::kScreenGap == both.drc.x);

    std::printf(failures ? "geometry_test: %d failure(s)\n" : "geometry_test: ok\n", failures);
    return failures != 0;
}
