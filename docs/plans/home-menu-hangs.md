# HOME Menu and missing apps

## Goal

Pressing HOME, or opening an app that has no compiled program, never leaves a game frozen.

## Done criteria

1. Without a compiled HOME Menu, HOME never reaches the console software. Cafe opens its own menu instead, with a short notice saying that the console's HOME Menu is not compiled and where to compile it. Proof: a test of the decision, and 30 HOME presses in a real game with the picture still changing.
2. Opening something without a program from the HOME Menu (Manual, an uncompiled app, the Wii U Menu through Close Software) returns to the game or menu that asked. Where the console software cannot recover, the session ends with a Cafe message naming the app and what to do. It never hangs. Proof: a test, and one real run per case.
3. Starting an uncompiled game from the Wii U Menu compiles it at once while the console waits, then the same launch goes on. Canceled or failed, the Wii U Menu comes back with a message naming the game, or the run ends without a compiled one. Stopping the game or closing the window meanwhile cancels the compile. Proof: tests of the kernel, the channel, the session and the window, and one real run each of a finished, a canceled and a stopped compile.
4. HOME with a compiled HOME Menu behaves as before. Proof: one real run that opens it, returns to the game and closes the software.

`make test` passes on the final branch.

## Progress

Landed:

- HOME without a compiled HOME Menu opens Cafe's menu with a notice, and never reaches the console software. The bare SDL window logs it.
- An applet without a program gets a stand-in, which returns to the title that asked. A notice names the app.
- A launch of a game without a program holds the guest: the kernel does not answer yet, and Cafe compiles the game with its usual popup over the held picture. The new bundle is added to the running process, which closes and replaces nothing, and the launch goes on. Canceled or failed, the Wii U Menu starts instead.
- Any other launch without a program gives the running title its normal EXIT, and ends the run when root asks for the next title. A dialog names the title. When that is the Wii U Menu, Cafe returns to the library with a notice instead.
- The guest's pause has two sides, Cafe's menu and the kernel's wait, and ends when neither needs it.
- The freeze itself: a stand-in returned the foreground before coreinit's memory driver had finished its release, which left an alarm queued twice. It now keeps the foreground of a game or the Wii U Menu for 100 ms, which neither other wakeups nor a pause shorten.
- The library keeps showing the game while the HOME Menu is over it, with Resume and Stop game.

Verified by running real games in a private window and NAND:

- Before the changes, Wind Waker HD froze after 12, 12 and 2 HOME presses in three runs.
- 30 HOME presses without a HOME Menu, with Cafe's menu closed after each. The picture still changed after the last one.
- With HOME sent to the stand-in on purpose (a temporary build), 40 presses gave 40 releases, 40 acquires and no freeze.
- Manual and Internet Browser from the HOME Menu over a game, then Resume. Internet Browser from the Wii U Menu.
- Close Software without a Wii U Menu: the game exits, root asks for the next title, then the library shows with the notice.
- An uncompiled Mario Kart 8 started from the Wii U Menu: compiled to its first picture, canceled (the Wii U Menu came back, and a second launch worked), hidden and then stopped from Cafe's menu, and ended with the window's close button. No compiler was left running.
- With both menus compiled: HOME opens over Splatoon, returns to it, and Close Software goes to the Wii U Menu.
- HOME in a directly booted game, in Cafe's window and in the bare SDL window.

`make test` passes. Not verified:

- A compile that fails was not seen in a real run, only in the tests. The same goes for a canceled one without a compiled Wii U Menu.
- A crash after a launch that ended for want of a program is reported as the crash. No test covers that line of `ui/cafe_ui.cpp`.
- HOME in a standalone program has only a test of the decision.
- The new sentences on the Storage page and in the setup guide were not looked at on screen, since both need a console dump.
- Saves were not compared after a run that ended this way. The title gets the same EXIT as from Stop game.

A second independent review covered the compile during a launch. Its two findings are fixed: a game that was built
but does not load now says so, and the running title takes the newest of several new builds. The second has no test.

## Friction

- `RECOMP_IOSU` names the library file, not its directory. With the directory, Play says that Cafe's system files need compiling.
- The Wii U Menu refuses a downloaded game whose account is gone, so not every installed game can test a launch from it.
- There is no `make test-ui`. The window's tests run with `make -C tests check`, or one by one from `build/recomp/tests`.
- `perf` could not record call graphs, and reading a frozen title's memory needed a preloaded library that allows tracing.

## Later

- Socket timeouts of the guest go on while it is paused, as before this change. A long compile can end them.
