# Controller settings and host controllers

## Goal

Settings shows the connected controllers and lets the user test, remap and tune each one. Every controller that SDL
can open works as the GamePad, including ones that SDL has no button layout for.

Emulating the Wii U's own Pro Controller and Wii Remotes, and with them several players, is a separate scope that
follows this one: Pro Controller with player assignment first, Wii Remotes last.

## Findings

- `translate` in `runtime/display_gamepad.h` fixes the button layout. Only the keyboard can be rebound. Back paddles,
  the touchpad button and the Misc2 to Misc6 buttons do nothing.
- Only SDL gamepads are opened. A joystick without an SDL mapping is ignored, and nothing tells the user.
- Some devices that report a joystick are not controllers (a Keychron K10 HE keyboard does), so an unknown joystick
  must do nothing until the user sets it up.
- Dead zone, trigger point and layout are shared by all controllers.
- With two gyro controllers, motion comes from the first in hash order, not from the one in use.
- The settings page never shows which controller is connected. Its stick preview is a fixed example.
- `CafeUiHost::setting` carries only numbers, so controller names and mappings need new calls. The library and a
  running game are separate processes, and each opens the controllers itself.

## Done criteria

1. Settings lists every connected controller with its name and, where reported, its battery level. The list updates
   on connect and disconnect, and has an empty state. Proof: window_test with a fake host; gamepad_test with SDL virtual
   controllers.
2. A live view shows the selected controller's sticks with the real dead zone, its triggers with the press point, and
   its pressed buttons. Proof: window_test.
3. Each GamePad button, stick clicks and HOME included, can be bound to any button or trigger of the controller,
   paddles and the touchpad button too. Button names match the controller (Cross, not A, on a PlayStation one).
   A press made while binding does not navigate the menu or reach the game. Proof: gamepad_test and window_test.
4. Bindings and tuning are kept per controller model, survive a restart, and apply during a game. Existing saved
   settings stay in effect as the starting values. Proof: preferences_test and gamepad_test.
5. A joystick without a mapping is listed as not set up and does nothing until a guided setup has mapped its buttons
   and axes. It then works like any other controller, also after a restart. Proof: gamepad_test with a virtual joystick.
6. Motion follows the gyro controller used last. Proof: gamepad_test.
7. A button vibrates the selected controller, and a strength setting applies in games. Proof: gamepad_test with a
   virtual controller's rumble callback.
8. The default layout gives usable input for each SDL controller type: Xbox 360 and One, PS3, PS4, PS5, Switch Pro,
   Joy-Con left, right and pair, GameCube, Steam and standard. Buttons that a type lacks are listed in the docs.
   Proof: a table test in gamepad_test.
9. The page works with keyboard and with controller alone, and fits at 1024x600 and 1280x720 with each corner style.
   Proof: window_test and screenshots.
10. **manual (user)**: buttons, sticks, gyro and vibration on the physical controllers the user has.

`make test` passes on the final branch.

## Chunks

- [x] 1. Input core: binding table, per-model profiles, last-used gyro, rumble strength, type table test.
      `runtime/display_gamepad.h`, `tests/gamepad_test.cpp`.
- [x] 2. Unmapped joysticks: listing, guided capture, saved SDL mappings. Same files.
- [x] 3. Host interface and storage: controller list, live state, capture and text settings.
      `ui/cafe_ui.h`, `runtime/gx2_vk_host.cpp`, `ui/preferences.*`, `ui/remote.*`, `tests/preferences_test.cpp`.
- [x] 4. Settings page: controller picker, live view, bindings, tuning, setup; keyboard and mouse below.
      `ui/ControlsSettings.qml`, new QML components, `tests/window_test.cpp`.
- [x] 5. Docs: `docs/usage.md`, `docs/runtime.md`.

Each chunk runs `make -C tests` for its own test binary. The last one runs `make test`.

## Progress

- Chunks 1 to 5 are done, with gamepad_test, window_test, preferences_test and guestview_test.
- SDL reports the touch-sensitive sticks and grips of Steam controllers as Misc3 to Misc6 (checked in SDL 3.4.20's
  source), so a resting thumb would have been bound. They are kept out of the bindings.
- Run in the app under a private KWin with a virtual Xbox 360 controller and an unknown joystick: the live view, binding
  a button with the controller, the saved result, the setup's first step, and the page in three corner styles, both modes,
  1280x720 and 1024x600.
- Independent review (gpt-6.3-astra): four blocking and four smaller findings, all accepted and fixed. A
  changed face layout could bind a button twice, a controller could get stuck in its own setup, a button held as the setup
  began was never accepted, and touch sensors or a controller without a gyro could take the motion.
- The maintainer reports that gyro and vibration work (part of criterion 10).
- Not run: a binding during a running game in the app, every step of the setup in the app, and a local Windows build.

## Friction

- `scripts/shell.sh` takes seconds to evaluate, and inside it python3 and dbus-run-session are Nix's. Scripts that drive the
  app with evdev and KWin run it directly.
- Several app windows in one KWin take the focus from each other. Each needs a KWin of its own.
- SDL takes a trigger that is held as the controller connects for its resting place until it moves.
- window_test's `with` finds visible items only and returns null otherwise.
- window_test takes about two minutes to build and run. With other sessions compiling (load about 30) it sometimes fails,
  mostly at the dialog click checks, on an unmodified main too.
- The UI tests share one make recipe, so the ones after a failure do not run.

## Later

- PlayStation and Steam touchpads as the GamePad's touch screen.
- A message when a controller disconnects during play (from input-and-focus.md).
- SDL's driver for Wii Remotes and Wii U Pro Controllers is off by default because it breaks the DolphinBar.
- Bindings per game.
- Press a button on a controller to choose it in the settings.
- Bind stick directions to buttons, for controllers without sticks.
