#pragma once
#include "display_geometry.h"
#include "runtime.h"

namespace display {

// Keyboard to GamePad buttons: arrows are the +Control Pad, Z/X/A/S are A/B/X/Y,
// Q/W are L/R, Enter is +, Backspace is -, H is HOME.
inline void on_key(SDL_Keycode key, bool down) {
    uint32_t button = 0;
    switch (key) {
    case SDLK_Z: button = 0x8000; break;
    case SDLK_X: button = 0x4000; break;
    case SDLK_A: button = 0x2000; break;
    case SDLK_S: button = 0x1000; break;
    case SDLK_LEFT: button = 0x0800; break;
    case SDLK_RIGHT: button = 0x0400; break;
    case SDLK_UP: button = 0x0200; break;
    case SDLK_DOWN: button = 0x0100; break;
    case SDLK_Q: button = 0x0020; break;
    case SDLK_W: button = 0x0010; break;
    case SDLK_RETURN: button = 0x0008; break;
    case SDLK_BACKSPACE: button = 0x0004; break;
    case SDLK_H: button = 0x0002; break;
    }
    if (down) g_input.buttons |= button;
    else g_input.buttons &= ~button;
}

// The mouse over the GamePad picture is the stylus. x and y are in window coordinates.
inline void on_mouse(SDL_Window *window, const ScreenLayout &layout, float x, float y, bool pressed) {
    int window_width = 0, window_height = 0;
    if (!window || !SDL_GetWindowSize(window, &window_width, &window_height) || window_width <= 0 ||
        window_height <= 0)
        return;
    float dx = x * layout.pixel_width / window_width - layout.drc.x;
    float dy = y * layout.pixel_height / window_height - layout.drc.y;
    if (dx >= 0 && dx < layout.drc.w && dy >= 0 && dy < layout.drc.h) {
        g_input.touch_x = (int)(dx * 1280 / layout.drc.w);
        g_input.touch_y = (int)(dy * 720 / layout.drc.h);
        g_input.touched = pressed;
    } else {
        g_input.touched = false;
    }
}

} // namespace display
