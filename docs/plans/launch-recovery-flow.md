# Launch and recovery flow

## Goal

Smooth the path from adding a game to playing it, and from a crash back to playing. The launch
hint matches the input in use, a finished import offers Play, restarts say why and return you to
where you were, and the crash dialog names the title and the cause and offers a retry.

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
- A rebuilt game needs no restart: each start is a new process that reads the bundles from disk. This
  replaced "Restart and play" (2026-12-22).
- Cafe's own builds never replace it (`RPX_SKIP_HOST=1`), so adding, playing and rebuilding titles need
  no restart (user, 2026-12-22: "the UI should be able to stay open"). Sources whose titles the open
  Cafe cannot load stop a build before it starts.
- A Cafe that `make` built again meanwhile does need one, since a start runs the program on disk under the old
  window. `launch()` in `ui/Main.qml` is the last step of every start and checks for it, so closing or
  hiding a build popup does not get around it. The same program written again does not count. Settings
  that wait for a restart do not stop a start.
- Restore state is a one-shot entry in QSettings, written just before `host->restart` and removed
  when read. A normal start finds no entry and restores nothing.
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
3. A build from Cafe leaves the window open and the program alone, and offers Play. When another build
   replaced Cafe itself, the popup shows Restart instead of Play, and no start from the
   library, the popup or the crash dialog goes through before that restart; a dialog says why. A rebuilt
   game alone, or a setting that waits for a restart, does not stop a start. Proof: `window_test`.
4. A plain restart from the top bar or the setup guide returns to the same tab with the same title
   selected. Proof: unit test of the one-shot restore entry (written, read once, gone), and **manual (user)**.
5. The top bar's restart state says why ("Cafe was updated" or "Restart to apply settings") in the status text or the button's tooltip, using the reason Cafe already knows.
   Proof: screenshot at 1280x720 and 1024x600 with Square and Round corners.
6. The crash dialog shows a one-line summary ("<title> stopped" plus a short cause), with the raw
   error under a Details toggle that starts closed, and buttons Restart title, Open Logs, Copy and
   Close. Copy puts the report from Decisions on the clipboard. Proof: unit test of the report text,
   screenshot of both Details states, and **manual (user)**: crash a title and press Restart title.
7. Keyboard and controller focus still work in every changed popup: the primary button takes focus
   on open and keeps it when the guest's last frame goes, left and right move between buttons, Escape or
   B closes. Proof: `window_test`, `CAFE_UI_KEYS` runs with
   screenshots, and **manual (user)** with a controller.
8. `make test` passes, and `git diff --check origin/main...HEAD` is clean.

## Chunks

- [x] **1. Input source and launch hint** (criteria 1, 7). Files: `ui/cafe_ui.cpp`, `ui/preferences.h`,
  `ui/preferences.cpp`, `ui/Main.qml`, `tests/preferences_test.cpp`. Skills: `test-driven-development`.
  Verify: `make test`.
- [x] **2. Restore after restart** (criteria 3, 4, 5). One-shot restore entry in `Preferences`, read in
  `Main.qml`/`Shell.qml`/`Library.qml`; restart reason text in `Shell.qml` from `Preferences` and
  `NandStore`. Files: `ui/preferences.*`, `ui/nandstore.*`, `ui/Shell.qml`, `ui/Library.qml`,
  `ui/Main.qml`, tests. Skills: `test-driven-development`. Verify: `make test`, screenshots.
- [x] **3. Play after import** (criteria 2, 3, 7). `CompilePopup.qml` gains Play, wired through `Main.qml` to `session.launch` or the restore entry from chunk 2. Files:
  `ui/CompilePopup.qml`, `ui/Main.qml`, `ui/nandstore.*` (expose the built title ID and name if
  needed). Verify: `make test`, `CAFE_UI_KEYS` screenshots.
- [x] **4. Crash dialog** (criteria 6, 7). Summary, Details toggle, Restart title, report text.
  Files: `ui/Main.qml`, `ui/cafe_ui.cpp` (keep the cause and exit status apart), possibly a small
  helper with a unit test. Skills: `test-driven-development`, `design:ux-copy`. Verify: `make test`,
  screenshots.
- [ ] **5. Review** (all criteria) by `gpt-6-luna` in its own worktree, per `rpi-fresh-review` step 5.

Chunks 1 and 4 are small enough to do inline. Chunks 2 and 3 share files and go in order, each to a
Sonnet (medium) worker.

## Progress

- 2026-12-21: branch `feat/launch-recovery-flow` created from `origin/main`, plan drafted (c5e7171e).
- Chunk 1 (59cbcd91, inline): `Preferences.controllerInput`, set by an event filter on the main view;
  `cafe_ui_key` marks its key events as a controller's. Hint text, the Appearance setting label and the
  controls table in `docs/usage.md` updated.
- Chunk 2 (2a8121f5, Sonnet worker plus planner fixes): one-shot `restore/` entry in QSettings, removed
  again if the restart returns; `Preferences.setPlace` kept current by Shell; restored tab, selection and
  launch (deferred with `Qt.callLater`, since the host connects `Session::launchRequested` only after the
  scene loads); restart reason texts. Library publishes its selection only after applying the requested
  one, follows model resets, and keeps the last selection through a filter that matches nothing.
- Chunk 3 (48a8af4b, inline): `NandStore.rebuildingName`; CompilePopup shows Play, or Restart and play
  when this job replaced a loaded build (`staleBuild`, not the global restart flag); left and right move
  between all its buttons.
- Chunk 4 (4892d7bb, inline): `ui/crashreport.{h,cpp}`; the dialog shows "<title> stopped", the cause,
  Details with the copied report, and Restart title, Close, Open Logs, Copy. The crashed title comes from
  the runtime's crash report file (`title <id>,`), only `recomp-crash-*` files count (a dump goes on
  running), Session resets the shown title on launch, a title switch refreshes Session at once, and
  paths under home start with `~` in the copied report.
- Review: four rounds by `gpt-6.3-astra` (medium), each in its own worktree. Rounds 1 to 3 found 10
  blocking defects, all fixed (the chunk entries above describe the fixed behavior); round 4 passed all fixes with one
  non-blocking Discord case, also fixed (a late first title report that differs from the launched title
  now updates Discord; not unit-tested, since `DiscordPresence` exposes no state).
- Rebased with autosquash onto `origin/main` f0810e15; the final tree equals the pre-rebase branch plus
  the upstream changes (compared diffs; only blob hashes and line offsets differ).
- Verified: `make host`; `preferences_test`, `nandstore_test`, `crashreport_test`, and the new
  `session_test` (fails without the shown-title reset); full `make test` passed on the pre-rebase head
  (`check: ok`); `git diff --check` clean. After the rebase, each commit passed `make host` and the UI
  tests it has, and full `make test` passed on the code head (`check: ok (191 s, jobs=8, skipped=6)`).
- Not verified: any screen or interaction. Criteria 1 to 7 need a running Cafe with system titles, a real
  import, a restart and a crash; all are **manual (user)**. The screenshot checks in criteria 2, 5, 6 and
  7 were not done.

- 2026-12-22: "Restart and play" and `staleBuild` from chunks 2 and 3 are gone (see Decisions).
- Review of d11f5aed (coordinator): a late last frame took the focus from the crash dialog; Restart was
  offered while a title started; closing or hiding a build popup got around the restart after an update.
  Fixed. `window_test` drives the real scene with key presses, with a stand-in host and guest picture,
  and fails without each of the fixes. The menu hint now uses the input that asked for the title.
- Restarting a title from the crash dialog could crash the window (seen in 2 of 3 runs). A title whose
  picture had the number of the last one shown got no texture, since the numbers started over with each
  title. They now count on over titles and views. `guestview_test` fails without the fix. With it, 15 of 15
  restarts kept the window, and each loaded the library built just before.
- A title the console software refuses is explained, with the code in the details, and the dialog does not
  offer it again. When a running title asked for it, that one is what stopped, so the dialog names both and
  offers the one that ran. The dialog names the cause for the code of a missing or unverified ticket. What the
  other codes mean is not known.

## Friction

- Headless run in the new worktree failed: `fatal [host]: .../build/recomp/root: cannot open shared
  object file`. A fresh worktree has no system titles, so screenshot checks need `make system` or a
  shared build first.
- Worker (chunk 2): the guard hook blocked an in-place `sed -i`; it used the Edit tool instead.
- The chunk 2 brief didn't say the launch request is connected only after the scene loads, which led
  to an auto-launch that would have been lost. Briefs that touch startup should state the order.
- Review took four rounds: each fix of crash attribution exposed another ordering case (title poll,
  stale shown title, dump reports). A Session unit test from the start would have caught two of them.
- Autosquash conflicted twice: fixups to chunk 2 touched lines chunk 3 changed later. Resolved by hand
  and checked by comparing the final diff with the pre-rebase one.
- The guard hook's shared-checkout rule blocked `git checkout --detach` inside a `cd` to the scope
  worktree, since the shell starts in the main checkout. Ran the per-commit loop in a scratch worktree
  with explicit paths instead.

## Later

- A build version in the crash report (the UI has no version string today).
- Show controller glyphs in other key hints now that Cafe tracks the input source (Logs, setup guide).
- A build that finishes while its popup is hidden only shows a toast, without Play.
- Dev hooks to open the crash dialog and the build outcome with synthetic data, so they can be
  screenshot headlessly.
