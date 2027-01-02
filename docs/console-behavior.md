# Console behavior

[Known limits](limits.md) / [Architecture](architecture.md)

What a Wii U does where the host has to imitate its timing, order and memory layout, how we know it, and how our code
differs. Use this page to check a change to file requests, timers, threads, audio, video timing or texture tiling against
the console.

| Behavior | Console | Ours | Evidence |
|---|---|---|---|
| [File requests](#file-requests) | A read takes milliseconds and leaves the core free | Dispatched on a host worker thread; completes in tens of microseconds | Measured, SD card only |
| [Thread order](#thread-order) | By priority, then first come first served | Same | Measured |
| [Thread wake-up](#thread-wake-up) | 4 to 5 us on an idle core | 8 to 16 us, milliseconds on a loaded PC | Measured |
| [Display rate](#display-rate) | 59.94 Hz | 60000/1001 Hz by default | Console measured |
| [Audio frames](#audio-frames) | 3 ms | 3 ms, adjusted by up to 10% | Measured |
| [Sleeps and alarms](#sleeps-and-alarms) | About 3 us late | About 70 us late | Measured |
| [GamePad samples](#gamepad-samples) | Usually 3 per frame at 60 Hz, up to 16 | Held input every 5 ms, up to 16 | Measured |
| [GPU completion](#gpu-completion) | Not known | Up to two submissions reported early | None |
| [Free space and quotas](#free-space-and-quotas) | Not known | Fixed values | None |
| [Volume tiling](#volume-tiling) | Four slices per tile in modes 3 and 7 | Same | Measured |
| [Single-precision results](#single-precision-results) | Fused operations round once, then negate | Same, except near the smallest normal number with NI set | Measured |
| [IOSU threads](#iosu-threads) | By priority | By priority, switching only at system calls | Notes in our code |

## How the numbers were measured

"Measured" means, except for [volume tiling](#volume-tiling), [GamePad samples](#gamepad-samples) and
[single-precision results](#single-precision-results), that `tests/homebrew/cafe_behavior.c` ran on a retail Wii
U on 2026-12-25. Results are the range over four runs: two with log version 3 and two with version 4. The file results
come only from the two with version 4, because no GamePad was paired and version 3 stops without one. "Not known" means
that nobody has measured it.

Our numbers are the range over three runs of version 4 on a Ryzen 7 7800X3D, with recompiled coreinit, no window and SDL's
dummy audio device. The load average was 12 to 13 on 16 hardware threads, so an idle PC may do better.

The program is small and leaves most of the console idle. A busy game can see longer times than these.

To repeat a comparison, collect the output of one run here and at least two on a console, then:

```sh
python3 tests/behavior/compare.py HOST_LOG CONSOLE_LOG CONSOLE_LOG
```

## File requests

The file was on the SD card. **Internal storage, USB storage and discs have not been measured.**

| Median | Console | Ours (pre-worker, 2026-12-25) |
|---|---|---|
| Open a file | 2.6 to 2.7 ms | 0.008 ms |
| Read 4 KiB | 1.2 ms | 0.005 ms (~0.026 ms after worker change) |
| Read 64 KiB | 3.9 to 4.0 ms | 0.009 to 0.010 ms |
| Read 1 MiB | 46.4 ms | 0.08 ms |
| Request that reads nothing from the card | 0.09 to 0.10 ms | 0.004 ms |

- **Core:** while a thread waits for a read, a lower-priority thread of the same core gets 99% of the time it gets alone.
  Since commit `132749f0`, `/dev/fsa` requests run on a per-process host worker thread rather than blocking the calling
  core inside `submit_ipc`.
- **Async calls:** on the console the call returns after 0.17 ms and the callback follows when the read is done. With
  the host worker thread (`132749f0`), the async call returns and the callback arrives afterward via an interrupt, though
  fast host reads still finish orders of magnitude sooner than the console's SD card.
- **Order:** four async reads of 256, 4, 256 and 4 KiB were started without waiting. Their callbacks always came in the
  order the reads were started, in 16 rounds with one client and 16 with two clients taking turns. The first
  callback always arrived after the program had begun to submit the fourth read. This is the order a program sees. It does
  not show whether the storage works on several reads at once. All requests had the same priority and used the same file.

Our code: `submit_ipc` in `runtime/contexts.cpp` and `runtime/ios_fsa.cpp`. A title can depend on the time a read takes
([#169](https://github.com/sunryze-git/rpxrecomp/issues/169)).

## Thread order

These results are the same on both sides. Titles that setup builds with the system libraries run the console's own
scheduler from the recompiled coreinit.

- Events, semaphores, mutexes and thread queues wake waiting threads by priority. Threads of equal priority wake in the
  order they began to wait.
- Priority inheritance works: a low-priority thread that holds a mutex a high-priority thread waits for ran ahead of a
  medium-priority one.
- Two busy threads of equal priority took turns only after `OSSetThreadRunQuantum` gave them a time slice.
- A thread that becomes ready takes the core from one with a lower priority. The time until it runs:

| Made ready by | Console | Ours |
|---|---|---|
| A thread of the same core | 2.3 to 2.5 us | 1.9 to 2.0 us |
| An alarm | 1.9 to 2.1 us | 11 to 14 us |
| A thread of another core | 4.1 to 4.3 us | 2.0 to 14 us |

Our code takes a core away only at the end of a loop pass or when interrupts are enabled again (`ppc_interrupt` in
`runtime/contexts.cpp`).

## Thread wake-up

A thread on one core wakes a thread that waits on another, idle core, then keeps running. 200 wakes per method and run:

| Method | Console, median | Console, slowest | Ours, median | Ours, slowest |
|---|---|---|---|---|
| `OSResumeThread` | 4.3 to 4.4 us | 16 us | 15 to 16 us | 28 us |
| `OSSignalSemaphore` | 4.4 us | 5.9 us | 7.6 to 16 us | 23 us |
| `OSSendMessage` | 4.7 us | 9.1 us | 12 to 16 us | 31 us |
| `OSSignalEvent` | 4.3 to 4.4 us | 8.9 us | 15 to 16 us | 23 us |

- The waking call takes 0.7 to 0.8 us on the console (median), so the waking thread nearly always gets on first. In 1 of
  3,200 wakes the woken thread read the clock before it.
- On a loaded PC our delay grows a lot. At load averages of 27 to 29, medians reached 2.2 ms with 12 CPUs and 5.7 ms with
  two. A title in which one core waits for another only by being slower can break there
  ([#250](https://github.com/sunryze-git/rpxrecomp/issues/250)).

## Display rate

Over 600 vsyncs the console averaged 16.683326 ms on each of four runs. Its TV mode was not recorded.
The old host average was 16.666658 ms ([#279](https://github.com/sunryze-git/rpxrecomp/issues/279)).

AVM now schedules both outputs at 60000/1001 Hz. It carries fractional nanoseconds between deadlines.
On a screen that reports 60.00 Hz, live play uses 60 Hz to avoid repeating a frame about every 17 seconds.
That makes a frame-counted game run 0.1% fast there. The audio mixer keeps its own 3 ms deadlines.

The frame clock ignores the monitor. A capture at frame 60,000 now lands at 1,001 seconds.
Set `RECOMP_REFRESH_HZ=60` for the old timestamps. Whole-Hz overrides also apply to live play.

## Audio frames

| | Console | Ours |
|---|---|---|
| Mean time between frames | 3.000 ms | 2.960 to 2.961 ms |
| Shortest and longest | 2.98 to 3.02 ms | 2.67 to 3.09 ms |

- The AX thread runs at priority 14 on the core that called `AXInit`, on both sides.
- Ours aims for a 10% shorter frame while the host's audio queue is low, a 10% longer one while it is too full, and makes
  up at most four frames after a stall (`audio_thread` in `runtime/audio.cpp`).
- Our mean is 1.3% fast here with SDL's dummy device. It has not been measured with a real audio device.

## Sleeps and alarms

| Requested | Console, late by (median) | Ours, late by (median) |
|---|---|---|
| Sleep 0.1 ms | 2.5 to 2.6 us | 66 to 67 us |
| Sleep 1 ms | 2.6 to 2.7 us | 67 us |
| Sleep 5 ms | 2.7 to 2.8 us | 72 to 73 us |
| Sleep 16.667 ms | 2.9 to 3.0 us | 73 to 76 us |

A repeating 1 ms alarm keeps its rate on both sides. One interval lasts 0.99 to 1.01 ms on the console and up to 1.08 ms
here. Our code: `timer_main` in `runtime/contexts.cpp`.

## GamePad samples

On 2026-12-28 the vpad-timing homebrew probe polled a connected GamePad every 500 us on a Wii U.
Three two-second runs gave median gaps of 5.56 ms between successful reads, with occasional gaps up to
82 ms. After waiting 16.667 ms, 52 of 60 reads returned three samples. After 200 ms all ten returned
16, even with room for 32. Requesting one sample emptied the queue. Requesting zero left it intact.
Without a paired GamePad the earlier console test saw `VPAD_READ_INVALID_CONTROLLER` on every read.

Our live input in `runtime/input.cpp` approximates a held GamePad at 5 ms intervals. A late read repeats the
previous snapshot for up to 15 missed samples and ends with the current one. When more were missed, the previous
snapshot is older than all 16 samples, so the 15 repeats show the current sticks, motion and touch, and only the
buttons held both before and after the pause. Presses, releases and the change in acceleration are always in the newest
sample. We cannot reconstruct input changes between host snapshots, and have not measured where a real change during a
pause appears.

## GPU completion

Not known: how long the console's GPU takes to report finished work.

Ours reports up to two submissions as finished before the host GPU has run them, in performance mode
(`kMaxSpeculativeSubmissions` in `runtime/latte_tcl.cpp`). A title that picks its resolution from GPU time can choose
another one than on the console.

## Free space and quotas

Not known: which values titles see on a console, and what they do when a quota is full.

Ours reports 23 GiB free for file systems (`kInternalFreeBytes` in `runtime/fs.h`), and quotas never fill. The host's
`SAVEGetFreeSpaceSize` reports 256 MiB (`runtime/fs.cpp`).

## Volume tiling

Measured with the `tex_tiling` suite of `tests/conformance/gen_tex.py` in one run on a retail Wii U on 2026-12-25. Every
element of a volume held its own byte offset, and point sampling showed where the console finds each texel.

- **Thick tiles:** in tile modes 3 and 7 a tile is 8x8x4. It holds its four slices one after the other, each in the
  order of a thin tile. The next tile of the row follows after all four.
- **Bank rotation:** in mode 7 the banks rotate every four slices, not every slice.
- **Split tiles:** at 128 bits per texel a mode 7 tile has 4 KiB and is split into two halves of two slices. The console
  places the second half where the next four slices have their first. In a volume of 8 slices, slices 2 and 3 read
  the same bytes as slices 4 and 5, and the last quarter of the allocation is never read.

The suite has 30 cases: 8, 32 and 128 bits per texel, modes 2, 3, 4 and 7, volumes of 64x32 with 8 or 16 slices, three
swizzles at 32 bits, and mip levels 0 to 2 at 32 bits.

**Checked in emulation.** The original GX2 and AddrLib code confirms the address rules for 16 and 64 bits,
BC blocks, depth order and array slices. Modes 8 through 11 and 14 through 15 swap banks and align pitch to
at least the bank-swap width. Modes 12 through 15 rotate by one bank/pipe position per slice group. GX2 sizes
depth surfaces as thin and lowers macro thick modes (7, 11, 13, 15) to thin for 128-bit elements, including
BC2, BC3 and BC5. An explicit mode stays in the descriptor. For mode 7 texture reads at 128 bits we follow the
console's split tiles even though AddrLib computes a contiguous tile.

**Three-component formats** ([#296](https://github.com/sunryze-git/rpxrecomp/issues/296)). AddrLib sizes 24, 48
and 96-bit texels as three 8, 16 or 32-bit elements. Pitch counts components. The host addresses component
`c` at `3*x + c`, so a texel can span tiles without overwriting its neighbors. This is inferred from the allocation.
Matching the emulated GX2 CPU path, `GX2CopySurface` skips CPU copies for 24, 48 and 96-bit formats when either
surface is linear special; GPU sampling and the console blitter's behavior still need hardware tests.

**Still unmeasured on hardware.** The cases outside the console suite include drawing and copying to thick surfaces.
Where slices share bytes, the host stores drawn layers in ascending slice order.

Our code: `slice_group` and `for_each_element` in `runtime/gx2_surface.cpp`, and `tiling_glsl` in
`runtime/gx2_shader_vk.cpp`. `tests/console_tiling.h` holds a digest of the console's texels for each case, which
`surface_test` checks for the CPU path and `gx2_vk_raster_test tiling-parity` for the GPU kernel.

## Single-precision results

A program ran `fmadds`, `fmsubs`, `fnmadds`, `fnmsubs`, `fmuls`, `fadds`, `fsubs`, `fdivs`, `ps_madd`, `ps_mul` and
`ps_add` on 4096 triples of singles on a retail Wii U on 2027-01-02, once in each of the four rounding modes with
FPSCR[NI] clear and set. The triples aim at halfway cases, the smallest normal number, denormals, infinities and NaNs.

- **Fused operations round once.** A double result that is rounded again differs where it lands halfway between two singles.
- **The negated forms negate what they have rounded**, so rounding up gives the lower neighbor of the negated sum.
- **NI flushes results, not operands.** A result is flushed if it is below the smallest normal number before rounding.
- **Paired instructions** gave the same results as the scalar ones: `ps_madd` in both lanes, and `ps_mul` and `ps_add` in
  the first one, the only one read. That the other paired instructions do so too is inferred.

Ours gives the same, with one exception: x86-64 flushes after rounding. With NI set, a result just below the smallest
normal number can round up to it there, where the console gives zero. Which NaN an operation returns was not compared.

`tests/console_singles.h` holds 16 of the triples with their results. `check-ppc-diff`, `check-ppc-interpreter` and
`cargo test` compare our code with them.

## IOSU threads

Notes in our code say that the console's IOSU kernel runs the ready thread with the highest priority. No test covers it,
since a program cannot see IOSU's threads.

Ours runs one IOSU thread at a time and switches at its system calls (`runtime/iosu.cpp`). A request from the PowerPC side
that makes a higher-priority thread ready takes effect at the next one.
