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
- [x] **1B measurements** (measurement worker, Sonnet). Dynamic paired-single share on the
  three titles, plus the planner's synthetic vector kernel. Deferred to Later.
- [ ] **1C** r1 store gather-check upper bound on Menu (run inside the 1A batch), then the
  emitter change only for a passing gate.
- [x] **2A probe and audit** (worker, Sonnet high). Emitter hook for cache-block ops, store page
  bitmap, comparison at tracker scans, private host and bundles for three titles.
- [x] **Tier 2 counters** (worker, Sonnet). Gather writers by module and handovers per frame,
  host-only.
- [x] **2B/2C blocker map** (research worker, Sonnet high).
- [ ] **ABI v4 proposal** (planner), then adversarial review (GPT-6.3 Astra high).
- [ ] **Final review** (GPT-6.3 Astra) and final checks.

## Progress

- Static counts from generated C (`main` emitter): paired-single arithmetic is 0.10% of Menu
  instructions (3,579 of 3,423,823), 0.33% of MK8 (14,199 of 4,267,873) and 0.35% of Splatoon
  (16,197 of 4,667,407). r1-relative stores are 41% of Menu stores (207,237 of 506,695), 37% of
  MK8 (264,372 of 707,916) and 42% of Splatoon (326,277 of 775,692).
- 1C probe input: Menu sources with every r1-based store (D-form, `stwu` and `stmw` blocks)
  rewritten to helpers without the gather check. 311,247 static stores changed (207,237 direct,
  104,010 in update and store-multiple blocks). Script `1c/make_probe.py` in the state dir.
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

**Verdict: a dirty bitmap driven by `dcbf`/`dcbst` (plus `dcbi`, `dcbz` and host marks) would
miss GPU-visible changes. It cannot replace the write tracker on its own.**

The probe (`2a/flush-probe.patch` in the state dir, 851 lines, not committed) kept a state byte
per 4 KiB guest page per process: a guest store sets W and clears coverage; a later
`dcbf`/`dcbst` sets F, `dcbi` sets I, a bounded `SURFACE_SYNC` sets S; host writers set H (DMA
copy and fill, locked-cache DMA, CP and GPU writebacks, target and stream-out writebacks, FSA
file reads, publications up to 1 MiB). It also kept a 128-bit mask of stored but unflushed
32-byte lines per page. `st8`-`st64` (and everything built on them), `stwcx_` and `dcbz_` were
hooked in `ppc.h`; the emitter emitted a hook for `dcbf`, `dcbst` and `dcbi`. Pages were
classified at `record_write` and, for confirmed changes, where a texture, render target or
static geometry hash actually changed. With the probe applied, `check-ppc-diff` still passed
16,764 checks, and a synthetic test covered store then flush, flush then store, no store, sync,
host, `dcbi`, page-crossing and `dcbz` cases.

Run r3 (Menu 1,500 frames, MK8 2,500, Splatoon 1,500, all exit 0; MK8 missed events were 791,
800, 799 and 795 over four runs, Splatoon 471 in every run):

| | `dcbf` | `dcbst` | `dcbi` | `dcbz` | Bounded syncs |
| --- | ---: | ---: | ---: | ---: | ---: |
| Menu | 35.4M | 7.8M | 20.1M | 11.4M | 206k |
| MK8 | 64.7M | 6.8M | 18.3M | 60.5M | 240k |
| Splatoon | 59.8M | 21.8M | 18.0M | 30.6M | 134k |

Confirmed content changes (bytes differed) by what covered the last guest store:

| | Flush | Host mark | Sync only | Missed | No guest store (unattributed) | Missed 4 KiB pages / 64 KiB blocks |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Menu | 184 | 8,849 | 0 | 229 | 1,306 | 6 / 3 |
| MK8 | 175 | 5,284 | 3 | 799 | 22,358 | 457 / 61 |
| Splatoon | 4 | 611 | 0 | 471 | 4,846 | 105 / 8 |

- MK8 misses are ordinary stores and atomics with no later flush: a reference-count decrement
  (`lwarx`, `dcbst`, `stwcx.`) whose `dcbst` runs before the store, and heap-object stores on
  pages that also hold GPU-consumed data (top pages `0x37813000`, `0x37820000`, `0x377E6000`,
  texture pages near `0x12BE8000`). Hashes are per page, so the probe cannot prove that the
  unflushed bytes are the consumed bytes; the line-level mask still gives 740 confirmed events.
- Menu misses are a `dcbz` clear loop and a few stores (6 pages). Splatoon misses are all a
  `dcbz` clear loop followed by `dcbi` on the same pages. The PowerPC architecture defines `dcbi`
  as discarding modified lines, in which case the zeros were never meant to reach memory; if
  Espresso or Cafe OS writes them back instead, the 471 disappear. Unverified on hardware.
- Changes on pages no guest store touched in the whole run (1,306 Menu, 5,087 MK8, 4,096
  Splatoon unique pages) outnumber CPU misses. Some are host paths the probe did not hook. Any
  bitmap design must mark every host writer or keep a fallback.
- About 95% of raw tracker events are the static-geometry and display-list sync finding the same
  90 (Menu), 1,500 (MK8) and 220 (Splatoon) pages written about once per frame, almost never
  with changed bytes. That repeated work is a separate CP cost lead.
- `SURFACE_SYNC` ranges almost never decide coverage (3 confirmed pages in MK8).

Consequence for Tier 2: drop the flush-driven bitmap. The candidate that would be exact for
guest writes is a store-driven software dirty map (the probe's W bit: one byte store per guest
store, no faults, no scans), combined with explicit marks at every host writer and the current
tracker kept as a verified fallback until coverage is proven. Its guest cost has not been
measured.

## Tier 2 counters (host-only probe)

A host-only counter patch (`counters/counters-probe.patch` in the state dir, not committed) ran
once per title with unmodified ABI 3 bundles (shared Menu, private `-O2` MK8 and Splatoon).
Callers of `ppc_gather_store` were resolved by return address to bundle symbols and then to
guest modules through the section tables. Per-frame averages over 300-frame windows:

| Per frame | Menu | MK8 race | Splatoon |
| --- | ---: | ---: | ---: |
| `ppc_gather_store` calls | 96,733 | 73,245 | 93,580 |
| `ppc_read_pipe_status` calls | 26,723 | 20,912 | 24,089 |
| Share of both from `gx2.rpl` | 100% | 100% | 100% |
| Handovers (`hand_over`, each one `give` and one wake-up) | 106.5 | 144.1 | 134.1 |
| Vehicles resumed on another core | 0 | 0 | 0 |
| `give` to another core's vehicle | 0 | 0 | 0 |
| `host_IdlePoll` waits (timed out / notified) | 4.0 / 47.0 | 1.9 / 63.8 | 6.0 / 70.5 |

- Only GX2 writes the pipe in these titles, and it does so about 100,000 times per frame. A
  fault per gather store would cost about 200 ms/frame, so gather-writing code must keep
  checked stores. A module split (checked stores only in `gx2.rpl`) matches every observed
  store, but it is sound only with a fault fallback for code outside GX2, which needs the
  ABI v4 host handler.
- No vehicle migrated between cores and no handover crossed cores. Same-core fiber switches
  cover every handover seen. The hazard of compiler-cached thread-locals on another carrier
  (F3) can be avoided by keeping a vehicle on its core.

## Tier 2 blocker map (draft, before the 2A audit and the adversarial review)

Read-only research at `704b212`. Line numbers are approximate pointers into that revision.

### Facts that reshape the original 2B/2C ideas

- Guest memory is one 4 GiB anonymous private reservation per process at the bundle's
  compile-time `MEM_BASE` (`(slot + 1) << 32`, `src/emit.rs` `Slot::mem_base`), committed with
  `mprotect` (`runtime/platform_posix.cpp`, `runtime/core.cpp`). Generated code reaches it through
  one macro, `MEM` in `runtime/ppc.h`. The host reaches it through the thread-local `ppc_mem`.
- In the `-O2` Menu library, 816,640 of 28.0 million instructions (2.9%, about 8 MB of `.text`)
  are `movabs $0x200000000`: GCC rematerializes the base at almost every access (about 903,000
  `movbe`). A checked register-addressed store adds about five more instructions (`ppc_ea`
  range check and the gather range check).
- Write protection is per mapping (prototype `views.c` above). Per-core views multiply
  registration and `PAGEMAP_SCAN` work, which is already the largest CP thread cost.
- With `--coreinit all`, each guest context already runs on its own host thread (a "vehicle",
  `runtime/contexts.cpp`), one vehicle per core runs at a time, and saves and resumes already use
  `_setjmp`/`_longjmp` on the vehicle's stack. A handover is `give` (notify under `g_lock`) plus
  `park` (condvar wait). The event-driven-waits plan counted 106-144 handovers per frame; at the
  measured 0.95-1.25 ms/frame that is 7-12 us each, mostly wake latency, which is why a futex
  alone saved only 0.035-0.06 ms/frame.
- Idle and wait loops poll guest memory that other cores write without a host notify
  (`runtime/kernel.cpp` near the 0x0201E100 poll, `host_IdlePoll`'s 5 ms timeout). Fibers keep
  those timed polls, so they neither cause nor cure the earlier deadlock.

### 2B blockers (per-core memfd views, pinned base, trapped gather pipe)

| # | Blocker | Change needed | Risk | Scope |
| --- | --- | --- | --- | --- |
| B1 | Writes through another view are invisible to the tracker | Register and scan every view, or replace userfaultfd tracking | high | host |
| B2 | Anonymous private reservation per process | `memfd` per process and slot, several shared views, teardown | med | host |
| B3 | Base is a build constant that the bundle declares (`recomp_abi.h` `mem_base`) | Host-chosen base read from `%gs`, a pinned register or the context | high | ABI |
| B4 | Host `ppc_mem` and crash fault mapping assume one range | Designate a host view; map faults from every view | low | host |
| B5 | The per-core page shares page `0xFFFFF000` with host-only copies, used through `core_word` (about 20 sites, `contexts.cpp`) | Private page per view; host reaches core words through its own pointers | med | host |
| B6 | Migrated vehicles (`ctx.core` rewritten on resume) and `_longjmp` restore a stale pinned register | Reload the base after every resume point, or use `%gs` or the context | high | ABI |
| B7 | Gather stores are frequent; a fault costs 2.5 us | Keep checked stores in code that writes the pipe; trap only stragglers; async-signal-safe `ppc_gather_store`; x86 and AArch64 store decode | high | ABI and host |
| B8 | Windows uses `MEM_WRITE_WATCH` and `%gs` is the TEB | Keep Windows on the v3 layout or a software fallback | high | host and bundle variant |
| B9 | Mods compile against `PPC_MEM_BASE` (`recomp_mod_abi.h`) | Pass the base through the mod host interface; mod ABI bump | med | mod ABI |
| B10 | Shared memory loses transparent huge pages (`shmem_enabled` is `advise` here, anonymous is `always`) | Measure dTLB misses; `madvise(MADV_HUGEPAGE)` | med | host |

### 2C blockers (one host thread per core, fiber switches)

| # | Blocker | Change needed | Risk | Scope |
| --- | --- | --- | --- | --- |
| F1 | Guest setjmp records are `static __thread` in `ppc.h` and keyed by host frame address | Per-fiber storage reached from the context or swapped on switch; `PPCContext` is size-asserted | high | ABI |
| F2 | Per-vehicle thread-locals (`tls_vehicle`, `tls_thread`, `tls_waiter`, `tls_host_function`, `gx2.cpp` `tls_recording`, `hle_sock.cpp` `t_last_error` and others) | Move into a fiber struct behind one pointer swapped at each switch | med | host |
| F3 | A fiber resumed on another carrier sees TLS addresses the compiler cached | No-inline accessors in switching code, or same-core resumes only | high | host |
| F4 | `g_lock` is a thread-owned mutex held across a handover | Release on the carrier that resumes; drop before cross-carrier wakes | med | host |
| F5 | `give` across cores (`start_core`) and carrier lifetime | Per-core carrier with an inbox and futex wake; end carriers at process exit | med | host |
| F6 | Blocking host calls (`sc_wait` 10 ms, `host_IdlePoll` 5 ms, synchronous FSA I/O under `g_lock`) | Same stall as today; optional I/O offload later | low | host |
| F7 | HLE-coreinit mode (`threads.cpp`) is one pthread per guest thread throughout | Leave it on pthreads | high | host |
| F8 | Crash reports and stack-overflow detection identify host stacks | Fiber identity in crash reports; guard pages per fiber stack | low | host |

## ABI v4 proposal (for approval; nothing here is implemented)

### What the measurements rule out

- **Three per-core `memfd` views.** Write protection is per mapping, so the tracker would
  register and scan every view (B1), on top of B2, B5, B6 and B10, while its main payoff, a
  native per-core page, removes one predictable compare on register-addressed accesses.
- **A flush-driven dirty bitmap.** Not exact (2A): MK8 has unflushed GPU-visible CPU writes and
  every title has large non-CPU writers.
- **Trapping every gather store.** About 100,000 gather stores per frame at 2.5 us per fault.

### What one ABI v4 bump would contain

Batch every bundle-visible change into one bump, so titles are rebuilt once.

1. **Host-chosen base.** On Linux x86-64, generated code reaches guest memory through `%gs`
   (`__seg_gs` with a 32-bit address, which wraps like the guest's address arithmetic), set
   per host thread with `arch_prctl(ARCH_SET_GS)` on every vehicle and on each `ProcessScope`
   switch. This removes the `movabs` before almost every access (816,640 static instances in
   the `-O2` Menu library) and makes the base a host choice instead of `recomp_abi.h`
   `mem_base`. AArch64 uses a pinned register (`-ffixed-x28` and a global register variable)
   or the context. Windows keeps the v3 layout (`%gs` is the TEB, B8). Mods get the base through
   the mod host interface (B9).
2. **Gather checks only where the pipe is written.** At recompile time, stores in `gx2.rpl`
   (and `tcl.rpl`) keep the range check; every other store has none. The host maps the gather
   range `PROT_NONE`, and a SIGSEGV handler emulates any straggler store (decoding the store
   forms the bundle compiler emits, x86-64 and AArch64), counts it and logs the first one per
   function. On the three titles the count must be zero (100% of observed gather stores are in
   GX2). `ppc_gather_store` becomes async-signal-safe for that path.
3. **Guest setjmp records per context.** Move the bundle's `static __thread` jump records
   (`ppc.h`) into storage reached from `PPCContext` (or swapped by an exported hook), so that
   several vehicles can share one host thread (F1). The context layout and its size assertions
   change.
4. **Optional, decided by probe P3: store-driven dirty map.** Each guest store also writes one
   byte per 4 KiB page into a host-owned map (the 2A probe's W bit).

### Host-only work after the bump (no further ABI change)

- **2C fibers.** One carrier thread per core; each vehicle becomes a fiber with its own guarded
  stack (today 256 MiB pthread stacks); `give`/`park` become a user-space switch on the same
  carrier. Per-vehicle thread-locals move into a fiber struct behind one pointer (F2), `g_lock`
  ownership is handed to the resuming fiber (F4), and vehicles stay on their core (0
  migrations observed), which avoids F3. Cross-core `give` (none observed per frame, but
  `start_core` uses it) goes through a per-carrier inbox with a futex wake (F5). The
  HLE-coreinit mode stays on pthreads (F7). Target: most of the 106-144 handovers per frame at
  7-12 us each become switches of tens of nanoseconds (synthetic register swap 7 ns).
- **Software write tracking.** If P3 passes, the CP reads the store-driven map at its existing
  sync points instead of `PAGEMAP_SCAN`; every host writer marks the map explicitly; the
  userfaultfd tracker stays available as a checked fallback (both run and must agree in a debug
  mode) until the unattributed non-CPU changes in 2A are all explained.

### Probes before any ABI v4 code (each a patch outside the repo, Menu first, then MK8 and Splatoon)

- **P1 base:** Menu built with `MEM` through `__seg_gs` and a private host that sets the `%gs`
  base on vehicles; five paired rounds against the same build with the constant base.
- **P2 per-core accesses:** count register-addressed accesses that reach `0xFFFFFF00` and above
  per frame (the `ppc_ea` slow path). Near zero would allow a fault-based per-core page later;
  otherwise the compare stays.
- **P3 dirty map cost:** Menu with one extra byte store per guest store into a host map; five
  paired rounds. Compare the guest cost with the CP thread's `PAGEMAP_SCAN` time on the same
  workload (1.5-2.5 ms/frame on `main`; see the `perf/pagemap-scan` results).
- **P4 fiber handover:** a host branch that replaces same-core `give`/`park` with a register and
  stack swap, run with probe bundles whose `ppc.h` exports a hook to swap their jump records;
  measure handover cost per frame and frame pacing on the three titles.

### Done criteria for the ABI v4 scope (proposed)

1. `RECOMP_ABI_VERSION` is bumped once; a v3 bundle on a v4 host (and the reverse) is refused
   with a clear message; Windows still builds and runs v3-layout bundles.
2. `make test-core` passes (16,764 PPC checks) on x86-64 at every level and on AArch64; new
   synthetic tests cover `%gs`-based access with address wrap, the gather straggler handler
   (each store width, both architectures), jump records shared by two vehicles on one thread,
   and the per-core page.
3. Menu, MK8 and Splatoon reach their benchmark frames with zero trapped gather stores and draw
   counts matching v3; the user checks frames visually (**manual (user)**).
4. Paired guest CPU (five rounds, Tier 1 protocol) improves on all three titles, and the CP
   thread and whole-process CPU do not regress; each probe's predicted gain is reported next
   to the measured one.
5. 2C lands only if handover CPU per frame drops by at least half with no new deadlock in five
   runs per title, including cross-core idle loads.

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

## Later

- **Packed paired-single representation (1B).** Keep each FPR pair as one 2-lane vector local in
  functions that use paired singles: scalar single results broadcast, scalar double results
  blend into lane 0, `psq_l_`/`psq_st_` load and store both lanes at once. Expected ceiling about
  2% of Splatoon guest time; worth it only bundled with other emitter work.
