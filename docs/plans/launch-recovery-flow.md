# Launch and recovery flow

## Goal

Smooth the path from adding a game to playing it, and from a crash back to playing. The launch
hint matches the input in use, a finished import offers Play, restarts explain themselves and
return you to where you were, and the crash dialog is readable and easy to report or retry.

## Background

- The launch hint is fixed text: `ui/Main.qml` shows "Press Esc for the menu". Controllers open the
  menu with Guide or L3 + R3, which `runtime/display_gamepad.h` sends to the menu as Escape through
  `cafe_ui_key` (`ui/cafe_ui.cpp`). Qt can't tell those key events from keyboard events today.
- After a build ends, `ui/CompilePopup.qml` offers only Close (plus Logs and Copy on failure).
  `NandStore` knows the built title (`building`), whether it was already loaded (`stale`), and whether
  a restart is needed (`needs_restart`, `ui/nandstore.cpp`).
- `Preferences.restart()` re-execs the host with the same arguments (`runtime/gx2_vk_host.cpp`).
  Nothing about the current tab or selection survives, and the top bar only says "Restart to apply".
- A crash shows the first `fatal [` or `crash [` line, or "The runtime crashed." / "exited with
  code N" (`ui/cafe_ui.cpp`), as raw text in the `runtimeError` popup in `ui/Main.qml`. It offers OK, Open
  Logs and Copy.

## Decisions

- Controller detection: `cafe_ui_key` marks the last menu input as a controller, and real keyboard or
  mouse input clears it. The hint uses the source of the input that launched the title.
- "Restart and play" auto-launches that title after the restart. The user asked for it, so it isn't
  a surprise. Plain "Restart" only restores the tab and selection.
- Restore state is a one-shot entry in QSettings, written just before `host->restart` and removed
  when read, so a normal start never restores stale state.
- The crash report copies the title name and ID, the error line, renderer mode, internal resolution
  and the time. A build version is left for Later, since the UI has none to report today.

## Done criteria

1. Launching with keyboard or mouse shows "Press Esc for the menu". Launching with a controller
   shows a hint naming Guide and L3 + R3. Proof: a `preferences_test` (or new) unit test for the
   input-source state, and **manual (user)**: launch once each way.
2. After a successful import whose title needs no restart, the result popup shows Play as the
   primary button; Play closes it and launches the title, with the title selected in the Library.
   Proof: `CAFE_UI_KEYS` + `CAFE_UI_SHOT` capture of the popup with a synthetic title, and
   **manual (user)**: import a real game and press Play.
3. When the import or rebuild needs a restart, the popup shows "Restart and play"; after the restart
   that title launches by itself. Proof: unit test of the one-shot restore entry (written, read once,
   gone), and **manual (user)**.
4. A plain restart from the top bar or the setup guide returns to the same tab with the same title
   selected. Proof: unit test as in 3, and **manual (user)**.
5. The top bar's restart state says why (for example "Restart to use the new build" or "Restart to
   apply settings") in the status text or the button's tooltip, using the reason Cafe already knows.
   Proof: screenshot at 1280x720 and 1024x600 with Square and Round corners.
6. The crash dialog shows a one-line summary ("<title> stopped" plus a short cause), with the raw
   error under a Details toggle that starts closed, and buttons Restart title, Open Logs, Copy and
   OK. Copy puts the report from Decisions on the clipboard. Proof: unit test of the report text,
   screenshot of both Details states, and **manual (user)**: crash a title and press Restart title.
7. Keyboard and controller focus still work in every changed popup: the primary button takes focus
   on open, left and right move between buttons, Escape or B closes. Proof: `CAFE_UI_KEYS` runs with
   screenshots, and **manual (user)** with a controller.
8. `make test` passes, and `git diff --check origin/main...HEAD` is clean.

## Chunks

- [ ] **1. Input source and launch hint** (criteria 1, 7). Files: `ui/cafe_ui.cpp`, `ui/preferences.h`,
  `ui/preferences.cpp`, `ui/Main.qml`, `tests/preferences_test.cpp`. Skills: `test-driven-development`.
  Verify: `make test`.
- [ ] **2. Restore after restart** (criteria 3, 4, 5). One-shot restore entry in `Preferences`, read in
  `Main.qml`/`Shell.qml`/`Library.qml`; restart reason text in `Shell.qml` from `Preferences` and
  `NandStore`. Files: `ui/preferences.*`, `ui/nandstore.*`, `ui/Shell.qml`, `ui/Library.qml`,
  `ui/Main.qml`, tests. Skills: `test-driven-development`. Verify: `make test`, screenshots.
- [ ] **3. Play after import** (criteria 2, 3, 7). `CompilePopup.qml` gains Play / Restart and play,
  wired through `Main.qml` to `session.launch` or the restore entry from chunk 2. Files:
  `ui/CompilePopup.qml`, `ui/Main.qml`, `ui/nandstore.*` (expose the built title ID and name if
  needed). Verify: `make test`, `CAFE_UI_KEYS` screenshots.
- [ ] **4. Crash dialog** (criteria 6, 7). Summary, Details toggle, Restart title, report text.
  Files: `ui/Main.qml`, `ui/cafe_ui.cpp` (keep the cause and exit status apart), possibly a small
  helper with a unit test. Skills: `test-driven-development`, `design:ux-copy`. Verify: `make test`,
  screenshots.
- [ ] **5. Review** (all criteria) by `gpt-6-luna` in its own worktree, per `rpi-fresh-review` step 5.

Chunks 1 and 4 are small enough to do inline. Chunks 2 and 3 share files and go in order, each to a
Sonnet (medium) worker.

## Progress

- 2026-12-21: branch `feat/launch-recovery-flow` created from `origin/main` (f65fd8a2), plan drafted.

## Friction

- none yet

## Later

- A build version in the crash report (the UI has no version string today).
- Show controller glyphs in other key hints once the input source exists (Logs, setup guide).
