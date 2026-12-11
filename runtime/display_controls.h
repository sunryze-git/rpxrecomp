#pragma once
#include "display_gamepad.h"
#include "display_geometry.h"
#include "runtime.h"

namespace display {

// Keyboard to GamePad buttons: arrows are the +Control Pad, Z/X/A/S are A/B/X/Y,
// Q/W are L/R, Enter is +, Backspace is -, H is HOME.
inline void on_button(uint32_t button, bool down) {
    if (down) g_input.buttons |= button;
    else g_input.buttons &= ~button;
}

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
    on_button(button, down);
}

// The controller's buttons and sticks, which the keyboard's buttons add to.
inline void on_pad(const pad::PadState &state) {
    g_input.pad_buttons = state.buttons;
    g_input.left_x = state.left_x;
    g_input.left_y = state.left_y;
    g_input.right_x = state.right_x;
    g_input.right_y = state.right_y;
}

// The same keys as Qt::Key values.
inline void on_qt_key(int key, bool down) {
    uint32_t button = 0;
    switch (key) {
    case 0x5a: button = 0x8000; break; // Z
    case 0x58: button = 0x4000; break; // X
    case 0x41: button = 0x2000; break; // A
    case 0x53: button = 0x1000; break; // S
    case 0x01000012: button = 0x0800; break; // Left
    case 0x01000014: button = 0x0400; break; // Right
    case 0x01000013: button = 0x0200; break; // Up
    case 0x01000015: button = 0x0100; break; // Down
    case 0x51: button = 0x0020; break; // Q
    case 0x57: button = 0x0010; break; // W
    case 0x01000004: case 0x01000005: button = 0x0008; break; // Return, Enter
    case 0x01000003: button = 0x0004; break; // Backspace
    case 0x48: button = 0x0002; break; // H
    }
    on_button(button, down);
}

// The mouse over the GamePad picture is the stylus. x and y are in window coordinates.
inline void on_pointer(const ScreenLayout &layout, float x, float y, float window_width,
                       float window_height, bool pressed) {
    if (window_width <= 0 || window_height <= 0) return;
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

inline void on_mouse(SDL_Window *window, const ScreenLayout &layout, float x, float y, bool pressed) {
    int window_width = 0, window_height = 0;
    if (window && SDL_GetWindowSize(window, &window_width, &window_height))
        on_pointer(layout, x, y, window_width, window_height, pressed);
}

} // namespace display
