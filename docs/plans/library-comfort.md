# Plan: Everyday Play & Library Comfort in Cafe

## Goal

Reduce daily friction in Cafe with one-click title switching while a title is running, lightweight Library filtering, a clickable top-bar progress pill when a build runs in the background, and a clear drag-and-drop overlay with multi-item handling. Keep all UI copy terse with no prose.

## Design Decisions

1. **Reactive `TitleLibrary` filtering and live reload (`ui/titles.h`, `ui/titles.cpp`):**
   - Add `filter` (`Q_PROPERTY`, case-insensitive match on `name`, `code`, or hex `id`) and `totalCount` (`Q_PROPERTY`) on `TitleLibrary`.
   - Track active `TitleLibrary` instances so `TitleLibrary::reload()` resets live models (`beginResetModel`/`endResetModel`) and emits `totalCountChanged` without requiring a tab switch.
2. **One-click title switching (`ui/Main.qml`, `ui/Shell.qml`, `ui/Library.qml`):**
   - When a title is running and another title is selected in `Library`, `Play` becomes `Switch` and queues the target title in `Main.qml`, calls `session.stop()`, and launches the queued title once `returnedToLibrary` fires without error.
   - Show a compact `Rebuild required` micro-tag in the Library dock when `currentNeedsRebuild` is true.
3. **Lightweight Library filter bar (`ui/Library.qml`):**
   - When `titles.totalCount > 1`, show a compact filter row above the grid (`CafeTextField` with placeholder `"Filter titles…"`, clear button when non-empty, and tabular count `"N titles"` or `"M of N"`).
   - `Down` from the filter field moves focus to the grid; `Escape` clears a non-empty filter.
   - Zero matches show `"No matching titles"` + `Clear filter` (never `SetupGuide`).
4. **Top-bar background build progress pill & drag-and-drop overlay (`ui/Shell.qml`, `ui/Main.qml`):**
   - When `NandStore.compiling && NandStore.progressHidden`, show a clickable top-bar progress button (`Compiling 42%` / `Compiling…`) that calls `NandStore.showProgress()`, integrated into Left/Right top-bar focus navigation.
   - While dragging files over Cafe (`DropArea.containsDrag`), show a clean translucent drop overlay (`Drop game or mod folder`).
   - On drop: import all dropped mod folders if they are mods; for game folders, import the first and show a toast if multiple folders were dropped.

## Done Criteria

1. **`TitleLibrary` filtering & live reload (`ui/titles.h`, `ui/titles.cpp`):**
   - Filtering by name, product code, or hex title ID updates rows reactively and preserves `totalCount`; `TitleLibrary::reload()` updates live model instances.
   - Verified by: new/updated C++ unit test (`tests/titles_test.cpp` or existing test target) passing.
2. **Library switching & filter UI (`ui/Main.qml`, `ui/Shell.qml`, `ui/Library.qml`):**
   - Selecting a different title while running enables `Switch` (queues stop -> launch on clean exit, clears queue on error).
   - Filter bar filters the grid cleanly, resets selection into bounds, and shows `"No matching titles"` + `Clear filter` on empty match.
   - Verified by: `make host` + headless screenshots (`1280x720` and `760x480`) with synthetic titles (unfiltered, filtered, empty match).
3. **Top-bar progress pill & drag-and-drop overlay (`ui/Shell.qml`, `ui/Main.qml`):**
   - Hidden compiling jobs expose a clickable top-bar pill that reopens `CompilePopup` and participates in keyboard/controller navigation.
   - `DropArea` displays a clean overlay on drag hover and handles multi-item drops without silent loss.
   - Verified by: `make host` + code trace / headless screenshot.
4. **Build, tests & diff health:**
   - Verified by: `make host`, `make test-core`, `preferences_test`, `nandstore_test`, `titles_test`, and `git diff --check origin/main...HEAD`.
5. **Visual sign-off on screenshots (manual (user)):**
   - User reviews captures at `1280x720` and `760x480`.

## Chunks

- [x] **Chunk 1: `TitleLibrary` filtering, `totalCount`, live `reload()`, and unit test**
  - Files: `ui/titles.h`, `ui/titles.cpp`, `tests/titles_test.cpp`, `tests/Makefile`
  - Skills: `test-driven-development`, `verification-before-completion`
- [x] **Chunk 2: `Main.qml`, `Shell.qml`, `Library.qml` (Switch, filter bar, progress pill, drop overlay)**
  - Files: `ui/Main.qml`, `ui/Shell.qml`, `ui/Library.qml`
  - Skills: `frontend-design`, `verification-before-completion`
- [x] **Chunk 3: Verification, headless screenshots, and fresh-context review (`claude-sonnet-5-5`, `medium`)**

## Progress

- 2026-12-19: Created scope worktree on branch `feat/library-comfort` and committed plan (`2a4f1121`).
- **Chunk 1 (`29d996eb`):** Added `filter`, `totalCount`, and live model reset on `setTitles()`/`reload()` in `TitleLibrary`, plus `tests/titles_test.cpp` wired into `tests/Makefile`. `titles_test`, `preferences_test`, and `nandstore_test` compiled cleanly (`-Wall`) and passed.
- **Chunk 2 (`fd73847d`):** Added one-click `Switch` title queueing (`Main.qml`, `Shell.qml`, `Library.qml`), compact `Library` filter bar + `Rebuild required` dock tag, clickable top-bar background progress pill (`Shell.qml`), and drag-and-drop overlay with multi-item handling (`Shell.qml`). Verified with `make host`, `make test-core`, and headless `gamescope` captures at `1280x720` and `760x480` with 4 synthetic titles.
- **Chunk 3 (Fresh review, `claude-sonnet-5-5`, `medium` on `fd73847d`):** Zero blocking code defects; Criterion 1 PASS, Criteria 2–4 verified via `make host`, `make test-core`, unit tests, and screenshots, Criterion 5 UNVERIFIED (manual user sign-off). Fixed non-blocking edge case so `showFilter` stays visible if a filter is active when `totalCount` drops to 1.

## Friction

- `CAFE_UI_KEYS` sends `QKeyEvent` without text payload, so headless key injection focuses `filterField` but does not type characters; filtering behavior is verified by `titles_test`.

## Later

- Scopes 3 and 4 (Error recovery & Log viewer, Narrow-window & accessibility) and the small CLI track.
