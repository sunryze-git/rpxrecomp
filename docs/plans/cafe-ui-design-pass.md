# Plan: Cafe UI Holistic Frontend Design Pass

## Goal

Refine Cafe's Qt Quick UI (`ui/`) so every main surface shares Cafe's calm, hardware-native dark instrument aesthetic without generic template defaults, focusing rework on the Mods manager, selector/input affordances, top-bar focus geometry, and subtle consistency details while leaving strong existing surfaces intact.

## Visual Audit Summary (Before)

Baseline screenshots were captured headlessly (`gamescope --backend headless`) using 100% synthetic titles, NAND metadata, and mods at `1280x720` and `760x480`.

### Keep mostly untouched (already intentional and restrained)
- **`Theme.qml` palettes and `Glass.qml`**: Cohesive dark surfaces (`Midnight`, `Graphite`, `Moss`, `Dusk`), user-selectable corners (`Square` / `Soft` / `Round`), frosted translucent floating overlay, Fira Sans typography, zero decorative shadows or SaaS card bloat.
- **`Library.qml` icon grid**: Clean 128x128 native icons, crisp concentric `FocusRing`, calm spacing.
- **`Settings.qml` and subpages (`Display`, `Graphics`, `Audio`, `Controls`, `Appearance`, `Console`, `Advanced`)**: Horizontal `Segmented` bar + centered `ScrollPage` (`840px`) + `SettingRow` rhythm works well at both `1280x720` and `760x480`. `ScreenPreview.qml` and `StickPreview.qml` are genuinely bespoke hardware diagrams.
- **`Logs.qml`**: Focused, legible monospace log stream with muted timestamps and danger error tinting.
- **`Nand.qml` overall structure**: Settings-list layout fits NAND operations well (only minor input-height/consistency fixes needed).

### Rework or refine (concrete weaknesses observed in screenshots)
1. **`Mods.qml` (primary rework)**:
   - Reuses `Nand.qml`'s `SettingGroup`/`SettingRow` template instead of a purpose-built mod manager: a redundant `"Mods"` heading sits right below the active `"Mods"` tab, followed by two full-height boilerplate rows (`Title` and `Add a mod`) that consume over half of a `760x480` viewport before the mod list even starts.
   - Mod rows jam three unrelated dimensions into a single middle-dot metadata string (`60 Hz, 1 code patch, 1 code hook · Requires rebuild · Starlight Drift`).
   - Every row displays a bordered red `Remove…` button right next to the primary toggle switch, so stacked red buttons shout louder than mod names and active switches.
   - Disabled mods have the same visual weight as enabled mods; pending rebuilds look like another generic setting row (`Code mods`); invalid manifest warnings dump unstyled raw file paths at the bottom.
2. **`Picker.qml` (affordance gap)**:
   - Inherits `CafeButton` with `AlignLeft` and no chevron or dropdown indicator, so selectors (`All titles` in Mods, Language/Country in Console) look indistinguishable from plain buttons.
3. **`Shell.qml` top bar focus & indicator collision**:
   - When a tab is focused via keyboard/controller, its `FocusRing` bottom edge sits ~1px above the 3px accent underline (stacked double cyan bars), and in narrow mode the underline width subtracts `Theme.s4` while tab padding uses `Theme.s3`.
4. **Shared input/control & subtle surface consistency**:
   - `TextField` styling is duplicated across `Nand.qml`, `AudioSettings.qml`, and `AdvancedSettings.qml`; `Nand.qml`'s `Console address` field is missing `height: Theme.controlHeight`, and none of the text fields show a `FocusRing` for keyboard/controller focus parity.
   - `Library.qml` bottom dock uses middle-dot concatenation (`WUP-P-STLD · Update v32 · DLC`) and stretches the `Mods` button text to `Mods (Rebuild)` instead of a clean status dot/indicator.
   - `ScreenPreview.qml` and `StickPreview.qml` sit between `SettingRow`s without a subtle container or bottom hairline, visually bleeding into the next row.
   - `PerformanceOverlay.qml` uses a middle-dot header (`Last sample · N frames`) and lacks a 1px hairline border against dark game frames.

## Two-Pass Design Plan

### Pass 1: Token System, Layout Concepts, and Principles
- **Color**: Keep the 4 existing themes (`Midnight` `#0e1218`/`#151b23`/`#1c232d`/`#5bb4e0`/`#e8edf3`/`#aeb8c6`, plus `Graphite`, `Moss`, `Dusk`). Add derived semantic tokens in `Theme.qml`: `controlBorder` (`#26ffffff`), `accentSoft` (`Qt.alpha(accent, 0.14)`), `dangerSoft` (`Qt.alpha(danger, 0.14)`), `warning` (amber/warm tone per theme or harmonized tint), and `surfaceSubtle` (`Qt.alpha(raised, 0.72)`) so tinted callouts and micro-tags stay compatible with `Glass` transparency across all 4 themes and all 3 corner modes.
- **Type**: Keep `Fira Sans` (Regular/Medium/SemiBold) and the existing scale (`tSmall: 13`, `tBody: 14`, `tLabel: 16`, `tTitle: 20`, `tDisplay: 28`), with `tnum` tabular figures on counts and telemetry. No all-caps eyebrows, no middle-dot metadata strings, no trailing periods on single-sentence details.
- **Layout (Mods workspace concept)**:
  ```text
  +----------------------------------------------------------------------+
  | [All titles v]  4 of 5 active               [Add mod...] [Folder]    |  <- compact toolbar
  +----------------------------------------------------------------------+
  | | Rebuild Starlight Drift to apply code mods       [Rebuild]         |  <- contextual banner (only when needed)
  +----------------------------------------------------------------------+
  | | 60 FPS Frame Pacing                  [60 Hz] [Code patch] [Hook]   |
  | | Starlight Drift · (no middle dots)   [Folder] [Remove]   ( o )     |  <- structured mod row
  +----------------------------------------------------------------------+
  |   Wider Camera FOV (dimmed)            [2 data patches]              |
  |   Cobalt Harbor                        [Folder] [Remove]   (o  )     |
  +----------------------------------------------------------------------+
  ```
- **Principles**:
  1. Spend visual emphasis once per surface: active Play/Rebuild CTA and enabled mod switches carry accent; destructive secondary actions stay quiet until hovered, focused, or confirming.
  2. Every component must look transparent-menu safe (`Glass` overlay over a live game): avoid heavy opaque card stacks; prefer hairline dividers, 2-3px left status rails, and low-alpha tinted callout bands.
  3. Preserve 100% keyboard/controller focus chains (`Shell.qml` Up/Down/Left/Right/PgUp/PgDn/Back, `FocusRing`, `Accessible.*`).

### Pass 2: Review Against the Brief & Revisions
Reviewing Pass 1 critically against the `frontend-design` anti-default checklist:
- **Revision 1 (Avoid badge clutter in `Mods.qml`)**: Putting 3-4 bordered pills on the same row as the title and 3 right-hand controls would look like a noisy SaaS dashboard at `760x480`. Revise: place the mod title + target title label cleanly on the left, put concise low-noise capability tags (`60 Hz`, `Code patch`, `Code hook`, `4 content files`, `2 data patches`, `Plugin`, plus a single accent-tinted `Rebuild` tag only when `requiresRebuild` is true) on a clean wrapping second line underneath the title, and keep the right column dedicated to quiet `Folder` + quiet `Remove` (turning danger on hover/focus/confirming) + primary `CafeSwitch`.
- **Revision 2 (Keep `Library.qml` dock quiet and avoid C++ model churn unless worthwhile)**: In `Library.qml`, keep the grid untouched; render dock metadata cleanly (e.g., product code + subtle `Update v32` / `DLC` tags parsed from or exposed cleanly alongside `detail`, avoiding middle dots) and add an accent dot on the `Mods` button when `currentNeedsRebuild` is true (keeping accessible text clear).
- **Revision 3 (Drop unnecessary `warning` theme palette complexity)**: The existing 4 themes already define `accent`, `good`, and `danger` carefully tuned for contrast. Use `accent` / `accentSoft` for rebuild-required callouts and `danger` / `dangerSoft` for errors and manifest warnings instead of introducing an uncalibrated fifth semantic color.

## Done Criteria

1. **Theme & shared controls (`Theme.qml`, `CafeButton.qml`, `Picker.qml`, `CafeTextField.qml`, `CMakeLists.txt`)**:
   - `Theme.qml` exposes derived soft-tint and border tokens that work across all 4 themes and 3 corner styles.
   - `Picker.qml` renders a crisp right-side chevron indicator and clear selected-item indicator in its popup while preserving Left/Right stepping and keyboard/controller popup navigation.
   - `CafeTextField.qml` unifies text inputs across `Nand.qml`, `AudioSettings.qml`, and `AdvancedSettings.qml` with `Theme.controlHeight` and `FocusRing`.
   - `CafeButton.qml` supports a quiet-danger hover/focus treatment (or clean `danger` + `quiet` combination) and crisper rest borders without breaking primary/danger/quiet buttons.
   - Verified by: `make host` + before/after screenshots of `Mods`, `NAND`, and `Settings`.
2. **Shell top bar & focus geometry (`Shell.qml`)**:
   - Top tab `FocusRing` and active underline indicator no longer collide at either `1280x720` or `760x480`, and underline width matches narrow vs. wide tab padding.
   - Full keyboard/controller navigation (Left/Right across tabs and actions, Down into page, Back to tabs, PgUp/PgDn) stays intact.
   - Verified by: `make host` + `1280x720` and `760x480` screenshots with tab focus active.
3. **Purpose-built Mods workspace (`Mods.qml`)**:
   - Compact top toolbar replaces the redundant `"Mods"` heading and stacked boilerplate rows, showing title scope `Picker`, active/total mod count, `Add mod…`, and `Open folder`.
   - Dedicated contextual rebuild/status banner appears only when rebuilding, pending rebuild, waiting for restart, or showing an import status/error.
   - Purpose-built mod rows replace `SettingRow` + middle-dot metadata strings with a subtle left active rail, dimmed disabled styling, structured low-noise capability tags, clear target-title line when unfiltered, quiet secondary `Folder`/`Remove` actions (with unmistakable inline removal confirmation), and primary `CafeSwitch`.
   - Styled invalid-manifest warning callout replaces raw floating text.
   - Verified by: `make host` + `1280x720` and `760x480` screenshots (populated, narrow, and with warning/rebuild states).
4. **Targeted polish on `Library.qml`, `ScreenPreview.qml`, `StickPreview.qml`, `PerformanceOverlay.qml`, `Nand.qml`**:
   - `Library.qml` dock replaces middle-dot metadata string with clean separated metadata/tags and shows a clean status dot on `Mods` when rebuild is needed.
   - `ScreenPreview.qml` and `StickPreview.qml` gain subtle bottom separation/framing so they bind to their controlling row.
   - `PerformanceOverlay.qml` drops the middle-dot header and adds a subtle 1px hairline border.
   - `Nand.qml` uses `CafeTextField` (`height: Theme.controlHeight`).
   - Verified by: `make host` + screenshots of `Library`, `NAND`, `Settings > Display`, `Settings > Controls`.
5. **All build and automated tests pass cleanly**:
   - Verified by: `make host`, `make test-core`, `make -C tests check-mods check-modstore ../build/recomp/tests/nandstore_test ../build/recomp/tests/preferences_test ../build/recomp/tests/consolestore_test` (and running those binaries), plus `git diff --check`.
6. **Visual sign-off on before/after screenshots (manual (user))**:
   - Review before/after screenshots across `1280x720` and `760x480`, plus live translucent `Glass` overlay over a running title if desired.

## Chunks

- [x] **Chunk 1: Theme tokens, `Picker`, `CafeButton`, `CafeTextField`, and `Shell` top-bar polish**
  - Files: `ui/Theme.qml`, `ui/CafeButton.qml`, `ui/Picker.qml`, `ui/CafeTextField.qml` (new), `ui/NumberField.qml`, `ui/Shell.qml`, `ui/Nand.qml`, `ui/AudioSettings.qml`, `ui/AdvancedSettings.qml`, `ui/CMakeLists.txt`
  - Skills: `frontend-design`, `verification-before-completion`
  - Verification: `scripts/shell.sh make -f runtime/host.mk -j$(nproc)` + headless screenshots of `Shell` tabs (`1280x720` & `760x480`), `NAND`, `Settings`.
- [x] **Chunk 2: Purpose-built `Mods.qml` manager workspace**
  - Files: `ui/Mods.qml`
  - Skills: `frontend-design`, `verification-before-completion`
  - Verification: `scripts/shell.sh make -f runtime/host.mk -j$(nproc)` + headless screenshots of `Mods` (`1280x720`, `760x480`, confirm, rebuild banner, and Graphite/Round + warning states).
- [x] **Chunk 3: Targeted surface polish (`Library.qml`, `ScreenPreview.qml`, `StickPreview.qml`, `PerformanceOverlay.qml`) + full verification**
  - Files: `ui/Library.qml`, `ui/ScreenPreview.qml`, `ui/StickPreview.qml`, `ui/PerformanceOverlay.qml`
  - Skills: `frontend-design`, `verification-before-completion`
  - Verification: `make host`, `make test-core`, Qt UI C++ tests (`check-mods`, `check-modstore`, `nandstore_test`, `preferences_test`, `consolestore_test`), full before/after screenshot pass, `git diff --check`.

## Progress

- Renamed branch `t3/cafe-ui-design-pass` to `feat/cafe-ui-design-pass` and committed plan (`cf4b6fc`).
- **Chunk 1 (`e3bfbf3`)**: Added derived semantic tint/border tokens to `Theme.qml`, subtle/danger hover polish to `CafeButton.qml`, right chevron and active-item marker to `Picker.qml`, unified `CafeTextField.qml` (adopted in `Nand.qml`, `AudioSettings.qml`, `AdvancedSettings.qml`) plus `FocusRing` in `NumberField.qml`, and fixed top-bar focus/underline collision + narrow underline width + brand divider in `Shell.qml`. Verified with host build and headless screenshots (`1280x720` and `760x480`).
- **Chunk 2 (`5bf3e83`)**: Redesigned `Mods.qml` as a purpose-built mod manager with a compact workspace toolbar (title `Picker`, active count, quiet `Open folder`, `Add mod…`), contextual rebuild and status banners (suppressing redundant toggle echoes), scannable mod rows with left active rail, dimmed disabled state, structured capability tags, quiet `Folder` / `Remove…` with inline confirmation, quiet drag-and-drop footer, and cleaned invalid-manifest warning callout. Verified across normal, narrow, confirm, rebuild-banner, and Graphite/Round states.
- **Chunk 3 (`dfb7870`)**: Refined `Library.qml` bottom dock (separated product code + micro-tags without middle dots, clean accent indicator dot on `Mods` when rebuild is required), framed `ScreenPreview.qml` and `StickPreview.qml` in subtle inset panels, and added a 1px hairline border + non-middle-dot sample header to `PerformanceOverlay.qml`.
- **Verification**: `scripts/shell.sh make -f runtime/host.mk -j$(nproc)` (clean), `make test-core` (all Rust + C + Python checks pass), `check-mods`, `check-modstore`, `nandstore_test`, `preferences_test`, `consolestore_test` (all pass), `git diff --check origin/main...HEAD` (clean), and before/after headless screenshots inspected across all surfaces.
- **Fresh review (`claude-sonnet-5-5`, `medium`, `35a6b82`)**: Criteria 1-5 PASS, Criterion 6 UNVERIFIED (manual user visual sign-off); zero blocking findings. Verified N6 (`CafeTextField`/`NumberField` `FocusRing` clipping) has 27px clearance inside `ScrollPage`'s 32px `Theme.s6` horizontal margin. Parked minor non-blocking polish items under Later.

## Friction

- `CAFE_UI_KEYS` did not switch tabs under the live desktop Wayland session because the newly spawned window opened unfocused (`isActive() == false`). Running under `gamescope --backend headless` with `QT_QPA_PLATFORM=xcb` gave the window active focus and captured clean headless screenshots without opening desktop windows.
- Reviewer (`claude-sonnet-5-5`): `build.log` globbing across sibling worktrees' scratchpads returned other sessions' logs (switched to exact path); full `host.mk` build in the fresh worktree took several minutes.

## Later

- Interactive theme preview swatches in `AppearanceSettings.qml` (showing the 4 palette colors directly on the Theme selector).
- Optional keyboard shortcut / quick filter in `Logs.qml` (e.g., Errors only / Copy log) if users request log filtering.
- Minor Mods / Library polish from fresh review: `Accessible.AlertMessage` role on Mods banners, Back/Escape key shortcut to dismiss inline Remove confirmation, focus restoration after deleting the last mod row, and dedicated `TitleLibrary` update/DLC roles instead of splitting `detail`.
