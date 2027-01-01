// display_gamepad.h: button and stick mapping, routing to the menu and the guest, and a virtual
// controller that SDL attaches and detaches.
#include "display_gamepad.h"
#include "pad_script.h"
#include <cstdio>

using namespace display::pad;

static int failures;
#define CHECK(c)                                                    \
    do {                                                            \
        if (!(c)) {                                                 \
            std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); \
            failures++;                                             \
        }                                                           \
    } while (0)

namespace {

RawPad pressed(std::initializer_list<SDL_GamepadButton> buttons) {
    RawPad raw;
    for (auto button : buttons) raw.down[button] = true;
    raw.face_labels = {SDL_GAMEPAD_BUTTON_LABEL_A, SDL_GAMEPAD_BUTTON_LABEL_B, SDL_GAMEPAD_BUTTON_LABEL_X,
                       SDL_GAMEPAD_BUTTON_LABEL_Y};
    return raw;
}

void test_buttons() {
    CHECK(translate(pressed({SDL_GAMEPAD_BUTTON_SOUTH})).buttons == kA);
    CHECK(translate(pressed({SDL_GAMEPAD_BUTTON_EAST})).buttons == kB);
    CHECK(translate(pressed({SDL_GAMEPAD_BUTTON_WEST})).buttons == kX);
    CHECK(translate(pressed({SDL_GAMEPAD_BUTTON_NORTH})).buttons == kY);
    // A Switch controller labels south B: the letters win over the positions.
    RawPad nintendo = pressed({SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_SOUTH});
    nintendo.face_labels = {SDL_GAMEPAD_BUTTON_LABEL_B, SDL_GAMEPAD_BUTTON_LABEL_A, SDL_GAMEPAD_BUTTON_LABEL_Y,
                            SDL_GAMEPAD_BUTTON_LABEL_X};
    CHECK(translate(nintendo).buttons == (kA | kB));
    RawPad station = pressed({SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST, SDL_GAMEPAD_BUTTON_WEST});
    station.face_labels = {SDL_GAMEPAD_BUTTON_LABEL_CROSS, SDL_GAMEPAD_BUTTON_LABEL_CIRCLE,
                           SDL_GAMEPAD_BUTTON_LABEL_SQUARE, SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE};
    CHECK(translate(station).buttons == (kA | kB | kX));
    RawPad unlabeled = pressed({SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_NORTH});
    unlabeled.face_labels = {};
    CHECK(translate(unlabeled).buttons == (kA | kY));

    CHECK(translate(pressed({SDL_GAMEPAD_BUTTON_DPAD_LEFT, SDL_GAMEPAD_BUTTON_DPAD_UP})).buttons == (kLeft | kUp));
    CHECK(translate(pressed({SDL_GAMEPAD_BUTTON_DPAD_RIGHT, SDL_GAMEPAD_BUTTON_DPAD_DOWN})).buttons ==
          (kRight | kDown));
    CHECK(translate(pressed({SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER})).buttons ==
          (kL | kR));
    CHECK(translate(pressed({SDL_GAMEPAD_BUTTON_START})).buttons == kPlus);
    CHECK(translate(pressed({SDL_GAMEPAD_BUTTON_BACK})).buttons == kMinus);
    CHECK(translate(pressed({SDL_GAMEPAD_BUTTON_LEFT_STICK})).buttons == kStickL);
    CHECK(translate(pressed({SDL_GAMEPAD_BUTTON_RIGHT_STICK})).buttons == kStickR);
    CHECK(translate(pressed({SDL_GAMEPAD_BUTTON_MISC1})).buttons == kHome);
    // Back and Start together are HOME alone.
    CHECK(translate(pressed({SDL_GAMEPAD_BUTTON_BACK, SDL_GAMEPAD_BUTTON_START, SDL_GAMEPAD_BUTTON_SOUTH})).buttons ==
          (kHome | kA));
    // Guide, or both stick clicks together, opens the menu and is no GamePad button.
    const PadState guide = translate(pressed({SDL_GAMEPAD_BUTTON_GUIDE}));
    CHECK(guide.guide && guide.buttons == 0);
    const PadState sticks =
        translate(pressed({SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK, SDL_GAMEPAD_BUTTON_SOUTH}));
    CHECK(sticks.guide && sticks.buttons == kA);

    RawPad triggers = pressed({});
    triggers.axes[SDL_GAMEPAD_AXIS_LEFT_TRIGGER] = 20000;
    CHECK(translate(triggers).buttons == kZL);
    triggers.axes[SDL_GAMEPAD_AXIS_LEFT_TRIGGER] = 8000;
    triggers.axes[SDL_GAMEPAD_AXIS_RIGHT_TRIGGER] = 32767;
    CHECK(translate(triggers).buttons == kZR);
}

void test_tuning() {
    // By position the face buttons keep the GamePad's places whatever they are labeled.
    Tuning by_position;
    by_position.face_by_position = true;
    CHECK(translate(pressed({SDL_GAMEPAD_BUTTON_EAST}), by_position).buttons == kA);
    CHECK(translate(pressed({SDL_GAMEPAD_BUTTON_SOUTH}), by_position).buttons == kB);
    CHECK(translate(pressed({SDL_GAMEPAD_BUTTON_NORTH}), by_position).buttons == kX);
    CHECK(translate(pressed({SDL_GAMEPAD_BUTTON_WEST}), by_position).buttons == kY);

    Tuning light;
    light.trigger = 4000;
    RawPad trigger = pressed({});
    trigger.axes[SDL_GAMEPAD_AXIS_RIGHT_TRIGGER] = 5000;
    CHECK(translate(trigger).buttons == 0);
    CHECK(translate(trigger, light).buttons == kZR);

    Tuning wide;
    wide.deadzone = 0.4f;
    RawPad nudge = pressed({});
    nudge.axes[SDL_GAMEPAD_AXIS_LEFTX] = 16384; // half travel
    CHECK(translate(nudge).left_x > 0.3f);
    CHECK(translate(nudge, wide).left_x > 0 && translate(nudge, wide).left_x < 0.2f);
    nudge.axes[SDL_GAMEPAD_AXIS_LEFTX] = 10000;
    CHECK(translate(nudge, wide).left_x == 0);

    // The shared copy hands back what was stored.
    SharedTuning shared;
    CHECK(shared.load() == Tuning{});
    Tuning mixed{0.2f, 9000, true, true, true, false};
    mixed.motion = MotionMode::Stick;
    shared.store(mixed);
    CHECK(shared.load() == mixed);
}

void test_orient() {
    PadState state;
    state.left_x = 0.5f;
    state.left_y = 0.8f;
    state.right_x = -0.2f;
    state.right_y = -0.9f;
    state.buttons = kA | kLeftStickUp | kLeftStickRight | kRightStickDown | kRightStickLeft | kStickL;
    CHECK(orient(state, {}) == state);

    Tuning invert_left;
    invert_left.invert_left_y = true;
    PadState inverted = orient(state, invert_left);
    CHECK(inverted.left_y == -0.8f && inverted.right_y == -0.9f && inverted.left_x == 0.5f);
    CHECK(inverted.buttons == (kA | kLeftStickDown | kLeftStickRight | kRightStickDown | kRightStickLeft | kStickL));
    Tuning invert_right;
    invert_right.invert_right_y = true;
    CHECK(orient(state, invert_right).buttons ==
          (kA | kLeftStickUp | kLeftStickRight | kRightStickUp | kRightStickLeft | kStickL));
    CHECK(orient(state, invert_right).right_y == 0.9f);

    Tuning swap;
    swap.swap_sticks = true;
    PadState swapped = orient(state, swap);
    CHECK(swapped.left_x == -0.2f && swapped.left_y == -0.9f && swapped.right_x == 0.5f && swapped.right_y == 0.8f);
    CHECK(swapped.buttons == (kA | kRightStickUp | kRightStickRight | kLeftStickDown | kLeftStickLeft | kStickR));
    CHECK(orient(swapped, swap) == state); // swapping twice puts them back

    // Inverting follows the physical stick, then swapping moves it: the old left stick, inverted, is now the right.
    Tuning both = swap;
    both.invert_left_y = true;
    PadState turned = orient(state, both);
    CHECK(turned.right_y == -0.8f && turned.left_y == -0.9f);
    CHECK(turned.buttons & kRightStickDown);
}

void test_sticks() {
    float x, y;
    stick(2000, -2000, x, y);
    CHECK(x == 0 && y == 0); // inside the dead zone
    stick(32767, 0, x, y);
    CHECK(x == 1 && y == 0);
    stick(-32768, 32767, x, y); // up is negative in SDL and positive here; the corner is clamped
    CHECK(x < 0 && y < 0 && std::hypot(x, y) <= 1.0001f);
    stick(0, -32767, x, y);
    CHECK(x == 0 && y == 1);
    stick(16384, 0, x, y);
    CHECK(x > 0.3f && x < 0.5f); // the dead zone is rescaled away

    RawPad raw = pressed({});
    raw.axes[SDL_GAMEPAD_AXIS_LEFTX] = -32767;
    raw.axes[SDL_GAMEPAD_AXIS_RIGHTY] = 32767;
    PadState state = translate(raw);
    CHECK(state.left_x == -1 && state.right_y == -1);
    CHECK(state.buttons == (kLeftStickLeft | kRightStickDown));
    raw.axes[SDL_GAMEPAD_AXIS_LEFTX] = 10000; // past the dead zone but short of half travel
    CHECK(translate(raw).buttons == kRightStickDown);
}

void test_merge() {
    PadState a, b;
    a.buttons = kA;
    a.left_x = 0.3f;
    b.buttons = kB;
    b.left_x = -0.8f;
    b.guide = true;
    PadState both = merge(a, b);
    CHECK(both.buttons == (kA | kB) && both.guide && both.left_x == -0.8f);
}

std::vector<MenuKey> step(Router &router, PadState state, Target target, uint64_t time, PadState *guest = nullptr) {
    std::vector<MenuKey> keys;
    PadState result = router.update(state, state, target, time, keys);
    if (guest) *guest = result;
    return keys;
}

bool has(const std::vector<MenuKey> &keys, int key, bool down, bool repeat = false) {
    for (const auto &k : keys)
        if (k.key == key && k.down == down && k.repeat == repeat) return true;
    return false;
}

void test_menu() {
    Router router;
    PadState guest;
    PadState state;
    step(router, state, Target::Menu, 0);
    state.buttons = kDown;
    auto keys = step(router, state, Target::Menu, 0, &guest);
    CHECK(keys.size() == 1 && has(keys, kKeyDown, true));
    CHECK(guest == PadState{}); // the guest sees nothing while the menu is up
    CHECK(step(router, state, Target::Menu, 100).empty());
    CHECK(has(step(router, state, Target::Menu, 400), kKeyDown, true, true)); // repeats after the delay
    CHECK(step(router, state, Target::Menu, 450).empty());
    CHECK(has(step(router, state, Target::Menu, 500), kKeyDown, true, true));
    state.buttons = 0;
    CHECK(has(step(router, state, Target::Menu, 520), kKeyDown, false));

    // The left stick moves the focus too, with some play before it lets go.
    state.left_x = 0.6f;
    CHECK(has(step(router, state, Target::Menu, 1000), kKeyRight, true));
    state.left_x = 0.4f;
    CHECK(step(router, state, Target::Menu, 1010).empty());
    state.left_x = 0.2f;
    CHECK(has(step(router, state, Target::Menu, 1020), kKeyRight, false));
    state.left_x = 0;

    // A activates and does not repeat, B goes back, Y is the Menu key, L and R change tabs.
    state.buttons = kA | kB | kY | kL | kR;
    keys = step(router, state, Target::Menu, 2000);
    CHECK(has(keys, kKeyMenu, true));
    CHECK(has(keys, kKeyReturn, true) && has(keys, kKeyBack, true) && has(keys, kKeyPageUp, true) &&
          has(keys, kKeyPageDown, true));
    keys = step(router, state, Target::Menu, 3000);
    CHECK(!has(keys, kKeyReturn, true, true) && !has(keys, kKeyBack, true, true));
    CHECK(has(keys, kKeyPageUp, true, true));
    // The target loses the controller: held keys are released.
    keys = step(router, state, Target::None, 3010);
    CHECK(has(keys, kKeyReturn, false) && has(keys, kKeyPageDown, false));
    state.buttons = 0;
}

void test_guest() {
    Router router;
    PadState guest, state;
    state.buttons = kA;
    state.left_y = 0.9f;
    auto keys = step(router, state, Target::Guest, 0, &guest);
    CHECK(keys.empty());                            // no menu keys over the guest
    CHECK(guest.buttons == 0 && guest.left_y == 0); // held on arrival: wait for the release
    state.buttons = kB;
    step(router, state, Target::Guest, 10, &guest);
    CHECK(guest.buttons == kB);
    state.buttons = kA | kB; // pressed again
    step(router, state, Target::Guest, 20, &guest);
    CHECK(guest.buttons == (kA | kB));

    // Guide opens the menu over the guest and closes it again.
    state.guide = true;
    keys = step(router, state, Target::Guest, 30);
    CHECK(has(keys, kKeyEscape, true));
    CHECK(!has(keys, kKeyReturn, true)); // A goes to the guest only
    state.guide = false;
    CHECK(has(step(router, state, Target::Guest, 40), kKeyEscape, false));
    // Nobody gets a window's input while no window is active.
    state.guide = true;
    keys = step(router, state, Target::None, 50, &guest);
    CHECK(keys.empty() && guest == PadState{});

    // A press that closes the menu does not reach the guest.
    Router closing;
    PadState press;
    press.buttons = kB;
    step(closing, press, Target::Menu, 0);
    step(closing, press, Target::Guest, 10, &guest);
    CHECK(guest.buttons == 0);
    press.buttons = 0;
    step(closing, press, Target::Guest, 20, &guest);
    press.buttons = kB;
    step(closing, press, Target::Guest, 30, &guest);
    CHECK(guest.buttons == kB);

    // A button held in the game does not press in the menu that opens over it, and a stick held
    // across the switch stays still for the guest until it returns to centre.
    Router opening;
    PadState held;
    held.buttons = kA | kDown;
    held.left_x = 0.9f;
    step(opening, held, Target::Guest, 0, &guest);
    step(opening, held, Target::Guest, 10, &guest);
    keys = step(opening, held, Target::Menu, 20);
    CHECK(!has(keys, kKeyReturn, true) && !has(keys, kKeyDown, true));
    held.buttons = 0;
    step(opening, held, Target::Menu, 30);
    held.buttons = kA;
    CHECK(has(step(opening, held, Target::Menu, 40), kKeyReturn, true));
    held.buttons = 0;
    step(opening, held, Target::Guest, 50, &guest);
    CHECK(guest.left_x == 0);
    held.left_x = 0;
    step(opening, held, Target::Guest, 60, &guest);
    held.left_x = 0.5f;
    step(opening, held, Target::Guest, 70, &guest);
    CHECK(guest.left_x == 0.5f);
}

// The pairs that mean HOME and the menu, pressed and let go one button after the other as fingers do.
void test_chords() {
    constexpr auto kL3 = SDL_GAMEPAD_BUTTON_LEFT_STICK, kR3 = SDL_GAMEPAD_BUTTON_RIGHT_STICK;
    constexpr auto kBack = SDL_GAMEPAD_BUTTON_BACK, kStart = SDL_GAMEPAD_BUTTON_START;
    Chord menu(kL3, kR3), home(kBack, kStart);
    const auto at = [&](uint64_t time, std::initializer_list<SDL_GamepadButton> buttons,
                        Target target = Target::Guest) {
        RawPad raw = pressed(buttons);
        home.update(raw, target, time);
        menu.update(raw, target, time);
        return translate(raw);
    };
    // Opening the menu: the guest never gets the first stick click.
    Router router;
    PadState guest;
    step(router, at(0, {}), Target::Guest, 0);
    for (uint64_t time : {10, 26}) {
        CHECK(step(router, at(time, {kL3}), Target::Guest, time, &guest).empty());
        CHECK(guest.buttons == 0);
    }
    CHECK(has(step(router, at(42, {kL3, kR3}), Target::Guest, 42, &guest), kKeyEscape, true));
    CHECK(guest.buttons == 0);
    CHECK(has(step(router, at(58, {kR3}, Target::Menu), Target::Menu, 58), kKeyEscape, false));
    step(router, at(74, {}, Target::Menu), Target::Menu, 74);
    // Closing it: nor the one that is let go last.
    step(router, at(500, {kR3}, Target::Menu), Target::Menu, 500);
    CHECK(has(step(router, at(516, {kL3, kR3}, Target::Menu), Target::Menu, 516), kKeyEscape, true));
    for (uint64_t time : {532, 548, 700}) {
        step(router, at(time, {kR3}), Target::Guest, time, &guest);
        CHECK(guest.buttons == 0);
    }
    step(router, at(716, {}), Target::Guest, 716, &guest);
    CHECK(guest.buttons == 0);

    // HOME alone, without Minus before it or Plus after it.
    CHECK(at(1000, {kBack}).buttons == 0);
    CHECK(at(1030, {kBack, kStart}).buttons == kHome);
    CHECK(at(1060, {kStart}).buttons == 0);
    CHECK(at(1200, {kStart}).buttons == 0);
    CHECK(at(1216, {}).buttons == 0);

    // Each button alone still works, a moment later, and as long as it was held.
    CHECK(at(2000, {kStart, SDL_GAMEPAD_BUTTON_SOUTH}).buttons == kA);
    CHECK(at(2049, {kStart}).buttons == 0);
    CHECK(at(2050, {kStart}).buttons == kPlus);
    CHECK(at(2100, {}).buttons == kPlus);
    CHECK(at(2149, {}).buttons == kPlus);
    CHECK(at(2150, {}).buttons == 0);
    // Also one let go before that, however late the next look at the controller is.
    CHECK(at(3000, {kL3}).buttons == 0);
    CHECK(at(3016, {}).buttons == 0);
    CHECK(at(3080, {}).buttons == kStickL);
    CHECK(at(3096, {}).buttons == 0);

    // Every press and release arrives in order: a double tap, and also when the looks at the controller are late.
    const auto becomes = [&](uint64_t time, std::initializer_list<uint32_t> expected) {
        for (uint32_t buttons : expected) {
            const PadState state = at(time += 16, {});
            CHECK(state.buttons == buttons && !state.guide);
        }
    };
    at(4000, {kL3});
    at(4016, {});
    at(4032, {kL3});
    CHECK(at(4048, {}).buttons == 0);
    becomes(4048, {kStickL, 0, kStickL, 0, 0});
    at(5000, {kStart});
    at(5016, {});
    at(5032, {kStart});
    CHECK(at(5200, {}).buttons == kPlus);
    becomes(5200, {0, kPlus, kPlus, 0, 0}); // the last release was seen at 5200
    // Buttons that follow each other are no pair, however close.
    at(6000, {kL3});
    at(6016, {kR3});
    CHECK(at(6080, {}).buttons == kStickL);
    becomes(6080, {kStickR, kStickR, kStickR, 0, 0});
    // A tap right before the pair still counts, and comes before it.
    at(7000, {kBack});
    at(7016, {});
    at(7032, {kStart});
    at(7048, {kBack, kStart});
    CHECK(at(7064, {kBack, kStart}).buttons == kMinus);
    CHECK(at(7080, {kBack, kStart}).buttons == 0);
    CHECK(at(7096, {kBack, kStart}).buttons == kHome);
    CHECK(at(7112, {kStart}).buttons == 0);
    CHECK(at(7300, {}).buttons == 0);

    // So does a press that the target should have had before the second button was seen.
    at(7400, {kL3});
    CHECK(at(7480, {kL3, kR3}).buttons == kStickL);
    CHECK(at(7496, {kL3, kR3}).guide);
    CHECK(at(7512, {}).buttons == 0);

    // What was pressed for another target does not reach the guest, neither late nor while it is still held.
    for (const Target other : {Target::Menu, Target::None}) {
        at(8000, {}, other);
        at(8016, {kStart}, other);
        CHECK(at(8032, {}).buttons == 0);
        becomes(8032, {0, 0, 0, 0, 0});
        at(8200, {}, other);
        at(8216, {kStart}, other);
        for (uint64_t time : {8232, 8248, 8264, 8280, 8400}) CHECK(at(time, {kStart}).buttons == 0);
        at(8416, {});
        at(8432, {kStart});
        CHECK(at(8482, {kStart}).buttons == kPlus);
        at(8498, {});
        CHECK(at(8600, {}).buttons == 0);
        // Nor does one that the guest had before.
        at(8616, {kL3});
        at(8632, {}, other);
        for (uint64_t time : {8648, 8664, 8680, 8696}) CHECK(at(time, {}).buttons == 0);
    }
    // A button held since then still makes a pair with the other.
    at(9000, {kL3}, Target::Menu);
    CHECK(at(9016, {kL3, kR3}).guide);
    CHECK(at(9032, {kL3, kR3}, Target::Menu).guide); // still held for the menu
    CHECK(!at(9048, {}, Target::Menu).guide);
}

void test_motion() {
    Aim aim;
    PadState pad;
    pad.right_y = 1;
    pad.buttons = kRightStickUp | kA;
    aim.update(pad, MotionMode::Mouse, true, 1);
    aim.drag(0, -120);
    auto mouse = aim.update(pad, MotionMode::Mouse, true, 50'000'001);
    CHECK(std::abs(mouse.angle.x + 0.05f) < 1e-6f && std::abs(mouse.gyro.x + 1) < 1e-5f);
    CHECK(mouse.dir.y.z < 0 && mouse.dir.z.y > 0 && pad.right_y == 1);
    // Looks closer together than a frame leave the rate, and lose no movement.
    aim.drag(0, -120);
    CHECK(aim.update(pad, MotionMode::Mouse, true, 54'000'001).gyro.x == mouse.gyro.x);
    auto next = aim.update(pad, MotionMode::Mouse, true, 66'000'001);
    CHECK(std::abs(next.angle.x + 0.1f) < 1e-6f && next.gyro.x < mouse.gyro.x);
    mouse = next;
    auto held = aim.update(pad, MotionMode::Mouse, true, 100'000'001);
    CHECK(held.gyro.length() == 0 && held.angle.x == mouse.angle.x);
    aim.update(pad, MotionMode::Stick, true, 150'000'001);
    pad.right_y = 1;
    pad.buttons |= kRightStickUp;
    auto stick = aim.update(pad, MotionMode::Stick, true, 200'000'001);
    CHECK(std::abs(stick.gyro.x + 1.f / 3) < 1e-5f && pad.right_y == 0 && pad.buttons == kA);
    auto paused = aim.update(pad, MotionMode::Stick, false, 250'000'001);
    CHECK(paused.gyro.length() == 0 && paused.angle.x == stick.angle.x);
    auto off = aim.update(pad, MotionMode::Off, true, 300'000'001);
    CHECK(off.angle.length() == 0 && off.dir.y.y == Motion{}.dir.y.y);

    Motion m;
    for (int i = 0; i < 10000; ++i) m.move({0.001f, 0.002f, -0.003f}, 0.01f);
    CHECK(std::abs(m.dir.x.length() - 1) < 1e-5f && std::abs(m.dir.y.dot(m.dir.z)) < 1e-5f);
    CHECK(std::abs(m.acc.length() - 1) < 1e-5f);
}

void test_script() {
    Controller controller;
    Script script("1,0,1,-0.5,0;4,0,0,0,0", "0,0,0,0;2,30,0,0;4,30,0,0");
    controller.update({{kA | kLeftStickLeft, -1}, {}});
    script.apply(controller, 0);
    CHECK(controller.read().pad.left_x == -1);
    script.apply(controller, 1);
    auto [pad, motion] = controller.read();
    CHECK(pad.buttons == (kA | kLeftStickUp | kRightStickLeft));
    CHECK(pad.left_y == 1 && pad.right_x == -0.5f && pad.left_x == 0);
    CHECK(std::abs(motion.angle.x + 15.f / 360) < 1e-6f && std::abs(motion.gyro.x + 2.5f) < 1e-5f);
    for (int frame = 2; frame <= 6; ++frame) {
        controller.update({{kB, 1}, {}});
        script.apply(controller, frame);
    }
    auto held = controller.read();
    CHECK(held.pad.left_x == 0 && held.pad.buttons == kB && held.motion.gyro.length() == 0);
    CHECK(std::abs(held.motion.dir.z.y - std::sin(Motion::pitch + std::numbers::pi_v<float> / 6)) < 1e-6f);
    for (auto bad : {"0,0,0,0", "1,0,0,0,2", "0,nan,0,0,0", "1,0,0,0,0;1,1,0,0,0"}) {
        try {
            Script invalid(bad, nullptr);
            CHECK(false);
        } catch (const std::invalid_argument &) {}
    }
}

// Starts SDL with only the virtual devices of the tests. A real controller would add its own input, and the tests
// would vibrate it. SDL_Quit forgets the hints, and the environment cannot change these.
bool start_sdl() {
    SDL_SetHintWithPriority(SDL_HINT_JOYSTICK_HIDAPI, "0", SDL_HINT_OVERRIDE);
    SDL_SetHintWithPriority(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT, "0xffff/0xffff", SDL_HINT_OVERRIDE);
    if (!SDL_Init(SDL_INIT_GAMEPAD)) {
        std::printf("skip virtual devices: %s\n", SDL_GetError());
        return false;
    }
    const bool isolated = !SDL_HasJoystick();
    CHECK(isolated);
    if (!isolated) SDL_Quit(); // before a test vibrates it
    return isolated;
}

// A virtual controller stands in for hardware: it shows up as a gamepad, its state is read and it
// goes away without leaving anything open.
void test_virtual_controller() {
    if (!start_sdl()) return;
    {
        Gamepads pads;
        CHECK(pads.available() && !pads.connected());
        SDL_VirtualJoystickDesc desc;
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
        desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        desc.name = "Virtual test pad";
        SDL_VirtualJoystickSensorDesc sensors[] = {{SDL_SENSOR_GYRO, 100}, {SDL_SENSOR_ACCEL, 100}};
        desc.sensors = sensors;
        desc.nsensors = 2;
        desc.SetSensorsEnabled = [](void *, bool) { return true; };
        struct Motors {
            uint16_t low = 0, high = 0;
        } motors;
        desc.userdata = &motors;
        desc.Rumble = [](void *user, Uint16 low, Uint16 high) {
            *static_cast<Motors *>(user) = {low, high};
            return true;
        };
        SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
        CHECK(id != 0);
        if (id) {
            SDL_PumpEvents();
            auto poll = [&] {
                SDL_Event event;
                while (SDL_PollEvent(&event)) {
                    if ((event.type == SDL_EVENT_GAMEPAD_ADDED || event.type == SDL_EVENT_GAMEPAD_REMOVED) &&
                        event.gdevice.which == id)
                        pads.handle(event);
                    if (event.type == SDL_EVENT_GAMEPAD_SENSOR_UPDATE && event.gsensor.which == id) pads.handle(event);
                }
            };
            poll();
            CHECK(pads.connected());
            SDL_Joystick *joystick = SDL_OpenJoystick(id);
            SDL_SetJoystickVirtualButton(joystick, SDL_GAMEPAD_BUTTON_SOUTH, true);
            SDL_SetJoystickVirtualAxis(joystick, SDL_GAMEPAD_AXIS_LEFTX, 32767);
            SDL_UpdateJoysticks();
            PadState state = pads.states(Target::Guest).menu;
            CHECK(state.buttons & kA);
            CHECK(state.left_x == 1);
            pads.motion(state, MotionMode::Auto, true, SDL_GetTicksNS());
            const float gyro[] = {std::numbers::pi_v<float>, 0, 0};
            const float accel[] = {0, SDL_STANDARD_GRAVITY, 0};
            CHECK(SDL_SendJoystickVirtualSensorData(joystick, SDL_SENSOR_ACCEL, 1, accel, 3));
            CHECK(SDL_SendJoystickVirtualSensorData(joystick, SDL_SENSOR_GYRO, 1, gyro, 3));
            CHECK(SDL_SendJoystickVirtualSensorData(joystick, SDL_SENSOR_GYRO, 10'000'001, gyro, 3));
            SDL_UpdateJoysticks();
            poll();
            auto sample = pads.motion(state, MotionMode::Auto, true, SDL_GetTicksNS());
            CHECK((sample.acc - Motion{}.acc).length() < 1e-5f);
            CHECK(std::abs(sample.gyro.x + 0.5f) < 1e-5f);
            CHECK(std::abs(sample.angle.x + 0.005f) < 1e-6f && sample.dir.z.y > 0);
            const float yaw[] = {0, std::numbers::pi_v<float>, 0};
            const float tilted[] = {0, 0, -SDL_STANDARD_GRAVITY};
            CHECK(SDL_SendJoystickVirtualSensorData(joystick, SDL_SENSOR_ACCEL, 20'000'001, tilted, 3));
            CHECK(SDL_SendJoystickVirtualSensorData(joystick, SDL_SENSOR_GYRO, 20'000'001, yaw, 3));
            SDL_UpdateJoysticks();
            poll();
            auto turned = pads.motion(state, MotionMode::Auto, true, SDL_GetTicksNS());
            CHECK(std::abs(turned.acc.z + std::cos(Motion::pitch)) < 1e-5f && turned.acc.y > 0);
            CHECK((turned.gyro + Motion{}.acc * 0.5f).length() < 1e-5f);
            pads.rumble(true);
            CHECK(motors.low && motors.high);
            pads.rumble(false);
            CHECK(!motors.low && !motors.high);
            SDL_CloseJoystick(joystick);
            SDL_DetachVirtualJoystick(id);
            SDL_PumpEvents();
            poll();
            CHECK(!pads.connected() && pads.states(Target::Guest).menu == PadState{});
            CHECK(pads.motion(state, MotionMode::Auto, true, SDL_GetTicksNS()).gyro.length() == 0);
        }
    }
    SDL_Quit();
}

void test_bindings() {
    const Tuning base{0.3f, 9000};
    CHECK(Profile::parse("", base).tuning == base && Profile::parse("", base).bindings == Bindings{});
    const Profile own =
        Profile::parse("deadzone=0.2;trigger=0.5;faces=1;swapSticks=1;rumble=0.25;a=16;a2=27;minus=-1", base);
    CHECK(own.tuning.deadzone == 0.2f && own.tuning.trigger == 16384 && own.tuning.face_by_position &&
          own.tuning.swap_sticks);
    CHECK(own.rumble == 0.25f && own.bindings.outputs[0].first == 16 &&
          own.bindings.outputs[0].second == kRightTrigger);
    // Text that cannot be right changes nothing.
    const Profile bad = Profile::parse("deadzone=x;=1;a;a=99;a=1.5;a3=1;zz=1;;trigger=nan;b=-2", base);
    CHECK(bad.tuning == base && bad.bindings == Bindings{});

    // A paddle presses A in addition to its button, and a button can move to another one.
    Bindings bindings = Profile::parse("a2=16;b=9;l=1", {}).bindings;
    CHECK(translate(pressed({SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1}), {}, bindings).buttons == kA);
    CHECK(translate(pressed({SDL_GAMEPAD_BUTTON_SOUTH}), {}, bindings).buttons == kA);
    CHECK(translate(pressed({SDL_GAMEPAD_BUTTON_LEFT_SHOULDER}), {}, bindings).buttons == kB);
    CHECK(translate(pressed({SDL_GAMEPAD_BUTTON_EAST}), {}, bindings).buttons == kL);
    bindings = Profile::parse("home=26;zl=5", {}).bindings;
    RawPad trigger = pressed({});
    trigger.axes[SDL_GAMEPAD_AXIS_LEFT_TRIGGER] = 32767;
    CHECK(translate(trigger, {}, bindings).buttons == kHome);
    // The pairs keep their meaning whatever their buttons are bound to.
    bindings = Profile::parse("a2=4;b2=6;x2=7;y2=8", {}).bindings;
    CHECK(translate(pressed({SDL_GAMEPAD_BUTTON_BACK, SDL_GAMEPAD_BUTTON_START}), {}, bindings).buttons == kHome);
    const PadState menu =
        translate(pressed({SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK}), {}, bindings);
    CHECK(menu.guide && !menu.buttons);

    // The menu and the guest can see different buttons. One held as the menu closes stays unpressed as the guest has
    // it.
    Router router;
    std::vector<MenuKey> keys;
    PadState plain, bound;
    plain.buttons = kB;
    bound.buttons = kL;
    router.update({}, {}, Target::Menu, 0, keys);
    router.update(plain, bound, Target::Menu, 10, keys);
    CHECK(keys.size() == 1 && has(keys, kKeyBack, true));
    CHECK(router.update(plain, bound, Target::Guest, 20, keys).buttons == 0);
    router.update({}, {}, Target::Guest, 30, keys);
    CHECK(router.update(plain, bound, Target::Guest, 40, keys).buttons == kL);
}

void test_setup() {
    RawJoystick rest{std::vector<bool>(12), {0, 0, 0, 0}, {0}};
    Setup setup(rest);
    // One trigger rests at the end of its axis, which it reports late.
    rest.axes[2] = -32768;
    setup.update(rest);
    const auto give = [&](auto change) {
        RawJoystick raw = rest;
        change(raw);
        const size_t before = setup.step();
        setup.update(raw);
        CHECK(setup.step() == before + 1);
        setup.update(raw); // still held
        CHECK(setup.step() == before + 1);
        setup.update(rest);
    };
    for (int button : {1, 2, 0, 3}) give([&](RawJoystick &raw) { raw.buttons[button] = true; });
    for (int side : {SDL_HAT_UP, SDL_HAT_DOWN, SDL_HAT_LEFT}) give([&](RawJoystick &raw) { raw.hats[0] = side; });
    give([&](RawJoystick &raw) { raw.hats[0] = SDL_HAT_RIGHT; });
    // A button that has a place already skips a step, here the left shoulder.
    give([&](RawJoystick &raw) { raw.buttons[1] = true; });
    give([&](RawJoystick &raw) { raw.buttons[5] = true; });
    setup.back();
    setup.update(rest);
    CHECK(setup.step() == 9);
    give([&](RawJoystick &raw) { raw.buttons[6] = true; });
    give([&](RawJoystick &raw) { raw.axes[2] = 32767; });
    give([&](RawJoystick &raw) { raw.axes[3] = -32768; });
    while (setup.step() < Setup::kFirstStick) setup.skip();
    setup.update(rest);
    give([&](RawJoystick &raw) { raw.axes[0] = 32767; });
    give([&](RawJoystick &raw) { raw.axes[1] = -32768; });
    CHECK(!setup.done());
    // A stick's axis has one place, whichever way it is pushed.
    RawJoystick same = rest;
    same.axes[0] = -32768;
    setup.update(same);
    CHECK(setup.step() == 18);
    setup.update(rest);
    give([&](RawJoystick &raw) { raw.buttons[2] = true; });
    setup.skip();
    CHECK(setup.done());
    const std::string mapping = setup.mapping({}, "Odd, pad");
    CHECK(mapping == std::string(32, '0') +
                         ",Odd  pad,a:b1,b:b2,x:b0,y:b3,dpup:h0.1,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,"
                         "rightshoulder:b6,lefttrigger:a2,righttrigger:-a3,leftx:a0,lefty:a1~,platform:" +
                         SDL_GetPlatform() + ",");
    // The button and the hat held as it starts count after they were let go.
    RawJoystick held = rest;
    held.buttons[0] = true;
    held.hats[0] = SDL_HAT_UP;
    Setup early(held);
    early.update(held);
    early.update(held);
    CHECK(early.step() == 0);
    early.update(rest);
    early.update(held);
    CHECK(early.step() == 1);
    // The two halves of an axis can be two triggers.
    Setup shared(rest);
    while (shared.step() < 10) shared.skip();
    for (int value : {32767, -32768}) {
        shared.update(rest);
        RawJoystick pulled = rest;
        pulled.axes[3] = int16_t(value);
        shared.update(pulled);
    }
    CHECK(shared.step() == 12);
    Setup empty(rest);
    while (!empty.done()) empty.skip();
    CHECK(empty.mapping({}, "x").empty());
}

// A virtual device whose state the test sets.
struct Device {
    struct Motors {
        uint16_t low = 0, high = 0;
    } motors;
    SDL_JoystickID id = 0;
    SDL_Joystick *joystick = nullptr;

    Device(const char *name, uint16_t vendor, uint16_t product, SDL_JoystickType type, bool gyro = false) {
        SDL_VirtualJoystickDesc desc;
        SDL_INIT_INTERFACE(&desc);
        desc.type = type;
        desc.vendor_id = vendor;
        desc.product_id = product;
        desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
        desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        desc.name = name;
        const SDL_VirtualJoystickSensorDesc sensors[] = {{SDL_SENSOR_GYRO, 100}};
        desc.sensors = sensors;
        desc.nsensors = gyro;
        desc.SetSensorsEnabled = [](void *, bool) { return true; };
        desc.userdata = &motors;
        desc.Rumble = [](void *user, Uint16 low, Uint16 high) {
            *static_cast<Motors *>(user) = {low, high};
            return true;
        };
        id = SDL_AttachVirtualJoystick(&desc);
        joystick = SDL_OpenJoystick(id);
        CHECK(id && joystick);
    }
    ~Device() {
        SDL_CloseJoystick(joystick);
        SDL_DetachVirtualJoystick(id);
    }
    void press(int button, bool down = true) {
        SDL_SetJoystickVirtualButton(joystick, button, down);
        SDL_UpdateJoysticks();
    }
    void axis(int index, int16_t value) {
        SDL_SetJoystickVirtualAxis(joystick, index, value);
        SDL_UpdateJoysticks();
    }
};

// Only what the test attaches takes part.
void pump(Gamepads &pads, std::initializer_list<const Device *> devices) {
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        const bool pad = event.type == SDL_EVENT_GAMEPAD_ADDED || event.type == SDL_EVENT_GAMEPAD_REMOVED;
        for (const Device *device : devices)
            if (pad && event.gdevice.which == device->id) pads.handle(event);
    }
}

const Gamepads::Info *info(const std::vector<Gamepads::Info> &list, const Device &device) {
    const auto found = std::ranges::find(list, device.id, &Gamepads::Info::id);
    return found == list.end() ? nullptr : &*found;
}

void test_devices() {
    if (!start_sdl()) return;
    {
        Gamepads pads;
        Device first("First", 0x1111, 1, SDL_JOYSTICK_TYPE_GAMEPAD, true),
            second("Second", 0x1111, 2, SDL_JOYSTICK_TYPE_GAMEPAD, true);
        pump(pads, {&first, &second});
        auto list = pads.list({});
        CHECK(info(list, first) && info(list, first)->ready && info(list, first)->name == "First");
        CHECK(info(list, first)->model == "1111-0001" && info(list, first)->rumble && info(list, first)->gyro);
        CHECK(!info(list, first)->sources[SDL_GAMEPAD_BUTTON_GUIDE]);

        // Settings reach the model they are for, and only the guest.
        pads.set_profile("1111-0002", "a=9;l=-1;rumble=0.5");
        second.press(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
        auto states = pads.states(Target::Guest);
        CHECK(states.guest.buttons == kA && states.menu.buttons == kL);
        list = pads.list({});
        CHECK(info(list, second)->held == 1u << SDL_GAMEPAD_BUTTON_LEFT_SHOULDER &&
              info(list, second)->guest.buttons == kA);
        CHECK(!info(list, first)->held);
        second.press(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, false);
        first.press(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER);
        CHECK(pads.states(Target::Guest).guest.buttons == kL);

        // Motion follows the controller in use, and stays while both are.
        const auto sensing = [&](const Device &device) {
            return SDL_GamepadSensorEnabled(SDL_GetGamepadFromID(device.id), SDL_SENSOR_GYRO);
        };
        CHECK(sensing(first) && !sensing(second));
        second.press(SDL_GAMEPAD_BUTTON_SOUTH);
        pads.states(Target::Guest);
        CHECK(sensing(first) && !sensing(second));
        first.press(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, false);
        pads.states(Target::Guest);
        CHECK(!sensing(first) && sensing(second));
        second.press(SDL_GAMEPAD_BUTTON_SOUTH, false);
        pads.states(Target::Guest);
        CHECK(!sensing(first) && sensing(second));

        // The controller whose layout is asked for drives nothing meanwhile, and the others still do.
        CHECK(pads.begin_setup(first.id));
        first.press(SDL_GAMEPAD_BUTTON_SOUTH);
        CHECK(!pads.states(Target::Menu).menu.buttons);
        second.press(SDL_GAMEPAD_BUTTON_EAST);
        CHECK(pads.states(Target::Menu).menu.buttons == kB);
        second.press(SDL_GAMEPAD_BUTTON_EAST, false);
        first.press(SDL_GAMEPAD_BUTTON_SOUTH, false);
        pads.end_setup();

        pads.rumble(true);
        CHECK(first.motors.low == 0x8000 && first.motors.high == 0xC000);
        CHECK(second.motors.low == 0x4000 && second.motors.high == 0x6000);
        pads.rumble(false);
        CHECK(!first.motors.low && !second.motors.low);
        pads.test_rumble(second.id);
        CHECK(!first.motors.low && second.motors.low == 0x4000);
    }
    {
        // A thumb resting on a Steam controller, or a controller without a gyro, does not hold or take the motion.
        Gamepads pads;
        Device steam("Steam", 0x28de, 0x1142, SDL_JOYSTICK_TYPE_GAMEPAD, true),
            other("Other", 0x1111, 3, SDL_JOYSTICK_TYPE_GAMEPAD, true),
            plain("Plain", 0x1111, 4, SDL_JOYSTICK_TYPE_GAMEPAD);
        pump(pads, {&steam, &other, &plain});
        steam.press(SDL_GAMEPAD_BUTTON_MISC3);
        other.press(SDL_GAMEPAD_BUTTON_SOUTH);
        plain.press(SDL_GAMEPAD_BUTTON_SOUTH);
        pads.states(Target::Guest);
        CHECK(SDL_GamepadSensorEnabled(SDL_GetGamepadFromID(other.id), SDL_SENSOR_GYRO));
        CHECK(!SDL_GamepadSensorEnabled(SDL_GetGamepadFromID(steam.id), SDL_SENSOR_GYRO));
    }
    std::string mapping;
    {
        // A joystick without a layout is listed and does nothing until its setup is done.
        Gamepads pads;
        Device odd("Odd stick", 0x2222, 1, SDL_JOYSTICK_TYPE_UNKNOWN);
        pump(pads, {&odd});
        odd.press(3);
        auto list = pads.list({});
        CHECK(info(list, odd) && !info(list, odd)->ready && info(list, odd)->name == "Odd stick");
        CHECK(!pads.states(Target::Guest).guest.buttons);
        odd.press(3, false);
        CHECK(!pads.poll_setup() && pads.begin_setup(odd.id));
        pads.poll_setup();
        odd.press(3);
        CHECK(pads.poll_setup()->step() == 1);
        odd.press(3, false);
        pads.poll_setup();
        while (!pads.poll_setup()->done()) pads.poll_setup()->skip();
        mapping = pads.setup_mapping();
        pads.end_setup();
        CHECK(!pads.add_mapping("nonsense"));
        CHECK(pads.add_mapping(mapping.c_str()));
        pump(pads, {&odd});
        list = pads.list({});
        CHECK(info(list, odd)->ready);
        odd.press(3);
        CHECK(pads.states(Target::Guest).guest.buttons == kA);
    }
    SDL_Quit();
    // The next start gets the saved layout first and the controller later.
    if (!start_sdl()) return;
    for (const bool saved : {false, true}) {
        Gamepads pads;
        if (saved) CHECK(pads.add_mapping(mapping.c_str()));
        Device odd("Odd stick", 0x2222, 1, SDL_JOYSTICK_TYPE_UNKNOWN);
        pump(pads, {&odd});
        odd.press(3);
        CHECK(pads.states(Target::Guest).guest.buttons == (saved ? kA : 0));
    }
    SDL_Quit();
}

// Each type of controller with names or letters of its own, by the IDs of a real one: its letters
// give the right buttons and every button it has gets a name of its own.
void test_types() {
    if (!start_sdl()) return;
    const struct {
        uint16_t vendor, product;
        SDL_GamepadType type;
        uint32_t south, east, west, north;
        const char *bottom, *trigger;
    } types[] = {
        {0x045e, 0x028e, SDL_GAMEPAD_TYPE_XBOX360, kA, kB, kX, kY, "A", "LT"},
        {0x054c, 0x0268, SDL_GAMEPAD_TYPE_PS3, kA, kB, kX, kY, "Cross", "L2"},
        {0x054c, 0x09cc, SDL_GAMEPAD_TYPE_PS4, kA, kB, kX, kY, "Cross", "L2"},
        {0x054c, 0x0ce6, SDL_GAMEPAD_TYPE_PS5, kA, kB, kX, kY, "Cross", "L2"},
        {0x057e, 0x2009, SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO, kB, kA, kY, kX, "B", "ZL"},
        {0x057e, 0x2006, SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT, kB, kA, kY, kX, "B", "ZL"},
        {0x057e, 0x2007, SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT, kB, kA, kY, kX, "B", "ZL"},
        {0x057e, 0x0337, SDL_GAMEPAD_TYPE_GAMECUBE, kA, kX, kB, kY, "A", "L"},
#if SDL_VERSION_ATLEAST(3, 6, 0)
        {0x28de, 0x1142, SDL_GAMEPAD_TYPE_STEAM, kA, kB, kX, kY, "A", "LT"},
#endif
    };
    for (const auto &type : types) {
        Gamepads pads;
        Device device("Typed", type.vendor, type.product, SDL_JOYSTICK_TYPE_GAMEPAD);
        pump(pads, {&device});
        const auto list = pads.list({});
        const auto *pad = info(list, device);
        CHECK(pad && pad->ready);
        if (!pad || !pad->ready) continue;
        SDL_Gamepad *gamepad = SDL_GetGamepadFromID(device.id);
        RawPad raw;
        for (int i = 0; i < 4; i++) raw.face_labels[i] = SDL_GetGamepadButtonLabel(gamepad, SDL_GamepadButton(i));
        const uint32_t faces[] = {type.south, type.east, type.west, type.north};
        for (int i = 0; i < 4; i++) {
            raw.down.reset();
            raw.down[i] = true;
            const uint32_t got = translate(raw).buttons;
            if (got != faces[i])
                std::printf("%04x:%04x type %d button %d gives %x\n", type.vendor, type.product,
                            SDL_GetGamepadType(gamepad), i, got);
            CHECK(got == faces[i]);
        }
        CHECK(SDL_GetGamepadType(gamepad) == type.type);
        CHECK(pad->sources[0] && std::string(pad->sources[0]) == type.bottom);
        CHECK(pad->sources[kLeftTrigger] && std::string(pad->sources[kLeftTrigger]) == type.trigger);
        // A thumb that rests on a Steam controller's stick presses nothing.
        const bool steam = type.vendor == 0x28de;
        device.press(SDL_GAMEPAD_BUTTON_MISC3);
        const auto touched = pads.list({});
        CHECK(bool(info(touched, device)->held) == !steam && bool(pad->sources[SDL_GAMEPAD_BUTTON_MISC3]) == !steam);
        // The virtual device has every button. A single Joy-Con has no triggers and one button beside Guide.
        if (type.product == 0x2006 || type.product == 0x2007) continue;
        for (int i = 0; i < kSources; i++)
            for (int j = 0; j < i; j++)
                CHECK(!pad->sources[i] || !pad->sources[j] || std::string(pad->sources[i]) != pad->sources[j]);
    }
    SDL_Quit();
}

} // namespace

int main() {
    test_buttons();
    test_tuning();
    test_orient();
    test_sticks();
    test_merge();
    test_menu();
    test_guest();
    test_chords();
    test_motion();
    test_script();
    test_virtual_controller();
    test_bindings();
    test_setup();
    test_devices();
    test_types();
    std::printf(failures ? "gamepad_test: %d failure(s)\n" : "gamepad_test: ok\n", failures);
    return failures != 0;
}
