# Plan: First-Time Setup Flow in Cafe

## Goal

Give new Cafe users a low-friction, GUI-first onboarding flow that walks them from zero to playing titles: locating or pulling a console dump and firmware body, creating the virtual NAND, building the initial system titles, and adding games or apps, with live re-detection and a visible restart prompt whenever a build requires restarting Cafe.

## Scope & Sequencing

This is **Scope 1** of a broader GUI UX roadmap. Subsequent scopes will be separate PRs (and can be tracked as GitHub issues):
- **Scope 2:** Everyday play & Library comfort (one-click Switch title, Library search/filter, top-bar background progress pill, drag-and-drop overlay & multi-item handling).
- **Scope 3:** Clear recovery, errors & Log viewer (scrollable/copyable error & build failure popups with Open Logs, upgraded Logs page with wrap/copy/error filter, visible ConsoleSettings error feedback, non-stale Mods rebuild banner).
- **Scope 4:** Responsive narrow-window & controller ergonomics (Settings section bar & SettingRow stacking on narrow windows, Back/Escape on inline confirmations, Segmented accessibility).
- **Later (CLI track):** `--help` flag, `nand install` in top-level usage, option-specific CLI errors, Vulkan startup error detail.

## Design Decisions

1. **Configurable dump and firmware paths with live re-check (`ui/nandstore.h`, `ui/nandstore.cpp`, `ui/preferences.cpp`):**
   - Persist optional `dumpPath` and `firmwarePath` in `Preferences` (empty means default `repo/build/dumps/console` and `repo/build/dumps/fw/fw-body.bin`).
   - Environment variables (`CAFE_DUMPS`, `FW_BODY`) still override saved paths when explicitly set.
   - Expose `dumps`, `firmware`, `hasFirmware`, `built` (with `NOTIFY changed`), `setDumpPath(location)`, `setFirmwarePath(location)`, and `recheck()` on `NandStore`.
   - `showDumps()` creates the default dump directory (`mkpath`) before opening if it does not exist yet (matching `showBackups()`), so users can drop files into it immediately.
   - Automatically re-check dump/firmware/NAND state when Cafe becomes active (`Preferences.appActive` flips true) or when the Setup/NAND surface opens, so copying files in a file manager updates the UI without restarting Cafe.
2. **Guided Setup Component (`ui/SetupGuide.qml`, `ui/CMakeLists.txt`):**
   - Reusable, transparent-menu-safe (`Glass` compatible across all 5 themes and 3 corner modes), full keyboard/controller navigation (`FocusRing`, `Accessible.*`).
   - Four sequential steps with clear status indicators (completed check, active accent rail, or waiting muted state):
     1. **Console dump & firmware**: shows detected status for `storage_mlc01` dump and `fw-body.bin`, with `Choose dump...`, `Choose fw-body.bin...`, `Open folder`, `Recheck`, and `Pull from console` (when `pullBlocked` is empty).
     2. **Virtual NAND**: `Create NAND` once a dump is detected; shows ready state once `NandStore.exists`.
     3. **Build system titles**: `Build system` once dump and firmware are ready (with progress via `CompilePopup`); shows `Restart Cafe` when build completes and requires restart.
     4. **Add games & apps**: `Add game...` once NAND exists, plus a short note that decrypted game, update, or DLC folders can also be dropped anywhere on the window.
   - Shown in `Library.qml` when `titles.rowCount() === 0 && !running && !starting` (replacing the 3-line dead end), and at the top of `Nand.qml` while setup is incomplete (`!NandStore.exists || NandStore.built === 0`). Once setup is complete, `Nand.qml` stays uncluttered for daily management while keeping `Choose folder...` / `Choose file...` / `Recheck` under `Console dump`.
3. **Top-bar Restart Callout (`ui/Shell.qml`):**
   - When `NandStore.lastJob === "build" && NandStore.succeeded && !NandStore.busy` or `(NandStore.lastJob === "import" && NandStore.succeeded && NandStore.staleBuild && !NandStore.busy)` or `Preferences.restartNeeded`, show a clean, accessible `Restart` action in the top bar (hidden while a title is running if appropriate, or clearly styled next to status) so users never lose the restart prompt after navigating away from `NAND`.

## Done Criteria

1. **Configurable paths & live re-check (`NandStore` + `Preferences`):**
   - `NandStore` exposes `dumps` (NOTIFY), `firmware` (NOTIFY), `hasFirmware` (NOTIFY), `built` (NOTIFY), `setDumpPath(urlOrPath)`, `setFirmwarePath(urlOrPath)`, and `recheck()`.
   - Saved `dumpPath` and `firmwarePath` round-trip in `Preferences`; `CAFE_DUMPS` / `FW_BODY` env vars take precedence when set; `showDumps()` creates the directory if missing.
   - Verified by: unit tests in `tests/nandstore_test.cpp` and `tests/preferences_test.cpp` passing.
2. **Guided Setup UI in empty Library and incomplete NAND (`ui/SetupGuide.qml`, `ui/Library.qml`, `ui/Nand.qml`):**
   - With zero built titles and no running title, `Library` displays `SetupGuide` with all 4 steps in order, accurate enabled/disabled states, and working folder/file pickers + `Recheck`.
   - `Nand.qml` displays `SetupGuide` while incomplete and keeps `Choose folder...`, `Choose fw-body.bin...`, and `Recheck` under `Console dump` once complete.
   - Verified by: `make host` + headless screenshots (`1280x720` and `760x480`) of empty Library (no dump, dump-only, NAND-ready) and NAND page.
3. **Top-bar restart prompt (`ui/Shell.qml`):**
   - When a system build or stale title rebuild/import completes (or `Preferences.restartNeeded` is true), a `Restart` button appears in the top bar and stays reachable by keyboard/controller navigation.
   - Verified by: `make host` + headless screenshot / code trace of top-bar focus chain.
4. **Full keyboard/controller focus & build/test health:**
   - Focus moves cleanly from `Shell` tabs into `SetupGuide` steps and back with Up/Down/Left/Right/Back without focus traps.
   - Verified by: `make host`, `make test-core`, `nandstore_test`, `preferences_test`, and `git diff --check origin/main...HEAD`.
5. **Visual sign-off on screenshots (manual (user)):**
   - User reviews before/after captures at `1280x720` and `760x480` (Frostline + at least one other theme).

## Chunks

- [x] **Chunk 1: `NandStore` & `Preferences` path configuration, `hasFirmware`, live `recheck()`, and C++ unit tests**
  - Files: `ui/preferences.h`, `ui/preferences.cpp`, `ui/nandstore.h`, `ui/nandstore.cpp`, `tests/preferences_test.cpp`, `tests/nandstore_test.cpp`
  - Skills: `test-driven-development`, `verification-before-completion`
  - Verification: build and run `preferences_test` and `nandstore_test`, plus `make test-core`.
- [x] **Chunk 2: `SetupGuide.qml`, `Library.qml`, `Nand.qml`, `Shell.qml` integration and `CMakeLists.txt`**
  - Files: `ui/SetupGuide.qml` (new), `ui/Library.qml`, `ui/Nand.qml`, `ui/Shell.qml`, `ui/CMakeLists.txt`
  - Skills: `frontend-design`, `verification-before-completion`
  - Verification: `make host`, headless screenshots at `1280x720` and `760x480` across setup states (empty/no dump, dump+fw ready, NAND created, populated).
- [x] **Chunk 3: Fresh-context cross-model review & polish**
  - Reviewer: `claude-sonnet-5-5` (`medium` effort) via `delegate_task` (`isolation: "worktree"`) against all Done Criteria.

## Progress

- 2026-12-19: Created scope worktree on branch `feat/first-run-setup` and committed plan (`f8f137e8`).
- **Chunk 1 (`d31b4290`):** Added `dumpPath` and `firmwarePath` to `Preferences`, added `firmware`, `hasFirmware`, `restartNeeded`, `setDumpPath`, `setFirmwarePath`, `recheck()`, and notify-able `dumps`/`built` to `NandStore`, plus `mkpath` in `showDumps()` and unit tests in `preferences_test` and `nandstore_test`. Both test binaries compiled cleanly (`-Wall`) and passed.
- **Chunk 2 (`32585432`):** Added `SetupGuide.qml`, integrated it into empty `Library.qml` and incomplete `Nand.qml`, added `Choose...`/`Recheck` controls under `Console dump`, and added a top-bar `Restart` callout in `Shell.qml`. Verified with `make host`, `make test-core`, and headless `gamescope` captures (`1280x720` empty, `760x480` empty, `1280x720` dump+firmware ready, `1280x720` NAND tab, and `1280x720` Midnight theme).
- **Chunk 3 (Fresh review, `claude-sonnet-5-5`, `medium` on `32585432`):** Zero blocking findings; Criterion 1 PASS, Criterion 3 PASS (code trace), Criteria 2 and 4 partial (reviewer ran `preferences_test`, `nandstore_test`, `git diff --check`, and inspected screenshots), Criterion 5 UNVERIFIED (manual user visual sign-off). Applied non-blocking polish: reactive `hasTitles` in `Library.qml`, initial focus into `SetupGuide` on empty Library, removed duplicate `recheck()` in `Nand.qml`, and removed local path from this plan.

## Friction

- `CAFE_UI_SIZE` and `CAFE_UI_KEYS` (`Key@ms` format) were needed for `760x480` and tab-switching headless captures under `gamescope --backend headless`.
- Reviewer: `scripts/shell.sh make -C tests ...` prints verbose compiler commands, and piping to `tail` masks exit status; reran test binaries directly.

## Later

- Optional automatic file-system watcher (`QFileSystemWatcher`) on the dump folder if `appActive` + `Recheck` feels insufficient.
- Scopes 2, 3, 4 (Library comfort & drag-and-drop, Error recovery & Logs, Narrow-window & accessibility) and the small CLI ergonomics track.
