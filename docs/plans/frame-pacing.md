# Even frame times

**Goal:** show every finished frame at the vsync it was made for. A title that averages 60 FPS with an idle GPU
should not have late frames. No title or vendor checks, and no added latency.

## Done criteria
1. Steam Frame, Wii U Menu plaza, frames 2000-2590: 99% of swap intervals are at most 18 ms in each of 3
   alternating runs, with all cores and with the cores 3-7 that Steam gives a game.
2. Steam Frame, Mario Kart 8 race start, frames 2200-2750: no lower FPS and no larger share of late frames.
3. Desktop, plaza: no more late frames and no more CPU time per frame than main.
4. `latte_tcl_test` fails without the presenting change. `host_workers_test` covers the choice of cores.
5. `check-vulkan-raster` passes on RADV with validation, and `make test-core` passes.
6. **manual (user):** the plaza and a race look smooth in the worn headset.

## Cause
A swap interval is the time between two flips that the render thread picks up. The window redraws from there, so a late
pickup is a late image, not a fault of the offscreen runs. Vsync ticks were at most 0.25 ms late.

- **Late pickup:** a title sends its next frame about 0.1 ms after the flip. The render thread often woke up with both
  waiting, recorded the whole next frame first and presented up to 8.2 ms late. The interval after it was short by the
  same amount. This hit 32 of 590 flips.
- **Missed vsync:** the threads that run the guest's cores sometimes ran on the two cores with 21% of the fastest
  core's speed. The guest's logic then took 16 to 21 ms instead of 8, and the frame missed a vsync. 15 of 20 missed
  vsyncs had a guest thread on such a core. This also cost the last 1 to 2 FPS.

## Chunks
- [x] Present a flipped frame before recording more, and stop between submissions when a flip arrives.
- [x] Keep the guest's cores off host cores under half the fastest one's speed, if at least 4 others are left.
- [x] Measurements for criteria 1 to 3.
- [x] Independent review, and a fix for the blocking defect it found.

## Progress
Offscreen runs, 3 per build, in turn. A range covers the 3 runs.

| Setup | Build | FPS | p95 ms | p99 ms | Over 18 ms | Over 20 ms |
|---|---|---|---|---|---|---|
| Frame, plaza, all cores | main | 58.6-59.2 | 23.9-24.1 | 33.5 | 9.0-11.8% | 9.0-11.8% |
| | presenting change only | 58.0-59.1 | 17.2-17.7 | 33.3-33.4 | 1.7-3.4% | 1.5-3.4% |
| | both | 60.0 | 16.8 | 17.4-17.7 | 0.2-0.5% | 0% |
| Frame, plaza, cores 3-7 | main | 60.0 | 16.8-23.7 | 24.0-25.2 | 4.9-7.6% | 4.9-7.6% |
| | both | 60.0 | 16.8 | 17.4 | 0.2% | 0% |
| Frame, race | main | 59.4-60.0 | 16.8-19.6 | 25.2-25.8 | 4.7-6.0% | 1.1-3.3% |
| | both | 59.7-60.0 | 16.8-17.2 | 17.4-17.6 | 0-0.2% | 0-0.2% |

- In the plaza render CPU stays at 6.5 ms and GPU at 6.5 ms per frame, with the GPU 40% and the busiest core 50%
  busy. The limit is the 60 Hz cap.
- Desktop RX 9070 XT, plaza, frames over 18 ms in 5 swapped pairs: main 0.2, 0.2, 1.7, 0.3 and 0.3%, both changes 0,
  0.3, 0, 0 and 0%. CPU per frame is 4.2 to 4.5 ms on both builds in runs with little other load. Builds running
  beside a run raised it to 5.5 to 7.3 ms on either build. Two earlier runs with both changes, on a loaded machine,
  fell to 56 and 57 FPS; that did not repeat.
- `latte_tcl_test` fails without the presenting change and passes 20 of 20 times with it. `check-vulkan-raster`,
  `check-vulkan-zero-alloc` and `make test-core` pass.

- The stop is between guest submissions, so a flip usually waits for the current one: at most 1.3 ms in the plaza. A
  submission that runs out of budget or waits for memory can still be presented over, as before.
- An independent review reproduced flips that never let a queued submission run. The worker now always records
  between two presentations, and `latte_tcl_test` covers it: it failed every time before the fix and passes 50 of 50.
- Steam Frame after that fix, 3 alternating pairs each. The plaza has no frame over 18 ms in 1,773, against 8.8 to 11.5%
  on main, at 59.7 to 60.0 FPS. The race has none in 1,653, against 4.4 to 5.3%, at 60.0 FPS. GPU 40 and 46% busy,
  busiest core 48 and 59%. The limit is the 60 Hz cap.
- The plaza on cores 3-7 after that fix, 3 runs: 1 frame of 1,773 over 18 ms, a missed vsync, at 59.9 to 60.0 FPS.
- `make test-core`, `check-vulkan-raster` and `check-vulkan-zero-alloc` pass on the final code, with no validation
  messages.
- The two late frames left in the race are pipeline compiles (31 and 40 ms of shader wait).
- Desktop with a limited CPU, Mario Kart 8, 3 runs per build with the same filled shader cache: 0.1 to 0.6% of
  frames over 18 ms with both changes at 59.7 to 59.9 FPS, against 0.9 to 18.5% on main at 57.5 to 60.0 FPS. GPU 16
  to 17% and the busiest thread 51 to 53% busy, so the limit is the 60 Hz cap. The main run with 18.5% also had 77
  ms of shader wait and a little other load. The runs on main came first, not in turn. With a cache from one race of
  its own, the new build waited 550 to 1262 ms for shaders: one race does not reach every effect.
- Criterion 6 is open. In a first try with this build in the worn headset, a race felt no different. Its late frames had
  more draws than the race start above, and render CPU and GPU time together went over a vsync. This change does not
  help such frames.

## Friction
- The harness on the Steam Frame named source and output folders that were gone, and needed `RECOMP_ROOT` and
  `RECOMP_IOSU` when the host is built outside the bundle tree.
- Reflink copies of the NAND do not work on the Frame's ext4 home, so a copy per run costs 4.8 GB. One copy refreshed
  with `rsync` before each run works.
- Desktop runs overlapped other builds, so the first two series were repeated with the load recorded.
- `make test-core` does not run `latte_tcl_test`, `contexts_test` or `threads_test`; they need the project shell.

## Later
- Threads that a guest thread starts and that do not ask for every core inherit the narrowed set. A mod's helper
  threads are one case.
- `latte_tcl_test` fails with `RECOMP_FRAME_CLOCK=1`, also on main: one wait there uses host time.
- Show intervals between displayed images in the frame statistics, next to the swap interval.
