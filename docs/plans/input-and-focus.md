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

Not started.

## Friction

## Later

- A message when a controller disconnects during play.
