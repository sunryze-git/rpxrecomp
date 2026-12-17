# Plan: Runtime Mod Foundation & High Refresh Rate

## Goal

Add the runtime foundation for per-title mods and configurable refresh rates (#53): decouple guest vblank cadence from hardcoded 60 Hz, load per-title mod packages with `/vol/content` VFS overlays and post-load guest data patches, and expose a versioned C ABI (`recomp_mod_abi.h`) for native C/C++ mod plugins.

## Done criteria

1. **Configurable refresh rate:** `guest_clock` (`runtime/clock.h`), `avm::vsync_thread` (`runtime/avm.cpp`), and HLE GX2 vblank waits (`runtime/gx2.cpp`) use a configurable target refresh rate (default 60 Hz, overridable via `RECOMP_REFRESH_HZ` or mod API), and 60 Hz behavior is unchanged.
   - Verified by: `make -C tests ../build/recomp/tests/clock_test && ./build/recomp/tests/clock_test` (including new 60/120/144 Hz and invalid-input cases).
2. **Mod manifest discovery and parsing:** `runtime/mods.{h,cpp}` discovers enabled mods from `RECOMP_MODS_DIR` (or `<nand>/mods`), matches them by `title_ids`, orders them deterministically by `(priority, directory_name)`, and parses `[mod]` metadata and `[data_patches]` entries (`hex`, `u8`, `u16`, `u32`, `f32`).
   - Verified by: `make -C tests check-mods`.
3. **VFS content overlays:** `Nand` (`runtime/nand.{h,cpp}`) stacks ordered mod `content/` directories over base + update content for `/vol/content`, merging directories, preserving case-insensitive lookup, and rejecting guest writes to overlay files.
   - Verified by: `make -C tests ../build/recomp/tests/nand_test && ./build/recomp/tests/nand_test` (including new multi-mod overlay tests).
4. **Runtime data patches:** `runtime/core.cpp` applies enabled mods' `[data_patches]` to guest memory after module 0's sections load, rejecting and logging any patch whose address range falls outside mapped sections.
   - Verified by: `make -C tests check-mods`.
5. **Native C/C++ mod plugin ABI:** `runtime/recomp_mod_abi.h` defines `RECOMP_MOD_ABI_VERSION = 1` and `RecompModHost`; `runtime/mods.cpp` loads a mod's `.so`/`.dll` plugin, invokes `recomp_mod_init`, supports `read_mem`/`write_mem`/`set_refresh_hz`/vblank callbacks, and invokes `recomp_mod_shutdown` on process teardown.
   - Verified by: `make -C tests check-mods` (compiling and loading a synthetic test plugin `.so`).
6. **Full host build and core CI suite stay green:** The host binary builds cleanly with no new warnings and existing core + runtime tests pass.
   - Verified by: `make test-core`, `make -C tests ../build/recomp/tests/clock_test ../build/recomp/tests/nand_test ../build/recomp/tests/process_test check-mods check-fs`, running those binaries, and `make host`.
7. **Live title smoke test (manual (user)):** Running a title (e.g., Mario Kart 8 or Splatoon) with a local mod setting `refresh_hz = 120` and a `content/` overlay confirms the overlay loads and vblank paces at 120 Hz.

## Chunks

- [x] **Chunk 1: Configurable guest refresh rate**
  - Files: `runtime/clock.h`, `runtime/avm.cpp`, `runtime/gx2.cpp`, `tests/clock_test.cpp`
  - Skills: `test-driven-development`
  - Details:
    - Add `guest_clock::refresh_hz()`, `guest_clock::set_refresh_hz(uint32_t hz)` (clamped/validated, e.g., 1..1000, default 60, initial value from `RECOMP_REFRESH_HZ` if valid), `guest_clock::ticks_per_frame()`, and `guest_clock::vsync_period_ns()`.
    - Replace hardcoded `/ 60` in `runtime/clock.h`, `kVsyncPeriod` in `runtime/avm.cpp`, and `kVblankPeriod` in `runtime/gx2.cpp` with the dynamic helpers.
    - Add unit tests in `tests/clock_test.cpp` covering 60 Hz identity, 120 Hz, 144 Hz, env var parsing, and invalid-value fallback.
  - Verification: `make -C tests check-clock`

- [x] **Chunk 2: Mod manifest parser and VFS content overlays**
  - Files: `runtime/mods.h`, `runtime/mods.cpp`, `runtime/nand.h`, `runtime/nand.cpp`, `tests/nand_test.cpp`, `tests/mods_test.cpp`, `tests/Makefile`
  - Skills: `test-driven-development`
  - Details:
    - Implement zero-dependency INI/TOML-subset manifest parser (`mod.toml`) in `runtime/mods.{h,cpp}` supporting `[mod]` (`name`, `title_ids`, `enabled`, `priority`, `refresh_hz`, `plugin`) and `[data_patches]` (`0xADDR = hex | u8:V | u16:V | u32:V | f32:V`, written big-endian for PPC scalar types).
    - Implement mod directory discovery (`RECOMP_MODS_DIR`, else `<nand_root>/mods`) with deterministic ordering by `(priority, dir_name)`.
    - Add `Nand::set_content_overlays(uint64_t title_id, std::vector<std::string> dirs)` and `Nand::clear_content_overlays(uint64_t title_id)` in `runtime/nand.{h,cpp}`, generalizing the existing `update_content_directory` / `merged_directory` chain in `Nand::resolve` and `Nand::read_only`.
    - Add `check-mods` target to `tests/Makefile` and unit tests in `tests/nand_test.cpp` and `tests/mods_test.cpp`.
  - Verification: `make -C tests check-nand check-mods check-fs`

- [x] **Chunk 3: Native mod plugin ABI, runtime data patches, and process wiring**
  - Files: `runtime/recomp_mod_abi.h`, `runtime/mods.h`, `runtime/mods.cpp`, `runtime/core.cpp`, `runtime/avm.cpp`, `runtime/gx2.cpp`, `runtime/runtime.h`, `tests/mods_test.cpp`, `tests/Makefile`
  - Skills: `test-driven-development`, `verification-before-completion`
  - Details:
    - Add `runtime/recomp_mod_abi.h` defining `RECOMP_MOD_ABI_VERSION` (1), `RecompModVblankCallback`, `RecompModHost`, and plugin entrypoints `recomp_mod_init` / `recomp_mod_shutdown`.
    - Implement data patch application (validated against the bundle's mapped sections) and plugin loading/unloading/callback dispatch in `runtime/mods.cpp`.
    - Wire mod activation into `runtime/core.cpp` on process creation / module 0 load (content overlays, data patches, `refresh_hz`, plugin init) and teardown on process reclaim (plugin shutdown, clear overlays, reset refresh rate if no active title overrides it).
    - Invoke registered mod vblank callbacks from `avm::vsync_thread` and HLE `GX2WaitForVsync` / `GX2SwapScanBuffers`.
    - Extend `tests/mods_test.cpp` to build and load a synthetic shared-library plugin, exercising `recomp_mod_init`, `read_mem`/`write_mem`, data patch bounds checking, vblank callback dispatch, and `recomp_mod_shutdown`.
  - Verification: `make -C tests check-clock check-nand check-mods check-fs check-process && make test-core && make host`

## Progress

- Worktree created at `/home/sunryze/workspace/rpxrecomp-mod-runtime-foundation` on branch `feat/mod-runtime-foundation` from `origin/main` (`fdc62ea`).
- Plan committed (`b9c32c2`).
- Chunk 1 landed (`32d1a6e`): configurable refresh rate in `runtime/clock.h`, `runtime/avm.cpp`, `runtime/gx2.cpp`; verified with `clock_test` (`clock_test: ok`).
- Chunk 2 landed (`b515e40`): mod manifest parser/discovery (`runtime/mods.{h,cpp}`) and multi-layer `/vol/content` VFS overlays (`runtime/nand.{h,cpp}`); verified with `mods_test`, `nand_test`, and `fs_test`.
- Chunk 3 landed (`dc17c7c`): versioned C plugin ABI (`runtime/recomp_mod_abi.h`), bounds-checked data patches, plugin lifecycle, vblank callbacks, process wiring, and synthetic C plugin + process lifecycle tests. Verified with `clock_test`, `nand_test`, `process_test`, `check-mods`, `check-fs`, `make test-core`, and `make host`.
- Fresh-context review (`claude-sonnet-5-5`, medium effort) on `aa38f05`: 0 blocking findings, 8 non-blocking notes; criteria 1 to 6 PASS, criterion 7 UNVERIFIED (manual user item).
- Review fixes landed: released runtime lock around GX2 vblank callbacks (N1), updated `system_thread_sleep` to use dynamic refresh helpers (N2), documented ABI `struct_size` and locking contracts in `runtime/recomp_mod_abi.h` (N3/N4), preserved `#` inside quoted manifest strings and logged skipped malformed manifests (N5). Re-verified with `clock_test`, `nand_test`, `process_test`, `check-mods`, `check-fs`, `make test-core`, `make host`, and `git diff --check`.

## Friction

- Chunk 2 (`gpt-6-luna`): first parser test run caught a typed integer parsing bug; fixed and re-verified.
- Chunk 3 (`gpt-6.3-astra`): rejected plugin initially retained its refresh override; fixed and covered by regression test.
- Chunk 3 (`gpt-6.3-astra`): pre-existing `nandstore_test.cpp:132` failure on `make test` (unrelated to this branch; unchanged UI rebuilds installed games after updates while unchanged test expects no rebuild).
- Reviewer (`claude-sonnet-5-5`): `$TMPDIR` was unset in the agent shell, causing initial background verification logs to fail silently; reran verification in foreground and passed.

## Later

- **Scope 2 (`feat/recomp-code-hooks`):** Generalize `src/overrides.rs` and `src/emit.rs` for native code hooks (`orig(ctx)` wrappers) and pre-translation Cemu `patches.txt` patching matched by `rpx.patch_checksum`.
- **Scope 3 (`feat/cafe-mod-ui`):** Per-title Mods panel in Cafe's Qt Quick UI (enable/disable, inspect changes, rebuild prompt for code mods).
- **Renderer mod hooks (post PR #97):** Expose host-side Vulkan pass / shader-hash hooks and camera/jitter metadata plumbing for FSR/DLSS/RT mods.
