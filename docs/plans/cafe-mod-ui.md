# Plan: Mod Auto-Discovery, Cemu Pack Support, and Cafe Mods UI

## Goal

Finish Scope 3 of #53 so mods and Cemu graphic packs work end-to-end without manual CLI flags: extend `mod.toml` and `rpxrecomp` for automatic code-hook/patch discovery and richer Cemu `patches.txt` syntax, add a tested `ModStore` backend with Cemu graphic-pack import and one-click title rebuilds, and add a controller-friendly Mods UI integrated into Cafe's Library and drag-and-drop flow.

## Done criteria

1. **Manifest code-mod fields & `--mods-dir` auto-discovery:** Both `runtime/mods.{h,cpp}` and `src/mods.rs` parse `patches = [...]`, `code_hooks = [...]`, and `[code_hooks]` (`0xADDR = label`) in `mod.toml` with path-traversal validation; `rpxrecomp --mods-dir <dir>` on title builds discovers enabled mods matching `title.id` in deterministic `(priority, dir_name)` order and feeds their hooks and patches into recompilation before analysis.
   - Verified by: `cargo test --locked` and `make -C tests check-mods`.
2. **Extended Cemu `patches.txt` syntax:** `src/cemu_patch.rs` supports top-level `$var` presets, `$var` chains and arithmetic expressions (`+`, `-`, `*`, `/`, parentheses, unary `-`, including float expressions like `.float ($w/$h)/(16/9)`), and additional PPC32 instructions (`cmpwi crN, ...`, `cmplwi crN, ...`, `cmpw crN, ...`, `bctrl`, `blrl`, `bdnz`).
   - Verified by: `cargo test --locked`.
3. **Cafe `ModStore` backend & Cemu graphic-pack import:** `ui/modstore.{h,cpp}` lists all installed mods (enabled and disabled) with change inspection metadata (content file count, data patches, code patches, code hooks, refresh rate, plugin, `requiresRebuild`), toggles `enabled` atomically in `mod.toml` while preserving comments/formatting, imports both native mods (`mod.toml`) and Cemu graphic packs (`rules.txt` + `patches.txt` + `content/`), removes mods safely inside the mods root, and tracks per-title rebuild state.
   - Verified by: `make -C tests check-modstore` (running `tests/modstore_test.cpp`).
4. **One-click rebuild wiring with `--mods-dir`:** `NandStore` (`ui/nandstore.{h,cpp}`) exposes `rebuildTitle(id, name)` and passes `--mods-dir <mods_dir>` to `rpxrecomp` when the mods directory exists, while keeping all existing `nandstore_test` scenarios passing.
   - Verified by: `make -C tests ../build/recomp/tests/nandstore_test && ./build/recomp/tests/nandstore_test`.
5. **Cafe Mods UI & smart drag-and-drop:** `ui/Mods.qml`, `ui/Library.qml`, and `ui/Shell.qml` add a Mods tab, a per-title Mods shortcut in the Library dock, inspection details + enable/disable switches + rebuild/restart controls + remove confirmation, and window-wide drag-and-drop routing (mod / Cemu pack folders go to `ModStore`, game/update dumps go to `NandStore`).
   - Verified by: `make host` (compiling all C++ and QML resources cleanly with zero new warnings).
6. **Full core + runtime + UI test suite stays green:** All Rust, C, C++, and Qt headless tests pass cleanly.
   - Verified by: `make test-core`, `make -C tests check-mods check-modstore check-fs ../build/recomp/tests/clock_test ../build/recomp/tests/nand_test ../build/recomp/tests/process_test ../build/recomp/tests/nandstore_test ../build/recomp/tests/preferences_test`, running those binaries, and `make host`.
7. **Live UI & title smoke test (manual (user)):** Opening `cafe`, dropping a Cemu graphic pack (e.g. Splatoon `60FPSPlaza`) onto the window, inspecting/toggling it in Mods, rebuilding the title, and launching confirms the UI flow and patched title behavior.

## Chunks

- [x] **Chunk 1: Manifest code-mod fields, `--mods-dir` auto-discovery, and extended Cemu `patches.txt`**
  - Worker: `codex` / `gpt-6.3-astra` (`reasoningEffort: "medium"`)
  - Files: `src/mods.rs` (new), `src/lib.rs`, `src/main.rs`, `src/cemu_patch.rs`, `runtime/mods.h`, `runtime/mods.cpp`, `tests/mods_test.cpp`
  - Skills: `test-driven-development`, `rust-best-practices`, `rust-testing`
  - Details:
    - Extend `mods::Mod` in `runtime/mods.{h,cpp}` with `std::vector<std::string> patches` (resolved paths under mod dir) and `std::vector<uint32_t> code_hooks` (sorted unique), parsing `[mod]` keys `patches = [...]` (relative, no `..`) and `code_hooks = [...]` (hex addresses) as well as `[code_hooks]` (`0xADDR = name`). Add `mods::discover_all_mods(root, warnings)` returning all valid mods (enabled and disabled) sorted by `(priority, id)`.
    - Add pure-Rust `src/mods.rs` mirroring the same `mod.toml` subset and `(priority, id)` discovery order for a given `title_id`, collecting enabled mods' `code_hooks` and `patches` files.
    - Wire `--mods-dir <dir>` into `src/main.rs` (`USAGE`, `run`, `recompile_title`) so title builds auto-load matching enabled mods' hooks and patches before explicit `--hook`/`--patch` flags.
    - Extend `src/cemu_patch.rs` with top-level `$var` presets, recursive `$var` expansion with cycle detection, arithmetic expression evaluation (`+`, `-`, `*`, `/`, unary `-`, parentheses) for `.float`/`.double`/numeric values, and `cmpwi crN, rA, imm`, `cmplwi crN, rA, imm`, `cmpw crN, rA, rB`, `bctrl`, `blrl`, `bdnz`.
    - Add thorough Rust and C++ unit tests.
  - Verification: `cargo test --locked && make -C tests check-mods && make -C tests ../build/recomp/tests/process_test && ./build/recomp/tests/process_test`

- [x] **Chunk 2: Cafe `ModStore` backend, Cemu pack importer, and `NandStore` rebuild wiring**
  - Worker: `codex` / `gpt-6.3-astra` (`reasoningEffort: "medium"`)
  - Files: `ui/modstore.h` (new), `ui/modstore.cpp` (new), `ui/nandstore.h`, `ui/nandstore.cpp`, `ui/CMakeLists.txt`, `tests/modstore_test.cpp` (new), `tests/nandstore_test.cpp`, `tests/Makefile`
  - Skills: `test-driven-development`
  - Details:
    - Implement `ModStore` (`QML_ELEMENT`, `QML_SINGLETON`) using `mods::default_mods_dir(NandStore::location())` and `mods::discover_all_mods` from `runtime/mods.cpp`.
    - Expose properties and invokables: `modsDir`, `count`, `status`, `succeeded`, `modsForTitle(titleId)`, `titleModCount(titleId)`, `titleNeedsRebuild(titleId)`, `clearRebuildNeeded(titleId)`, `setEnabled(modId, enabled)`, `isModFolder(pathOrUrl)`, `importMod(pathOrUrl, fallbackTitleId)`, `removeMod(modId)`, `openModsFolder()`, `openModFolder(modId)`, `refresh()`.
    - Ensure `setEnabled` edits `mod.toml` atomically (temp file + rename) while preserving unrelated lines/comments, and marks affected titles as needing rebuild when a mod with `code_hooks` or `patches` is toggled/imported/removed.
    - Support importing both `mod.toml` folders and Cemu graphic pack folders (`rules.txt` -> parse `[Definition]` `name`, `titleIds`, optional `[Preset]` vars, generate `mod.toml`, copy `patches.txt` and `content/`).
    - Add `NandStore::rebuildTitle(id, name)` and pass `--mods-dir <mods_dir>` in `NandStore::buildInstalled` / `rebuildTitle` when `<mods_dir>` exists.
    - Add `tests/modstore_test.cpp`, wire `check-modstore` into `tests/Makefile` (`check`), and extend `tests/nandstore_test.cpp` for `--mods-dir` and `rebuildTitle`.
  - Verification: `make -C tests check-modstore ../build/recomp/tests/nandstore_test && ./build/recomp/tests/nandstore_test && make host`

- [x] **Chunk 3: Cafe Mods UI, Library dock shortcut, and smart drag-and-drop**
  - Worker: `codex` / `gpt-6.3-astra` (`reasoningEffort: "medium"`)
  - Files: `ui/Mods.qml` (new), `ui/Library.qml`, `ui/Shell.qml`, `ui/CMakeLists.txt`
  - Skills: `frontend-design`, `verification-before-completion`
  - Details:
    - Create `ui/Mods.qml` matching Cafe's design language (`Theme.qml`, `ScrollPage`, `SettingGroup`, `SettingRow`, `CafeButton`, `CafeSwitch`, `Picker`, full keyboard + controller navigation).
    - Show title filter ("All titles" or any installed title), "Add mod / Cemu pack…" (`FolderDialog`), "Open mods folder", rebuild banner/button when the selected title needs a rebuild (plus Cancel/Restart feedback wired to `NandStore`), inspectable mod rows (name, title IDs, change summary, rebuild badge, enable switch, folder button, remove button with inline confirmation), and clean empty state.
    - Add a "Mods" button in `ui/Library.qml`'s bottom dock (showing mod count or rebuild dot/text when applicable) that emits `openMods(titleId)`.
    - Add `"Mods"` tab in `ui/Shell.qml` (`["Library", "Mods", "NAND", "Settings", "Logs"]`), pass the selected filter title from Library, clear rebuild state when `NandStore` finishes rebuilding a title, and route dropped folders via `ModStore.isModFolder(url)` vs `NandStore.importTitle(url)`.
    - Register `Mods.qml` in `ui/CMakeLists.txt`.
  - Verification: `make host && make test-core && make -C tests check-mods check-modstore check-fs ../build/recomp/tests/clock_test ../build/recomp/tests/nand_test ../build/recomp/tests/process_test ../build/recomp/tests/nandstore_test ../build/recomp/tests/preferences_test && ./build/recomp/tests/clock_test && ./build/recomp/tests/nand_test && ./build/recomp/tests/process_test && ./build/recomp/tests/nandstore_test && ./build/recomp/tests/preferences_test`

## Progress

- Scope worktree created at `../rpxrecomp-cafe-mod-ui` on branch `feat/cafe-mod-ui` from `origin/main` (`3424704`).
- Plan committed (`fbf8355`).
- **Chunk 1 (`a2c8350c`):** Extended `runtime/mods.{h,cpp}` with `patches`, `code_hooks`, `[code_hooks]`, and `discover_all_mods`; added pure-Rust `src/mods.rs` and repeatable `--mods-dir` auto-discovery in `src/main.rs`; extended `src/cemu_patch.rs` with top-level `$var`, chained `$var` + cycle checks, float/int arithmetic expressions, and `cmpwi`/`cmplwi`/`cmpw` with `crN`, `bctrl`, `blrl`, `bdnz`. Verified: `cargo test --locked` (158 passed), `check-mods`, `process_test`, `git diff --check`.
- **Chunk 2 (`178d9f41`):** Implemented `ModStore` (`ui/modstore.{h,cpp}`) with inspection metadata, atomic `mod.toml` enable toggling, native mod + Cemu graphic pack (`rules.txt`) import, safe removal, and rebuild tracking; added `NandStore::rebuildTitle` and conditional `--mods-dir` passing (`ui/nandstore.{h,cpp}`); added `tests/modstore_test.cpp` and extended `tests/nandstore_test.cpp`. Verified: `check-modstore`, `nandstore_test`, `consolestore_test`, `check-mods`, `make host`, `JOBS=5 make test` (passed), `git diff --check`.
- **Chunk 3 (`d0f6f7a1`):** Added `ui/Mods.qml`, Library dock Mods button + rebuild/count hint (`ui/Library.qml`), Mods tab + rebuild-clear wiring + smart drag-and-drop routing (`ui/Shell.qml`), and CMake QML registration (`ui/CMakeLists.txt`). Verified: `make host`, `make test-core`, `check-mods`, `check-modstore`, `check-fs`, `clock_test`, `nand_test`, `process_test`, `nandstore_test`, `preferences_test`, `git diff --check`, plus synthetic 760x480 UI smoke test.
- **Fresh review (`claude-sonnet-5-5`, `medium`, `640f9fa`):** Criteria 1 to 6 PASS, Criterion 7 UNVERIFIED (manual user item); flagged B1 (unfiltered Rebuild banner could target an uninstalled region ID from a multi-region pack) plus non-blocking N1-N6.
- **Review fixes (`c7ed3e2`):** Fixed B1 (filter pending rebuild IDs to installed `filters.ids` in `ui/Mods.qml`), N1 (clear `NandStore::building` at start of `importTitle`/`rebuildTitle` + test), N2 (`Binding` with `RestoreBindingOrValue` + snap-back on `CafeSwitch` in `ui/Mods.qml`), N3 (strip UTF-8 BOM and note `$var` presets on Cemu `rules.txt` import + test), and N6 (reject symlinked/missing declared `patches`/`plugin` files + test, refresh on partial `removeRecursively` failure, global `(priority, id)` sort across `--mods-dir` roots). Re-verified with `make test-core`, `check-mods`, `check-modstore`, `check-fs`, `clock_test`, `nand_test`, `process_test`, `nandstore_test`, `preferences_test`, `consolestore_test`, `make host`, and `git diff --check`.
- **Fresh re-review (`claude-sonnet-5-5`, `medium`, `c7ed3e2`):** PASS on B1, N1, N2, N3, and N6; zero blocking issues. Ready to push and open PR when requested.

## Friction

- Chunk 1 (`gpt-6.3-astra`): follow-up tests caught chained register substitution and malformed `cr+1` acceptance (both fixed); one Cargo test-filter command needed correction.
- Chunk 2 (`gpt-6.3-astra`): pre-existing stale expectation in `tests/nandstore_test.cpp:132` (update fixture already had base game installed, so unchanged `NandStore` rebuilt it) failed before edits; updated expectation while adding `--mods-dir` and `rebuildTitle` coverage.
- Chunk 3 (`gpt-6.3-astra`): Cafe keyboard injection stayed on Library during synthetic UI smoke testing, so direct X11 events were used to exercise Mods UI interactions.
- Reviewer (`claude-sonnet-5-5`): headless `qml` snippet failed to load for N2 runtime check; an initial in-place `sed` attempt was blocked by the guard hook and switched to structured edit.

## Later

- **Zero Shader Stutter (#10):** Revisit smart async first-use draw deferral + Cafe prewarm progress once PR #97 (`perf/vk-endgame-renderer`) lands to avoid merge conflicts in `runtime/gx2_vk_raster.cpp`.
- **Dynamic guest heap read/write in `RecompModHost` (ABI v3):** Add checked `read_guest`/`write_guest` (beyond static `bundle.sections`) and starter Mod SDK template for native game-logic mods (e.g. Splatoon camera/interpolation).
- **Cemu `rules.txt` preset selector:** Allow choosing among multi-preset options in Cemu graphic packs (e.g. resolution/aspect presets) inside Cafe's Mods UI.
- **Persist rebuild-needed state and bulk `setup.sh` mod wiring (from review N5):** Persist per-title rebuild flags across Cafe restarts and pass `--mods-dir` from `scripts/setup.sh` bulk builds.
- **Hot-reload rebuilt bundles without restarting Cafe:** Allow unloading/reloading a non-running title's bundle `.so` after rebuild so `staleBuild` no longer needs a Cafe restart.
