#pragma once
#include "pad_input.h"
#include "pad_profile.h"
#include "pad_setup.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cmath>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace display::pad {

// A Tuning that one thread changes while another reads.
class SharedTuning {
    std::atomic<float> deadzone{Tuning{}.deadzone};
    std::atomic<int16_t> trigger{Tuning{}.trigger};
    std::atomic<bool> face_by_position{false}, swap_sticks{false}, invert_left_y{false}, invert_right_y{false};
    std::atomic<MotionMode> motion{MotionMode::Auto};

public:
    Tuning load() const {
        return {deadzone, trigger, face_by_position, swap_sticks, invert_left_y, invert_right_y, motion};
    }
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

inline PadState translate(RawPad raw, const Tuning &tuning = {}, const Bindings &bindings = {}) {
    PadState state;
    uint32_t buttons = 0;
    const auto take = [&](SDL_GamepadButton first, SDL_GamepadButton second) {
        if (!raw.down[first] || !raw.down[second]) return false;
        raw.down[first] = raw.down[second] = false;
        return true;
    };
    // Few controllers have a HOME button to spare: Back and Start together are HOME.
    if (take(SDL_GAMEPAD_BUTTON_BACK, SDL_GAMEPAD_BUTTON_START)) buttons |= kHome;
    // Platforms such as SteamOS reserve Guide for their own overlay: both stick clicks together also open the menu.
    const bool stick_chord = take(SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK);
    for (size_t i = 0; i < kOutputCount; i++) {
        auto [first, second] = bindings.outputs[i];
        if (first == kDefaultSource) first = default_source(i, raw.face_labels, tuning.face_by_position);
        if (source_held(raw, first, tuning.trigger) || source_held(raw, second, tuning.trigger))
            buttons |= kOutputs[i].button;
    }
    stick(raw.axes[SDL_GAMEPAD_AXIS_LEFTX], raw.axes[SDL_GAMEPAD_AXIS_LEFTY], state.left_x, state.left_y,
          tuning.deadzone);
    stick(raw.axes[SDL_GAMEPAD_AXIS_RIGHTX], raw.axes[SDL_GAMEPAD_AXIS_RIGHTY], state.right_x, state.right_y,
          tuning.deadzone);
    state.buttons = buttons | directions(state);
    state.guide = raw.down[SDL_GAMEPAD_BUTTON_GUIDE] || stick_chord;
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
            if (next == kBoth && !pending.empty() && pending.back().buttons && time_ms < pending.back().due)
                pending.pop_back();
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
                     kKeyRight = 0x01000014, kKeyDown = 0x01000015, kKeyPageUp = 0x01000016, kKeyPageDown = 0x01000017,
                     kKeyMenu = 0x01000055, kKeyBack = 0x01000061;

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
    std::array<Key, 10> keys{{{kKeyUp, true},
                              {kKeyDown, true},
                              {kKeyLeft, true},
                              {kKeyRight, true},
                              {kKeyPageUp, true},
                              {kKeyPageDown, true},
                              {kKeyReturn, false},
                              {kKeyBack, false},
                              {kKeyEscape, false},
                              {kKeyMenu, false}}};
    Target target = Target::None;
    uint32_t suppressed = 0;
    bool stick_suppressed = false;

    std::array<bool, 10> wanted(const PadState &state) const {
        auto direction = [&](size_t index, uint32_t button, float axis) {
            const bool was = keys[index].down;
            return (state.buttons & button) || (was ? axis >= kStickRelease : axis >= kStickPress);
        };
        return {direction(0, kUp, state.left_y),
                direction(1, kDown, -state.left_y),
                direction(2, kLeft, -state.left_x),
                direction(3, kRight, state.left_x),
                bool(state.buttons & kL),
                bool(state.buttons & kR),
                bool(state.buttons & kA),
                bool(state.buttons & kB),
                state.guide,
                bool(state.buttons & kY)};
    }

public:
    // Returns what the guest gets and appends the menu's key events to menu.
    // The menu reads the controller as it is and the guest as the user set it up, so that no binding can
    // lock the user out of the menu.
    PadState update(const PadState &state, PadState guest, Target now, uint64_t time_ms, std::vector<MenuKey> &menu) {
        const bool sticks = guest.left_x || guest.left_y || guest.right_x || guest.right_y;
        if (now == Target::Guest && target != Target::Guest) {
            suppressed = guest.buttons;
            stick_suppressed = sticks;
        }
        const bool to_menu = now == Target::Menu && target != Target::Menu;
        target = now;
        suppressed &= guest.buttons;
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
        // A mouse reports too seldom to give a steady rate over less than a frame.
        if (mode == source && source == MotionMode::Mouse && guest && active && now - last_poll < 15'000'000)
            return pose;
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
public:
    // What the settings show of a controller.
    struct Info {
        SDL_JoystickID id = 0;
        std::string name, model, guid;
        bool ready = false; // SDL knows its layout
        bool rumble = false, gyro = false, charging = false;
        int battery = -1;  // percent
        uint32_t held = 0; // one bit per source, with triggers at the press point
        std::array<float, SDL_GAMEPAD_AXIS_COUNT> axes{};
        PadState guest;
        std::array<const char *, kSources> sources{}; // names, null for one it lacks
        std::array<int, kOutputCount> defaults{};
    };
    struct States {
        PadState menu, guest;
    };

private:
    struct Pad {
        SDL_Gamepad *gamepad;
        std::string model;
        Chord home{SDL_GAMEPAD_BUTTON_BACK, SDL_GAMEPAD_BUTTON_START};
        Chord menu{SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK};
    };
    std::map<SDL_JoystickID, Pad> open;
    std::map<std::string, std::string, std::less<>> profiles; // by model
    bool started = false;
    SDL_JoystickID sensor_pad = 0;
    Aim aim;
    bool rumbling = false;
    std::unique_ptr<SDL_Joystick, decltype(&SDL_CloseJoystick)> setup_joystick{nullptr, SDL_CloseJoystick};
    std::optional<Setup> setup;

    // Every connection of a controller shares its settings. One without an ID is told apart by all SDL knows.
    static std::string model_of(SDL_JoystickID id) {
        const uint16_t vendor = SDL_GetJoystickVendorForID(id), product = SDL_GetJoystickProductForID(id);
        if (!vendor && !product) return guid_of(id);
        char text[10];
        SDL_snprintf(text, sizeof text, "%04x-%04x", vendor, product);
        return text;
    }
    static std::string guid_of(SDL_JoystickID id) {
        char text[33];
        SDL_GUIDToString(SDL_GetJoystickGUIDForID(id), text, sizeof text);
        return text;
    }
    Profile profile(const std::string &model, const Tuning &base) const {
        const auto found = profiles.find(model);
        return found == profiles.end() ? Profile{base} : Profile::parse(found->second, base);
    }
    static RawPad read(SDL_Gamepad *gamepad) {
        RawPad raw;
        for (int button = 0; button < SDL_GAMEPAD_BUTTON_COUNT; button++)
            raw.down[button] = SDL_GetGamepadButton(gamepad, SDL_GamepadButton(button));
        for (int axis = 0; axis < SDL_GAMEPAD_AXIS_COUNT; axis++)
            raw.axes[axis] = SDL_GetGamepadAxis(gamepad, SDL_GamepadAxis(axis));
        for (int i = 0; i < 4; i++)
            raw.face_labels[i] = SDL_GetGamepadButtonLabel(gamepad, SDL_GamepadButton(SDL_GAMEPAD_BUTTON_SOUTH + i));
        return raw;
    }
    static bool in_use(SDL_Gamepad *gamepad, const RawPad &raw) {
        for (int i = 0; i < SDL_GAMEPAD_BUTTON_COUNT; i++)
            if (raw.down[i] && !touch_sensor(SDL_GetGamepadVendor(gamepad), SDL_GetGamepadProduct(gamepad), i))
                return true;
        return std::ranges::any_of(raw.axes, [](int value) { return std::abs(value) >= 16384; });
    }

    // The strength and the duration cap a pattern that stays on; stopping is explicit.
    void rumble_pad(const Pad &pad, bool on, uint32_t ms = 60'000) {
        const float strength = on ? profile(pad.model, {}).rumble : 0;
        SDL_RumbleGamepad(pad.gamepad, uint16_t(0x8000 * strength), uint16_t(0xC000 * strength), strength ? ms : 0);
    }

    bool use_sensor(SDL_JoystickID id) {
        SDL_Gamepad *pad = open.at(id).gamepad;
        if (!SDL_GamepadHasSensor(pad, SDL_SENSOR_GYRO) || !SDL_SetGamepadSensorEnabled(pad, SDL_SENSOR_GYRO, true))
            return false;
        if (SDL_GamepadHasSensor(pad, SDL_SENSOR_ACCEL)) SDL_SetGamepadSensorEnabled(pad, SDL_SENSOR_ACCEL, true);
        if (const auto old = open.find(sensor_pad); old != open.end()) {
            SDL_SetGamepadSensorEnabled(old->second.gamepad, SDL_SENSOR_GYRO, false);
            SDL_SetGamepadSensorEnabled(old->second.gamepad, SDL_SENSOR_ACCEL, false);
        }
        sensor_pad = id;
        aim = {};
        return true;
    }
    void select_sensor() {
        for (const auto &[id, pad] : open)
            if (use_sensor(id)) break;
    }

    void add(SDL_JoystickID id) {
        if (open.contains(id)) return;
        if (SDL_Gamepad *gamepad = SDL_OpenGamepad(id)) {
            const auto &pad = open.emplace(id, Pad{gamepad, model_of(id)}).first->second;
            if (rumbling) rumble_pad(pad, true);
        } else SDL_Log("Cannot open the controller: %s", SDL_GetError());
        if (!sensor_pad) select_sensor();
    }

public:
    // Without `wanted` it stays empty, for a title whose window's process reads the controllers.
    explicit Gamepads(bool wanted = true) {
        if (!wanted) return;
        if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
            SDL_Log("Controllers are unavailable: %s", SDL_GetError());
            return;
        }
        started = true;
        add_all();
    }
    ~Gamepads() {
        setup_joystick.reset();
        for (auto &[id, pad] : open) SDL_CloseGamepad(pad.gamepad);
        if (started) SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
    }
    Gamepads(const Gamepads &) = delete;
    Gamepads &operator=(const Gamepads &) = delete;

    void add_all() {
        int count = 0;
        SDL_JoystickID *ids = SDL_GetGamepads(&count);
        for (int i = 0; i < count; i++) add(ids[i]);
        SDL_free(ids);
    }

    bool available() const { return started; }
    bool connected() const { return !open.empty() || setup; }
    void drag(float dx, float dy) { aim.drag(dx, dy); }
    // Vibrates every controller that can, or stops them. Only a change reaches the controllers.
    void rumble(bool on) {
        if (on == rumbling) return;
        rumbling = on;
        for (const auto &[id, pad] : open) rumble_pad(pad, on);
    }
    void test_rumble(SDL_JoystickID id) {
        if (const auto pad = open.find(id); pad != open.end() && !rumbling) rumble_pad(pad->second, true, 400);
    }
    Motion motion(PadState &pad, MotionMode source, bool guest, uint64_t now) {
        if (source == MotionMode::Auto && !sensor_pad) source = MotionMode::Mouse;
        return aim.update(pad, source, guest, now);
    }

    void set_profile(std::string_view model, std::string_view text) {
        profiles.insert_or_assign(std::string(model), std::string(text));
    }
    // Teaches SDL a controller's layout. Those already connected with it work at once.
    bool add_mapping(const char *mapping) {
        if (!started || SDL_AddGamepadMapping(mapping) < 0) return false;
        add_all();
        return true;
    }

    // Asks for the layout of a controller. One that has a layout can get another.
    bool begin_setup(SDL_JoystickID id) {
        setup.reset();
        setup_joystick.reset(SDL_OpenJoystick(id));
        if (setup_joystick) setup.emplace(RawJoystick::read(setup_joystick.get()));
        return bool(setup);
    }
    void end_setup() {
        setup.reset();
        setup_joystick.reset();
    }
    // The running setup after another look at the controller. Null when none runs or the controller left.
    Setup *poll_setup() {
        if (setup && !SDL_JoystickConnected(setup_joystick.get())) end_setup();
        if (!setup) return nullptr;
        setup->update(RawJoystick::read(setup_joystick.get()));
        return &*setup;
    }
    std::string setup_mapping() const {
        if (!setup) return {};
        const char *name = SDL_GetJoystickName(setup_joystick.get());
        return setup->mapping(SDL_GetJoystickGUID(setup_joystick.get()), name ? name : "");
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

    // The menu gets the controllers as they are and the guest as the user set them up.
    States states(Target target, const Tuning &tuning = {}) {
        States result;
        SDL_JoystickID used = 0;
        for (auto &[id, pad] : open) {
            // Its buttons answer the setup.
            if (setup && id == SDL_GetJoystickID(setup_joystick.get())) continue;
            RawPad raw = read(pad.gamepad);
            if (id != sensor_pad && SDL_GamepadHasSensor(pad.gamepad, SDL_SENSOR_GYRO) && in_use(pad.gamepad, raw))
                used = id;
            pad.home.update(raw, target, SDL_GetTicks());
            pad.menu.update(raw, target, SDL_GetTicks());
            const Profile own = profile(pad.model, tuning);
            result.menu = merge(result.menu, translate(raw, own.tuning));
            result.guest = merge(result.guest, orient(translate(raw, own.tuning, own.bindings), own.tuning));
        }
        // Motion comes from the controller in use, if it has a gyro. Two in use at once do not take turns.
        const auto current = open.find(sensor_pad);
        if (used && (current == open.end() || !in_use(current->second.gamepad, read(current->second.gamepad))))
            use_sensor(used);
        return result;
    }

    std::vector<Info> list(const Tuning &tuning) const {
        std::vector<Info> result;
        int count = 0;
        SDL_JoystickID *ids = SDL_GetJoysticks(&count);
        for (int n = 0; n < count; n++) {
            Info info;
            info.id = ids[n];
            const auto found = open.find(info.id);
            const char *name =
                found != open.end() ? SDL_GetGamepadName(found->second.gamepad) : SDL_GetJoystickNameForID(info.id);
            info.name = name ? name : "";
            info.model = model_of(info.id);
            info.guid = guid_of(info.id);
            if (found != open.end()) describe(info, found->second.gamepad, profile(info.model, tuning));
            result.push_back(std::move(info));
        }
        SDL_free(ids);
        return result;
    }

private:
    static void describe(Info &info, SDL_Gamepad *gamepad, const Profile &own) {
        info.ready = true;
        const SDL_PropertiesID properties = SDL_GetGamepadProperties(gamepad);
        info.rumble = SDL_GetBooleanProperty(properties, SDL_PROP_GAMEPAD_CAP_RUMBLE_BOOLEAN, false);
        info.gyro = SDL_GamepadHasSensor(gamepad, SDL_SENSOR_GYRO);
        const SDL_PowerState power = SDL_GetGamepadPowerInfo(gamepad, &info.battery);
        info.charging = power == SDL_POWERSTATE_CHARGING || power == SDL_POWERSTATE_CHARGED;
        const RawPad raw = read(gamepad);
        const SDL_GamepadType type = SDL_GetGamepadType(gamepad);
        for (int i = 0; i < kSources; i++) {
            const bool trigger = i >= kLeftTrigger;
            const bool has = trigger ? SDL_GamepadHasAxis(gamepad, i == kLeftTrigger ? SDL_GAMEPAD_AXIS_LEFT_TRIGGER
                                                                                     : SDL_GAMEPAD_AXIS_RIGHT_TRIGGER)
                                     : SDL_GamepadHasButton(gamepad, SDL_GamepadButton(i));
            const auto label =
                trigger ? SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN : SDL_GetGamepadButtonLabel(gamepad, SDL_GamepadButton(i));
            if (touch_sensor(SDL_GetGamepadVendor(gamepad), SDL_GetGamepadProduct(gamepad), i)) continue;
            if (has) info.sources[i] = source_name(type, label, i);
            if (source_held(raw, i, own.tuning.trigger)) info.held |= 1u << i;
        }
        for (size_t i = 0; i < raw.axes.size(); i++) info.axes[i] = std::max(raw.axes[i] / 32767.f, -1.f);
        for (size_t i = 0; i < kOutputCount; i++)
            info.defaults[i] = default_source(i, raw.face_labels, own.tuning.face_by_position);
        info.guest = orient(translate(raw, own.tuning, own.bindings), own.tuning);
    }
};

} // namespace display::pad
