#pragma once
#include "pad_input.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cmath>
#include <cstdint>
#include <deque>
#include <unordered_map>
#include <vector>

namespace display::pad {

// The GamePad's VPAD button bits.
inline constexpr uint32_t kA = 0x8000, kB = 0x4000, kX = 0x2000, kY = 0x1000;
inline constexpr uint32_t kLeft = 0x0800, kRight = 0x0400, kUp = 0x0200, kDown = 0x0100;
inline constexpr uint32_t kZL = 0x0080, kZR = 0x0040, kL = 0x0020, kR = 0x0010;
inline constexpr uint32_t kPlus = 0x0008, kMinus = 0x0004, kHome = 0x0002;
inline constexpr uint32_t kStickR = 0x20000, kStickL = 0x40000;

enum class MotionMode { Auto, Mouse, Stick, Off };

// How the controller's raw input is read, as the user sets it.
struct Tuning {
    float deadzone = 0.1f;           // of a stick's travel
    int16_t trigger = 16384;         // axis value at which ZL and ZR count as pressed
    bool face_by_position = false;   // the four face buttons follow their place, not their letter
    bool swap_sticks = false;
    bool invert_left_y = false, invert_right_y = false;
    MotionMode motion = MotionMode::Auto;
    bool operator==(const Tuning &) const = default;
};

// A Tuning that one thread changes while another reads.
class SharedTuning {
    std::atomic<float> deadzone{Tuning{}.deadzone};
    std::atomic<int16_t> trigger{Tuning{}.trigger};
    std::atomic<bool> face_by_position{false}, swap_sticks{false}, invert_left_y{false}, invert_right_y{false};
    std::atomic<MotionMode> motion{MotionMode::Auto};

public:
    Tuning load() const { return {deadzone, trigger, face_by_position, swap_sticks, invert_left_y, invert_right_y, motion}; }
    void store(const Tuning &value) {
        deadzone = value.deadzone;
        trigger = value.trigger;
        face_by_position = value.face_by_position;
        swap_sticks = value.swap_sticks;
        invert_left_y = value.invert_left_y;
        invert_right_y = value.invert_right_y;
        motion = value.motion;
    }
};

// What a controller reports, before it is mapped. The labels are those SDL gives the four face
// buttons by position (south, east, west, north).
struct RawPad {
    std::bitset<SDL_GAMEPAD_BUTTON_COUNT> down;
    std::array<int16_t, SDL_GAMEPAD_AXIS_COUNT> axes{};
    std::array<SDL_GamepadButtonLabel, 4> face_labels{};
};

// The button a face button stands for. Letters follow the label on the controller, so A is A on
// an Xbox and a Switch controller alike; a controller with no letters follows the Xbox layout.
// With by_position, the buttons keep the GamePad's places instead (east is A, south is B, north is X
// and west is Y).
inline uint32_t face_button(SDL_GamepadButtonLabel label, int position, bool by_position = false) {
    if (by_position) {
        constexpr uint32_t places[] = {kB, kA, kY, kX};
        return places[position];
    }
    switch (label) {
    case SDL_GAMEPAD_BUTTON_LABEL_A: case SDL_GAMEPAD_BUTTON_LABEL_CROSS: return kA;
    case SDL_GAMEPAD_BUTTON_LABEL_B: case SDL_GAMEPAD_BUTTON_LABEL_CIRCLE: return kB;
    case SDL_GAMEPAD_BUTTON_LABEL_X: case SDL_GAMEPAD_BUTTON_LABEL_SQUARE: return kX;
    case SDL_GAMEPAD_BUTTON_LABEL_Y: case SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE: return kY;
    default: break;
    }
    constexpr uint32_t xbox[] = {kA, kB, kX, kY};
    return xbox[position];
}

// Radial dead zone with the remaining travel rescaled to the full range.
inline void stick(int16_t raw_x, int16_t raw_y, float &x, float &y, float deadzone = Tuning{}.deadzone) {
    float sx = std::max(raw_x / 32767.0f, -1.0f), sy = std::max(-raw_y / 32767.0f, -1.0f);
    float length = std::hypot(sx, sy);
    if (length <= deadzone) {
        x = y = 0;
        return;
    }
    float scale = (std::min(length, 1.0f) - deadzone) / (1 - deadzone) / length;
    x = sx * scale;
    y = sy * scale;
}

inline PadState translate(const RawPad &raw, const Tuning &tuning = {}) {
    PadState state;
    auto held = [&](SDL_GamepadButton button) { return raw.down[button]; };
    uint32_t buttons = 0;
    constexpr SDL_GamepadButton faces[] = {SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST,
                                           SDL_GAMEPAD_BUTTON_WEST, SDL_GAMEPAD_BUTTON_NORTH};
    for (int i = 0; i < 4; i++)
        if (held(faces[i])) buttons |= face_button(raw.face_labels[i], i, tuning.face_by_position);
    const struct { SDL_GamepadButton button; uint32_t mask; } others[] = {
        {SDL_GAMEPAD_BUTTON_DPAD_LEFT, kLeft}, {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, kRight},
        {SDL_GAMEPAD_BUTTON_DPAD_UP, kUp}, {SDL_GAMEPAD_BUTTON_DPAD_DOWN, kDown},
        {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, kL}, {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, kR},
        {SDL_GAMEPAD_BUTTON_START, kPlus}, {SDL_GAMEPAD_BUTTON_BACK, kMinus},
        {SDL_GAMEPAD_BUTTON_LEFT_STICK, kStickL}, {SDL_GAMEPAD_BUTTON_RIGHT_STICK, kStickR},
        {SDL_GAMEPAD_BUTTON_MISC1, kHome},
    };
    for (const auto &[button, mask] : others)
        if (held(button)) buttons |= mask;
    if (raw.axes[SDL_GAMEPAD_AXIS_LEFT_TRIGGER] >= tuning.trigger) buttons |= kZL;
    if (raw.axes[SDL_GAMEPAD_AXIS_RIGHT_TRIGGER] >= tuning.trigger) buttons |= kZR;
    // Few controllers have a HOME button to spare: Back and Start together are HOME.
    if (held(SDL_GAMEPAD_BUTTON_BACK) && held(SDL_GAMEPAD_BUTTON_START)) buttons = (buttons & ~(kPlus | kMinus)) | kHome;
    // Platforms such as SteamOS reserve Guide for their own overlay: both stick clicks together also open the menu.
    const bool stick_chord = held(SDL_GAMEPAD_BUTTON_LEFT_STICK) && held(SDL_GAMEPAD_BUTTON_RIGHT_STICK);
    if (stick_chord) buttons &= ~(kStickL | kStickR);
    stick(raw.axes[SDL_GAMEPAD_AXIS_LEFTX], raw.axes[SDL_GAMEPAD_AXIS_LEFTY], state.left_x, state.left_y,
          tuning.deadzone);
    stick(raw.axes[SDL_GAMEPAD_AXIS_RIGHTX], raw.axes[SDL_GAMEPAD_AXIS_RIGHTY], state.right_x, state.right_y,
          tuning.deadzone);
    state.buttons = buttons | directions(state);
    state.guide = held(SDL_GAMEPAD_BUTTON_GUIDE) || stick_chord;
    return state;
}

// What the guest gets: the sticks as the user turned them around (inverted first, as they sit on the
// controller, then swapped). The menu reads the unturned state.
inline PadState orient(PadState state, const Tuning &tuning) {
    const auto exchange = [&](uint32_t a, uint32_t b) {
        const bool had_a = state.buttons & a, had_b = state.buttons & b;
        state.buttons = (state.buttons & ~(a | b)) | (had_b ? a : 0) | (had_a ? b : 0);
    };
    if (tuning.invert_left_y) {
        state.left_y = -state.left_y;
        exchange(kLeftStickUp, kLeftStickDown);
    }
    if (tuning.invert_right_y) {
        state.right_y = -state.right_y;
        exchange(kRightStickUp, kRightStickDown);
    }
    if (tuning.swap_sticks) {
        std::swap(state.left_x, state.right_x);
        std::swap(state.left_y, state.right_y);
        // The right group's bits sit four places below the left's.
        const uint32_t left = state.buttons & kLeftDirections, right = state.buttons & kRightDirections;
        state.buttons = (state.buttons & ~(kLeftDirections | kRightDirections)) | (left >> 4) | (right << 4);
        exchange(kStickL, kStickR);
    }
    return state;
}

// Who the controller drives: the interface's menu, the guest, or nobody while no window is active.
enum class Target { None, Menu, Guest };

// A pair of buttons that together mean something else, HOME or the menu. The two never go down at once, so what
// they do reaches the target kWait later, one change per update. If both are held by then, the first one's press
// is dropped, and neither counts again until it is released.
class Chord {
    static constexpr uint64_t kWait = 50; // ms
    static constexpr unsigned kBoth = 3;
    struct Change {
        unsigned buttons;
        uint64_t due;
    };
    SDL_GamepadButton ids[2];
    std::deque<Change> pending;
    unsigned shown = 0, last = 0; // what the target has, and will have after the pending changes
    unsigned ignored = 0;         // held, but not for the target
    Target target = Target::None;

public:
    Chord(SDL_GamepadButton first, SDL_GamepadButton second) : ids{first, second} {}
    // Leaves both buttons pressed while the pair is held, for translate to find.
    void update(RawPad &raw, Target now, uint64_t time_ms) {
        const unsigned held = raw.down[ids[0]] | raw.down[ids[1]] << 1;
        if (now != target) {
            // Nothing pressed for one target reaches the next.
            target = now;
            pending.clear();
            ignored = held;
            shown = last = held == kBoth ? kBoth : 0;
        }
        ignored = held == kBoth ? kBoth : ignored & held;
        const unsigned next = held == kBoth ? kBoth : held & ~ignored;
        if (next != last) {
            if (next == kBoth && !pending.empty() && pending.back().buttons && time_ms < pending.back().due) pending.pop_back();
            pending.push_back({next, next == kBoth || last == kBoth ? time_ms : time_ms + kWait});
            last = next;
        }
        if (!pending.empty() && time_ms >= pending.front().due) {
            shown = pending.front().buttons;
            pending.pop_front();
        }
        for (int i = 0; i < 2; i++) raw.down[ids[i]] = shown >> i & 1;
    }
};

// Several controllers act as one: buttons add up and the stick pushed furthest wins.
inline PadState merge(const PadState &a, const PadState &b) {
    auto far = [](float ax, float ay, float bx, float by, float &x, float &y) {
        const bool first = std::hypot(ax, ay) >= std::hypot(bx, by);
        x = first ? ax : bx;
        y = first ? ay : by;
    };
    PadState result;
    result.buttons = a.buttons | b.buttons;
    result.guide = a.guide || b.guide;
    far(a.left_x, a.left_y, b.left_x, b.left_y, result.left_x, result.left_y);
    far(a.right_x, a.right_y, b.right_x, b.right_y, result.right_x, result.right_y);
    return result;
}

// A key for the interface, as a Qt::Key value.
struct MenuKey {
    int key;
    bool down, repeat;
};
inline constexpr int kKeyEscape = 0x01000000, kKeyReturn = 0x01000004, kKeyLeft = 0x01000012, kKeyUp = 0x01000013,
                     kKeyRight = 0x01000014, kKeyDown = 0x01000015, kKeyPageUp = 0x01000016,
                     kKeyPageDown = 0x01000017, kKeyMenu = 0x01000055, kKeyBack = 0x01000061;

// Turns the controller's state into what the target gets. While the menu is up its keys come from
// the D-pad, the left stick and the buttons and the guest sees nothing; a button held when the
// guest gets the controller back stays unpressed until released, so the press that closed the menu
// does not reach the guest.
class Router {
    struct Key {
        int key;
        bool navigation; // repeats while held
        bool down = false;
        bool blocked = false; // held when the menu got the controller: ignored until released
        uint64_t next_repeat = 0;
    };
    static constexpr uint64_t kRepeatDelay = 400, kRepeatInterval = 100;
    std::array<Key, 10> keys{{{kKeyUp, true}, {kKeyDown, true}, {kKeyLeft, true}, {kKeyRight, true},
                              {kKeyPageUp, true}, {kKeyPageDown, true}, {kKeyReturn, false}, {kKeyBack, false},
                              {kKeyEscape, false}, {kKeyMenu, false}}};
    Target target = Target::None;
    uint32_t suppressed = 0;
    bool stick_suppressed = false;

    std::array<bool, 10> wanted(const PadState &state) const {
        auto direction = [&](size_t index, uint32_t button, float axis) {
            const bool was = keys[index].down;
            return (state.buttons & button) || (was ? axis >= kStickRelease : axis >= kStickPress);
        };
        return {direction(0, kUp, state.left_y), direction(1, kDown, -state.left_y),
                direction(2, kLeft, -state.left_x), direction(3, kRight, state.left_x),
                bool(state.buttons & kL), bool(state.buttons & kR), bool(state.buttons & kA),
                bool(state.buttons & kB), state.guide, bool(state.buttons & kY)};
    }

public:
    // Returns what the guest gets and appends the menu's key events to menu.
    PadState update(const PadState &state, Target now, uint64_t time_ms, std::vector<MenuKey> &menu) {
        const bool sticks = state.left_x || state.left_y || state.right_x || state.right_y;
        if (now == Target::Guest && target != Target::Guest) {
            suppressed = state.buttons;
            stick_suppressed = sticks;
        }
        const bool to_menu = now == Target::Menu && target != Target::Menu;
        target = now;
        suppressed &= state.buttons;
        stick_suppressed &= sticks;
        auto want = wanted(state);
        for (size_t i = 0; i < keys.size(); i++) {
            Key &key = keys[i];
            if (to_menu && i != 8) key.blocked = want[i];
            else if (!want[i]) key.blocked = false;
            // Only the menu button works over the guest.
            const bool active = i == 8 ? target != Target::None : target == Target::Menu;
            const bool press = want[i] && active && !key.blocked;
            if (press && !key.down) {
                menu.push_back({key.key, true, false});
                key.next_repeat = time_ms + kRepeatDelay;
            } else if (press && key.navigation && time_ms >= key.next_repeat) {
                menu.push_back({key.key, true, true});
                key.next_repeat = time_ms + kRepeatInterval;
            } else if (!press && key.down) {
                menu.push_back({key.key, false, false});
            }
            key.down = press;
        }
        if (target != Target::Guest) return {};
        PadState guest = state;
        guest.buttons &= ~suppressed;
        if (stick_suppressed) guest.left_x = guest.left_y = guest.right_x = guest.right_y = 0;
        return guest;
    }
};

class Aim {
    Motion pose;
    Vec3 mouse, acceleration;
    Direction sensor_frame;
    uint64_t last_gyro = 0, last_event = 0, last_poll = 0;
    bool have_acc = false, active = false;
    MotionMode mode = MotionMode::Off;

    void turn(float pitch, float yaw, float seconds) {
        // Turn about world up so panning a raised screen does not roll it.
        pose.move(Vec3{pitch, 0, 0} - pose.acc * yaw, seconds);
    }

public:
    void drag(float dx, float dy) { mouse = mouse + Vec3{dy, -dx, 0} * (1.f / 2400); }

    void sensor(const SDL_GamepadSensorEvent &event) {
        if (!active || mode != MotionMode::Auto) return;
        const auto *v = event.data;
        if (!std::isfinite(v[0]) || !std::isfinite(v[1]) || !std::isfinite(v[2])) return;
        if (event.sensor == SDL_SENSOR_ACCEL) {
            Vec3 acc = Vec3{v[0], -v[1], v[2]} * (1 / SDL_STANDARD_GRAVITY);
            if (!have_acc) {
                // A controller resting on its grips can point below horizontal. Treat its
                // initial pitch as the GamePad's holding pose, preserving roll and later motion.
                if (std::abs(acc.length() - 1) > 0.15f || std::hypot(acc.y, acc.z) < 0.5f) return;
                float pitch = std::atan2(-acc.z, -acc.y);
                sensor_frame.rotate({(Motion::pitch - pitch) / (2 * std::numbers::pi_v<float>), 0, 0});
            }
            acceleration = sensor_frame.transform(acc);
            have_acc = true;
        } else if (event.sensor == SDL_SENSOR_GYRO) {
            uint64_t time = event.sensor_timestamp ? event.sensor_timestamp : event.timestamp;
            if (last_gyro && time > last_gyro && time - last_gyro <= 100'000'000) {
                float seconds = float(time - last_gyro) * 1e-9f;
                Vec3 rate = sensor_frame.transform({-v[0], v[1], -v[2]});
                if (rate.length() < 0.01f) rate = {};
                pose.move(rate * (seconds / (2 * std::numbers::pi_v<float>)), seconds);
            } else pose.gyro = {};
            last_gyro = time;
            last_event = event.timestamp;
        }
    }

    Motion update(PadState &pad, MotionMode source, bool guest, uint64_t now) {
        if (mode != source) {
            *this = {};
            mode = source;
        }
        float seconds = active && now > last_poll ? std::min(0.1f, float(now - last_poll) * 1e-9f) : 0;
        last_poll = now;
        active = guest;
        if (!guest) {
            last_gyro = 0;
            pose.gyro = {};
        } else if (mode == MotionMode::Auto) {
            if (have_acc) pose.acc = acceleration;
            if (now > last_event && now - last_event > 100'000'000) pose.gyro = {};
        } else if (mode == MotionMode::Mouse) {
            turn(mouse.x, mouse.y, seconds);
        } else if (mode == MotionMode::Stick) {
            turn(-pad.right_y * seconds / 3, -pad.right_x * seconds / 3, seconds);
            pad.right_x = pad.right_y = 0;
            pad.buttons &= ~kRightDirections;
        }
        mouse = {};
        return pose;
    }
};

// The controllers SDL has opened. Use it from one thread that also pumps SDL's events.
class Gamepads {
    struct Pad {
        SDL_Gamepad *gamepad;
        Chord home{SDL_GAMEPAD_BUTTON_BACK, SDL_GAMEPAD_BUTTON_START};
        Chord menu{SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK};
    };
    std::unordered_map<SDL_JoystickID, Pad> open;
    bool started = false;
    SDL_JoystickID sensor_pad = 0;
    Aim aim;
    bool rumbling = false;

    void rumble_pad(SDL_Gamepad *pad, bool on) {
        // The strength and the duration cap a pattern that stays on; stopping is explicit.
        if (on) SDL_RumbleGamepad(pad, 0x8000, 0xC000, 60'000);
        else SDL_RumbleGamepad(pad, 0, 0, 0);
    }

    void select_sensor() {
        for (const auto &[id, entry] : open) {
            SDL_Gamepad *pad = entry.gamepad;
            if (!SDL_GamepadHasSensor(pad, SDL_SENSOR_GYRO) ||
                !SDL_SetGamepadSensorEnabled(pad, SDL_SENSOR_GYRO, true)) continue;
            if (SDL_GamepadHasSensor(pad, SDL_SENSOR_ACCEL))
                SDL_SetGamepadSensorEnabled(pad, SDL_SENSOR_ACCEL, true);
            sensor_pad = id;
            break;
        }
    }

    void add(SDL_JoystickID id) {
        if (open.contains(id)) return;
        if (SDL_Gamepad *gamepad = SDL_OpenGamepad(id)) {
            open.emplace(id, Pad{gamepad});
            if (rumbling) rumble_pad(gamepad, true);
        } else SDL_Log("Cannot open the controller: %s", SDL_GetError());
        if (!sensor_pad) select_sensor();
    }

public:
    Gamepads() {
        if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
            SDL_Log("Controllers are unavailable: %s", SDL_GetError());
            return;
        }
        started = true;
        int count = 0;
        SDL_JoystickID *ids = SDL_GetGamepads(&count);
        for (int i = 0; i < count; i++) add(ids[i]);
        SDL_free(ids);
    }
    ~Gamepads() {
        for (auto &[id, pad] : open) SDL_CloseGamepad(pad.gamepad);
        if (started) SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
    }
    Gamepads(const Gamepads &) = delete;
    Gamepads &operator=(const Gamepads &) = delete;

    bool available() const { return started; }
    bool connected() const { return !open.empty(); }
    void drag(float dx, float dy) { aim.drag(dx, dy); }
    // Vibrates every controller that can, or stops them. Only a change reaches the controllers.
    void rumble(bool on) {
        if (on == rumbling) return;
        rumbling = on;
        for (const auto &[id, pad] : open) rumble_pad(pad.gamepad, on);
    }
    Motion motion(PadState &pad, MotionMode source, bool guest, uint64_t now) {
        if (source == MotionMode::Auto && !sensor_pad) source = MotionMode::Mouse;
        return aim.update(pad, source, guest, now);
    }

    void handle(const SDL_Event &event) {
        if (event.type == SDL_EVENT_GAMEPAD_ADDED) {
            add(event.gdevice.which);
        } else if (event.type == SDL_EVENT_GAMEPAD_REMOVED) {
            if (auto it = open.find(event.gdevice.which); it != open.end()) {
                SDL_CloseGamepad(it->second.gamepad);
                open.erase(it);
                if (event.gdevice.which == sensor_pad) {
                    sensor_pad = 0;
                    aim = {};
                    select_sensor();
                }
            }
        } else if (event.type == SDL_EVENT_GAMEPAD_SENSOR_UPDATE && event.gsensor.which == sensor_pad) {
            aim.sensor(event.gsensor);
        }
    }

    PadState state(Target target, const Tuning &tuning = {}) {
        PadState result;
        for (auto &[id, pad] : open) {
            SDL_Gamepad *gamepad = pad.gamepad;
            RawPad raw;
            for (int button = 0; button < SDL_GAMEPAD_BUTTON_COUNT; button++)
                raw.down[button] = SDL_GetGamepadButton(gamepad, SDL_GamepadButton(button));
            for (int axis = 0; axis < SDL_GAMEPAD_AXIS_COUNT; axis++)
                raw.axes[axis] = SDL_GetGamepadAxis(gamepad, SDL_GamepadAxis(axis));
            for (int i = 0; i < 4; i++)
                raw.face_labels[i] = SDL_GetGamepadButtonLabel(gamepad, SDL_GamepadButton(SDL_GAMEPAD_BUTTON_SOUTH + i));
            pad.home.update(raw, target, SDL_GetTicks());
            pad.menu.update(raw, target, SDL_GetTicks());
            result = merge(result, translate(raw, tuning));
        }
        return result;
    }
};

} // namespace display::pad
