# HOME Menu and missing apps

## Goal

Pressing HOME, or opening an app that has no compiled program, never leaves a game frozen.

## Done criteria

1. Without a compiled HOME Menu, HOME never reaches the console software. Cafe opens its own menu instead, with a short notice saying that the console's HOME Menu is not compiled and where to compile it. Proof: a test of the decision, and 30 HOME presses in a real game with the picture still changing.
2. Opening something without a program from the HOME Menu (Manual, an uncompiled app, the Wii U Menu through Close Software) returns to the game or menu that asked. Where the console software cannot recover, the session ends with a Cafe message naming the app and what to do. It never hangs. Proof: a test, and one real run per case.
3. Starting an uncompiled game from the Wii U Menu ends with a message naming the game and how to compile it. Proof: as above.
4. HOME with a compiled HOME Menu behaves as before. Proof: one real run that opens it, returns to the game and closes the software.

`make test` passes on the final branch.

## Progress

Not started.

## Friction

## Later

- The race inside the foreground change that the stand-in program exposes, if it stays reachable another way.
