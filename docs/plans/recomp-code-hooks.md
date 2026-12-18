# Plan: Recompiler Code Hooks & Cemu `patches.txt` Support

## Goal

Enable native C/C++ function hooking (`install_hook` with chaining and `orig(ctx)`) for declared guest addresses and pre-translation Cemu `patches.txt` code/data patching matched by `rpx.patch_checksum` (Scope 2 of #53).

## Done criteria

1. **Hookable function emission:** `rpxrecomp` accepts `--hook <addr>` and `--hooks <file>` (and `[code_hooks]` addresses); declared guest addresses are seeded into analysis and emitted with a mutable `ppc_func_t *` slot initialized to `fn_orig_<ADDR>`, while all unhooked functions remain direct C calls.
   - Verified by: `cargo test --locked` (including new `emit.rs` and CLI tests).
2. **Runtime hook installation and teardown:** `RecompBundle` exports `RecompHook` entries (`addr`, `orig`, `slot`), `RecompModHost` exposes `install_hook(host_ctx, addr, replacement, &out_orig)` with chaining support, and `mods::Session::shutdown()` restores all hooked slots to `orig`.
   - Verified by: `make -C tests check-mods` (synthetic C plugin installing a hook, chaining to `orig`, verifying behavior before and after shutdown).
3. **Pre-translation Cemu `patches.txt` parser and assembler:** `src/cemu_patch.rs` parses Cemu patch groups, matches `moduleMatches` against `rpx.patch_checksum`, expands `$var` presets, resolves labels and `.origin = codecave`, assembles common PPC32 patch instructions and typed data directives (`.int`, `.uint`, `.short`, `.byte`, `.float`, `.double`, `.string`, raw 32-bit hex words), and applies them to `Rpx` sections before `Program::analyze` / `emit`.
   - Verified by: `cargo test --locked` (synthetic RPX tests covering checksum matching, data directives, PPC32 instruction encoding, branch relocations, codecave allocation, and full patch-to-C emission).
4. **CLI wiring for patches:** `rpxrecomp` accepts repeatable `--patch <file>` on title and program builds, applies matching patch groups to loaded modules after linking and before analysis, and rejects invalid patch files with clear errors.
   - Verified by: `cargo test --locked`.
5. **Full host build and core CI suite stay green:** All Rust, C, C++, and Python core tests pass and `cafe` builds cleanly with no new warnings.
   - Verified by: `make test-core`, `make -C tests ../build/recomp/tests/clock_test ../build/recomp/tests/nand_test ../build/recomp/tests/process_test check-mods check-fs`, running those binaries, and `make host`.
6. **Live title smoke test (manual (user)):** Recompiling a title with a Cemu FPS/aspect `patches.txt` or native `--hook` plugin and running it in `cafe` confirms the patched/hooked behavior on a real game.

## Chunks

- [x] **Chunk 1: Recompiler hookable functions and `RecompHook` ABI**
  - Worker: `gpt-6.3-astra` (`reasoningEffort: "low"`)
  - Files: `runtime/recomp_abi.h`, `src/overrides.rs`, `src/emit.rs`, `src/main.rs`, `tests/process_test.cpp` (if `RecompBundle` init needs update)
  - Skills: `test-driven-development`, `rust-best-practices`, `rust-testing`
  - Details:
    - Bump `RECOMP_ABI_VERSION` to `3` in `runtime/recomp_abi.h` and add `RecompHook { uint32_t addr; ppc_func_t *orig; ppc_func_t **slot; }` plus `const RecompHook *hooks; uint32_t hook_count;` to `RecompBundle`.
    - Add `pub hooks: BTreeSet<u32>` to `Overrides` (`src/overrides.rs`) and include `hooks` in `Overrides::entries()`.
    - In `src/emit.rs`: for any function in `hooks` (and not in `host_functions`), emit `static void fn_orig_<ADDR>(PPCContext *restrict c) { ... }`, `static ppc_func_t *hook_slot_<ADDR> = fn_orig_<ADDR>;`, and `void fn_<ADDR>(PPCContext *restrict c) { TAIL hook_slot_<ADDR>(c); }`. Export the `recomp_hooks` array in `bundle.c` and wire into `recomp_bundle`.
    - Add `--hook <hex-addr>` (repeatable) and `--hooks <file>` (newline-separated hex addresses, `#` comments allowed) CLI flags in `src/main.rs` applying to module 0.
    - Add Rust unit tests in `src/emit.rs` and `src/main.rs` verifying hooked wrapper emission, non-hooked direct calls, and CLI parsing.
  - Verification: `cargo test --locked`

- [x] **Chunk 2: Runtime `install_hook` plugin API and chaining/restore**
  - Worker: `gpt-6.3-astra` (`reasoningEffort: "low"`)
  - Files: `runtime/recomp_mod_abi.h`, `runtime/mods.h`, `runtime/mods.cpp`, `tests/mods_test.cpp`
  - Skills: `test-driven-development`
  - Details:
    - Add `bool (*install_hook)(void *host_ctx, uint32_t addr, ppc_func_t *replacement, ppc_func_t **out_orig);` to `RecompModHost` in `runtime/recomp_mod_abi.h` (bump `RECOMP_MOD_ABI_VERSION` to `2` or preserve layout cleanly with `struct_size`, documenting chaining and teardown restoration).
    - Implement `install_hook` in `runtime/mods.cpp`: locate `addr` in `bundle->hooks` under `State::lock`, reject null `replacement` or unknown `addr` (returning `false`), return the current `*slot` via `out_orig` (supporting multi-mod chaining), store `replacement` into `*slot`, and record the hook for automatic restoration on `shutdown()` (and rollback if `recomp_mod_init` returns `false`!).
    - Extend `tests/mods_test.cpp` (including the synthetic C11 test plugin) to test installing a hook, chaining to `orig`, rejecting an unhookable address, rolling back a hook on failed init, and restoring `orig` on `shutdown()`.
  - Verification: `make -C tests ../build/recomp/tests/process_test check-mods && ./build/recomp/tests/process_test && make host`

- [x] **Chunk 3: Pre-translation Cemu `patches.txt` parser, PPC32 mini-assembler, and `--patch` CLI**
  - Worker: `gpt-6.3-astra` (`reasoningEffort: "low"`)
  - Files: `src/cemu_patch.rs` (new), `src/lib.rs`, `src/rpx.rs`, `src/main.rs`
  - Skills: `test-driven-development`, `rust-best-practices`, `rust-testing`, `verification-before-completion`
  - Details:
    - Implement `src/cemu_patch.rs` (pure Rust, zero new crate dependencies):
      - Parse Cemu `patches.txt` files: `[Group]` headers, `moduleMatches = ...` (comma-separated hex checksums), `$var = value` preset definitions, `.origin = 0xADDR | codecave`, labels (`_name:`), `#`/`;` comments.
      - Match groups where `moduleMatches` contains `rpx.patch_checksum` (if `moduleMatches` is absent, skip with error/warning).
      - Support data directives: `.int`, `.uint`, `.short`, `.byte`, `.float`, `.double`, `.string`, and raw 32-bit hex instruction words (`0xADDR = 0x60000000`).
      - Support common PPC32 instructions used in Cemu patches (`nop`, `blr`, `b`, `bl`, conditional branches `beq`/`bne`/`blt`/`bgt`/`ble`/`bge`, `li`, `lis`, `ori`, `oris`, `addi`, `addis`, `mr`, `lwz`, `stw`, `lfs`, `stfs`, `lfd`, `stfd`, `cmpwi`, `cmplwi`, `cmpw`, `fmr`, `fmuls`, `fadds`, `fsubs`, `fdivs`, `mflr`, `mtlr`, `mtctr`, `bctr`, `stwu`) with two-pass label/branch resolution.
      - Support `.origin = codecave` by allocating a new `SHT_PROGBITS | SHF_EXECINSTR` section in `Rpx` aligned after the highest existing code section.
      - Apply patches to `Rpx` sections with bounds checking (rejecting out-of-range writes cleanly).
    - Wire repeatable `--patch <file>` into `src/main.rs` after `load(...)` (so relocations are already applied) and before `Program::analyze(...)`.
    - Add thorough unit tests in `src/cemu_patch.rs` covering checksum matching, preset substitution, data directives, PPC32 instruction encoding + relative branches, codecave allocation, error cases, and an end-to-end synthetic RPX patch -> analyze -> emit test.
  - Verification: `make test-core && make -C tests ../build/recomp/tests/clock_test ../build/recomp/tests/nand_test ../build/recomp/tests/process_test check-mods check-fs && ./build/recomp/tests/clock_test && ./build/recomp/tests/nand_test && ./build/recomp/tests/process_test && make host`

## Progress

- Scope worktree on branch `feat/recomp-code-hooks`, fast-forwarded to `origin/main` (`ce4dba7`).
- User approved plan ("go", `gpt-6.3-astra` at `low` reasoning effort).
- **Chunk 1 (`4012793b`):** Bumped `RECOMP_ABI_VERSION` to 3, added `RecompHook` and `hooks`/`hook_count` to `RecompBundle`, added `Overrides::hooks` (seeded into analysis), emitted `fn_orig_<ADDR>` / `hook_slot_<ADDR>` wrappers and sorted `recomp_hooks` in `recomp_tables.c` while keeping unhooked functions direct, and added `--hook` / `--hooks` CLI flags. Verified: `cargo test --locked`, `make test-core`, `make -C tests check-mods`, `git diff --check`.
- **Chunk 2 (`317213d1`):** Bumped `RECOMP_MOD_ABI_VERSION` to 2, added `RecompModHost::install_hook` with chaining (`out_orig`), failed-init rollback, and automatic `shutdown()` slot restoration, plus synthetic C11 plugin tests in `tests/mods_test.cpp`. Verified: `process_test`, `check-mods`, `make host`, `make test-core`, `git diff --check`.
- **Chunk 3 (`d0b4ac06`):** Added `src/cemu_patch.rs` (Cemu `patches.txt` parser, `moduleMatches` checksum matching, `$var` preset substitution, big-endian data directives, PPC32 mini-assembler, `.origin = codecave` allocation, checked section writes) and wired repeatable `--patch <file>` into `src/main.rs` for program and title builds. Verified: `cargo test --locked` (147 passed), `make test-core`, `clock_test`, `nand_test`, `process_test`, `check-mods`, `check-fs`, `make host`, `git diff --check`.
- **Fresh review (`claude-sonnet-5-5`, `medium`):** Passed Criteria 1, 2, 4, 5; flagged blocking B1 (codecave placed after all loaded sections instead of after highest `SHF_EXECINSTR` code section) plus non-blocking N1-N5.
- **Review fixes (`5485ad7f`):** Fixed B1 (codecave after highest code section + cross-module loaded-section overlap check + tests), N4 (enforce `s.initializing` in `install_hook` + post-init rejection test), N1/N2 (warnings for ignored `--hook` and unmatched `--patch`, log applied patch groups), N5 (removed absolute path from plan and `File::create_new` in test), and logged N3 under Later. Re-ran full verification (`cargo test --locked` 148 passed, `make test-core`, `clock_test`, `nand_test`, `process_test`, `check-mods`, `check-fs`, `make host`, `git diff --check`): all passed.
- **Fresh re-review (`claude-sonnet-5-5`, `medium`, `5485ad7f`):** PASS on B1, N1/N2, N4, N5, and Criterion 3; zero blocking issues. Ready to push and open PR when requested.

## Friction

- Chunk 1: `cargo fmt` reformatted unrelated files (restored by worker); brief mentioned `bundle.c` while actual generated table file is `recomp_tables.c`.
- Chunk 3: Clippy hit incompatible compiler artifacts in shared target dir and existing repo-wide warnings; note on codecave placement (after all loaded sections vs. after highest code section for PPC +/-32 MiB branch reach) flagged for review.

## Later

- **Scope 3 (`feat/cafe-mod-ui`):** Per-title Mods panel in Cafe's Qt Quick UI (enable/disable, inspect changes, rebuild prompt for code mods).
- **Mod-manifest `[code_hooks]` & `patches.txt` auto-discovery:** Let `rpxrecomp` read a title's enabled mods directory directly to collect `--hook` and `--patch` inputs automatically during `make system` / Cafe rebuilds.
- **Renderer mod hooks (post PR #97):** Host-side Vulkan pass / shader-hash hooks and camera/jitter metadata plumbing for FSR/DLSS/RT mods.
- **Extended Cemu `patches.txt` syntax (from Scope 2 review N3):** Support `$var` chains and arithmetic expressions (e.g. `.float ($w/$h)/(16/9)`), top-level `$var` definitions before `[group]`, and additional PPC32 instructions (`cmpwi cr1, ...`, `bctrl`, `blrl`, `bdnz`).
