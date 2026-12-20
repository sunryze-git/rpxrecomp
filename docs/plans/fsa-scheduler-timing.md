# Filesystem reads and scheduler latency

## Goal

Measure whether a synchronous host FSA read delays unrelated guest work through the
runtime scheduler lock. Separate the cost of the read from time a second thread
actually spends waiting for the lock.

## Done criteria

1. Trace the caller through host FSA ReadFile and observe scheduler lock ownership
   at the transfer. Record which dispatch path the synthetic fixture covers.
2. Exercise a temporary file through the real transfer code with a warm read,
   an otherwise identical no-I/O control and a deliberately delayed read.
   Check returned counts and bytes. Use a bounded timeout for every run.
3. Record transfer time, lock hold time and the second thread's acquisition delay
   with a monotonic clock. Show sample counts, median and p95 over five alternating
   runs per case under flock /tmp/rpxrecomp-bench.lock. Include uncontended cost.
   Require zero incorrect reads, hangs or crashes in five runs for each case.
4. Report whether wait time tracks the injected delay and whether a measurable
   effect remains for warm reads. A synthetic delay establishes mechanism only.
   Make no title performance claim and leave runtime defaults unchanged.

## Chunks

- [x] Trace runtime/ios.cpp, runtime/iosu_ipc.cpp, runtime/ios_fsa.cpp and
  runtime/threads.cpp with concurrency-debugging. Verify ownership at runtime.
- [x] Run a temporary probe outside tracked sources using the repository dev shell
  and optimized host flags. Record exact build and run commands, logs and any
  temporary patch in Progress. Verify counts, payloads and timing controls.
- [x] Check the raw samples, record the decision here and verify git diff --check.
  If warm reads show material contention, propose a separate fix with ordering,
  guest buffer lifetime, close and shutdown tests.

## Progress

- Base 9774e232. Host device dispatch documents runtime lock ownership.
  The read path calls platform::fread_staged inline. Title-level contention is unknown.
  No direct /dev/fsa fixture found in tests.

### Which callers serialize

For recompiled coreinit, `context_syscall` takes the runtime lock before
case 0x20 and releases it on return (runtime/contexts.cpp:1239-1289).
`submit_ipc` calls `ios::submit` inline. An IOCTLV request goes through
`ioctlv_at` and `do_ioctlv` (runtime/ios.cpp:175,282,334) to the device
selected at open. The host `/dev/fsa` handler dispatches ReadFile (0x0F)
to `transfer` (runtime/ios_fsa.cpp:442,505). It holds the lock over both
the file read and the copy into guest memory, in chunks of at most 256 KiB
(runtime/platform.h:53-72). This is distinct from host FS calls in fs.cpp.

The HLE IOS_IoctlvAsync wrapper also acquires the lock (runtime/runtime.h:292).
`run_async` calls the device before queuing completion (runtime/ios.cpp:350-355).
For IOSU host device requests, `outside` drops the IOSU kernel lock and takes
the runtime lock (runtime/iosu_kernel.h:97-108). These are separate entry paths.

The mutex is global (runtime/threads.cpp:31,792-811). Another core can still
execute guest instructions. It waits if it needs that mutex during the read.
Simply unlocking inside transfer would leave a borrowed file exposed to close
and client teardown (runtime/ios_fsa.cpp:271,481-483,496-498). Any change must
also preserve file position, request state and guest buffer lifetime.

### Synthetic results

On a Ryzen 7 7800X3D, a second host thread tried to enter the real scheduler
as soon as the first signaled from inside the lock. The fixture used the
contexts_test harness and called the real `transfer` directly, acquiring the
lock where the caller normally would. It bypassed IPC and device selection.
A linker wrapper asserted lock ownership on each fread and optionally slept
2 ms before the first read. Each positioned read used a warmed temporary file.
The zero-byte control skipped the seek. The free control had no lock holder.

Five rounds alternated forward and reverse order with 200 trials per case per
round. Values are pooled median / nearest-rank p95 in microseconds. Hold spans
the signal through transfer return, excluding mutex entry and unlock. Wait
spans the second thread's sched_enter, including any host wakeup delay. Overlap
counts attempts timestamped before the end of the measured hold.

| Case | Transfer | Hold | Wait | Overlap / 1000 |
| --- | ---: | ---: | ---: | ---: |
| Free | n/a | n/a | 0.020 / 0.030 | n/a |
| Zero bytes | 0.040 / 0.041 | 0.060 / 0.061 | 0.040 / 0.050 | 18 |
| Warm 64 KiB | 4.749 / 8.095 | 4.769 / 8.115 | 7.184 / 10.921 | 993 |
| Warm 1 MiB | 111.432 / 136.860 | 111.452 / 136.880 | 113.421 / 139.947 | 1000 |
| 64 KiB with delay | 2064.341 / 2068.057 | 2064.361 / 2068.077 | 2067.120 / 2071.965 | 1000 |

All 5000 trials completed. Counts, payloads and staged read counts passed.
No locked trial recorded acquisition before the holder finished transfer.
The competing thread usually missed the zero-byte operation. Its wait is
a baseline for a short operation, not a contended mutex handoff cost.

An injected 2 ms sleep added about 2.06 ms of median wait. Even warm reads
showed a size-dependent cost when the attempt coincided with the read.
This deliberately maximizes overlap. It cannot estimate how often that
happens in a title or how much frame time a redesign would recover.
Before changing dispatch, measure naturally overlapping waits per frame,
separating loading and gameplay. Count the union of blocked intervals to
avoid double counting multiple waiters and check the frame critical path.

Local artifacts (outside git) are in
`~/.local/state/rpxrecomp/fsa-9774/actual/`. From there run
`bash build.sh` (optimized PIC build in scripts/shell.sh), then
`flock -w 30 /tmp/rpxrecomp-bench.lock timeout 60s ./bench 200 >raw.csv`.
See bench.patch, run.log, raw.csv and analysis.py. The build omits FSA
device registration to isolate the transfer and does not change repo sources.

### Independent repeats after review

The first five rounds shared one process. Run `bash repeats/run.sh` from
the artifact directory for five fresh processes with independent temporary
files, then `python3 check_repeats.py`. All five exited 0 with empty stderr,
5000 trials each. No acquisition preceded transfer return in any locked case.
Each process alternated the same five rounds. The zero-byte control calls
transfer with count and position flags cleared, so it performs no file I/O.

| Case | Transfer median / p95 (µs) | Hold median / p95 (µs) | Wait median / p95 (µs) |
| --- | ---: | ---: | ---: |
| Free | n/a | n/a | 0.020 / 0.031 |
| Zero bytes | 0.040 / 0.041 | 0.060 / 0.061 | 0.040 / 0.051 |
| Warm 64 KiB | 4.759 / 6.844 | 4.779 / 6.864 | 7.083 / 9.898 |
| Warm 1 MiB | 107.836 / 130.058 | 107.856 / 130.078 | 109.564 / 132.543 |
| 64 KiB with delay | 2064.240 / 2068.348 | 2064.260 / 2068.368 | 2066.945 / 2072.616 |

Per-process median wait ranged from 6.803 to 7.364 µs for warm 64 KiB
and 108.392 to 111.447 µs for warm 1 MiB. The review reproduced the initial
summary from raw data and ran a 125-sample smoke check before these repeats.

## Friction

- The earlier contexts_test executable was absent at the guessed tests/ path.
  The test Makefile places binaries under build/recomp/tests.

- The measurement worker initially missed the plan in the linked checkout.
  Discarded its proxy probe because it used a stand-in mutex and released the
  contender too late. The replacement used the runtime and recorded overlap.
- Including contexts_test.cpp emitted warnings about unnamed namespace linkage
  and the unused renamed main. The probe calls neither that main nor its stress test.

- The first review launch selected the wrong provider. Explicitly selecting
  Claude resolved it. The local build script assumes this worktree path.

## Later

- Validate any observed cost on a representative workload before changing dispatch.
- Fiber default readiness still needs visual comparison and shutdown soak.

## Workload follow-up

Measure natural overlap during launch and later frames before deciding whether
to change filesystem dispatch. Keep all instrumentation, launch inputs and raw
traces outside the committed tree. Check for a repeatable gameplay effect,
separate startup outliers, and compare against an uninstrumented host.

### Method

At 9774e232, build the host with
`scripts/shell.sh make -f runtime/host.mk -j6 JOBS=6`. Use existing ABI 4
workloads offscreen with pthread vehicles and disposable filesystem copies.
The temporary probe recorded monotonic timestamps around host FSA command
dispatch (including the read and copy), after failed trylocks through mutex
acquisition in sched_enter and sched_relock_raw, and at renderer flips.
Every observed FSA command entered with scheduler lock ownership.

Merge simultaneous waiters into a union before intersecting with the union
of FSA spans. Count each nanosecond once and split at frame boundaries.
This measures concurrent wall time. It includes host scheduling delay,
excludes wakeup after the FSA operation, and does not show whether a waiter
was on the frame critical path. It misses other lock sites, condition variable
reacquisition and filesystem paths outside this dispatch.

The local reproduction directory is `~/.local/state/rpxrecomp/fsa-9774/live/`.
The probe is in live.patch and trace.h. Launches use
`flock -w 60 /tmp/rpxrecomp-bench.lock timeout 100s python3 run.py NAME TITLE SECONDS`.
Run `python3 analyze.py mk1 sp1 mk2` and `python3 detail.py mk1 sp1 mk2`
there. Raw event files contain timings, command IDs, frame numbers and draw
counts. The 10-second window starts at probe initialization and includes
time before the first flip. It overlaps the early frame window.

### Friction

The earlier scan-bench script was unavailable. MK8 used scripted A presses
every 45 frames starting at frame 300. Draw counts provide a cross-check
against prior race measurements, without visual confirmation. Splatoon stayed
at 107 draws per frame in the late window. Treat it as a static scene.

### Measurements

All four primary launches exited 0. The order was mk1 (mk8, 56 s), sp1
(splatoon, 62 s), mkbase (unmodified mk8, 56 s) and mk2 (mk8, 56 s).
The baseline averaged 16.980 ms per interval after 10 seconds versus 16.948
and 17.005 ms traced. One baseline cannot resolve small tracing overheads.
Frame counts agreed with spike.py after accounting for the first flip.
verify.py also cross-checks the late overlaps by direct interval comparison.

| Run | First 10 s FSA ms | Of which overlapping ms | Later frames | Mean draws | FSA calls | FSA ms | Overlapping ms |
| --- | ---: | ---: | --- | ---: | ---: | ---: | ---: |
| mk1 | 114.123 | 5.681 | 2200-2499 | 1253 | 4 | 0.150 | 0 |
| mk2 | 117.033 | 5.026 | 2200-2499 | 1204 | 4 | 0.053 | 0 |
| sp1 | 110.394 | 10.911 | 1200-1499 | 107 | 2 | 0.021 | 0 |

The two MK8 race windows each lasted five seconds. Even removing the full
command duration would account directly for less than 0.001 ms per frame
on average. No steady-state case for asynchronous FSA emerged here.

Loading had bursts. From the first flip through frame 2199, mk1 and mk2
recorded 28.616 and 38.526 ms overlap across 48 and 54 intervals respectively.
The busiest intervals by overlap were frame 458 (7.765 ms of 16.114 ms)
and 465 (12.465 ms of 30.784 ms). Splatoon frame 402 had 17.775 ms in
32.644 ms. The respective intervals contained 444, 752 and 1109 commands,
including 98, 151 and 322 reads. No individual command contributed more
than 0.563 ms of overlap in these intervals (spikes.py). Trace the source
of those read/write bursts before choosing an I/O architecture.

### Startup finding

The longest mutex acquisition in each primary trace preceded the first flip
and had zero FSA overlap (mk1 1373 ms, mk2 1309 ms, sp1 1856 ms).
A separate diagnostic build added owner.patch over live.patch and recorded
return addresses for waits and scheduler scopes over 100 ms. In both 13 s
runs (slowMK and slowSP), addr2line on launch/cafe-owner resolved the long
wait to iosu::request entering the runtime via iosu::outside. It coincided
with host_TCLGetInfo after AddrCreate, ending as that host call returned.
A scheduler scope alone can include time parked without the lock.

Adding phases.patch timed the calls directly. In both 13 s launches,
TCLGetInfo reported scheduler ownership before and after prepare_renderer.
The longest wait overlapped that call for 2387 of 2389 ms in phaseMK and
3044 of 3044 ms in phaseSP. The following times are nested, in milliseconds.

| Run | Prepare renderer | Context construction | PipelineArchive::load | Recipes |
| --- | ---: | ---: | ---: | ---: |
| phaseMK | 2531 | 755 | 746 | 724 |
| phaseSP | 3158 | 1564 | 1555 | 1383 |

Run `python3 phase_summary.py phaseMK phaseSP` and
`python3 verify.py mk1 mkbase mk2 sp1 slowMK slowSP phaseMK phaseSP`.
All eight successful launches used the same runner. The original 8 s
diagnostic was rejected before launch because the loading cutoff was 10 s.
A check read an unfinished summary and passed after the run completed.

Startup varied substantially across launches. These spans identify work to
profile, not a predicted speedup. Archive load includes reading, hashing,
decoding and validating stages. Separate those costs and time open_vulkan
before trying to overlap renderer setup with other work. Offscreen mode
requests the Vulkan session on demand. The UI can request it earlier.

## Renderer startup experiment

### Goal and checks

1. Separate archive read, digest, decode and validation time from Vulkan device
   and driver cache work. Check counts, byte sizes and timestamps on both titles.
2. Compare first flip on the same instrumented binary with normal startup,
   early session request, and early request plus parallel archive loading.
   Run twice per mode in opposite orders. Require a successful sampling run,
   a usable archive and a matching archive path for each parallel launch.
3. Check whether parallel loading helps with the normal on-demand session
   policy. Remove the temporary code and rebuild the original host.

### Method

Local artifacts are under `~/.local/state/rpxrecomp/fsa-9774/startup/`.
Apply probe.patch at the repo root and build with
`scripts/shell.sh make -f runtime/host.mk -j4 JOBS=4`. Run series.sh from
the artifact directory. For the separate on-demand check apply late.patch
over the probe, rebuild and run late.sh. Use extract.py for results.csv.
The runner uses the same offscreen ABI 4 bundles as above with fresh
disposable filesystem copies, warm caches, pthreads, ten-second deadlines,
frame stats and serialized launches. First flip is measured by spike.py
from before host spawn to receipt of the first frame log.

The normal CLI requests a session on first use. The early variant uses the
display loop's existing UI request path for a direct launch. The parallel
variant resolves the title-specific archive after device features are known,
before reading the Vulkan driver cache. A worker loads and checks it using
the existing loader. The renderer joins the worker before consuming recipes
and checks the archive path. The worker never creates Vulkan objects.

This probe is specific to single-title launches. A production implementation
would need explicit ownership across device initialization failure, title
switches, cache invalidation and shutdown. The library UI can initialize its
device before a title is selected. These measurements cannot establish a
gain for that path.

### Results

All 12 primary samples completed. MK8 ran normal, early, then early plus
parallel. Splatoon ran the reverse order, then both sequences were reversed.
First flip in ms, with both observations shown in chronological order per mode:

| Title | Normal | Early session | Early session plus parallel archive | Mean saving vs normal |
| --- | ---: | ---: | ---: | ---: |
| MK8 | 2301, 1924 | 1941, 1792 | 1456, 1618 | 575.5 ms (27.2%) |
| Splatoon | 2647, 2551 | 2581, 2563 | 1909, 1825 | 732 ms (28.2%) |

The largest spread was 377 ms between normal MK8 launches. Each combined
launch still beat both normal launches for its title. These are observations
on a single machine with a small sample and variable desktop load.

Mean normal timings in ms follow. The driver cache phases are nested in
device construction, which is nested in session creation. Recipe archive
loading follows session creation in normal mode.

| Phase | MK8 | Splatoon |
| --- | ---: | ---: |
| Display session | 933.45 | 812.82 |
| Vulkan device | 690.40 | 575.17 |
| Driver cache path and read | 44.93 | 17.50 |
| Create Vulkan pipeline cache | 401.20 | 375.51 |
| Driver cache change-detection hash | 117.28 | 112.64 |
| Recipe archive total | 368.56 | 818.26 |
| Open, allocate and read archive | 14.56 | 34.54 |
| Hash archive payload | 150.40 | 328.67 |
| Hash individual stages | 148.18 | 327.36 |
| Decode vertex and fragment stages | 25.95 | 55.71 |
| Explicit stage and recipe validity checks | 0.04 | 0.07 |
| Remaining archive work including recipe construction | 29.44 | 71.91 |

The two archive hashing steps account for about 80% of archive time.
Validation here counts explicit valid_spirv and valid_recipe calls only.
Decoder bounds checks stay in the decode and remaining work measurements.
The parallel runs retained all checks. The MK8 archive was ready by the
time the renderer joined the worker in both early launches. Splatoon still
waited 145 and 102 ms at the join.

### Isolating parallel archive loading

The follow-up kept session creation on demand. In one pair per title,
MK8 went from 1992 to 1544 ms (448 ms saved, parallel launch first).
Splatoon went from 2639 to 2050 ms (589 ms saved, normal launch first).
Archive work overlapped the driver cache interval by 385 and 576 ms
respectively. These four launches used the same second build. All 16
sampling runs succeeded, with the same archive size and recipe count per
title (724 and 1383), no path mismatches and frames after six seconds.
Use check.py after extract.py to separate the two batches.

Prioritize a scoped asynchronous archive load for direct launches. Preserve
the on-demand session and synchronous fallback. Recheck with a selected
library title, cold and absent caches, device failures, and repeated exits
before considering a default change. No visual or shutdown parity claim
follows from timed sampling. No production code was retained.

### Friction

An analysis pass reached a new run directory before stats.json existed.
The extractor now skips incomplete launches and check.py requires all 16.

## Implementation: on-demand archive prefetch

Goal: overlap recipe loading with driver cache creation when a renderer
requests a new device. Preserve lazy session creation and pre-existing UI
sessions. Carry only a title ID and an owned archive path into startup.

### Done criteria and chunks

- [x] Device and display: pass an optional startup callback from open_vulkan
  to the device after feature selection. Build with scripts/shell.sh make
  -f runtime/host.mk -j4 JOBS=4 and link the standalone display test.
- [x] Renderer and prewarm: consume the result once for the matching archive.
  Preserve the normal loader, cache checks and synchronous fallback. Verify
  cold, warm, corrupt, mismatched and abandoned loads using the synthetic
  Vulkan raster fixture and tests/gx2_vk_prewarm_test.py.
- [ ] Check the final host against the baseline with reversed direct launches,
  check shutdown and device failure paths, and review the diff independently.
  UI visual parity remains manual. No change to eager session policy.

### Progress and verification

- c18bcfa6 added device-owned prefetch and synchronous fallback. 094f72f6
  extended tests. Both received independent review with no blocking findings.
- Host, raster fixture and standalone display fixture built. The prewarm suite
  passed with warm, missing, disabled, truncated and digest-damaged caches.
  The cache fixture consumes once and discards a title 1 job for title 2.
  Tests abandon a job at teardown and throw during device initialization after
  starting a load. Both display_test and display_test stop passed with zero
  Vulkan validation warnings or errors. No Windows, non-x86 or UI visual checks.
- Local logs and commands are in `~/.local/state/rpxrecomp/fsa-9774/impl/`
  (check.sh, final.log, synthetic.sh, bench.inc and synthetic.log).
  An external fixture linked the final Vulkan test objects and loaded 32
  synthetic recipes with 60 MiB of stage data. Four reversed pairs measured
  from open_vulkan to both device and archive readiness. Serial mean was
  691.949 ms, parallel 465.126 ms. All eight launches passed payload and
  hash-presence checks. The fixture did not submit synthetic shaders to Vulkan.
  This measures overlap, not first frame or gameplay speed.

### Friction and remaining checks

- The first build worker did not retain logs. The logged rerun hit a compiler
  scratch quota under /tmp. Setting TMPDIR on the workspace disk fixed it.
- The old ABI 4 benchmark worktree was gone. The title runner stopped before
  launch, and the other installed benchmark bundles checked were ABI 3.
  The final host first-flip comparison remains open. Earlier title results
  are prototype measurements only.
- A mismatched job can take time to join before fallback. Check portability
  of atomic shared pointers on older C++20 toolchains when testing other hosts.
