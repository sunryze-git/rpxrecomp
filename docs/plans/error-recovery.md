# Plan: Better Recovery, Errors & Log Viewer in Cafe

## Goal

Make failures in Cafe immediately readable and actionable: scrollable and copyable runtime/build error dialogs with one-click jump to Logs, an upgraded Logs viewer with line wrapping, filtering, and copy, top-visible ConsoleSettings errors, and a dismissible Mods completion banner.

## Design Decisions

1. **Upgraded `LogModel` (`ui/logs.h`, `ui/logs.cpp`, `tests/ui_logs_test.cpp`):**
   - Add `errorsOnly` (`bool`), `filter` (`QString`, case-insensitive), `totalCount` (`int`), and `errorCount` (`int`) properties with reactive model updates.
   - Add `formattedText()`, `copyAll()`, `copyText(text)`, and `clear()` invokables.
2. **Upgraded `Logs.qml` (`ui/Logs.qml`):**
   - Compact top bar: `Filter logs…` field, `Errors` toggle (with count when non-zero), `Copy`, and `Clear`.
   - Wrap long log lines (`Text.Wrap`) with dynamic row height so no error text is elided; clicking a line copies it and notifies via toast.
3. **Scrollable, actionable error dialogs (`ui/Main.qml`, `ui/CompilePopup.qml`, `ui/Shell.qml`):**
   - Replace eliding 6-to-8-line `Text` blocks in `Main.qml` (`runtimeError`) and `CompilePopup.qml` (build outcome) with scrollable `Flickable` + `CafeScrollBar` text areas.
   - Add `Copy` and `Open Logs` buttons on failure (wired to `shell.openLogs()`).
4. **Visible `ConsoleSettings` error banner & non-stale `Mods` completion banner (`ui/ConsoleSettings.qml`, `ui/Mods.qml`):**
   - Move `ConsoleStore.problem` from the bottom of `ConsoleSettings.qml` to a compact `Theme.dangerSoft` banner at the top of the page.
   - In `Mods.qml`, add `Dismiss` on the `"Rebuild complete"` banner (and don't resurrect stale `"Rebuild complete"` banners after leaving/re-entering the tab when no rebuild or restart is pending).

## Done Criteria

1. **`LogModel` filtering, counts, formatting & clear (`ui/logs.h`, `ui/logs.cpp`):**
   - `errorsOnly`, `filter`, `totalCount`, `errorCount`, `formattedText()`, and `clear()` behave accurately on live incoming lines and resets.
   - Verified by: `tests/ui_logs_test.cpp` passing.
2. **`Logs.qml` toolbar & wrapping (`ui/Logs.qml`):**
   - Filter input, `Errors` toggle, `Copy`, `Clear`, and wrapped multi-line rows render cleanly at `1280x720` and `760x480`.
   - Verified by: `make host` + headless screenshots (`1280x720` and `760x480`).
3. **Error popups, `ConsoleSettings` banner & `Mods` banner (`ui/Main.qml`, `ui/CompilePopup.qml`, `ui/Shell.qml`, `ui/ConsoleSettings.qml`, `ui/Mods.qml`):**
   - Both error dialogs scroll long messages and expose `Copy` and `Open Logs` without clipping.
   - `ConsoleStore.problem` renders at the top of `ConsoleSettings.qml`.
   - `Mods.qml` `"Rebuild complete"` banner can be dismissed and does not stick across tab visits.
   - Verified by: `make host` + code trace / headless screenshots.
4. **Build, tests & diff health:**
   - Verified by: `make host`, `make test-core`, `ui_logs_test`, `preferences_test`, `nandstore_test`, `titles_test`, and `git diff --check origin/main...HEAD`.
5. **Visual sign-off on screenshots (manual (user)):**
   - User reviews captures at `1280x720` and `760x480`.

## Chunks

- [x] **Chunk 1: `LogModel` filtering, counts, copy/clear helpers, and `ui_logs_test.cpp`**
  - Files: `ui/logs.h`, `ui/logs.cpp`, `tests/ui_logs_test.cpp`, `tests/Makefile`
- [x] **Chunk 2: `Logs.qml`, `Main.qml`, `CompilePopup.qml`, `Shell.qml`, `ConsoleSettings.qml`, `Mods.qml`**
  - Files: `ui/Logs.qml`, `ui/Main.qml`, `ui/CompilePopup.qml`, `ui/Shell.qml`, `ui/ConsoleSettings.qml`, `ui/Mods.qml`
- [x] **Chunk 3: Verification, headless screenshots, and fresh-context review (`claude-sonnet-5-5`, `medium`)**

## Progress

- 2026-12-19: Created scope worktree on branch `feat/error-recovery` and committed plan (`a49b64d5`).
- **Chunk 1 (`5ea7aa03`):** Added `errorsOnly`, `filter`, `totalCount`, `errorCount`, `formattedText()`, `copyAll()`, `copyText()`, and `clear()` to `LogModel`, plus unit tests in `ui_logs_test.cpp`.
- **Chunk 2 (`ea190e7b`):** Upgraded `Logs.qml` (toolbar + line wrapping + tap-to-copy), made `Main.qml` (`runtimeError`) and `CompilePopup.qml` scrollable with `Copy` and `Open Logs`, moved `ConsoleStore.problem` to a top alert banner in `ConsoleSettings.qml`, and added `Dismiss` on `Mods.qml`'s `"Rebuild complete"` banner. Verified with `make host`, `make test-core`, and headless `gamescope` captures of `Logs` at `1280x720` and `760x480`.
- **Chunk 3 (Fresh review, `claude-sonnet-5-5`, `medium` on `ea190e7b`):** Caught 1 blocking issue (`LogModel::take()` using `beginResetModel()` when filtered or at the 2000-line cap, losing scroll position). Replaced with incremental `beginInsertRows`/`beginRemoveRows` + index shifting, narrowed `matches()` to `line.text`, and added live-filtered + 2000-line-cap incremental tests in `ui_logs_test.cpp`.

## Friction

- Reviewer: `qmllint` cannot resolve `QtQuick` / `Cafe.Ui` imports inside `scripts/shell.sh`.

## Later

- Scope 4 (Narrow-window Settings layout & accessibility) and the small CLI ergonomics track.
