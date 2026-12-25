# Faster heavy frames on the Steam Frame

**Goal:** raise the frame rate of heavy Mario Kart 8 race scenes on the Steam Frame as played in the headset. Changes
are general: no title or vendor checks, and pixels stay exact.

## Done criteria
1. An offscreen setup gives about the same cost per draw and frame rate as the user's headset log.
2. The cause of the higher cost per draw, the readback and the order of work in a late frame are explained.
3. Each kept change shows a gain in at least 3 alternating pairs in that setup: FPS, p95, p99, frames over 18 and
   20 ms, use of the cores and the GPU, and the named limit.
4. Each kept change has a regression test. `check-vulkan-raster` with validation, `make test-core` and 50 runs of
   `latte_tcl_test` pass on the final code.
5. **manual (user):** a race is smoother in the worn headset.

## The user's session
- One swap interval is not always one frame of the title. Intervals with no draws sit next to ones with the draws of
  two frames. This, not heavier scenes, is why late intervals average 1,450 draws and on-time ones 625.
- CPU and GPU cost per draw are the same in late and on-time intervals: 10.4 and 11.5 against 10.3 and 10.4 us.
  The whole session is dearer than the offscreen race start (6.5 and 6.2 us). Its scenes also differ.
- 4,100 of 7,168 intervals hold a 30,720 byte readback. The worker waits 2.8 ms for it on average.

## Reproduction
The user's recorded race runs offscreen on cores 3-7 with a stand-in for the worn headset. Cost per draw in us:

| Stand-in | FPS, frames 1900-2600 | CPU per draw | GPU per draw |
|---|---|---|---|
| none | 60.2 | 6.7-8.1 | 6.4-7.8 |
| spinning cores and compute | 60.2 | 6.8-7.8 | 7.3-9.3 |
| 27% of the GPU with image copies, spinning cores | 58.3 | 7.2-8.5 | 8.7-8.8 |
| the same, cores copy memory for 1 ms, 120 times a second | 54.6 | 9.3-11.0 | 9.4-9.8 |
| the same, for 2.5 ms | 46.0 | 12.0-15.4 | 10.6-13.4 |
| the user's session | 48.9 | 10.4 | 11.0 |

- The fourth row is the setup for all later runs. Memory traffic is enough to explain the higher CPU cost: the render
  thread runs fewer instructions per cycle at the same clock, and its stalls on memory almost double.
- This is not proof that the headset's own load is memory traffic. Nobody measured clocks or traffic in the user's
  session. The stand-in was tuned to match the cost per draw.
- The setup is still lighter than the session: 52 FPS against 49 over the whole race.

## A frame's work
Means per interval with that load, frames 1500-1900, from a local event trace:

| Part | ms |
|---|---|
| Worker records | 8.7 |
| GPU busy | 9.2 |
| Both at once | 5.0 |
| Neither (guest logic and waiting for vsync) | 6.0 |
| GPU idle while the worker records | 3.8 |
| GPU runs on alone while the guest waits for it | 4.1 |

A late frame goes: the guest sends the frame, the worker records for 10 ms while the GPU starves between submissions,
the GPU finishes 3.5 to 4 ms later, the guest sends a little more and waits another 1.2 to 1.8 ms, then flips at the
next vsync. The work took a little over 16.7 ms, so the flip is a whole vsync late. That sum being about CPU plus GPU
time is a coincidence: they already overlap by half.

The readback is a reflection cube with two levels. It starts in the middle of a page. An older array target still has a
layer right before it, and the guest writes there every frame. The check for CPU writes reports that layer, and the
cube's check took any report as a change to the faces. The cube then went through guest memory: the worker submitted,
waited until the GPU was idle, and read and stored all 12 faces.

## Chunks
- [x] Count only CPU writes inside the faces when a drawn cube is sampled.
- [x] Measure it in alternating pairs.
- [x] Submit sooner while the GPU is idle: measured and dropped.
- [x] Full raster suite, `make test-core` and 50 runs of `latte_tcl_test`: all pass, no validation messages.

## Progress
Submission size, 2 runs each with the trace build. Work is the time from a frame's first submission to the guest's last
wait for the GPU, which has no vsync steps:

| Submit | FPS | Over 18 ms | Mean work ms |
|---|---|---|---|
| every 128 draws (now) | 52.4, 52.1 | 16, 17% | 15.4, 15.5 |
| every 64 | 53.1, 51.6 | 15, 20% | 14.6, 15.4 |
| every 32 | 50.3, 50.7 | 24, 26% | 15.7, 15.6 |
| from 16 draws when the GPU is idle | 55.5, 53.0 | 8, 14% | 13.6, 14.7 |
| from 32 draws when the GPU is idle | 52.6, 54.1 | 16, 12% | 15.3, 14.2 |

Two threads for recording were not built. Turning draws into Vulkan commands and submitting them takes about 1.7 of
7.7 ms, and up to 3 of 13.5 ms in the heaviest frames, so a second thread for that part gains less than the 3 ms bar.

Cubes kept on the GPU, 4 alternating rounds, range and (mean) of the runs:

| Frames | Build | FPS | p95 ms | p99 ms | Over 18 ms | Over 20 ms |
|---|---|---|---|---|---|---|
| 1500-2690 | before | 51.4-55.2 (52.7) | 33.4-33.7 | 33.7-33.9 | 9.8-19.6% (15.8) | 9.2-18.1% (14.8) |
| 1500-2690 | after | 53.9-54.7 (54.4) | 33.3-33.4 | 33.5-33.7 | 9.9-12.4% (11.2) | 9.7-11.3% (10.6) |
| 2150-2690 | before | 51.5-58.8 (54.9) | | | 2.3-20.0% (10.8) | |
| 2150-2690 | after | 58.5-59.9 (58.9) | 17.0-17.4 | | 0.4-2.9% (2.1) | |

- The title uses the cube in frames 2150-2690. The readback wait there falls from 1.0-1.6 ms a frame to 0. In round 4
  the old build was faster over the whole race (55.2 against 53.9), so the gain there is close to the noise.
- Use, before and after: GPU 35-37% busy at 903 MHz, render core 54-59%, next core 46-51%, others 18-40%. No part is
  full. The limit is the chain of recording, the GPU's tail and guest logic, which must fit in one vsync.
- The change adds no buffering. Input delay was not measured.
- An independent review found no problem in the code. The new test case fails without the fix.

Submitting sooner while the GPU is idle, both dropped:
- From 16 draws: the same 4 rounds gave 55.7 FPS on average against 54.4. On the desktop it raised submissions from 10
  to 29 a frame and the render thread's time from 5.0 to 5.8 ms.
- Only after the GPU was seen busy at 24 draws or later: 4 rounds gave 55.3 FPS against 55.1 over the whole race and
  59.5 against 58.8 in frames 2150-2690. That is noise. Its desktop cost was not measured.

## Friction
- The race start used before is short, light and has no headset load, so it hid the problem.
- The old stand-in calibrated its GPU load at a low clock and then used 12% of the GPU instead of 27%.
- The regression test first modeled the wrong neighbor and failed with the fix as well.

## Later
- Record clocks, cooling and GPU use by process in a real headset session.
- Block-compressed cubes made from many small drawn targets still read back while a race loads.
