#pragma once
#include <SDL3/SDL_rect.h>
#include <algorithm>
#include <cmath>
#include <iterator>
#include <optional>
#include <string_view>

namespace display {

inline constexpr int kScreenGap = 12;

// How the TV and GamePad pictures share a window: whichever fits larger, or one fixed way.
enum class Arrangement { Auto, SideBySide, Stacked };

// How each picture is resampled to its place in the window, in the order of the setting's values.
enum class Filter { Nearest, Bilinear, SharpBilinear, Bicubic, Fsr };
inline constexpr std::string_view kFilterNames[] = {"nearest", "bilinear", "sharp-bilinear", "bicubic", "fsr"};

inline std::optional<Filter> parse_filter(std::string_view name) {
    for (size_t i = 0; i < std::size(kFilterNames); ++i)
        if (name == kFilterNames[i]) return Filter(i);
    return {};
}

enum class Antialias { Off, Fxaa };
inline constexpr std::string_view kAntialiasNames[] = {"off", "fxaa"};

inline std::optional<Antialias> parse_antialias(std::string_view name) {
    for (size_t i = 0; i < std::size(kAntialiasNames); ++i)
        if (name == kAntialiasNames[i]) return Antialias(i);
    return {};
}

// Effects on each picture: anti-aliasing at its own size, then after scaling CAS sharpening (0 off, up
// to 1) and color. Brightness is a gamma, contrast stretches around the middle gray. The defaults change nothing.
struct Picture {
    Antialias antialias = Antialias::Off;
    float sharpening = 0, brightness = 1, contrast = 1, saturation = 1;
    bool finishes() const { return sharpening > 0 || brightness != 1 || contrast != 1 || saturation != 1; }
    bool operator==(const Picture &) const = default;
};

struct ScreenLayout {
    SDL_Rect tv, drc; // drawable pixels, measured from the top left
    int pixel_width = 0, pixel_height = 0;
};

// With both screens, swap puts the GamePad first (left or top) and gamepad_scale sizes its picture
// against the TV's, from a fraction of it up to equal.
inline ScreenLayout screen_layout(SDL_Point tv_size, SDL_Point drc_size, int pixel_width, int pixel_height,
                                  float pixel_density, Arrangement arrangement = Arrangement::Auto,
                                  bool swap = false, double gamepad_scale = 1) {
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

    // Fit the two panels, keeping each display's own aspect ratio.
    const double scale = std::clamp(gamepad_scale, 0.1, 1.0);
    double tv_ratio = aspect_height(tv_size), drc_ratio = aspect_height(drc_size) * scale;
    int gap = std::clamp<int>(std::lround(kScreenGap * pixel_density),
                              0, std::min(pixel_width, pixel_height) / 8);
    double row_width = std::min((pixel_width - gap) / (1 + scale), pixel_height / std::max(tv_ratio, drc_ratio));
    double stack_width = std::min(double(pixel_width), (pixel_height - gap) / (tv_ratio + drc_ratio));
    bool side_by_side = arrangement == Arrangement::Auto ? row_width >= stack_width
                                                          : arrangement == Arrangement::SideBySide;
    int w = (int)(side_by_side ? row_width : stack_width);
    const int drc_width = std::max(1, (int)(w * scale));
    layout.tv = SDL_Rect{0, 0, w, (int)(w * aspect_height(tv_size))};
    layout.drc = SDL_Rect{0, 0, drc_width, (int)(drc_width * aspect_height(drc_size))};
    SDL_Rect &first = swap ? layout.drc : layout.tv, &second = swap ? layout.tv : layout.drc;
    if (side_by_side) {
        first.x = (pixel_width - first.w - second.w - gap) / 2;
        second.x = first.x + first.w + gap;
        first.y = (pixel_height - first.h) / 2;
        second.y = (pixel_height - second.h) / 2;
    } else {
        first.x = (pixel_width - first.w) / 2;
        second.x = (pixel_width - second.w) / 2;
        first.y = (pixel_height - first.h - second.h - gap) / 2;
        second.y = first.y + first.h + gap;
    }
    return layout;
}

} // namespace display
