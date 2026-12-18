# Event-driven Latte waits

Branch `perf/event-driven-waits`, stacked on the renderer changes in #97 at `091e3ae`.

## Goal

Reduce whole-process CPU milliseconds per frame by waking guest interrupt and timestamp
waiters when their work is ready and the command processor (CP) when it can progress.
Remove avoidable guest scheduler lock contention without changing guest ordering or pacing.

## Design and limits

- A host condition variable would occupy the emulated core. Deliver a latched event through
  the kernel interrupt path so another guest thread can run there. Only the guest IH thread
  runs interrupt callbacks. Keep host-coreinit and single-threaded service behavior.
- Publish before signaling. Register under the predicate lock and recheck after waking.
  Leave CP, inbox and retirement locks before entering the scheduler or calling guest code.
  Keep each goal visible to the CP until served. Reset wakes waiters to recheck their goals.
- Wait for the earliest GPU value or a separate host timeline. Respect the speculative
  window and deferral deadline. Recheck unsignaled guest stores within 100 microseconds.
  No changes to write tracking or special cases for titles, guest addresses or devices.

## Done criteria

1. Synthetic tests force completion before arming, between check and sleep, and after parking.
   Each fix has a test that fails without it. With no polling tick or unrelated submission,
   eligible interrupts, timestamp wakeups and retirements arrive at the first legal opportunity,
   never early, late, duplicated or lost. Check sequence and event counts with controlled
   barriers and fake clocks. Wall-clock watchdogs only catch hangs.
2. Exercise bursts, disabled and re-enabled sources, writeback visibility before callbacks,
   competing goals, early flush consumption, zero, finite and unlimited timeouts, recording,
   frame clock, pause, reset during swap, and exit while blocked. Another guest thread on the
   same core must run and be able to satisfy a wait. Cover accurate and frame-ahead modes,
   rendering disabled and the fallback service.
3. CP tests advance GPU completion without submitting more work, release register and memory
   waits without a new packet, and interrupt a pending GPU wait with submit, flip, flush, reset
   and shutdown. Preserve writeback order, the speculation bound, deferred flush deadline and
   existing register and memory rescan tests. Confirm zero steady-state allocations.
4. Every commit passes the verification block below. Record exit codes, skips and validation
   results. Require zero Vulkan VUIDs. The negative fixture must reject
   `Fixture-UnrelatedValidationRule` as checked by `tests/gx2_vk_validation_test.py`.
5. Compare two valid warm runs per build and scene after the last code change, on the same
   machine, harness, settings, bundles and cache state. Report both runs, per-thread and total
   CPU ms/frame, draws, FPS and context switches. Whole-process CPU must fall beyond noise
   with no title losing frame rate. Repeat matched pairs if results overlap or regress.
   The proposed 2 to 4 ms/frame saving is a hypothesis.
6. Separate diagnostic runs show the change in empty IH wakes, timestamp sleeps, CP wake
   reasons, handovers, timer interrupts and scheduler-lock samples. Count any added worker.
   Confirm that reducing switches reduces spinning. If material spin remains, mitigate it
   and demonstrate progress under contention with unchanged PPC reservation semantics.
7. Obtain independent review of the concurrency and interface changes, address findings
   and rerun verification on the final tree.

### Verification on every commit

Run from the scope worktree. Use the same exclusive lock for every heavy build, test,
benchmark and profiling session, including review runs.

```sh
flock /tmp/rpxrecomp-bench.lock scripts/shell.sh make test-core
flock /tmp/rpxrecomp-bench.lock scripts/shell.sh make -C tests check-vulkan
flock /tmp/rpxrecomp-bench.lock scripts/shell.sh make host
flock /tmp/rpxrecomp-bench.lock scripts/shell.sh make -C tests latte_tcl_test
flock /tmp/rpxrecomp-bench.lock scripts/shell.sh bash -euc '
  for i in {1..100}; do timeout 30s build/recomp/tests/latte_tcl_test; done
  RECOMP_LATTE_RENDER=0 timeout 30s build/recomp/tests/latte_tcl_test
'
flock /tmp/rpxrecomp-bench.lock scripts/shell.sh make test
git diff --check 091e3ae...HEAD
```

## Chunks

- [x] Measure the polling overhead and separate the sources of command processor waits.
- [x] Wake the guest IH thread and timestamp waiters through the kernel interrupt path.
- [x] Wake the CP on GPU progress, register changes, new work, reset and shutdown.
- [ ] Validate the stacked changes with the checks above and compare matched warm runs.

## Progress

The guest bridge uses a reusable auto-reset event for each context vehicle. Completion
and timeout compete under the scheduler lock. The guest signals the event at an interrupt
boundary. A frame-locked clock can stop while waiting for work, so the timer thread tracks
host deadlines and the waiter rechecks the budget after recording or pause.

The CP waits on either GPU completion or its own host-signaled timeline. Submissions,
flips, flushes, register writes, reset and shutdown can interrupt the wait. The renderer
keeps the existing speculative retirement bound and deferred submission deadline.

### Initial investigation

The first measurements used a local renderer revision with a different display-list scan
cadence. In two warm runs per build, whole-process CPU fell by 1.53 ms/frame on Menu,
3.24 on MK8 and 1.38 on Splatoon. These observations motivated the change. The PR reports
fresh measurements against the published renderer base separately.

Separate probes on that local revision measured the following counts per frame over
300-frame windows. The only remaining timed CP checks were for plain memory in MK8
(0.12 per frame). There was no additional host worker.

| Scene | Empty IH returns | Timestamp waits | Timer expirations | Guest handovers | Scheduler entries |
| --- | ---: | ---: | ---: | ---: | ---: |
| Menu before | 44.59 | 13.93 | 66.64 | 233.05 | 1029.43 |
| Menu after | 0 | 2.00 | 9.15 | 106.01 | 438.49 |
| MK8 before | 79.21 | 37.78 | 110.25 | 398.36 | 1554.37 |
| MK8 after | 0 | 2.00 | 23.64 | 143.83 | 605.29 |
| Splatoon before | 79.65 | 3.71 | 105.38 | 312.23 | 1450.52 |
| Splatoon after | 0 | 2.00 | 19.84 | 129.46 | 600.72 |

Menu CPU-clock samples in the suspected scheduler lock function fell from 333 of 8,381
to 142 of 8,391. The precise retry edge is unverified. The emitter already yields on some
short reservation loops. Leave PPC helpers and bundles unchanged.

The original polling loops failed the new synthetic assertions. A review found gaps in
the timestamp tests. Removing the retirement recheck, either flush safeguard, reset wake
or goal filter, or waking on every IH push now fails a dedicated assertion. The tests
exercise the real timer loop and idle delivery with a frozen guest clock. The guest
event callbacks are stubs, so migration and rounding changes inside the actual guest
signal call remain untested in isolation.

## Friction

The published base has a different CP run signature and different test fixtures. Keep
its scan cadence and check the wait reasons in the existing suspended and volatile lists.
The original local base also failed an unrelated NAND importer assertion in the full suite.

The first waiter test also woke when a lower timestamp retired. Matching the registration
to the requested goal removed the extra wake. The fixture raises the maximum deferral so
a descheduled test thread cannot accidentally force a flush between controlled steps.

## Later

Investigate general memory notifications separately if waits on plain guest stores remain
significant. Keep changes to the write tracker out of this scope.
