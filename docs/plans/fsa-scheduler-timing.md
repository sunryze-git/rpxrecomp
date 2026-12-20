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
