#pragma once
#include <SDL3/SDL_rect.h>
#include <algorithm>
#include <cmath>

namespace display {

inline constexpr int kScreenGap = 12;

// How the TV and GamePad pictures share a window: whichever fits larger, or one fixed way.
enum class Arrangement { Auto, SideBySide, Stacked };

struct ScreenLayout {
    SDL_Rect tv, drc; // drawable pixels, measured from the top left
    int pixel_width = 0, pixel_height = 0;
};

inline ScreenLayout screen_layout(SDL_Point tv_size, SDL_Point drc_size, int pixel_width, int pixel_height,
                                  float pixel_density, Arrangement arrangement = Arrangement::Auto) {
    ScreenLayout layout{};
    layout.pixel_width = pixel_width;
    layout.pixel_height = pixel_height;
    bool tv = tv_size.x > 0, drc = drc_size.x > 0;
    if ((!tv && !drc) || pixel_width <= 0 || pixel_height <= 0) return layout;

    auto aspect_height = [](SDL_Point size) { return double(size.y) / size.x; };
    if (!tv || !drc) {
        double ratio = aspect_height(tv ? tv_size : drc_size);
        int w = (int)std::min(double(pixel_width), pixel_height / ratio);
        int h = (int)(w * ratio);
        (tv ? layout.tv : layout.drc) = SDL_Rect{(pixel_width - w) / 2, (pixel_height - h) / 2, w, h};
        return layout;
    }

    // Fit two equal-width panels, keeping each display's own aspect ratio.
    double tv_ratio = aspect_height(tv_size), drc_ratio = aspect_height(drc_size);
    int gap = std::clamp<int>(std::lround(kScreenGap * pixel_density),
                              0, std::min(pixel_width, pixel_height) / 8);
    double row_width = std::min((pixel_width - gap) / 2.0, pixel_height / std::max(tv_ratio, drc_ratio));
    double stack_width = std::min(double(pixel_width), (pixel_height - gap) / (tv_ratio + drc_ratio));
    bool side_by_side = arrangement == Arrangement::Auto ? row_width >= stack_width
                                                          : arrangement == Arrangement::SideBySide;
    int w = (int)(side_by_side ? row_width : stack_width);
    auto rect = [&](double ratio) {
        return SDL_Rect{0, 0, w, (int)(w * ratio)};
    };
    layout.tv = rect(tv_ratio);
    layout.drc = rect(drc_ratio);
    if (side_by_side) {
        layout.tv.x = (pixel_width - 2 * w - gap) / 2;
        layout.drc.x = layout.tv.x + w + gap;
        layout.tv.y = (pixel_height - layout.tv.h) / 2;
        layout.drc.y = (pixel_height - layout.drc.h) / 2;
    } else {
        layout.tv.x = layout.drc.x = (pixel_width - w) / 2;
        layout.tv.y = (pixel_height - layout.tv.h - layout.drc.h - gap) / 2;
        layout.drc.y = layout.tv.y + layout.tv.h + gap;
    }
    return layout;
}

} // namespace display
