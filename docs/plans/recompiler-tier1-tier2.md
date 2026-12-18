# Recompiler and runtime CPU roadmap: Tier 1 (ABI v3) and Tier 2 (ABI v4 audit and design)

Branch `perf/recompiler-tier1-tier2`, based on `main` at `704b212`.

## Goal

Cut guest CPU time per frame with changes that keep bundle ABI v3 (Tier 1), and settle with
measurements and a reviewed design whether the larger ABI v4 changes are worth a bump (Tier 2).
Every result is paired against GCC `-O2`, the default proposed in PR #127.

## Constraints

- Keep `-frounding-math` and `-ffp-contract=off`. Never add `-ffast-math`, `-fno-signed-zeros`,
  `-ffinite-math-only` or `-ffp-contract=fast`.
- Never modify the shared bundles in the main checkout's `build/recomp`. Build private bundles
  in a state directory outside the repo.
- Take `flock /tmp/rpxrecomp-bench.lock` for every timing run, profile run, bundle build and
  test suite run. Other scopes use the same machine.
- No ABI v4 bump is committed in this scope. Tier 2 ends with a plan for the user to approve.
- Closed dead ends, not repeated here: one combined store check plus merged register-save chains
  (+0.165 ms/frame on Menu), `-fzero-call-used-regs=skip` alone (inconclusive), native coreinit
  leaf and sync overrides (0.03-0.06 ms/frame, scheduler invariants), fewer host wakes with one
  pthread per guest thread (deadlocks on cross-core idle loads).

## Measurement protocol

Same as [guest-codegen-flags](https://github.com/sunryze-git/rpxrecomp/pull/127): Menu frames
1200-1499 on private NAND and bundle copies, offscreen performance mode, no input. Guest CPU is
the sum of in-window `perf record -k monotonic -e cpu-clock -F 1999` periods in the bundle DSO
divided by 300 frames. Five rounds in alternating order (ABBA). A mode wins when the candidate
beats the baseline in at least four of five pairs and the median paired gain is at least
0.1 ms/frame. Ties and mixed directions are inconclusive and keep the current default.
Every window needs exit 0, 300 consecutive frames and no frame gap over 100 ms.
Raw logs live under `rpxrecomp-bench/recompiler-tier1-tier2` in the user's state directory.

## Done criteria

1. **1A compiler shootout.** For GCC `-O2` (baseline), Clang `-O2`, Clang `-O2` with ThinLTO
   and LLD, GCC `-O2 -flto=auto`, and instrumented PGO with LTO, the plan records build wall
   time, link time, peak RSS, `.so` and `.text` size and five paired Menu guest CPU rounds.
   Evidence: the results table below and the run directory.
2. **1A wiring.** Only for a mode that meets the win rule: `runtime/recomp.mk` gains opt-in
   (or default, if it wins cleanly and needs no per-title data) support, `make test-core` passes
   with that compiler (including `check-ppc-diff`, 16,764 checks, compiled by it), and the
   change is committed. A mode that loses or needs a per-title profile is recorded and not
   made default.
3. **1B paired singles.** Static and dynamic `ps_*` frequency is recorded for Menu, MK8 and
   Splatoon (share of guest samples in functions that contain paired-single arithmetic).
   Vector emission is implemented only if those functions hold at least 5% of guest samples in
   a title. If implemented: `make test-core` passes with zero mismatches and a paired gain is
   shown on that title. Otherwise the numbers and the reason are recorded here.
4. **1C gather checks.** An upper-bound probe measures what removing the gather check from every
   store whose base is r1 saves on Menu (the emitter already treats r1 as the stack pointer
   when it skips the per-core check, `src/ppc.rs` `ea_disp`). If the probe meets the win rule,
   a GPT-6.3 Astra review checks the soundness argument, the change lands with synthetic tests,
   and `make test-core` passes. Otherwise it is dropped with the numbers.
5. **2A flush audit.** A temporary probe (patch file outside the repo, not committed) compares
   pages the write tracker finds dirty with pages covered by `dcbf`/`dcbst`/`dcbi`/`dcbz`,
   host writers and bounded `SURFACE_SYNC` since the page was armed, on Menu, MK8 and Splatoon.
   The plan records, per title, dirty pages consumed, how many were covered, how many were
   missed and the missed addresses, with a verdict on a flush-driven dirty bitmap.
6. **2B/2C design.** The plan maps every blocker for per-core `memfd` views with a pinned base
   and for one host thread per core with assembly context switches, with `file:line` evidence,
   a rollout and done criteria. A GPT-6.3 Astra adversarial review is recorded and its blocking
   findings are resolved in the design. No ABI v4 code is committed.
7. **Final checks.** `git diff --check main...HEAD` is clean, `make test-core` passes at HEAD
   under the lock, and a fresh-context review from a different model family grades criteria
   1-6 with evidence.

## Chunks

- [ ] **1A. Compiler shootout** (measurement worker, Sonnet). Private Menu builds per mode from
  the generated sources of the guest-codegen-flags study. Wrapped Nixpkgs Clang 23.1.6 and LLD
  keep the Nix hardening flags and libc of the GCC baseline.
- [ ] **1A wiring** (planner) if a mode wins.
- [ ] **1B/1C measurements** (measurement worker, Sonnet). Dynamic paired-single share on the
  three titles; r1 store gather-check upper bound on Menu.
- [ ] **1B/1C implementation** (planner or worker) only for a passing gate.
- [ ] **2A probe and audit** (worker, Sonnet high). Emitter hook for cache-block ops, store page
  bitmap, comparison at tracker scans, private host and bundles for three titles.
- [ ] **2B/2C blocker map** (research worker, Sonnet high), then design (planner), then
  adversarial review (GPT-6.3 Astra high).
- [ ] **Final review** (GPT-6.3 Astra) and final checks.

## Progress

- Static counts from generated C (`main` emitter): paired-single arithmetic is 0.10% of Menu
  instructions (3,579 of 3,423,823), 0.33% of MK8 (14,199 of 4,267,873) and 0.35% of Splatoon
  (16,197 of 4,667,407). r1-relative stores are 41% of Menu stores (207,237 of 506,695), 37% of
  MK8 (264,372 of 707,916) and 42% of Splatoon (326,277 of 775,692).

## Friction

## Later
