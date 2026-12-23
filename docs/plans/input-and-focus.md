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
  preferences_test). A letter that an older version saved as it is keeps its button, also on the key that ZL now has
  (preferences_test, display_test). In the app, E + R passes Splatoon's title screen with a Russian layout.
- 3: Y opens the settings of the selected game, and the button shows a Y while a controller is in use. In the log,
  Right from the filter reaches its buttons, Down reaches the list, and Up and Down scroll it. A file or color picker
  opened with a controller is Qt's own: B closes it, L and R step through it, A presses its buttons. The pickers were
  run in the app with a virtual controller, not in a test.
- 4: the menu asks for the focus of the GamePad's window and gives it back. KWin grants that after a key but refuses it
  after a controller's button, so the GamePad's window then hides until play goes on. The hiding was run in the app under
  a private KWin only, since the offscreen platform never refuses.
- 5: Plus, Minus, L3 and R3 reach the game 50 ms late, each press and release in order. The game does not see a pair
  whose buttons both go down within 50 ms. After a slower start it has already seen the first one. Only buttons held at
  the same time are a pair, and a press made for the menu or without the focus never reaches the game (gamepad_test).
  An earlier version of this was also run in the app with Splatoon.
- 6: controller settings changed during a game reach the menu (guestview_test). The console's rumble setting turns
  vibration off (input_test).
- 7: all of it. The question before removing a mod or clearing the shader cache starts on Cancel. Arrow keys
  move sliders by 5%, and the dead zone by 1%. Enter in the library search goes to Play, and closing the search
  keeps the found game.
- 8: the screen stays on while a game plays and the menu is closed. In the app, a stand-in screen saver service got the
  request and its end. The mouse pointer hides after resting for 2 seconds over the game or the GamePad
  (guestview_test, and the cursor requests of the app under KWin).
- Also: the names in the library keep their place when it switches between grid and list.

Not run: vibration on a physical controller, a real idle timeout, the Windows build, the desktop portal's pickers,
and compositors other than KWin. The review's fixes to 2 and 5 were run in tests only, not in the app or with a physical
controller.

The full `make test` passes on the final code of this branch. After the final rebase, gamepad_test, preferences_test and
guestview_test were also run on four of the rebased commits, not every commit.

## Friction

- window_test exits at its first failed check and takes about a minute to build, so seeing every failure needed a
  copy that keeps going.
- `make test-ui` does not exist. Run the binaries from `make -C tests ../build/recomp/tests/window_test`.
- A game starts from the library of a private setup only when RECOMP_ROOT is the directory of the system files. With a
  file there, Cafe asks to compile the system files first.
- The QML files in build/recomp/tests/qml are links to ui/. Writing an old version there changes the source.
- Qt gives no item the active focus in a window without the focus, so keys cannot be passed on to the menu while the
  GamePad's window keeps it.
- preferences_test links only with the tools of `scripts/shell.sh`, and window_test needs its Qt modules.
- KWin leaves the pointer out of screenshots. The cursor requests in WAYLAND_DEBUG show it.

## Later

- A message when a controller disconnects during play.
- Escape in an open Picker list would close the menu while a game runs. Every Picker is disabled then today.
- Keys that a non-Latin layout puts signs on are only known for Q and W in Greek and Hebrew.
- A picker that was opened with the mouse stays the desktop's own for a controller until the page is opened again.
- On Wayland the GamePad's window can come back in another place after it hid for the menu.
- A press waiting for its 50 ms still counts if the window loses and gets back the focus between two looks at the controller, about 16 ms apart.
