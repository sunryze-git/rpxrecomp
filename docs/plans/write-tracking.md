# Reduce renderer CPU time spent tracking guest writes

Branch `perf/write-tracking`, starting at `2091719`.

## Goal

Reduce command processor (CP) thread CPU milliseconds per frame by making guest write tracking
cheaper across workloads. The longer-term renderer goal is 1-2 ms per frame. The estimate of
2-4 ms saved here is a hypothesis to test.

## Constraints and evidence

- The CP must see writes made before submission and before a blocked memory or register
  `WAIT_REG_MEM` releases. Keep the static geometry and display-list synchronization points,
  bounded flushes and explicit publications. A drain can contain several submissions.
- A target has a second ordering requirement. `Resources::submission_draw` snapshots the
  tracked planes at first draw. Later `cpu_writes_after_gpu` uses the saved epoch and guest
  baseline to preserve newer CPU bytes across GPU claims, stores and depth clears. Moving the
  snapshot to first use of each target would lose this distinction, including through aliases.
- In `Processor::sync_surface`, `uniform` requires zero base, at least `0xffffff00` bytes and
  masked control `0x08800000`. It identifies a global cache operation. The original GX2 mode
  is ambiguous. [WUT's flags](https://github.com/devkitPro/wut/blob/master/include/gx2/enum.h)
  are combinable, and [Decaf's packet construction](https://github.com/decaf-emu/decaf-emu/blob/master/src/libdecaf/src/cafe/libraries/gx2/gx2_memory.cpp)
  shows that both uniform blocks and texture plus shader can request the same cache actions.
  The current callback invalidates cached textures, leaving GPU target ownership intact.
  Preserve this distinction and the separate bounded and full target invalidations.
- Linux [async write protection](https://docs.kernel.org/admin-guide/mm/userfaultfd.html)
  treats a cleared protection bit as dirty. Registering larger ranges makes unarmed gaps
  eligible for scans. A broad probe can now find gaps on every pass. Filter results against
  live watches before recording or rearming pages, including for bounded flushes.
- Keep the implementation general. No bundle changes, title or hardware exceptions, polling
  or wait-loop edits, guest scheduler changes, or edits to `ppc.h` atomics.

## Done criteria

1. Synthetic regression tests exercise each change. Show each new test failing with the
   relevant behavior removed and passing with it. Pair scan or registration bounds with
   assertions on the bytes, pixels or decoded commands observed. Confirm the accelerated
   path ran on Linux. Test conservative fallback separately.
2. For color and depth targets, base textures and mips, static geometry and display lists,
   verify writes before submission and during a blocked memory or register wait are visible
   at the next required use. Cover an already satisfied wait, more than one submission in a
   drain, two views sharing a page, a late CPU write during a draw, and a rearm by another
   consumer. Retain `submission_scans`, `wait_scans`, `register_wait_scans`, `writeback_queries`,
   `global-uniform-sync`, `depth-clear-submission-order` and `tracked-page-ranges`.
3. On every commit and again at final HEAD, run each command under
   `flock /tmp/rpxrecomp-bench.lock` from the repo root. Require exit zero throughout.
   - `scripts/shell.sh make test-core`
   - `scripts/shell.sh make -C tests check-vulkan` with zero VUIDs. The injected
     `Fixture-UnrelatedValidationRule` failure is the intentional negative test.
   - `scripts/shell.sh make host`
   - `scripts/shell.sh make -C tests latte_test latte_tcl_test`, then
     `scripts/shell.sh bash -ec 'for i in {1..100}; do build/recomp/tests/latte_test; build/recomp/tests/latte_tcl_test; done'`.
     Require 100 passes of each executable.
   - Check the `gx2_zero_alloc_test` output in the Vulkan run for zero allocations, frees
     and readback bytes. Repeat with `scripts/shell.sh make -C tests check-vulkan-zero-alloc`.
4. Measure two valid warm runs per revision and scene with the same settings, cache state
   and scripted inputs. Use Menu and Splatoon title/plaza frames 1200-1499 and MK8 race
   frames 2200-2499 inclusive. Report both means of `Latte frame cpu=`, guest VMA counts
   sampled in-window, and total `PAGEMAP_SCAN` calls per frame with a breakdown by caller.
   Require fewer guest VMAs and scans and reduced CP time across the three workloads.
   If timing ranges overlap, repeat paired runs to resolve noise. Explain any shortfall.
5. Compare matching local TV and DRC screenshots for each scene and check draw counts.
   Require no rendering defects. **Manual (user)** for visual review of captured assets.
   Keep screenshots, logs, probes and private paths out of the repository.
6. A fresh Claude Sonnet reviewer at medium effort grades every criterion at the branch
   head in an isolated checkout, reviews the diff and runs the checks. Resolve blocking
   findings and recheck fixes. No probe changes in the final diff.

## Chunks

- [x] **Count the work before changing it.** After approval, use a temporary external patch
  for `runtime/gx2_texture_tracker.h`, `runtime/gx2_vk_resources.cpp` and
  `runtime/gx2_vk_renderer.cpp`. Count every scan, including continuations and retries,
  ranges, bytes walked, dirty hits, register/unregister calls, and protection changes.
  Separate static sync, target snapshot, texture validation and other callers. Correlate
  global syncs with clean and dirty texture checks. Cross-check totals against deltas of
  `WriteTracker::scan_count()`. Run criterion 4 on the base and use plain builds for timing.
  Use `linux-perf` and `systematic-debugging`.
- [x] **Separate registration from protection on Linux.** In `runtime/gx2_texture_tracker.h`
  and `runtime/gx2_vk_resources.{h,cpp}`, opt the process-owned renderer into persistent
  registration of fixed slabs wholly inside committed guest mappings. Use the runtime's
  mapping information, with exact registration for edges or unsupported mappings. Keep
  standalone trackers independent. Arm on first use, preserve overlapping users' epochs,
  and unprotect only final releases. Verify rollback, teardown, holes, unpopulated pages,
  reuse and a second tracker in `tests/latte_gpu_test.cpp` and `tests/latte_test.cpp`.
  Keep Windows and the no-tracker fallback working. Use `test-driven-development` and
  `concurrency-debugging`. Run criteria 1-3 and measure the effect with criterion 4.
- [x] **Make target and static scans cheaper.** In `runtime/gx2_texture_tracker.h`,
  `runtime/gx2_page_table.h` and `runtime/gx2_vk_resources.{h,cpp}`, compare exact active
  runs with bounded read-only probes that intersect dirty results with sorted live ranges.
  Rearm only the intersections, publish shared epochs and invalidate baseline bytes once.
  Reuse the target range list while coverage is stable, keeping the first-draw snapshot
  immutable within a submission. Never reuse a clean result across required boundaries.
  Handle partial walks, errors, other owners in gaps and the 4 GiB endpoint. Extend
  `tests/latte_test.cpp`, `tests/latte_gpu_test.cpp` and `tests/Makefile`. Use
  `test-driven-development`, `concurrency-debugging` and `linux-perf`. Run criteria 1-3
  and measure the effect with criterion 4.
- [x] **Batch texture checks without changing the packet contract.** In
  `runtime/gx2_vk_resources.{h,cpp}` and `runtime/gx2_texture_tracker.h`, try a bounded
  check of nearby tracked texture pages on first demand after a global invalidate. Reuse
  only successfully covered pages within the same ordering boundary. Check per-view epochs
  for base and mips even when another watch rearmed a page. Drop coverage on new submissions,
  blocked waits, new invalidations or watch changes. Preserve bounded updates, alias checks,
  untracked hashes and linear-texture frame checks. Extend `tests/latte_gpu_test.cpp`,
  `tests/latte_test.cpp` and `tests/Makefile`. Use `test-driven-development` and
  `linux-perf`. Run criteria 1-4. Keep only changes that pay for the extra pages scanned.
- [x] **Verify and review.** Use the shared lock for each heavy build, suite, benchmark and
  profile. Use the same local scan harness, with the built host copied outside the checkout.
  Repeat failures under matching conditions on both builds. Keep failed attempts separate,
  record their signatures, and rerun known launch failures or a missed race start. Collect
  criteria 1-6, including a fresh review after shared interface or concurrency changes.
  Update this plan with commits, verified results and unresolved issues. Use
  `verification-before-completion` and `receiving-code-review`.

## Progress

- 2026-12-17. Planning only. Rechecked the CPU clock, CP ordering, GX2 packet paths,
  watch lifetime and existing synthetic tests on `2091719`. No implementation or test changes.
- Warm desktop baseline with the supplied `cafe_fix2` host and scan harness, each run under
  the shared lock. Each entry is run 1 / run 2. CPU and invalidate scans are 300-frame
  means. We counted VMAs in the master process's 4 GiB guest slot from `/proc/<pid>/maps` at
  the start of the window. All six logs have consecutive frame numbers and exit status 0.

  | Scene | Frames | CP CPU ms/frame | Guest VMAs | Invalidate scans/frame |
  | --- | --- | ---: | ---: | ---: |
  | Menu | 1200-1499 | 6.352 / 6.689 | 1813 / 1815 | 76 / 76 |
  | MK8 race | 2200-2499 | 10.769 / 10.398 | 3087 / 3101 | 40 / 40 |
  | Splatoon title/plaza | 1200-1499 | 9.838 / 9.445 | 1563 / 1553 | 47 / 47 |

  MK8 recorded 1177-1219 draws per frame across the two race windows. Splatoon averaged
  33.33 ms between frames. The renderer's `invalidate_scans` counts only scans charged to
  `guest_changed`. Total scan counts still need the first chunk.
  Local evidence is under the state directory `rpxrecomp/write-tracking-2091719` in
  `wt2091719-<scene>-<run>`, using Menu runs 2 and 3 and runs 1 and 2 elsewhere.
  Each contains `run.log` and `maps-summary.txt`. Screenshots stay local and await visual review.
- A separate Menu `perf` capture (`wt2091719-menu-perf/menu.data`, frames 1190-1500)
  confirmed the kernel cost. Of 3781 samples on the thread identified by `cp_worker`,
  1175 included `do_pagemap_cmd`, accounting for 31.9% of sampled cycles weighted by
  event period. Static sync accounted for 14.6% of CP cycles in that handler, target
  snapshots 11.2%, texture checks 4.6% and other callers 1.4%. The 6.0% in `mt_find`
  is included in those numbers. Sampling alone cannot give exact ioctl counts.
  The profiled run is excluded from the timing pairs.
- After approval, the first `tracked-arena` assertion failed on the base at the unregistered
  gap. The test passed with persistent registration. The new disjoint-range and four-texture
  scan bounds then both failed on that build and passed after batching. The focused runs
  covered `latte_test`, `latte_tcl_test`, `tracked-page-ranges`, `depth-clear-submission-order`,
  `geometry-tracking` and `dirty-texture-levels` with no validation errors.
- Registration alone reduced guest VMAs to 272 on Menu and 203 on MK8. Single runs took
  6.422 and 10.841 ms/frame respectively. The MK8 window included three double/empty
  draw pairs. These exploratory runs do not establish a CPU improvement. The next change
  combines the static and target scans, filters gaps in user space and caches a read-only
  result for nearby textures until the next ordering boundary or invalidation.
- The renderer now registers adjacent fully mapped 2 MiB slabs together and falls back to
  exact ranges on edges or registration failure. The static and target walkers intersect
  reported dirty regions with the live ranges and rearm only those intersections. Target
  indexes version their coverage so the first draw can reuse a stable list of ranges.
  Texture validation shares a read-only bitmap across 64-page groups. A dirty bit, failed
  walk or multi-group span takes the exact path. A watch still checks its own epochs.
- The same-submission frame test caught a stale linear texture after the first batching
  change. Expire the bitmap at frame boundaries too. The corrected case and the arena
  rollback case passed. The host build, `make test-core` and `check-vulkan` passed with
  zero VUIDs. The steady-state test reported zero allocations, frees and readback bytes.
- Baseline counters from two warm instrumented runs per scene. Calls per frame include
  continuations and exact rearming after read-only walks. Each frame's sum matched the
  change in `WriteTracker::scan_count()`. The two global texture invalidations per frame
  coincided with 316-635 texture checks and no changed textures in the measured windows.
  A check can issue separate base and mip scans.

  | Scene | Static | Targets | Textures | Other | Total |
  | --- | ---: | ---: | ---: | ---: | ---: |
  | Menu | 221 / 218 | 101 / 101 | 534 / 534 | 171 / 171 | 1027 / 1024 |
  | MK8 race | 482 / 482 | 1504 / 1504 | 996 / 1002 | 84 / 85 | 3067 / 3073 |
  | Splatoon title/plaza | 233 / 222 | 105 / 105 | 1157 / 1194 | 116 / 116 | 1611 / 1638 |

- First implementation (`5ca0502`, 256 KiB maximum gap). The CP used 5.533 / 5.705 ms
  on Menu, 8.635 / 8.939 on MK8 and 9.549 / 9.843 on Splatoon. Guest VMAs fell to
  268 / 268, 203 / 203 and 148 / 150 respectively. On Menu the static calls rose to
  705 / 696 and outweighed the reduction in texture checks. Total scans reached
  1307 / 1297, missing criterion 4. On MK8 the first run dropped to 1881 calls, including
  243 target scans. The first Splatoon timing pair overlapped the baseline. One additional
  alternating pair gave 12.573 ms before and 8.680 ms after. Keep the original pairs.
- Claude Sonnet independently reviewed `5ca0502` and ran criterion 3 successfully, including
  100 runs of each Latte executable. It found no blocking code defects. Measurements were
  incomplete at review time. Added its suggested case of two texture views sharing a mip
  rearmed by another consumer and separated by a satisfied wait. A temporary build that
  discarded the previous epoch on a clean group failed the pixel assertion. The normal
  build passed. A regression test with a third watch about 512 KiB away failed the
  single-scan bound at 256 KiB and passed at 1 MiB.
- Raised the maximum gap to 1 MiB. On the first instrumented Menu run, the number of
  static calls fell to 227 and total calls to 813. This trades more pages walked for
  fewer kernel transitions. The 1 MiB host and core and Vulkan suites passed, with
  zero VUIDs. Use the instrumented runs for counts only.

### Results at `272d8ee`

The table uses plain hosts. Menu and Splatoon use the alternating pairs collected to
check timing noise. MK8 uses the original baseline and final race pair. Values are
per-run means over 300 frames, with VMAs sampled once per run.

| Scene | CP ms before | CP ms after | Mean saving | Guest VMAs before | Guest VMAs after |
| --- | ---: | ---: | ---: | ---: | ---: |
| Menu | 6.732 / 6.796 | 6.002 / 6.804 | 0.36 ms | 1815 / 1819 | 270 / 268 |
| MK8 race | 10.769 / 10.398 | 8.348 / 8.060 | 2.38 ms | 3087 / 3101 | 203 / 203 |
| Splatoon title/plaza | 10.099 / 10.919 | 9.933 / 10.212 | 0.44 ms | 1517 / 1577 | 148 / 150 |

MK8 has the clearest improvement. Both race windows stayed near 1200 draws per frame.
Only MK8 reached the estimated 2-4 ms saving. Timing on Menu and Splatoon was variable.
The original Menu comparison was 6.352 / 6.689 versus 6.863 / 5.565 ms (274 VMAs in both
updated runs). The repeat pairs also favored the update on average, but the second was
effectively tied. Splatoon's original baseline of 9.838 / 9.445 was faster than the later
updated runs. Both alternating pairs favored the update, with savings of 0.17 and 0.71 ms.
These observations do not establish a consistent speedup across runs on those two scenes.

Each scan column gives calls per frame in two runs, rounded independently. The probes
matched the tracker's scan counter on every measured frame. No probes are in the branch.

| Scene | Static | Targets | Textures | Other | Total | Change in total |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Menu | 227 / 231 | 100 / 100 | 314 / 318 | 171 / 171 | 813 / 820 | -20% |
| MK8 race | 627 / 620 | 196 / 195 | 629 / 613 | 85 / 86 | 1537 / 1514 | -50% |
| Splatoon title/plaza | 270 / 258 | 85 / 85 | 509 / 517 | 116 / 116 | 980 / 976 | -40% |

The biggest reduction on MK8 came from filtering dirty intersections in the target
snapshot. On Menu and Splatoon, nearby textures shared probes. Static calls still rose,
especially on MK8. Repeated page coverage on Menu increased from 1.14 to 1.18 GB per frame.
On MK8 it decreased from 1.65 to 1.40 GB and on Splatoon from 1.30 to 1.27 GB.

Both implementation commits passed criterion 3, including 100 runs of each Latte test,
zero VUIDs and zero allocations, frees and readback bytes. A fresh Claude Sonnet review
at each commit ran the same checks and found no blocking code defects. The second reviewer
checked the fail-first logs. The final measurements above were still in progress at review
time. A CPU write racing a texture probe within a submission remains unordered until a
required boundary. A wait that was already satisfied does not establish such a boundary.
Windows was not built or run.

The TV and GamePad captures matched the baseline dimensions in all six runs. Local RGB
differences include animation and camera variation. The side-by-side comparison is in
`review.html` alongside the private run directories. **Manual (user)** visual sign-off
is still open.

Local evidence is in the same state directory as the initial measurements. Plain runs
use `wt-wide-`, with `noise-` for the extra Menu pairs and `base-` for the repeated
baselines. Counter logs use `instrumentation/runs/wt-instr-` and `wt-tune-`. Use the
completed retries for MK8 and Splatoon on the base, and MK8 runs 1 and 3 on the update.

## Friction

- The first Menu sampler looked for the wrong process name and missed the guest slot count.
  Its CPU mean was 6.351 ms. Replaced it with a complete run and kept the original log.
- The local WUT header was unavailable at the expected location. Checked the public source.
  The syscall tracepoint directory was inaccessible without elevated privileges. No system
  settings were changed. Use tracker counters after approval for exact ioctl counts.
- The shared lock also serves the parallel waits work. Builds and measurements queue behind
  one another. The initial MK8 run contained a startup message mentioning a crash, also
  present in both successful baseline logs. Check the actual exit status and measured draws.
- One instrumented MK8 attempt used a mistyped lock path and overlapped the project test
  suite. Its log covers 15 seconds, through frame 727. The exact stop time was not recorded.
  Excluded the run. No timing window was reached.
  The helper now acquires the shared lock internally. A missing output directory prevented
  the first retry from launching. Fixed directory creation before the next attempt.
- The broader `make test` reached an unrelated failure at `nandstore_test.cpp:132`. The
  synthetic update import expects a different message. Reproduced the same assertion in
  a clean source snapshot of `2091719`. No NAND code changed here.
- One instrumented Splatoon startup stalled with no frames. Stopped and reran with a
  120-second no-frame cutoff. A later 256 KiB diagnostic run exited at frame 366 and was
  excluded. The first reviewer encountered a guard on a variable in a cleanup path and
  switched to a literal path.
- The initial diagnostic patch for the shared scan walker put a static counter around
  only the geometry caller. Moved it into the shared static sync before collecting results.
  The second instrumented MK8 run at 1 MiB had 87 anomalous draw counts in 300 frames
  and a mean interval of 23.72 ms. Kept its 1590 calls/frame in the logs and repeated
  the capture. Runs 1 and 3 both averaged 16.67 ms between frames. The two plain race
  runs were unaffected. The second reviewer reported a blocked sleep and an early return
  from a background wait while waiting for the shared lock.
- The repeat Menu timing windows include double and empty draw frames on the updated
  build, and the second averaged 17.11 ms between frames. Splatoon's second updated
  window also contained a double and empty frame. Retained all 300 frames in each mean.
  The measurement helper queued a duplicate diagnostic MK8 run that was canceled before
  launch. Some of the shared lock queues took several minutes.

## Later

- Consider replacing kernel tracking with notifications from `DCFlushRange`, `GX2Invalidate`,
  the gather pipe and inline cache instructions only after establishing coverage for
  unannounced writes. The current translator emits no notification for inline `dcbf` or
  `dcbst`. This would be a separate scope involving generated code.
