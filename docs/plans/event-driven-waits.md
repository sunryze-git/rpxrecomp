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
- [ ] Wake the CP on GPU progress, register changes, new work, reset and shutdown.
- [ ] Validate the stacked changes with the checks above and compare matched warm runs.

## Progress

The original investigation used a local renderer revision. The published renderer branch
has a different CP interface and scan cadence. Repeat timings on the published base before
drawing conclusions about this PR.

## Friction

The first waiter test also woke when a lower timestamp retired. Matching the registration
to the requested goal removed the extra wake. The fixture raises the maximum deferral so
a descheduled test thread cannot accidentally force a flush between controlled steps.

## Later

Investigate general memory notifications separately if waits on plain guest stores remain
significant. Keep changes to the write tracker out of this scope.
