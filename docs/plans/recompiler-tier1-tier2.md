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
   *Deviation, recorded after measuring:* the function-level gate passed (17-36%), but the
   instruction-level share was 1.6-3.9% and a synthetic kernel showed the only ABI v3-compatible
   form (per-op vectors over the separate lanes) 68% slower, so 1B was not implemented. See
   Progress.
4. **1C gather checks.** An upper-bound probe measures what removing the gather check from every
   store whose base is r1 saves on Menu (the emitter already treats r1 as the stack pointer
   when it skips the per-core check, `src/ppc.rs` `ea_disp`). If the probe meets the win rule,
   a GPT-6.3 Astra review checks the soundness argument, the change lands with synthetic tests,
   and `make test-core` passes. Otherwise it is dropped with the numbers.
   *Result:* the review found the r1 rule unsound (Progress, 1C result), so the change did not
   land although its tests and `make test-core` passed. Sound variants are under Later.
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

- [x] **1A. Compiler shootout** (measurement worker, Sonnet). Private Menu builds per mode from
  the generated sources of the guest-codegen-flags study. Wrapped Nixpkgs Clang 23.1.6 and LLD
  keep the Nix hardening flags and libc of the GCC baseline.
- [x] **1A wiring** (planner) if a mode wins: PGO as an opt-in (`recomp.mk` `PGO=`).
- [x] **1B measurements** (measurement worker, Sonnet). Dynamic paired-single share on the
  three titles, plus the planner's synthetic vector kernel. Deferred to Later.
- [x] **1C** r1 store gather-check upper bound on Menu (run inside the 1A batch), then the
  emitter change only for a passing gate. Not landed: the soundness review found
  counterexamples (the change stays on a local scratch branch).
- [x] **2A probe and audit** (worker, Sonnet high). Emitter hook for cache-block ops, store page
  bitmap, comparison at tracker scans, private host and bundles for three titles.
- [x] **2A v2** (worker, Sonnet high). The first probe tested a stricter rule than the proposed
  bitmap and could not tell which bytes changed (review findings 3, 4 and 9). The rerun
  evaluates sticky per-policy bitmaps against per-line byte diffs (state dir `2a-v2/`).
- [x] **Tier 2 counters** (worker, Sonnet). Gather writers by module and handovers per frame,
  host-only.
- [x] **2B/2C blocker map** (research worker, Sonnet high).
- [x] **ABI v4 proposal** (planner), then adversarial review (GPT-6.3 Astra high). Blocking
  findings resolved in the design below.
- [x] **Final review** (GPT-6.3 Astra) and final checks. Changes requested; all findings
  resolved (Final review below).

## Progress

- Static counts from generated C (`main` emitter): paired-single arithmetic is 0.10% of Menu
  instructions (3,579 of 3,423,823), 0.33% of MK8 (14,199 of 4,267,873) and 0.35% of Splatoon
  (16,197 of 4,667,407). r1-relative stores are 41% of Menu stores (207,237 of 506,695), 37% of
  MK8 (264,372 of 707,916) and 42% of Splatoon (326,277 of 775,692).
- 1C probe input: Menu sources with every r1-based store (D-form, `stwu` and `stmw` blocks)
  rewritten to helpers without the gather check. 311,247 static stores changed (207,237 direct,
  104,010 in update and store-multiple blocks). Script `1c/make_probe.py` in the state dir.
  Menu sources regenerated with the 1C emitter change (`_stack` store helpers for r1 bases)
  match the probe sources function for function (84,916 functions) once the probe's `_ng`
  suffix is renamed, and the helper bodies are the same, so the probe's timing applies to the
  change.
- **1C result: not landed, unsound.** The emitter change (kept on a local scratch branch, not in
  this PR: `_stack` store helpers for r1 D-form stores, emitter tests, helper tests) passed
  `make test-core` and the homebrew test, but the GPT-6.3 Astra soundness review found the rule
  unsound with two synthetic counterexamples, each reproduced at `-O0` through
  `-Os` with `PPC_GATHER_PIPE`:
  - r1 used as a temporary: `mr r12,r1; lis r1,0xfc2a; stw r3,0(r1); mr r1,r12`. The parent
    commit sends the store to the pipe; the change writes RAM or faults.
  - A title section next to the window: an RPX with writable `.bss` at `0xFC290000` loads, and
    with `r1 = 0xFC297FF0`, `stmw r26,32764(r1)` reaches the pipe with its last word. The
    hazardous r1 range is `0xFC298001`-`0xFC307FFF` for single stores and starts at `0xFC297F85`
    for `stmw`. The runtime takes stacks from guest input in many places (HLE `OSCreateThread`
    and fiber switches, guest context loads, scheduler switches, callback stacks, guest jump
    records, mod contexts).

  No shipping title is known to do either, and every runtime-allocated stack is far from the
  window, but the brief asked for sound pruning. The same weakness already affects the
  per-core shortcut: with `r1 = 0x10` on core 1, `stw r3,-44(r1)` wraps to `0xFFFFFFE4` and
  writes the raw address instead of the core's copy, in the parent commit too (pre-existing,
  under Later). The review verified the rest: 147,456 D-form translations differ only by the
  intended suffix, and the helpers match the checked stores byte for byte at five levels on
  x86-64 and AArch64. Timing (1A batch below, variant S): 4 of 5 paired wins, median paired gain
  0.248 ms/frame (5.9%), so the upper bound met the win rule.
- **1A result: PGO wins and is wired as an opt-in; no default changes.** Menu sources of the
  guest-codegen-flags study, `make -B -j12` without caches, five ABBA rounds of all six variants
  (`1a/` in the state dir; all 30 windows valid, exit 0, 300 frames, no gap over 100 ms):

  | Variant | Total / link s | Peak RSS, tree / cgroup GiB | `.so` / `.text` MB | Median guest ms/frame | Median paired vs G | Wins | Process ms/frame |
  | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
  | G: GCC 16.2 `-O2` | 290 / 0.8 | 4.2 / 3.7 | 160.5 / 130.0 | 4.245 | | | 11.02 |
  | L: Clang 23.1.6 `-O2` | 110 / 0.4 | 2.7 / 2.1 | 150.8 / 122.0 | 4.334 | +0.103 | 0/5 | 11.13 |
  | LT: Clang ThinLTO, LLD | 142 / 92 | 2.5 / 1.8 | 151.8 / 122.9 | 4.289 | +0.120 | 1/5 | 11.05 |
  | GL: GCC `-flto=auto` | 370 / 323 | 18.1 / 3.5 | 165.8 / 135.3 | 4.170 | -0.070 | 4/5 | 11.01 |
  | P: GCC LTO and PGO | 236 / 182 | 13.4 / 3.0 | 113.9 / 85.0 | 3.965 | -0.290 (-7.0%) | 5/5 | 10.92 |
  | S: 1C probe, GCC `-O2` | 261 / 0.8 | 4.2 / 3.8 | 142.3 / 111.8 | 4.007 | -0.248 | 4/5 | 10.88 |

  Tree RSS sums every process of the build, so the forked GCC LTO workers count shared pages many
  times; the cgroup peak (`memory.peak`, page cache included) is the real footprint. S is not a
  compiler mode; it is the 1C probe built like G.

  - Clang loses at `-O2` and with ThinLTO. GCC LTO alone wins 4 of 5 but misses the 0.1 ms bar.
    P is the only compiler mode that meets the win rule. Clang passed `ppc_helpers_test`,
    `ppc_diff_test` (16,764 checks) and `check-recomp-flags` with the same hardening flags as
    GCC.
  - P is an upper bound: its profile came from one run from startup to frame 1,500, which
    includes the measured frames 1,200-1,499, and it was built without
    `-fprofile-partial-training`, so code the profile missed is optimized for size (most of the
    `.text` shrink). P's first two rounds ran after the other variants' because the brief chose
    its compiler from them. The instrumented build took 356 s with a 5.2 GiB cgroup peak.
  - It needs a per-title profile, so it is opt-in: `runtime/recomp.mk` takes `PGO=generate` and
    `PGO=use` (GCC on a Linux target, with LTO, the flags P was measured with; other values,
    compilers and targets stop the build, and `PGO=use` stops when no `.gcda` file is present),
    and `docs/usage.md` gives the steps. `check-ppc-diff-pgo` (in `test-core`) builds the
    differential cases instrumented, runs them, then rebuilds them from that profile without
    `-w` and with `-Werror=missing-profile` and runs them again; it checks that each phase's
    link flags carry `-fprofile-generate` or `-fprofile-use`. Both phases pass at `-O1` and
    `-O2`; with the use flags emptied or pointed at a missing profile directory, it fails. LTO
    objects differ between identical builds, so comparing objects cannot show that a profile was
    read. The ordinary flag queries of `tests/Makefile` clear `PGO`, so a `PGO` on the command
    line no longer breaks `check-ppc-diff`.
  - End to end on the Menu through the wired `recomp.mk` (`1a/wiring/e2e.sh` in the state dir):
    the instrumented build, a training run (exit 0, 243 `.gcda` files), the rebuild (`.text`
    85,054,405 bytes against P's 85,042,789) and a run of the result to frame 1,500 (exit 0).
- **1B result: deferred, not implemented.** Two profiled runs per title (`1b/` in the state dir,
  windows Menu and Splatoon 1200-1499, MK8 2200-2499; MK8 and Splatoon used the older ABI 2
  bundles and host because the shared bundles are ABI 2). Functions that contain paired-single
  arithmetic hold 17% of Menu guest samples, 23-24% of MK8 and 35-36% of Splatoon, so the
  function-level gate passes. The instructions themselves are a small slice (line-weighted
  estimate): paired-single arithmetic 1.6% (Menu), 1.8-1.9% (MK8) and 3.8-3.9% (Splatoon) of guest
  time; moves and merges 0.5-0.7%; `psq_l_`/`psq_st_` 2.8-5.3%. Splatoon's C lacked 17-19% of its
  hot samples (one hot function missing from the fresh sources), so its shares are uncertain.
  A synthetic kernel (`1b/vecbench.c`: psq load, `ps_muls0` and three `ps_madds`, psq store, same
  flags as bundles, identical output digests) ran at 1.67 ns per pair in today's form, 2.81 ns
  with per-op 2-lane vectors that pack and unpack the separate `f`/`ps` lanes around each op, and
  1.29 ns with pairs kept packed across ops. Per-op vector emission is a 68% regression; only a
  packed register representation in the emitter wins, by about 23% on pure paired-single code.
  Its ceiling is about 2% of Splatoon guest time (23% of at most 9-10%), under the 0.1 ms/frame
  bar for most titles and a large emitter change, so it moves to Later.
- Tier 2 synthetic prototypes (`2b-proto/` in the state dir, kernel 7.4, 7800X3D under other load):
  - `views.c`: with `UFFD_FEATURE_WP_ASYNC` on a `memfd` mapped twice, a write through view B
    does not show in a `PAGEMAP_SCAN` of view A, and writes through an unregistered third view
    show in no scan. Write protection is per mapping, so per-core views would need every view
    registered and scanned (three or four times today's scan work) unless write tracking moves
    off userfaultfd.
  - `costs.c`: a store to a `PROT_NONE` page emulated by a SIGSEGV handler costs 2.5-2.6 us; a
    callee-saved register and stack swap costs 6.7-7.6 ns; a futex handover between two pthreads
    costs 3.6-6.2 us. Trapping every gather-pipe store is not viable; trapping rare stragglers is.

## 2A flush audit result

**Verdict (2A v2): a dirty bitmap driven by guest cache flushes is not exact in any title or
variant. Guest stores change GPU-consumed bytes with no flush before the consumer reads them,
mostly in static geometry and render targets, where the titles rely on whole-cache
`SURFACE_SYNC`s instead.** The write tracker stays.

The corrected probe (`2a-v2/flush-probe-v2.patch` in the state dir, SHA-256 `e57c7d25...`,
recorded in every log; not committed) keeps sticky per-page flags per policy until the page's
next report: V0 `dcbf`/`dcbst`, V1 adds `dcbi`, V2 adds `dcbz`. It records stores after they
complete and `stwcx.` only on success, and hooks the HLE `DCFlushRange` family (called 0 times:
these titles flush with guest `dcbf` loops). Each watched page has a shadow copy, so every
tracker, hash-validation or first-scan report is diffed per 32-byte line and each changed line is
classified: covered (a flush of its page since the last report), host (a host writer marked
it), MISSED (a guest store, neither of those) or no recorded writer. Host marks sit at the real
destination of every writer found, with no size limit, plus a link-time wrap of
`memcpy`/`memmove`/`memset`. A synthetic test (23 cases, including the review's counterexample
and a failed `stwcx.`) passes, and `check-ppc-diff` passes 16,764 checks with the patch. Two runs
per title (Menu 1,500 frames, MK8 2,500, Splatoon 1,500), all exit 0; tables are run r1, r2 in
parentheses where it differs by more than a few percent.

| Run r1, main process | Covered (V0) | Host | MISSED V0 | MISSED V1 | MISSED V2 | MISSED pages / 64 KiB blocks (V0, V2) | No recorded writer (ever guest-written) |
| --- | ---: | ---: | ---: | ---: | ---: | --- | ---: |
| Menu | 178,040 | 3,507,305 | 156,514 | 156,514 | 147,825 | 106 / 78, 86 / 74 | 206 (16) |
| MK8 | 660,242 | 8,429,050 | 362,738 | 361,759 | 322,741 | 781 / 192, 479 / 143 | 58 (22) |
| Splatoon | 4,321 | 4,695,636 (1,505,776) | 154,761 | 141,449 | 139,333 | 170 / 56, 65 / 48 | 28 (1) |

- Consumed pages: of the page reports with changed bytes (V0, r1), classified by their worst
  line, Menu had 134,760 (all lines flush-covered 9,971, host 54,147, no recorded writer 160,
  MISSED 70,482), MK8 219,937 (32,130 / 93,782 / 40 / 93,985) and Splatoon 123,483 (1,345 /
  49,201 / 22 / 72,915).
- 92.3-99.5% of MISSED lines lie inside the consumer's range (lowest Splatoon r1). Static
  geometry and display-list sync hold most of them (Menu 153,391 of 156,514), then render
  targets (MK8 about 117,000, Splatoon about 14,500, Menu 2,687); textures are small (MK8 about
  6,600).
- What else covers them (V0): an unbounded `SURFACE_SYNC` only for Menu 143,342, MK8 352,103
  and Splatoon 96,557 lines; a bounded sync for 150, 2,908 and 13,312; nothing for 13,022,
  7,727 and 44,892. A flush-driven design would have to treat every global sync as "everything
  dirty", which is today's full revalidation.
- Top functions of the last store on MISSED pages: Menu `fn_02489138` (about 114,000 lines),
  MK8 `fn_025C6888` and `fn_025C56AC` (about 55,000 each), Splatoon `fn_029FF590` (about
  27,000). Per-page attribution, so approximate. Pages and blocks are listed in
  `logs/final-*/missed-pages.tsv`.
- Same-value reports (reported, no byte changed) are large: MK8 80,110 target and 71,559
  static geometry tracker reports, Splatoon 138,315 static geometry. Render-target ownership
  depends on them (`gx2_vk_resources.cpp` 3046-3055), so any replacement must deliver them.
- With every host writer marked, guest stores and host marks explain all but 28-206 changed
  lines per run (a store and report race is the likely cause of those also guest-written). The
  host writers that must mark: gather-pipe destination writes, DMA copy and fill, locked-cache
  DMA, HLE `memcpy`/`memmove`/`memset`/`OSBlockMove`/`OSBlockSet`, IPC copybacks, FSA and FS
  reads, H.264 output, render-target copy-back, stream-out, depth fills, `note_guest_write`
  results, publish and unprotect. This is evidence for P3's store-driven map, not against it.
- V0 MISSED lines differ between the two runs by 4.4% (Menu), 2.9% (MK8) and 3.1% (Splatoon)
  of r1. Splatoon's host-covered gather lines differ 3x
  between runs, unexplained; it does not touch MISSED. Not measured: windows follow the current
  renderer's validation points, consumed ranges are `written()` spans rather than sampled
  texels, writers outside the copy wrap (libav internals, kernel `read`, sockets) are caught
  only by the no-recorded-writer residue, and only the main process was exercised.

### First probe (superseded)

The first probe (`2a/flush-probe.patch` in the state dir, 851 lines, not committed) kept a
state byte per 4 KiB guest page per process: a guest store set W and cleared coverage; a later
`dcbf`/`dcbst` set F, `dcbi` set I, a bounded `SURFACE_SYNC` set S; host writers set H. It also
kept a 128-bit mask of stored but unflushed 32-byte lines per page, and classified pages at
`record_write` and where a texture, render target or static geometry hash changed.
`check-ppc-diff` still passed 16,764 checks with it applied.

What the review found wrong with it (findings 3, 4 and 9):

- Every store reset the page's coverage. Under the proposed sticky bitmap, "store and flush
  line A, store line B, consume A" is covered; the probe counted it as a miss.
- `stwcx.` was recorded before knowing whether it succeeded, and guest hooks ran before the
  store, so the CP could consume the state between the two. `dcbi` and `dcbz` were recorded but
  never granted coverage, so the variants that include them were not tested.
- The render-target consumer counts full-page writes even when the bytes are restored
  (`runtime/gx2_vk_resources.cpp` 3046-3055), geometry hashes a whole span and blamed every
  marked page in it, and texture hashes do not say which bytes differed. "Confirmed" did not
  mean "consumed bytes changed".
- Host marks excluded publications over 1 MiB, and the final patch marked CP `map()` reads as
  host writes. Earlier drafts of this section mixed numbers from runs r3 and r4.

Run r3 only (Menu 1,500 frames, MK8 2,500, Splatoon 1,500, exit 0), for the record:

| | `dcbf` | `dcbst` | `dcbi` | `dcbz` | Bounded syncs |
| --- | ---: | ---: | ---: | ---: | ---: |
| Menu | 35.4M | 7.8M | 20.1M | 11.4M | 206k |
| MK8 | 64.7M | 6.8M | 18.3M | 60.5M | 241k |
| Splatoon | 59.8M | 21.8M | 18.0M | 30.6M | 134k |

Hash-changed events by the probe's rule. "No recorded writer" means no recorded store or host
mark in the sampled state; it does not prove that no guest store happened.

| | Flush | Host mark | Sync only | Page-rule misses (target / texture / geometry) | Line-rule misses | No recorded writer |
| --- | ---: | ---: | ---: | --- | ---: | ---: |
| Menu | 184 | 8,849 | 0 | 229 (200 / 23 / 6) | 229 | 1,306 |
| MK8 | 175 | 5,284 | 3 | 799 (545 / 141 / 113) | 751 | 22,358 |
| Splatoon | 4 | 611 | 0 | 471 (471 / 0 / 0) | 475 | 4,846 |

- Every Splatoon miss and most Menu and MK8 misses are at the render-target consumer, which can
  report same-value writes, so none of them is shown to be a byte change. Splatoon's are a
  `dcbz` clear loop followed by `dcbi` on the same pages.
- The texture misses (Menu 23, MK8 141) did change hashed bytes, but the probe cannot say that
  the unflushed lines are the changed ones, or that a sticky bitmap would have been clean.
- Events with no recorded writer are all at render-target and texture consumers. 2A v2 traced
  them to unmarked host writers (H.264 output in MK8, depth fills in Splatoon).
- Excluding first scans, the static-geometry and display-list consumers make 94.8% (Menu),
  55.3% (MK8) and 95.3% (Splatoon) of tracker reports, mostly the same pages every frame with
  no changed bytes. That repeated scan work is a separate CP cost lead.

## Tier 2 counters (host-only probe)

A host-only counter patch (`counters/counters-probe.patch` in the state dir, not committed) ran
once per title with unmodified ABI 3 bundles (shared Menu, private `-O2` MK8 and Splatoon).
Callers of `ppc_gather_store` were resolved by return address to bundle symbols and then to
guest modules through the section tables (sibling tail calls could hide a caller). Per-frame
averages over 300-frame windows:

| Per frame | Menu | MK8 race | Splatoon |
| --- | ---: | ---: | ---: |
| `ppc_gather_store` calls | 96,733 | 73,245 | 93,580 |
| `ppc_read_pipe_status` calls | 26,723 | 20,912 | 24,089 |
| Share of both from `gx2.rpl` | 100% | 100% | 100% |
| Handovers (`hand_over`, each one `give` and one wake-up) | 106.5 | 144.1 | 134.1 |
| Vehicles resumed on another core | 0 | 0 | 0 |
| `give` to another core's vehicle | 0 | 0 | 0 |
| `host_IdlePoll` waits (timed out / notified) | 4.0 / 47.0 | 1.9 / 63.8 | 6.0 / 70.5 |

- Only GX2 writes the pipe in these titles, about 100,000 times per frame. A fault per gather
  store would cost about 200 ms/frame, and unchecked stores with a fault fallback are unsound
  (review finding 1, below), so every store that could reach the pipe keeps its check.
- No vehicle migrated and no handover crossed cores in these windows, but the windows exclude
  startup, exit and contexts loaded on another core, which the scheduler supports
  (`runtime/contexts.cpp` 287-293, 380-404). A fiber design must keep migration.

## Tier 2 blocker map (draft, corrected after the review)

Read-only research at `704b212`. Line numbers are approximate pointers into that revision; rows
without a `file:line` need one before implementation.
Rows changed by the review say so.

### Facts that reshape the original 2B/2C ideas

- Guest memory is one 4 GiB anonymous private reservation per process at the bundle's
  compile-time `MEM_BASE` (`(slot + 1) << 32`, `src/emit.rs` `Slot::mem_base`), committed with
  `mprotect` (`runtime/platform_posix.cpp`, `runtime/core.cpp`). Generated code reaches it through
  one macro, `MEM` in `runtime/ppc.h`. The host reaches it through the thread-local `ppc_mem`.
- In the `-O2` Menu library, 816,640 of 28.0 million instructions (2.9%, about 8 MB of `.text`)
  are `movabs $0x200000000`: GCC rematerializes the base at almost every access (about 903,000
  `movbe`). A checked register-addressed store adds about five more instructions (`ppc_ea`
  range check and the gather range check).
- Write protection is per mapping (prototype `views.c` above, rerun by the review). Per-core
  views multiply registration and `PAGEMAP_SCAN` work, which is already the largest CP thread
  cost; the three-to-fourfold estimate is not measured.
- With `--coreinit all`, each guest context already runs on its own host thread (a "vehicle",
  `runtime/contexts.cpp`), one vehicle per core runs at a time, and saves and resumes already use
  `_setjmp`/`_longjmp` on the vehicle's stack. A handover is `give` (notify under `g_lock`) plus
  `park` (condvar wait). The event-driven-waits plan counted 106-144 handovers per frame; at the
  measured 0.95-1.25 ms/frame that is 7-12 us each, attributed (not measured) mostly to wake
  latency, which is why a futex alone saved only 0.035-0.06 ms/frame.
- Idle and wait loops poll guest memory that other cores write without a host notify
  (`runtime/kernel.cpp` near the 0x0201E100 poll, `host_IdlePoll`'s 5 ms timeout, `sc_wait`'s
  10 ms wait). Hypothesis, not shown: fibers that keep those timed polls do not change deadlock
  exposure. `host_IdlePoll` loops after its timeout and rechecks particular predicates, so the
  tests in the done criteria must show it.

### 2B blockers (per-core memfd views, pinned base, trapped gather pipe)

| # | Blocker | Change needed | Risk | Scope |
| --- | --- | --- | --- | --- |
| B1 | Writes through another view are invisible to the tracker | Register and scan every view, or replace userfaultfd tracking | high | host |
| B2 | Anonymous private reservation per process | `memfd` per process and slot, several shared views, teardown | med | host |
| B3 | Base is a build constant that the bundle declares (`recomp_abi.h` `mem_base`) | Host-chosen base from the context, a register or `%gs` | high | ABI |
| B4 | Host `ppc_mem` and crash fault mapping assume one range | Designate a host view; map faults from every view | low | host |
| B5 | The per-core page shares page `0xFFFFF000` with host-only copies, used through `core_word` (about 20 sites, `contexts.cpp`) | Private page per view; host reaches core words through its own pointers | med | host |
| B6 | Migrated vehicles (`ctx.core` rewritten on resume) and `_longjmp` restore a stale pinned register | Reload the base after every resume point, or use the context or `%gs` | high | ABI |
| B7 | Gather stores are frequent; a fault costs 2.5 us; the compiler merges and removes plain stores to one address (review finding 1) | Keep every check that analysis cannot exclude; no fault fallback | high | ABI and host |
| B8 | Windows uses `MEM_WRITE_WATCH` and `%gs` is the TEB (corrected) | A v4-versioned Windows bundle variant with flat constant addressing | high | host and bundle variant |
| B9 | Mods get `RecompModHost::mem_base` from `bundle.mem_base` (`runtime/mods.cpp` 445), and the host uses `bundle->mem_base` as slot identity when it reclaims a slot (`runtime/core.cpp` 933-953) (corrected) | Pass the process base in `mem_base`; give slots an explicit id; keep renderer release before unmapping | med | host and mod ABI |
| B10 | Shared memory loses transparent huge pages (`shmem_enabled` is `advise` here, anonymous is `always`) | Measure dTLB misses; `madvise(MADV_HUGEPAGE)` | med | host |

### 2C blockers (one host thread per core, fiber switches)

| # | Blocker | Change needed | Risk | Scope |
| --- | --- | --- | --- | --- |
| F1 | Guest setjmp records are `static __thread` in `ppc.h` and keyed by host frame address; `PPCContext` is copied whole (`contexts.cpp` 1199) and by interrupt delivery (corrected) | Keep records with the live host stack; a bundle-exported hook swaps them per fiber, with reset on reuse and overflow cleanup; `PPCContext` unchanged | high | ABI |
| F2 | Per-vehicle thread-locals: `tls_vehicle`, `tls_thread`, `tls_waiter`, `tls_host_function`, `tls_vehicle_stop`, `tls_holds_g_lock`, `tls_stop`, `tls_unblocked_depth`, `tls_pausable`, `tls_wait_times`, `tls_stub`, `gx2.cpp` `tls_recording`, `hle_sock.cpp` `t_last_error`, process identity, FP rounding state (expanded) | Classify each as per fiber or per carrier; per-fiber state behind one pointer swapped at each switch | med | host |
| F3 | A fiber resumed on another carrier sees TLS addresses the compiler cached, in any suspended generated or host frame and after LTO inlining | No-inline accessors in switching code, plus a check (or a rule on which frames may switch) that no suspended frame holds a TLS address; pinning vehicles to a core is not allowed (corrected: migration is supported today) | high | host |
| F4 | `g_lock` is a thread-owned mutex held across a handover | Separate designs for same-carrier switches (hand ownership to the resuming fiber) and cross-carrier notifications (drop first) | med | host |
| F5 | `give` across cores (`start_core`) and carrier lifetime | Per-core carrier with an inbox and futex wake; end carriers at process exit | med | host |
| F6 | Blocking host calls (`sc_wait` 10 ms, `host_IdlePoll` 5 ms, synchronous FSA I/O under `g_lock`) | Same stall as today; optional I/O offload later | low | host |
| F7 | HLE-coreinit mode (`threads.cpp`) is one pthread per guest thread throughout | Leave it on pthreads | high | host |
| F8 | Crash reports and stack-overflow detection identify host stacks | Fiber identity in crash reports; guard pages per fiber stack | low | host |
| F9 | Exit frees the vehicle and `_longjmp`s to its pthread's stop frame (`contexts.cpp` 1012-1031); a fiber cannot free the stack it runs on (added) | The dying fiber switches to the carrier's scheduler stack, which frees it; pause, stop and waiter checks of `threads.cpp` 864-883 are kept | high | host |
| F10 | The synthetic swap saved six registers and `%rsp` only; CET shadow stacks, glibc `__longjmp_chk` in fortified builds, alternate signal stacks and unwinding are untested (added) | Switch shadow stacks or refuse fibers when user shadow stacks are on; save FP control per fiber; test each case | high | host |

## Adversarial review (GPT-6.3 Astra, high, of "Draft the ABI v4 proposal")

Recommendation: approve the investigation, defer the ABI v4 rollout. Seven blocking findings,
three should-fix; the review verified the memory reservation, r1 handling, gather details,
counter data, 256 MiB vehicle stacks and `views.c`, and ran no title benchmarks or test
suites. How each finding is resolved in this revision:

| # | Finding | Resolution |
| --- | --- | --- |
| 1 | GCC merges or removes unchecked stores to one gather address (two `st32` became one, with a constant or a `%gs` base), so a fault fallback loses commands | Module split and fault fallback dropped; B7 rewritten; checks are removed only where analysis proves exclusion (the 1C r1 rule did not, see Later) |
| 2 | `%gs` pointers cannot be passed to `memcpy`, `memset` or atomics, casts drop the segment, and multi-byte accesses do not wrap | v4 item 1 compares a context base first; `%gs` only with a new access layer and the full differential suite through it |
| 3 | The probe's confirmed changes include same-value render-target writes | 2A verdict withdrawn; 2A v2 diffs bytes per 32-byte line and counts same-value reports apart |
| 4 | The probe reset coverage on every store, marked `stwcx.` before success and never used `dcbi`/`dcbz` | 2A v2 evaluates sticky per-policy bitmaps, successful conditional stores only, hooks after the store |
| 5 | P3 omits the software tracker's protocol and several host writers | P3 rewritten as a complete protocol prototype with the writer list |
| 6 | Pinning vehicles to a core changes scheduling semantics; the deadlock claim is unproven | Migration required (F3, 2C); deadlock neutrality is a hypothesis with tests |
| 7 | Fiber ownership, teardown, more TLS, CET and fortified `longjmp` | F1, F2, F9 and F10; 2C rewritten |
| 8 | B9 wrong; slot identity uses `mem_base`; Windows wording; fixed registers on AArch64 | B8 and B9 corrected; AArch64 uses a context base |
| 9 | Numbers from r3 and r4 mixed; "95%" wrong for MK8 | 2A section uses r3 only; shares corrected; category renamed |
| 10 | Probes and done criteria leave major paths untested | P1-P5 and the done criteria expanded |

## ABI v4 proposal (for approval; nothing here is implemented)

### What the measurements rule out

- **Three per-core `memfd` views.** Write protection is per mapping, so the tracker would
  register and scan every view (B1), on top of B2, B5, B6 and B10, while its main payoff, a
  native per-core page, removes one predictable compare on register-addressed accesses.
  Reconsider only if a complete software tracker removes B1.
- **Trapping gather stores, in all or some code.** About 100,000 gather stores per frame at
  2.5 us per fault, and the compiler does not keep plain stores to one address separate
  (finding 1).
- **A flush-driven dirty bitmap.** Not exact in any title under any variant (2A v2): guest
  stores reach GPU-consumed bytes with no flush, covered only by whole-cache syncs.

### What one ABI v4 bump would contain

Batch every bundle-visible change into one bump, so titles are rebuilt once.

1. **Host-chosen base, context base first.** P1 compares three forms on the same Menu build:
   today's constant, a base the host supplies, and `%gs` on Linux x86-64. Today's helpers
   (`MEM`, `ld32`, `st32` in `ppc.h`) take no context argument and `PPCContext` has an asserted
   size, so the host-supplied base is either a context field every helper reaches through a new
   argument (helper signatures and the context layout change) or a bundle global the host sets
   when the base changes (signatures stay, but every core must share that base; one load per
   access unless the compiler hoists it). P1 times both. Neither needs a new access layer and
   both work on every platform; the faster one is the default unless `%gs` wins P1 by the win
   rule. `%gs` needs its own
   access layer: the 32-bit effective address computed before conversion, unaligned load and
   store primitives that do not use `memcpy` or `memset` on segment pointers, atomics through a
   flat pointer, the wrap at the 4 GiB edge defined to match v3, and ownership of the GS base
   on every thread entry, process switch and callback (`ARCH_SET_GS`, or `WRGSBASE` when
   `HWCAP2_FSGSBASE` says the kernel enabled it, skipping redundant changes). AArch64 uses the
   context form; a fixed register needs proven entry and callback trampolines first. Windows
   gets a v4-versioned bundle variant with flat constant addressing (B8). Mods keep
   `RecompModHost::mem_base`, set to the process base, and slots get an explicit id (B9).
2. **Jump-state hook.** The bundle exports functions that switch its `static __thread` guest
   jump records (`ppc.h`) to per-fiber storage kept with that fiber's host stack, with reset on
   reuse and cleanup of overflow storage, so several fibers can share one carrier (F1).
   `PPCContext` does not change.
3. **Optional, decided by P3: store-driven dirty map.** Only if P3 shows a complete and exact
   protocol at a total cost below today's tracker.

Gather checks stay as in v3. Static pruning where the address provably excludes the pipe needs
no ABI change; the r1 rule alone is not such a proof (1C result), see Later for a sound one.

### Host-only work after the bump (no further ABI change)

- **2C fibers.** One carrier thread per core; each vehicle becomes a fiber with its own guarded
  stack (today 256 MiB pthread stacks); `give`/`park` become a user-space switch on the same
  carrier. Fibers belong to the process, not to a carrier: a context saved on one core and
  loaded on another resumes on the other carrier, through no-inline TLS accessors (F3).
  Per-vehicle state moves into a fiber struct (F2); `g_lock` handling differs for same-carrier
  switches and cross-carrier notifications (F4); cross-core `give` goes through a per-carrier
  inbox with a futex wake (F5); exit runs on the carrier's scheduler stack (F9); CET, fortified
  `longjmp` and FP control are handled or refused at startup (F10). The HLE-coreinit mode stays
  on pthreads (F7). Expected gain: most of the 106-144 handovers per frame at 7-12 us each
  become user-space switches. The 7 ns register swap is a microbenchmark of a smaller operation
  than a real switch.
- **Software write tracking.** Only if P3 passes: the CP reads the store-driven map at its
  sync points instead of `PAGEMAP_SCAN`, every host writer marks it explicitly (2A v2 lists
  them), and the
  userfaultfd tracker stays as a fallback that must agree in a debug mode, and stays for writers
  the host does not control.

### Probes before any ABI v4 code (each a patch outside the repo, Menu first, then MK8 and Splatoon)

- **P1 base:** the same Menu build with a constant base, a context field, a bundle global and
  `%gs`; five paired rounds each against the constant; `.text` size, dynamic instruction count
  and the number of actual GS base changes per frame. The `%gs` variant must pass the full
  differential suite through its access layer before it is timed.
- **P2 per-core page:** count accesses per frame to the whole top 4 KiB page, split into
  register-addressed accesses at `0xFFFFFF00` and above, absolute accesses and the host's core
  copies at `0xFFFFFC00`-`0xFFFFFEFF`. Near zero would allow a fault-based per-core page later;
  otherwise the compare stays.
- **P3 software tracker:** a complete producer and consumer protocol, not a byte store alone:
  page-crossing writes, atomic publication and consumption, concurrent writers, independent
  watchers, rearming before validating untouched bytes (`gx2_vk_resources.cpp` 1854-1862),
  renderer retirement and map scanning, with marks at every host writer (DMA copy and fill,
  locked-cache DMA, gather destination writes in `kernel.cpp` 1163-1178, HLE
  `memcpy`/`memmove`/`memset` in `coreinit.cpp` 80-84, IOSU IPC copybacks in `iosu_ipc.cpp`
  597-600, FSA reads, renderer writebacks, mod callbacks), `dcbz` and successful conditional
  stores. Pass: observer-visible results equal the userfaultfd tracker's under forced race
  interleavings and on the three titles; total cost (guest marks, CP consumption and
  whole-process CPU) below today's.
- **P4 fiber handover:** a host branch that replaces `give`/`park` with fiber switches, using
  probe bundles with the jump-state hook; measure handover CPU per frame, wake-to-run latency,
  frame pacing and scheduler progress separately, with migrations forced in a test mode.
- **P5 gather streams:** a command-stream differential (byte-identical pipe contents and
  pipe pointer behaviour against v3) with repeated addresses, mixed widths, overflow, display
  lists, gather writes outside GX2, patched code and homebrew. Required before any change to
  gather checks beyond proven exclusions; existing crash handling (`platform_posix.cpp`
  179-200) stays intact, and logging stays outside signal handlers.

### Done criteria for the ABI v4 scope (proposed)

1. `RECOMP_ABI_VERSION` is bumped once; a v3 bundle on a v4 host and the reverse are refused
   with a clear message, also when `RTLD_NOW` symbol resolution would fail before the version
   check; Windows builds and runs its v4 flat-addressing variant.
2. `make test-core` passes (16,764 PPC checks) on x86-64 at every level and on AArch64, with
   the differential suite run through each base form that ships; new synthetic tests cover
   address wrap and unaligned and atomic accesses through the shipped base, jump records of two
   fibers on one carrier, and the per-core page.
3. Runtime tests beyond `test-core` (which does not cover the runtime, `Makefile` 39-41, and
   whose differential test overrides the memory base): host and mods (`mem_base`), IOSU,
   several processes, slot reuse, frame-ahead readback retirement, Windows and AArch64.
4. Menu, MK8 and Splatoon reach their benchmark frames with draw counts and gather command
   streams matching v3; the user checks frames visually (**manual (user)**).
5. Paired guest CPU (five rounds, Tier 1 protocol) improves on all three titles, and the CP
   thread and whole-process CPU do not regress; each probe's predicted gain is reported next
   to the measured one.
6. 2C lands only if handover CPU per frame drops by at least half, five runs per title show no
   deadlock or progress regression, and forced migration, affinity change, interrupt, startup,
   exit, CET and fortified-build tests pass (or the mode is refused at startup where they
   cannot).

## Final review (GPT-6.3 Astra, before the fixes below)

Verdict: request changes, for the PGO test and for measurement and documentation errors; the
optimization choices and the decision to defer ABI v4 were supported. The review recalculated
the paired results from all 30 window records (each exit 0, 300 consecutive frames, no
duplicates) and matched the table except for the rounding and range errors fixed below. It did
not rerun title timings, full bundle builds, the full core suite or AArch64 tests, and found no
retained timing output for `vecbench` and `2b-proto`.

| Criterion | Grade | After the fixes |
| --- | --- | --- |
| 1. Compiler shootout | Partly met: peak RSS and `.so` size missing | Both columns added, tree and cgroup RSS apart |
| 2. Wiring | Met, with the blocking test findings 1-2 | Fixed (below) |
| 3. Paired singles | Met with justified deviation | Unchanged |
| 4. Gather checks | Partly met, rejection justified; all 84,916 generated functions matched | Unchanged |
| 5. Flush audit | Partly met: page-level counts missing, in-range share wrong | Counts added, percentages corrected |
| 6. ABI design | Partly met: `file:line` gaps, context and TLS choices | Choices stated, gaps flagged (finding 7) |
| 7. Final checks | Left to the planner | Below |

| # | Finding | Resolution |
| --- | --- | --- |
| 1 | Blocking. `check-ppc-diff-pgo` passed with the use flags emptied or pointed at a missing profile, because `-w` hides `-Werror=missing-profile`; `PGO=use` built a bundle with no profile | The use phase drops `-w` and adds `-Werror=missing-profile`; each phase's link flags must carry its `-fprofile-*` flag; `PGO=use` stops when no `.gcda` file is present. Both false positives now fail |
| 2 | Blocking. `PGO=generate check-ppc-diff` failed on undefined `__gcov_*` symbols and left objects that broke the next plain run | The ordinary flag queries pass `PGO=`; both runs pass |
| 3 | Blocking. Peak RSS and `.so` size per mode, and consumed and covered page counts, were missing | Added from the raw evidence |
| 4 | Blocking. Training was described as the measured 300 frames (it ran from startup to frame 1,500, including them); the in-range share was 96-99% (raw 92.3-99.5%); the run-to-run spread was undefined | Corrected in `docs/usage.md` and here; spread given as V0 differences relative to r1 |
| 5 | Guards accepted `generate use`, `use bad`, unknown compilers and Darwin | One exact mode; GCC identified by the preprocessor; Linux targets only |
| 6 | The usage example's paths did not match the preceding examples, and the profile lifecycle was missing | One title example with `--no-build` and without `--clean`; accumulation, fresh start, retraining, moving and going back documented |
| 7 | ABI precision: context field or bundle global, TLS addresses in suspended frames, r1 sketch bounds, missing `file:line` | v4 item 1, F3, the Later r1 sketch and the blocker map note |

Smaller corrections: the instrumented build peak (5.2 GiB cgroup, not 5.3), L process time
(11.13), LT build and link time (142 / 92 s), and P named as the only compiler mode that meets
the win rule (S also passes but is the rejected 1C probe).

Final checks (criterion 7), on the code with every fix (later edits touched only `docs/`):
`make test-core` passed under the lock
(exit 0, 16,764 checks in both `check-ppc-diff` and the two `check-ppc-diff-pgo` phases,
`final/test-core.log` in the state dir), and the homebrew test passed (`final/homebrew.log`).
The fixups were then folded with `git rebase --autosquash` onto the same base, which left the
tree unchanged, and `git diff --check main...HEAD` is clean. After `main` made `-O2` the default
(#127), the branch was rebased onto it without conflicts and `make test-core` passed again under
the lock, now at `-O2`: 16,764 checks in `check-ppc-diff` and in both PGO phases
(`final/test-core-rebased.log`).

Re-check of the fixes (GPT-6.3 Astra, medium, on the fixed branch): findings 1-5 resolved and
reproduced against the fixed code (both false positives and a bundle with no profile now stop;
an inherited `PGO=generate` and the plain run after it pass 16,764 checks; malformed modes,
`CC=false` and a Darwin target stop), 6 and 7 partly. What remained, and how it was resolved:

- Blocking: the documented training build had no `-B`, so on an existing build `make` found the
  bundle up to date and the title trained uninstrumented. Both builds now take `-B` and name
  `../set.so`, and the run starts the host on the bundle directory, as the end-to-end run did.
  A dry run on a synthetic existing build now issues the instrumented compiles and link, and
  `PGO=use` there stops without a profile.
- `docs/usage.md` said `--clean` removes the `build` directory; it removes the intermediates the
  bundle owns and does nothing with `--no-build`, so the remark was dropped.
- P1 lacked the bundle-global variant that v4 item 1 promises; added. Blocker rows without a
  `file:line` stay open and must be filled before any ABI v4 implementation.

## Friction

- The shared MK8 and Splatoon bundles are ABI 2 and the shared host is ABI 3, so profiles of
  those titles needed an older host and fresh ABI 3 bundles had to be built privately
  (`src/mk8`, `src/splatoon` in the state dir). The 1B worker's driver reported exit 0 for runs
  that failed this check because `perf` swallowed the host's exit status; validate runs by their
  frame lines.
- The guard blocks shell variables in `cp` paths and in-place `sed`; use literal paths, `find
  -print0 | xargs -0 cp -t`, and Python rewrites into new files.
- Counter worker: the stop hook asked three times for a repo test run on throwaway
  instrumentation that is never committed; a `pkill` meant for a queued chain killed the
  worker's own shell; `t3_background_wait` returned at once instead of blocking. The bench lock
  was busy for about 40 minutes before its first run.
- The planner's first brief to the counter worker pointed at the ABI 2 shared bundles; a queued
  correction reached it before those runs started.
- Flush audit worker: the brief missed that `stwcx_` does not go through `st32`, that Menu needs
  `--system-libs`, and that several consumers share one static scan. The stop hook fired many
  times while it waited on background jobs. A trailing `tail` on several files made a bundle
  job report failure although all three bundles built. Lock contention cost tens of minutes per
  queued job across four host rebuilds and twelve runs.
- The planner's 2A brief described per-page store and flush state instead of the sticky bitmap
  it meant to test, and the planner wrote the verdict from a summary that mixed two probe
  revisions; the review caught both, and the probe had to be rerun. Briefs for probes of a
  proposed mechanism should state its exact rule, and each table should name its run.
- The 1C soundness review found no AArch64 GCC or sysroot on the build machine and checked the
  helpers with a freestanding Clang harness under QEMU instead.
- Compiler shootout worker: the default 30-minute cap on background commands killed a GCC LTO
  link (rerun with an explicit timeout); a `pgrep -f` wait loop matched its own command line;
  `task_cancel` on its own background loop returned `task_not_found`; the brief did not say
  which compiler PGO should use if the first rounds were mixed.
- The planner called `t3_background_wait` in the same batch as the background command it waited
  on, with a guessed ID, twice; the ID exists only once the command returns.
- Flush audit v2 worker: `pkill -f` killed its own shell twice; a patch script once wrote into
  the worktree root; it ran three full sets of six runs because classification dimensions (sync
  kinds, more host writers) were added after the first sets, and only the last set is reported.
- Final review: the bench lock was busy long enough that the reviewer's first 60-second lock
  attempt timed out. The planner's own PGO test had passed without proving a profile was read;
  a test of a new mode needs a case that must fail.
- Planner: GNU make 4.4 keeps `\#` literally inside `$(shell)`, so the first GCC check never
  matched (printf `\043` works). The style guard blocked a command whose text quoted a banned
  phrase, and the removal check blocked an `rm` inside `bash -c`. The context ran out once
  mid-review and the work resumed from a summary.
- Re-check: another benchmark held the lock during both of the reviewer's test batches.

## Later

- **Packed paired-single representation (1B).** Keep each FPR pair as one 2-lane vector local in
  functions that use paired singles: scalar single results broadcast, scalar double results
  blend into lane 0, `psq_l_`/`psq_st_` load and store both lanes at once. Expected ceiling about
  2% of Splatoon guest time; worth it only bundled with other emitter work.
- **PGO without the measured workload (1A).** Train on one part of a title and measure another,
  and try `-fprofile-partial-training`, to find how much of P's 7% survives a profile that
  differs from the measured run. Also time MK8 and Splatoon.
- **Sound r1 gather pruning (1C).** Unreviewed sketch. The host never commits guest memory
  within 128 KiB of the gather window (nothing is committed there today; a title section there
  would be refused). A `stwu r1,d(r1)` keeps its checked store and aborts with a diagnostic when
  the new r1 lands in that band, the one case where the result differs from v3, which would
  gather the back chain. A store through r1 skips the check only when such a `stwu` dominates it
  on every path, alternate entries and resume points (setjmp returns, context resumes) included,
  with no call, no other write to r1, and r1 moved only by constant `addi` of at most 32 KiB in
  total. Each skipped store then starts within 64 KiB of an r1 value whose back-chain store
  showed it lies outside the band, and ends at most 124 bytes further (`stmw`). Coverage in Menu
  (linear-order estimate): 173,848 of 311,247 r1 stores (56%); the 40,649 `stwu` stores stay
  checked. A band check after each call (one compare with a cold abort, at about 240,000 call
  sites) would add 89,441 stores (about 85%). Each variant needs its own paired timing and
  soundness review.
- **Per-core shortcut through r1 (pre-existing, review finding).** An r1 D-form access whose
  address wraps into `0xFFFFFF00` and above (for example `r1 = 0x10`, displacement -44) skips
  `ppc_ea` and reaches the raw address instead of the running core's copy. Same class as the 1C
  counterexamples; a fix could reuse the band argument above. A candidate for a GitHub issue.
