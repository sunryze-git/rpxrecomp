# Keyboard, controller and focus

## Goal

Every page and the running game can be used with a keyboard or a controller alone.

## Done criteria

1. A key can be bound from Settings with keyboard and mouse. Leaving the page while it listens stops listening. Proof: window_test cases that fail before the change.
2. ZL and ZR have default keys that clash with no other default and do not replace a saved binding. Default keys work on non-Latin keyboard layouts. Proof: preferences_test or an input test.
3. With a controller, a button opens the settings of any selected game, with a hint. The Logs toolbar and the log itself can be reached and scrolled. A picker window can be used, or at least canceled. Proof: window_test.
4. With the GamePad picture in its own window, the menu takes controller and keyboard input. Proof: window_test.
5. Opening the menu with L3 + R3, and HOME with Back + Start, does not press those buttons in the game. Proof: unit test of the pad routing.
6. Controller settings changed during a game reach the menu. The Rumble switch and its text match what happens. Proof: unit test.
7. Removing a mod needs a deliberate move to Remove. Holding Left does not run past the first option. Sliders can reach every offered value. Escape in the search clears it before it closes the menu. Dragging the log up stops following. Proof: window_test.
8. The screen stays awake and the mouse pointer hides while a game is being played. Proof: unit test where possible, and **manual (user)**.

`make test` passes on the final branch.

## Progress

Landed, with a case in window_test unless noted:

- 1: a key binding keeps the focus while it listens, and stops listening when its page goes. Also run in the
  app under a private KWin with real clicks and keys.
- 2: ZL is E and ZR is R. A saved binding on E or R stays, and ZL or ZR then starts unset (preferences_test).
  Letters of other alphabets count as the Latin letter on their key, in games and when binding (guestview_test,
  preferences_test). In the app, E + R passes Splatoon's title screen with a Russian layout.
- 3, the log only: Right from the filter reaches its buttons, Down reaches the list, and Up and Down scroll it. Also
  run in the app with a keyboard.
- 7: all of it. The question before removing a mod or clearing the shader cache starts on Cancel. Arrow keys
  move sliders by 5%, and the dead zone by 1%. Enter in the library search goes to Play, and closing the search
  keeps the found game.

Open: the rest of 3, and 4, 5, 6 and 8. The full `make test` has not run on this branch yet.

## Friction

- window_test exits at its first failed check and takes about a minute to build, so seeing every failure needed a
  copy that keeps going.
- `make test-ui` does not exist. Run the binaries from `make -C tests ../build/recomp/tests/window_test`.
- A game cannot be started from the library of a private setup with only prebuilt bundles. Pass the bundle to
  the host instead.

## Later

- A message when a controller disconnects during play.
- Escape in an open Picker list would close the menu while a game runs. Every Picker is disabled then today.
- Keys that a non-Latin layout puts signs on are only known for Q and W in Greek and Hebrew.
