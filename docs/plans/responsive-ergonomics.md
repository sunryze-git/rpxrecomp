# Plan: Responsive Narrow-Window & Controller Ergonomics in Cafe

## Goal

Keep Cafe comfortable at narrow window sizes (such as 760x480 or the floating in-game overlay) and with keyboard/controller navigation: responsive Settings section selector, adaptive `SettingRow` stacking when controls would cramp labels, per-segment accessibility on `Segmented`, and Back/Escape dismissal for inline confirmations in `Nand` and `Mods`.

## Design Decisions

1. **Responsive `Settings.qml` section bar (`ui/Settings.qml`):**
   - Show the horizontal `Segmented` bar when it fits with horizontal margin (`page.width >= names.implicitWidth + 2 * Theme.s5`).
   - Switch to a centered `Picker` (which supports Left/Right stepping and popup selection) when the window is too narrow for all 7 segments.
2. **Adaptive `SettingRow.qml` stacking (`ui/SettingRow.qml`):**
   - Keep wide rows identical to today.
   - When `!compact && slot.width > 0 && (row.width - slot.width - Theme.s5) < 220`, stack `slot` cleanly below `copy` so labels and descriptions remain readable instead of cramping.
3. **Per-segment accessibility (`ui/Segmented.qml`):**
   - Expose each segment as `Accessible.RadioButton` with `Accessible.name`, `Accessible.checked`, and `Accessible.onPressAction`.
4. **Back/Escape cancel on inline confirmations (`ui/Nand.qml`, `ui/Mods.qml`):**
   - Pressing `Escape` or `Qt.Key_Back` while NAND Reset confirmation (`page.confirming`) or Mod Remove confirmation (`page.confirmingId`) is open cancels the confirmation instead of jumping away or closing the menu.
   - Add `Accessible.role: Accessible.AlertMessage` on `Mods.qml` banners.

## Done Criteria

1. **Responsive `Settings.qml` & `SettingRow.qml`:**
   - At `1280x720`, Settings renders the horizontal `Segmented` bar and side-by-side `SettingRow`s cleanly.
   - At narrow widths (`640x480` / `760x480`), Settings switches to `Picker` when `Segmented` would overflow, and wide-control `SettingRow`s stack cleanly without cramping text.
   - Verified by: `make host` + headless screenshots at `1280x720`, `760x480`, and `640x480` (`Settings > Controls` / `Graphics`).
2. **Accessibility & confirmation dismissal (`ui/Segmented.qml`, `ui/Nand.qml`, `ui/Mods.qml`):**
   - `Segmented` delegates expose `Accessible.RadioButton` semantics.
   - `Nand.qml` and `Mods.qml` intercept `Escape` and `Qt.Key_Back` while confirming.
   - Verified by: `make host` + code trace.
3. **Build, tests & diff health:**
   - Verified by: `make host`, `make test-core`, `git diff --check origin/main...HEAD`.
4. **Visual sign-off on screenshots (manual (user)):**
   - User reviews narrow and wide Settings captures.

## Chunks

- [x] **Chunk 1: `Settings.qml`, `SettingRow.qml`, `Segmented.qml`, `Nand.qml`, `Mods.qml`**
- [x] **Chunk 2: Verification, narrow/wide screenshots, and fresh-context review (`claude-sonnet-5-5`, `medium`)**

## Progress

- 2026-12-19: Created scope worktree on branch `feat/responsive-ergonomics` and committed plan (`2e6d881c`).
- **Chunk 1 (`f64f200e`):** Added responsive `Picker` fallback in `Settings.qml`, adaptive vertical stacking in `SettingRow.qml`, `Accessible.RadioButton` semantics in `Segmented.qml`, Back/Escape confirmation dismissal in `Nand.qml` and `Mods.qml`, and `Accessible.AlertMessage` on `Mods.qml` banners. Verified with `make host`, `make test-core`, `git diff --check`, and headless `gamescope` captures of `Settings` at `1280x720`, `760x480`, and `640x480`.
- **Chunk 2 (Fresh review, `claude-sonnet-5-5`, `medium` on `f64f200e`):** Zero blocking code defects; Criterion 4 UNVERIFIED (manual user sign-off). Added focus transfer on `compactNav` resize in `Settings.qml`.

## Friction

- None.

## Later

- Optional CLI ergonomics track (`--help`, `nand install` in usage, option-specific errors, Vulkan startup error code).
