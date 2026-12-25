# Console accuracy

**Goal:** know how close rpxrecomp is to a Wii U, in numbers where possible, and keep a short reference of
console behavior that a maintainer can read, check and explain.

Status: the texture fix (#243), the tests, the runs on a Wii U and the [reference page](../console-behavior.md) are done.
The plan for file timing is open. Runtime changes to timing need their own plan.

## Graphics score

Main at `615cb069`, Mesa 26.3.2, both shader emitters, 43 suites, 3,473 scored cases (`tex_risky:29` excluded).
A case passes only if every sample of it passes on every driver and emitter in the row.

| Drivers | Build | Exact | Equivalent | Pass | Review | Mismatch |
|---|---|---:|---:|---:|---:|---:|
| RADV | gate-v30 (`688e9d9`, never merged) | 3,117 | 115 | 3,232 | 15 | 226 |
| RADV | clean-final (`5198d0b`, 2026-12-15) | 2,787 | 261 | 3,048 | 39 | 386 |
| RADV | **main** | 2,784 | 261 | **3,045 (87.7%)** | 39 | 389 |
| RADV and lavapipe | gate-v30 | 3,018 | 166 | 3,184 | 30 | 259 |
| RADV and lavapipe | clean-final | 2,393 | 584 | 2,977 | 54 | 442 |
| RADV and lavapipe | **main** | 2,390 | 584 | **2,974 (85.6%)** | 54 | 445 |

Main at `32f2ddff` with the `SAMPLE_LZ` fix, scored on 2026-12-25 on the other two GPUs, both emitters:

| Drivers | Build | Exact | Equivalent | Pass | Review | Mismatch |
|---|---|---:|---:|---:|---:|---:|
| ANV, UHD 630, Mesa 26.1.8 | clean-final and **main with the fix** | 2,750 | 270 | **3,020 (87.0%)** | 39 | 414 |
| Turnip, Adreno 750, Mesa 27.0.0-devel | clean-final and **main with the fix** | 2,690 | 340 | **3,030 (87.2%)** | 39 | 404 |

No verdict changed on either driver. `tex_filter` 183, 186 and 189 are exact on both.

"Equivalent" means inside the numeric limits in `tests/conformance/functional.py`.

- The 2,945 of gate-v30 counted exact matches on four drivers. On these two it had 3,018. That renderer emulated
  more of Latte. The emulation was dropped the same day, before the work was merged, and pipeline counts fell by
  more than half. So main has to be compared with clean-final.
- Since clean-final, main gained no case and lost three: `tex_filter` 183, 186 and 189 (see Texture fix).

## Behavior map

Host code decides these. Rows 1 to 13 are ranked by what a game would notice. Row 14 was found later.
Evidence: **console** (measured), **public**, **notes** (an address an earlier contributor recorded in our code), **none**.
Titles that setup builds with the system libraries use the recompiled coreinit, so the console's own scheduler,
mutexes and events run there. The host coreinit serves only bundles built without `--coreinit all`. It lacks calls
that current homebrew needs at startup (`FSAMount`, `ProcUIInitEx`), so the behavior test cannot run there.

| # | Behavior | What we do | Evidence for the console | If it is wrong | Test |
|---|---|---|---|---|---|
| 1 | File requests | `/dev/fsa` reads the host file inside the system call. The calling core is held until then, and the answer is ready at once (`runtime/contexts.cpp` `submit_ipc`, `runtime/ios_fsa.cpp`) | console, SD card only | Threads that rely on a read taking time run in another order: Pikmin 3's movie (#169) | `fs_*`, `read_*` (#260) |
| 2 | Interrupts and preemption, recompiled coreinit | An alarm, IPC answer or reschedule reaches a running thread at its next loop back-edge, or when interrupts are enabled again (`ppc_interrupt`) | console | Late audio or input threads, races | `preempt_*`, `equal_*`, `wake_*`, `mutex_inheritance` |
| 3 | Display rate | Vsync at 60.000 Hz (`runtime/avm.cpp`) | console: 59.94 Hz | Video and audio of a movie drift by 0.1%, 3.6 s an hour | `vsync_rate` |
| 4 | GPU completion times | In performance mode, up to 2 submissions count as finished before the GPU ran them (`runtime/latte_tcl.cpp`) | none | Titles that scale their resolution by GPU time choose another one | Later |
| 5 | Audio frame timing | 3 ms frames, each up to 10% early or late to keep the host's queue full, and up to 4 made up after a stall (`runtime/audio.cpp`) | console: period, regularity, priority 14. Notes: order | Software mixers run out of time, music drifts from the game | `audio_*` |
| 6 | Alarms and sleeps | A host thread waits for the earliest deadline and flags the core (`timer_main`) | console | Frame pacing by sleep is uneven | `sleep_*`, `alarm_1ms_*` |
| 7 | GamePad samples | Each `VPADRead` returns one new sample (`runtime/input.cpp`) | none: no GamePad was paired | Games that count samples, or read faster than they arrive, see other input | `pad_*` |
| 8 | Save limits and free space | 23 GiB free always (the host's `SAVEGetFreeSpaceSize`: 256 MiB), quotas never fill, no owners or modes (`runtime/fs.h`, `runtime/ios_fsa.cpp`) | size: console. Free space: a placeholder | "Not enough space" never appears | Later |
| 9 | IOSU scheduling | One ARM thread at a time, switching at system calls (`runtime/iosu.cpp`) | notes | Slow answers from MCP or ACP, no wrong ones known | Later |
| 10 | Title load time | No added wait: a title starts as soon as the host has loaded it | none | How long the launch picture shows, and when the Menu's launch sound fades | none |
| 11 | Locked cache DMA and data cache | DMA ends inside the call, and memory is always coherent | notes | Nothing for correct programs | none |
| 12 | BOSS, NIM and camera services | Requests succeed with zeros, or the device is absent (`runtime/ios_offline.cpp`, `ios_nodev.cpp`) | notes | Online and camera features | none |
| 13 | Threads with the host coreinit | No preemption except for the audio thread, no time slices. Events wake by priority. Semaphores, mutexes and queues go to whichever host thread is first (`runtime/threads.cpp`) | public: decaf and Cemu preempt, decaf orders mutexes by priority, and they disagree on slices | Only bundles that setup never builds | none |
| 14 | CPU reads of drawn images | A CPU read does not copy them back. The renderer stores them only when it needs the bytes itself. `Resources::store_surface` could do it, but only tests call it (`runtime/gx2_vk_resources.cpp`, #244) | console: the recorded suites are read this way | Screenshots, thumbnails or effects made by the CPU show old memory. No title is known to be hit | `gx2_conformance.rpx`, by hand |

## Console test

`tests/homebrew/cafe_behavior.c` runs unchanged on both sides and only prints numbers.
`tests/behavior/compare.py` compares one host run with two or more console runs. It fails on a
different order or answer, on a time that leaves the console's range by more than the limit in its `LIMITS`, and on an
answer that changed between console runs. It refuses logs with a missing, repeated or malformed result.

Results on this PC, recompiled coreinit, runs 3 to 5 on 2026-12-24, load average 7.6, 3.4 and 1.1:

- Wake order is by priority and first come first served inside one. Priority inheritance and time slices work.
- A higher-priority thread takes the core after 2 to 9 us, or 3 to 18 us from another core.
- Sleeps end 63 to 91 us late (medians). Vsync is 16.667 ms.
- Audio frames come every 2.961 ms on average instead of 3 ms, 1.3% fast, with SDL's dummy audio device.
- A 4 KiB read takes about 5 us, a 1 MiB read about 0.08 ms (medians). No other thread of the core runs meanwhile, and an
  asynchronous read has finished before the call returns.
- A GamePad sample is new on each read. The test reads every 0.5 ms.

`idle_core_*` has a thread wake one that waits on core 2, by resume, semaphore, message and event, 200 times each, and
stay busy on its own core for up to 10 ms. It gives the time from just before that call to the woken thread's first look at
the clock, and how often that look came before the waker's own one after its call. A title whose threads load files on two
cores can depend on this (#250).

`read_order_*` starts four reads (256 KiB, 4 KiB, 256 KiB, 4 KiB) without waiting for any, through one client and through
two that take turns, and gives the order of their callbacks in each of 8 rounds. A program sees no more than that: the
storage may finish them in another order. `overlapped` counts the rounds in which the first read was not done when the
last one had started. Without that the order says nothing.

On the Wii U it takes about 22 seconds from `START` to `DONE` and then returns to the menu. It creates
threads, plays silence, shows an empty screen, reads the GamePad and reads one file of random bytes on the SD card (46
MiB or more). It writes nothing, neither to the SD card nor to system storage. A failed call, or a thread or callback
that has not come after about 10 seconds, prints an error and ends the run. A system call that never returns, such as
a file read or a wait for vsync, has no limit.

The same visit can run one new graphics suite, `tex_tiling` (30 cases, 7 MiB of results on the SD card).
It fills tiled volumes with their own byte offsets and reads them with the console's sampler, for tile modes 2, 3, 4
and 7, 8 to 128 bpp, mip levels and swizzles. The recorded suites have no thick-tiled texture, and a code audit found
that we address those (modes 3 and 7) as thin ones. The suite shows it: on this PC mode 3 gives the same addresses as
mode 2, and mode 7 the same as mode 4 except at 8 bpp, on RADV and lavapipe. On the Wii U, all 15 cases of modes 2 and 4
equal ours in every texel, and all 15 of modes 3 and 7 differ (#277).

Limit: the SD card is not the internal storage or a disc. Latency from those needs a second test that reads a
file of an installed title and discards the data, which needs its own approval.

No question needs disassembly now. Row 9 may later, since a program cannot see IOSU's threads from outside.

## Texture fix (#243)

The renderer kept one mip level for `SAMPLE_LZ` when the sampler's minimum LOD is 0 and ignored the sampler's LOD bias.
With a bias of 2, the console reads two levels further down and we read the base level. Replaying `tex_filter` on RADV
just before and at `a8c77bed` confirmed the cause: that commit changed only cases 183, 186 and 189, from exact to wrong,
with both emitters. The fix keeps the mip levels when the bias is positive.

## Questions for the next Wii U session

What we still want to know from the console. Add a row when a change depends on something nobody has measured. Nothing here
is approved: the user is asked before each session, with what each program does. The programs write only to their own
folder on the SD card.

| Question | Why it matters | What the test needs |
|---|---|---|
| How long do opens and reads of an installed game take, on internal storage and USB? | How long an answer would have to wait if step 2 of the file timing plan is needed (#169) | To read a file of an installed game and discard the data, which needs its own yes |
| Can a request overtake another one with a different priority or for a different file? | We answer in the order of the requests. Only one file and one priority were measured | An addition to `cafe_behavior.c` |
| How soon does a woken thread start when all three cores are busy? | Splatoon's launch hang (#250). Only idle cores were measured | An addition to `cafe_behavior.c` |
| How far apart do two cores leave `OSWaitRendezvous`? How soon after does a detached thread that returns at once show as ended? | Pikmin 3 relies on both cores leaving nearly together (#280) | An addition to `cafe_behavior.c`: cores 0 and 1 meet a few thousand times, with core 0 last, core 1 last and both at once, and each reads the time base on return. Report the median, 99th percentile and maximum |
| Does `stwcx.` fail after another core changed the word and put it back? | Ours can succeed (#262) | A small new test with two cores |
| How often does the GamePad have a new sample, and how many does a late reader get? | Ours gives a new one at each read | A paired GamePad, a new test |
| How long after the end of its work does the GPU report it? | Ours reports up to two submissions early | A new test |
| How much free space do titles see? | Ours reports fixed values. What a full quota does would need writes to system storage, so it stays out | A new test that only reads |
| Where do the texels of thick volumes lie at 16 and 64 bits per texel, and with BC1 and BC3? | Only 8, 32 and 128 bits were measured (#277). The fix does not wait for this | New `tex_tiling` cases for tile modes 3 and 7 |
| What does a copy or a draw into a 128-bit volume of 8 slices in tile mode 7 leave where two slices share memory? | Slices 2 and 3 read the same bytes as slices 4 and 5 (#277). Does the last write win? | New cases that write with `GX2CopySurface` and with a draw, then read the memory back |
| Where do the elements of macro-tiled surfaces with 24, 48 and 96 bits per element lie? | Our layout for them is wrong, found while fixing #277 | New `tex_tiling` cases for these formats |
| Do `SAMPLE_LZ` with a border and a positive LOD bias, and 3D point filtering with a positive bias, read the level and slice we read? | Two suspected differences, listed under Later | New `gx2_conformance` cases |

## Done criteria

1. `functional_gate.py` on RADV and lavapipe against clean-final reports no lost case and no pair to review.
2. A Vulkan test for `SAMPLE_LZ` with a positive sampler bias fails before the fix and passes after it.
3. ANV and Turnip are scored for main the same way.
4. **manual:** two console runs of `cafe_behavior.rpx` and one of `tex_tiling`, with the results kept outside
   the repository.
5. `compare.py` exits with 0 on this PC, or each remaining difference has an issue with its numbers.
6. `docs/console-behavior.md` has an entry for rows 1 to 9: what the console does, how we know, where our code does it,
   which test checks it. Entries without a console measurement say so. Each measured number matches the logs.
7. `python3 tests/behavior/compare_test.py` passes, runs in `make test-core`, and covers each way to fail.
8. `docs/limits.md` and `docs/threading.md` say which coreinit each statement about threads applies to, and match the test
   for the recompiled one.

## Reference page

`docs/console-behavior.md`:

- It holds the console fact and its evidence, labeled "measured", "public source" or "not known". Measured entries
  give the date and the test's revision. Code is cited by file and function name.
- `limits.md` keeps one plain sentence per difference with a link to the entry. The other pages keep explaining our code.
- It gets a row in the README's documentation table and in the docs map of `docs/plans/readme-docs.md`.

## Chunks

1. The `SAMPLE_LZ` fix and its test (criteria 1 and 2).
2. ANV and Turnip replays (3).
3. The behavior test, its comparison and the CI hook (4, 7).
4. The reference page and the limits text (6, 8).
5. A plan for file latency (#169) and for each other difference, agreed before any runtime change (5).

## Later

- Guest code speed. We run guest code much faster than the console, which can expose the same kind of race as #169.
  No title is known to break from it.
- The command processor rejects the integer texture formats `0x0D` (R32) and `0x22` (RGBA32), and skips the draws that
  use them (`texture` in `runtime/latte_render.cpp`). The suite replay does not go through that code. Whether a title
  needs these formats has not been checked.
- Software border sampling computes its LOD without the sampler's bias, in both emitters (`runtime/gx2_shader.cpp`,
  `runtime/gx2_shader_spv.h`). `SAMPLE_LZ` with a border wrap mode and a positive bias still reads level 0. Found by
  reading the code, not measured on the console.
- 3D point filtering snaps the depth coordinate with level 0's size. With a positive bias it could land between slices of
  a smaller level. Not confirmed here or on the console.
- GPU timing (row 4), quotas (row 8) and IOSU scheduling (row 9) tests.
- Seven `alu` cases (6, 167 to 170, and `holdout_alu` 27 and 28) return NaNs with the other sign since clean-final, on ANV
  with the direct emitter only. The verdicts are the same as before. `786f5087` is a likely cause, not confirmed.
- `docs/bench.md`: `submit` cannot start a standalone RPX with its own storage folder.

## Progress

- 2026-12-25: criterion 3 done.
- 2026-12-25: criteria 1 and 2 done. With the fix, RADV passes 3,048 cases and RADV with lavapipe 2,980, with none lost and
  no pair to review. The two new `tex_lod_bias` rows fail on RADV without the fix and pass with it.
- 2026-12-25: `gx2_conformance.rpx` ran all 30 `tex_tiling` cases without an error, but every pixel was blank.
- 2026-12-25: a review found that `cafe_behavior.c` could hang or time failed calls, and that `compare.py` accepted
  incomplete logs. Both are fixed. A variant of the program without priority inheritance reports `MH` instead of `HM`, and
  a missing or short data file ends the run with an error.
- 2026-12-25: RADV and lavapipe scored again with a test binary built from an empty folder (#245). Every verdict is the same.
- 2026-12-25: `blend`, `color_layout` and `holdout_tex_filter`, which have console results, also hold no drawn pixel when the
  same program runs here (0 of 88 cases in the first two). Accurate mode gives the same bytes. The cause is row 14. So this
  program can only be checked on the console, and the suites are scored here by replay.
- 2026-12-25: added `read_order_*`. With the barrier fix (#261), four runs here give the same orders as before it, and reads
  end in the order they started, with `overlapped` 0. A variant that starts B before A reports `BACD`, and a 40 MiB file
  ends the run with an error. The load average was near 30, so the times of these runs are not for the comparison.
- 2026-12-25: the Wii U ran `cafe_behavior.rpx` four times and `tex_tiling` once (criterion 4). No GamePad was paired, so
  the first two runs ended before the file tests. Version 4 of the program goes on without one, and `compare.py` then
  accepts the missing `pad_*` results and nothing else. The numbers are in the reference page (criterion 6).
- 2026-12-25: `compare.py` reports 23 or 24 differences in three runs on this PC, all in file requests, thread wake-up, display rate and audio
  rate (criterion 5). File requests are #169 and #260, thread wake-up is #250. Display and audio rate have no issue yet.

## Friction

- `make -C tests check-render-gate` waits for a bench slot without saying so when it starts outside the bench.
- A default `gx2_vk_raster_test` run does not include `tex_lod_bias`. Use its `hardware-measurements` mode.
- The Steam Frame has no `vk_mem_alloc.h` or SPIR-V headers, so the renderer test needs copies of them there.
- The bench queue delayed short jobs by 35 to 60 minutes. `debug` cannot ask for a quiet machine (`--timed`).
- `bench.py run` cannot start `cafe`, and bundling outside `scripts/shell.sh` rebuilds the host with the wrong compiler.
