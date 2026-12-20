# Milestone 2B core fibers

## Goal and checks

1. Opt in with RECOMP_FIBERS=1 on Linux x86-64. Keep pthreads for other hosts,
   active shadow stacks and HLE. Build with make host and make test-core.
2. Stress handoff, migration, guest jumps, FP state and shutdown in contexts_test.
3. Compare two titles under flock /tmp/rpxrecomp-bench.lock with scripts/spike.py.

## Chunks and progress

- [x] Fiber-aware ABI (`RECOMP_ABI_VERSION` 4): gives generated code and the
  runtime a common continuation and per-fiber jump records. Rebuild bundles for
  ABI 4. The manifest and loader both use `RECOMP_ABI_VERSION`.
- [x] Three-core carriers: dispatches on three permanent scheduler stacks per
  process and reports handovers and Linux process CPU alongside guest CPU in
  frame stats.
- [x] Multi-process migration stress test: exercises two concurrent processes with
  three carriers each. Passed ten consecutive runs each with GCC and Clang at
  `-O2 -fPIC`, alongside the existing pthread vehicle, threads and `make test-core`
  suites.
- [x] Fiber backtrace termination: terminates unwinding at the bottom of each
  fiber stack. Passed ten GCC and ten Clang runs with the backtrace assertion,
  and linked the host with `make host`.
- [x] Multi-title A/B measurements (Settings, Menu, MK8, Splatoon) and review
  hardening (two-phase carrier-exit TLS barrier, fiber-aware `on_render_thread`
  in HLE GX2, and `-O2 -fPIC` test gate).

## Design

OSSaveContext and interrupt entry already delimit every resumable stack.
Each vehicle reserves 256 MiB with a low guard page. SysV continuations save
RBX, RBP, R12-R15, RSP, the return PC, MXCSR and x87 control. Restore reapplies
guest FPSCR. Both generated guest jumps and host save points use this path
on fibers. HLE and pthread vehicles keep libc jump buffers.

Each core's running pointer is its inbox. While holding the runtime lock,
hand_over updates ownership and returns to the current carrier's scheduler.
Another carrier cannot observe the outgoing stack until the scheduler has
left it. The scheduler releases the lock before guest execution. A parked
fiber has no host waiter. Blocking calls still occupy the guest core and
retain the existing sc_wait and IdlePoll deadlines. On exit, the last
carrier clears the maps and frees every stack from its permanent stack,
then wakes process reclamation.

PPCContext carries the jump records and host function through a fiber pointer.
GX2 display-list recording, socket error and wait accounting follow the same
vehicle. Carrier accessors keep TLS addresses out of migrating frames.
Process and memory bindings are constant across a process's three carriers.
The wait node, mutex ownership, pause participation, crash stack and timer
belong to the carrier. The stub lookup is consumed before any suspension.
HLE thread, stop and interrupt-depth fields stay unused on carriers.

## Stress

Run make -C tests ../build/recomp/tests/contexts_test followed by
build/recomp/tests/contexts_test. For the migration regression, also build in
a fresh BUILD directory with CXXFLAGS='-O2 -fPIC -g -std=c++20 -Wall -I../runtime'.
Each process runs 20,000 event interrupts. The callback saves a context,
deliberately writes a stale FPSCR into guest memory and calls SwitchStack.
Every fourth pick forces the other context onto a different carrier. The
scheduler loads the saved context, which checks rounding, fiber identity and
host callback restoration, then jumps through an explicit guest setjmp and
an outer landing pad. Both processes start paused and exit with blocked,
parked and idle stacks. The forced picks are synthetic.

## Quick A/B measurements

One pthread launch then one fiber launch per title, same ABI 4 bundle and host,
SDL_VIDEO_DRIVER=offscreen and a disposable NAND, no concurrent local build.
Each run used scripts/spike.py --seconds 20 --loading 10 with the entire group
under flock /tmp/rpxrecomp-bench.lock. Change RECOMP_FIBERS from 0 to 1.
Settings used GCC 16.2 generated C. MK8 used the experimental LLVM backend
with Clang 23.1.5. Both used O2 and x86-64-v3. The table shows the last ten
seconds of each launch, with time in ms per frame. Handovers count hand_over
calls across the process. Process CPU includes all host threads.

| Title | Mode | Frames | Handovers/frame | Guest CPU | Process CPU | Wall interval |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Settings | pthread | 540 | 97.359 | 4.625 | 6.609 | 18.642 |
| Settings | fiber | 560 | 95.964 | 3.632 | 5.478 | 17.976 |
| MK8 | pthread | 573 | 125.075 | 3.385 | 5.136 | 17.510 |
| MK8 | fiber | 590 | 123.997 | 2.483 | 4.154 | 17.005 |

Guest CPU fell by 0.993 and 0.902 ms/frame respectively. Process CPU fell by
1.131 and 0.982 ms/frame. All four steady windows had zero cold stages. The
runs sampled startup scenes in fixed order with different frame counts. Wall
interval tracked vsync, and desktop load varied. These are preliminary results.
Local JSON and stderr are in build/results/{set,mk8}-{0,1}.{json,log}.
The timeline does not attribute time to FSA or separate lock stalls from I/O.

Follow-up serialized alternating A/B pairs (two reversed pairs per title, ABI 4
LLVM bundles, 12/12 runs exited 0, same host binary toggling `RECOMP_FIBERS`
0 vs 1):

| Title (frame window) | Mode | Handovers/frame | Guest CPU ms | Process CPU ms |
| --- | --- | ---: | ---: | ---: |
| Wii U Menu (1200-1499) | pthread | 106.967 | 7.859 | 14.442 |
| Wii U Menu (1200-1499) | fiber | 106.707 | 6.947 (-0.913) | 13.266 (-1.176) |
| MK8 race (2200-2499) | pthread | 148.370 | 8.347 | 17.508 |
| MK8 race (2200-2499) | fiber | 148.517 | 7.378 (-0.969) | 16.698 (-0.810) |
| Splatoon (1200-1499) | pthread | 125.023 | 10.900 | 18.900 |
| Splatoon (1200-1499) | fiber | 123.683 | 9.965 (-0.935) | 18.015 (-0.885) |

## Friction

The first optimized PIC regression aborted in self after migration. GCC
reused the old carrier's TLS address. A separate non-inlined lookup fixed
the reproducer. Initial builds also caught a syscall namespace collision
and missing declarations for the test's C bundle helpers.

An early nine-second Settings smoke run under build load timed out before
first flip. During shutdown it read unmapped guest address 0x30 in fn_02091378.
A second fault while reporting that crash reproduced with backtrace() on a
fresh fiber. Zero sentinel words and an empty frame chain fixed the walk.
The original guest fault remains unexplained. Both 25-second follow-ups
produced frames and completed guest shutdown, and all four timed launches
produced samples without a reported crash.

Overlapping bundle compiles drove up desktop load. Stopped Menu and Splatoon,
verified both compiler groups ended and limited the last host build to four jobs.

## Later

- Before flipping `RECOMP_FIBERS` on by default: run a pthread vs fiber rendered
  screenshot comparison (`shot_diff`) and a 50+ launch shutdown soak across both
  modes (the two-phase `running_carriers`/`carriers` exit barrier now prevents a
  non-last carrier from releasing its TLS while another carrier still runs a
  migrating fiber).
- Check synchronous FSA stalls with a trace that attributes lock hold time.
- Exercise active CET and non-Linux fallback on matching hosts.
