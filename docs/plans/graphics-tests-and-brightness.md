# Graphics tests and brightness (#158, #84, #19)

Branch `fix/graphics-tests-and-brightness`, based on `bb11c9a2`. One PR, one commit per logical change.
Phase 1 read code, history and recorded console captures. Phase 2 reproduced and fixed the problems, except
the color exports of #84, which are deferred.
"Done" and "Results" say what was run.

## Goal

- The zero-allocation test gives the same answer on a busy and an idle GPU, and still fails on a real leak.
- Depth clears round like the console on any conformant driver, with no tolerance and no vendor check.
  The same goal for color exports is deferred (#84 A).
- Brightness in the reported Splatoon tutorial lesson does not depend on internal resolution, or the
  remaining cause is known.

## #158: zero-allocation test

### Cause

The test is wrong, not the pool. Confirmed: with each measured frame finishing 8 ms late, the old test
failed 15 of 15 runs with the issue's 320-byte allocation in `capture`. When the warm-up had the same
backlog as the measured frames, the pool stopped growing.

- `Display::Producer::capture` (`runtime/gx2_vk_display.cpp:373`) reuses a pool image only when
  nothing else holds it (`use_count() == 1`, line 383). Otherwise it adds one.
- A recorder slot holds every image it uses until the slot is reclaimed after the GPU finishes
  (`Slot::release_resources`, `Recorder::reclaim_completed`, `runtime/gx2_vk_recorder.cpp`).
  Overwriting such an image sooner would be a bug.
- The ring has 24 slots (`runtime/gx2_vk_recorder.h:179`) and `prepare()` waits when it is full, so
  the pool has an upper bound. It grows to the deepest GPU backlog seen, then stops.
- The test never waits for the GPU in its first phase and warms up for 20 frames
  (`tests/gx2_zero_alloc_test.cpp`, `exercise`). The pool size it reaches depends on GPU speed. A
  deeper backlog during the measured frames then allocates legitimately.
- The second phase waits every second frame, but it can also need more images than a fast first
  phase left. The log in the issue may come from that phase: the first phase's summary is printed
  before the failure.
- Receipts (`submission_receipt`) and staging chunks grow with the backlog in the same way.

Reserving the maximum in the pool instead would cost video memory in every title: one 4x TV image is
about 59 MB, times up to 24.

### Done

Test only. Frames now run in pairs, in the warm-up and the measured frames alike:

1. Hold the GPU with a host-signaled timeline semaphore.
2. Submit two frames. Assert that the GPU has not passed the hold, so both stream-out copies are in
   flight, and that neither can be published yet.
3. Release and wait. Both copies go to the same address, so publish them one at a time by submission
   number. After each, check that frame's own vertex position and stream size.

The backlog is two frames every time, so GPU speed no longer decides it. The assertions for zero
allocations and zero frees and the number of measured frames are unchanged. This checks zero
allocations at a backlog of two frames. It does not check deeper backlogs, where the pool may
grow until it reaches the size of the ring.

Deviations from the first plan:

- **Holding the GPU for the whole warm-up hung.** With 12 frames held, a core dump showed
  `Recorder::prepare` in `wait_for` on a held slot. `prepare` returns to the lowest finished slot
  that has upload storage when the next one was never used, so it can reach a held slot long before
  all 24 are taken.
- **Waiting after every frame was tried and dropped.** It never failed, but nothing overlapped any
  more, and two unpublished copies do not prove two copies in flight.
- **A stall cannot hang the test.** A watchdog aborts it with a message after 20 seconds. Each hold has
  its own number, so a release that the watchdog sleeps through does not count against the next hold.

### Results

| Check | Failed |
|---|---|
| Old test, each measured frame 8 ms late | 15 of 15 |
| New test, each release 8 ms late, under raster load | 0 of 15 |
| New test under raster load | 0 of 50 |
| New test on lavapipe | 0 of 3 |
| New test, pool that never reuses an image | 3 of 3, in `capture` |
| New test, first of the two copies dropped | 3 of 3. A version that published both at once passed |
| New test with 30 frames held instead of 2 | Watchdog abort, no hang |
| New test, watchdog never woken by a release, holds longer than its limit in total | 0 of 1. A version with one flag for all holds aborted |

The unmodified test did not fail here by itself: 0 of 30 idle and 0 of 50 under load.

### Not verifiable here

Other drivers' own `malloc` calls. The test counts those too.

## #84: raster and resource tests on NVIDIA

The four failures have three separate causes.

### What the console does (confirmed from recorded captures)

`packed_export` and `msaa` in `~/workspace/gx2-conformance-results/baseline/clean-final/inputs`:

| Input | Target | GX2 result |
|---|---|---|
| 0.5 | RGBA8 | 128 |
| 0.5 | RGB10A2 | 512 (10-bit), 2 (2-bit) |
| 0.5 | RGBA16 | 0x8000 |
| 0.5/255, 1.5/255, 2.5/255 | RGBA8 | 0, 1, 2 |
| 0.9 | RGBA8 | 229 |
| 2 of 4 samples white | RGBA8 resolve | 128 |

So halves round up, and the tests' 128 is right. The value just above a tie rounds *down*, which fits a
conversion to a 16-bit float first. `floor(half(x) * 255 + 0.5)` reproduces all six unblended RGBA8
captures, and exact rounding does not. RADV already matches all six. Turnip and lavapipe get two of
them wrong, so lavapipe can stand in for a driver that rounds differently.

**How the console gets to 16 bits is not proven for RGBA8.** The six captures fit truncating the
mantissa and rounding it to nearest equally well. The two differ just below a tie: 0.49999 becomes 127
when truncated and 128 when rounded. The RGBA16F capture `packed_820_5` truncates: 0.003, 0.01 and 0.18
are stored as 0x1a24, 0x211e and 0x31c2, one below the nearest value. That RGBA8 exports take the same
step is an assumption. A console capture of 0.49999 in RGBA8 would settle it.

Vulkan does not require the console's choice between the two neighbors, so NVIDIA's 127 is allowed.

### A. Color exports: `fragment-texture-slots` and `sample_edge`

- **Cause:** the shader exports 0.5 unchanged (`runtime/gx2_shader_spv.h:6579` and its GLSL twin
  `runtime/gx2_shader.cpp`), and the driver rounds it. Confidence: high. Both cases store exactly 0.5.
- **Experiment:** export 1.5/255 on lavapipe. It should store 2 where the console stores 1.
- **Status: deferred.** `248e9c4d` fixed this by rounding in the shader, and a later commit backs it out
  because of its GPU cost. The driver rounds again, so `fragment-texture-slots` and `sample_edge` are
  still expected to fail on NVIDIA. #84 stays open for them.
- **What was tried:** for unblended 8-bit UNORM targets the shader computed the code as above and exported
  `code / 255`. Push constant bits chose it per color slot, because blending is dynamic state and must
  not change the pipeline (`canonical_pipeline_key`).
- **It worked where it could be tested:** 1.5/255 stored 1 on lavapipe instead of 2. Of 43 console suites
  (3,474 cases) on two drivers and both emitters, only `packed_1a_4` and `packed_1a_5` on lavapipe
  changed, and both then matched the console. RADV output did not change. It never ran on NVIDIA.
- **Test kept:** `blend-switch` checks that blending switches on and off between draws. It uses only exact
  codes, so it does not depend on rounding. It fails when blending is ignored or stays on, on RADV and
  lavapipe.
- **After the back-out:** all 201 commands of `check-vulkan` pass on RADV.

#### GPU cost

RX 9070 XT, RADV (Mesa 26.3.1), direct SPIR-V emitter, `3e5bc206` against `248e9c4d`. The workload is
synthetic: 8 full 4096x4096 layers per pass, 100 timed passes per case and process, GPU timestamps. Each
of 12 rotations ran base, export and base again (the control) in a different order. Output was
byte-identical. Medians in ns per million pixels, with bootstrap 95% intervals of the paired difference:

| Case | Base | Export | Control |
|---|---|---|---|
| `rgba8`, short shader | 5176 | +94 [+86, +105], +1.8% | -5 [-25, +5] |
| `rgba8-long`, 100 additions | 9473 | +3565 [+3551, +3574], +37.6% | +10 [-9, +17] |
| `rgba8-blend`, short shader | 7683 | -25 [-61, -10], -0.3% | 0 [-11, +15] |
| `rgba16f`, short shader | 9948 | -55 [-85, -2], -0.5% | -8 [-34, +8] |

Export / control difference from the base run in every rotation:

| Rotation | rgba8 | rgba8-long | rgba8-blend | rgba16f |
|---|---|---|---|---|
| 1 | +1611 / +1511 | +6198 / +2663 | +1995 / +1998 | +2787 / +2737 |
| 2 | +82 / -28 | +3569 / -8 | -8 / -24 | -52 / +3 |
| 3 | +79 / -23 | +3565 / -5 | -15 / -2 | -51 / +25 |
| 4 | +95 / -4 | +3579 / +21 | -85 / +13 | +26 / +12 |
| 5 | +98 / +2 | +3556 / +8 | -11 / -3 | -121 / -25 |
| 6 | +97 / +31 | +3564 / +27 | -23 / +1 | -73 / -6 |
| 7 | +93 / -32 | +3545 / -16 | -32 / -14 | -57 / +4 |
| 8 | +111 / +1 | +3565 / +12 | -63 / +11 | -121 / -65 |
| 9 | +93 / -5 | +3566 / -11 | -59 / -8 | -11 / -44 |
| 10 | +62 / -45 | +3546 / -41 | -62 / -73 | -96 / -30 |
| 11 | +90 / -19 | +3518 / +14 | -27 / +17 | +8 / -38 |
| 12 | +118 / +8 | +3592 / +11 | +23 / +19 | -70 / -11 |

- **Rotation 1 is an outlier.** Its base run was about 28% faster than all later ones, probably at another
  GPU clock, which shifts export and control alike. Without it the results are +1.8% and +37.6% too.
- **Possible interference:** all four checks between rotations read 7 to 11% GPU use, over the 5% limit.
  They ran right after the test's own process ended, so they probably saw that, but this is not proven.
  No compiler or game ran, and the GPU was idle before and after.
- **Blending and RGBA16F:** the small negative numbers are not a speedup. Both run the same extra
  instructions, about 32 vector instructions per shader, but were only timed with the short shader.
- **Limits:** one GPU and driver, automatic clocks, one color target. This says nothing about the frame
  rate of a game.

### B. Depth clears: `layered_depth_discard`

- **Cause:** the test clears a D16 layer to 0.5 (32767.5) with a raw `vkCmdClearDepthStencilImage` and
  expects 32768. Confidence: medium. The failing line is inside a helper with four callers, and the
  report has no backtrace. The 0.25 and 0.75 checks are not ties.
- The runtime has the same gap: `Raster::Impl::clear_depth` (`runtime/gx2_vk_raster.cpp:4216`) passes
  the value straight through, while its own D32F to D16 conversion rounds halves up
  (`runtime/gx2_vk_scale.cpp`, `unorm`). The two paths can disagree on one driver.
- **Experiment:** an NVIDIA backtrace (see the tester list).
- **Fix:** round D16 clear values to a D16 code in the runtime, through one helper, and make the test
  clear through it. The value is never below its code, so a driver that truncates stores it too.
- **Test:** clear to 0.5 and read 0x8000. RADV already passes, so there is no failing run here. A unit
  check of the helper covers the arithmetic.
- **Not covered:** D16 written by drawing, and D24. A 32-bit float cannot name every D24 code above 0.5.

### C. Scaled copies: `render-scale`

- **Cause:** the 2x copy is averaged back to native size with a linear `vkCmdBlitImage`
  (`runtime/gx2_vk_scale.cpp`, `blit`). Half red and half green gives 127.5. Confidence: high.
- The console has no 2x result, so neither 127 nor 128 is wrong.
- **Fix:** test only. In `scaled_crop` one subpixel of four stays red, and both colors are 252 instead
  of 255. The averages are then 63 and 189, and so are all steps on the way. The planned 63.75 and
  191.25 gave 63 and 192 on lavapipe, which rounds the two filter steps separately. The alternative,
  our own downsampling shader, adds a pass to every settled target for no console gain.
- **Test:** 2x still fails if the load returns a single subpixel (0 or 252).

### What an NVIDIA tester must run

On the PR branch, with validation layers installed. These are meant to pass now:

```sh
make -C tests check-vulkan-resources
RECOMP_VK_VALIDATION=1 build/recomp/tests/gx2_vk_raster_test render-scale
RECOMP_VK_VALIDATION=1 RECOMP_LATTE_RENDER_SCALE=2 build/recomp/tests/gx2_vk_raster_test render-scale
RECOMP_VK_VALIDATION=1 build/recomp/tests/gx2_vk_raster_test blend-switch
```

These are still expected to fail with 127 instead of 128, because the color export fix is deferred:

```sh
RECOMP_VK_VALIDATION=1 build/recomp/tests/gx2_vk_raster_test fragment-texture-slots
RECOMP_VK_VALIDATION=1 RECOMP_VK_READBACK_STRICT=0 build/recomp/tests/gx2_vk_raster_test
```

`make -C tests check-vulkan-raster` starts with the second one and stops there, so run the cases one by one.

If `check-vulkan-resources` still aborts, run the printed command under `gdb -batch -ex run -ex bt`
and send the backtrace. Also send:

- The driver version and the full output, including lines after the first failure is fixed. Each test
  stops at its first failure, so later ones are unknown today.
- A replay of the synthetic `packed_export` and `msaa` suites from
  `tests/conformance/gen_attachments.py`. It shows how NVIDIA rounds blends and resolves, which this
  PR does not change.

### Not verifiable here

Any NVIDIA result. RADV and lavapipe can only show that nothing regresses.

## #19: Splatoon brightness

### Cause

The renderer scaled every target above 1x, however small. Titles measure exposure by shrinking the scene
through small targets, with sample positions chosen for the native size. A scaled target makes those
samples miss pixels, so the measured exposure is wrong. `65b7bd4d` (#60, 2026-12-15), three days after
the report, fixed it: targets under 32 pixels stay native above 1x (`scale_size`,
`runtime/gx2_vk_scale.cpp`).

This is about the reported tutorial at the tested scales only. Confirmed by putting the old rule back in
a scratch build. Mean luma (0 to 255) of the report's crop, in
scripted runs with a frame-locked clock, on RADV:

| Scale | "Shoot ink with ZR", frame 1000 | Old rule | "Look left and right with R", frame 2300 | Old rule |
|---|---|---|---|---|
| 0.5x | 126.0 | | 109.0 | |
| 1x | 124.7 | | 105.1 | 105.4 |
| 1.5x | 125.2 | 141.2 | Not reached | |
| 2x | 125.2 | 188.5 | 106.1 | 124.9 |
| 4x | 124.6 | 188.1 | 105.7 | |

The second lesson is the reported one, with the same view in every run listed. The scripted input is not
fully repeatable: one 4x run and the only 1.5x run missed a balloon and stayed in the first lesson. A
threshold of 128 pixels instead of 32 gives 124.9 at 2x in the first lesson, so the targets from 32 to
127 pixels do not matter there.

The report's drift from 50 to 75 at 1x did not appear: 123.7 to 126.2 over frames 1000 to 4000 in the
first lesson, and 104.7 to 107.1 from frame 2200 to the end of the run in the second.

### Done

Regression test only, no renderer change. `reduction_chain` in `tests/latte_gpu_test.cpp` shrinks a
bright and dark pattern to 1x1 with guest sample positions at every scale. It passes on RADV and lavapipe.
With the old rule it reads 7, 252, 174 and 142 at 1.5x, 2x, 3x and 4x instead of 63.

### Which brightness is right

At 1x the renderer draws the sizes the title asked for, so 1x should match the console unless another
bug darkens it. Agreement between scales does not prove that. **Console check for the user:**

1. Start a new Splatoon save and stop at "Look left and right with R". Do not move the camera.
2. Capture the TV output after about 10 seconds and again after 60 seconds, by capture card. A photo
   only works for comparing the two captures with each other.
3. Note whether the picture brightens between them. That settles the 50 to 75 drift.

### Not verifiable here

- The console's brightness. The scales agree with each other, which does not show that they are right.
- Scenes after "Look left and right with R".
- 1.5x in that lesson, because the scripted run did not reach it. It was only measured in the lesson
  before.

## Phase 2 order and load

1. #158, then #84 C, B and A, then #19. Reproduce each before changing it.
2. Commits: zero-allocation test; `render-scale` test; D16 clears; UNORM8 exports; #19 regression test;
   docs. This plan is committed first. The UNORM8 exports are backed out again after the cost was measured.

| Step | CPU | GPU |
|---|---|---|
| Build the host and Vulkan tests | All 12 threads, and again after shader changes | None |
| #158 repeats | Light | Heavy for the runs under load, on purpose |
| Raster and resource tests, RADV | Moderate | Light |
| The same on lavapipe | Heavy, it renders on the CPU | None |
| Splatoon runs, about 12, at most 2 at once | Moderate | Moderate, 4x is heaviest |
| GPU cost of the export change | Light | Needs an otherwise idle GPU |

The existing Splatoon bundle in the main checkout can be read as it is: its build ID covers only
`recomp_abi.h` and `ppc.h`, which this scope does not change. No title rebuild is planned.

## Overlap with other PRs

- #160 and #161 also edit `tests/Makefile`, `runtime/latte_render.*`, `runtime/gx2_vk_renderer.cpp` and
  `runtime/gx2_vk_resources.*`. This scope adds two lines to `tests/Makefile` and the D16 clear helper to
  `runtime/gx2_vk_resources.*`, with its uses in the clear and reload code.
- #161 edits `runtime/gx2_vk_display.cpp` and `.h` near `Display::front`. The #158 fix leaves them
  alone.
- Neither touches `gx2_vk_raster.cpp`, `gx2_vk_scale.cpp`, `latte_gpu_test.cpp` or
  `gx2_zero_alloc_test.cpp`.
- `docs/titles.md` is ours only.

## Open questions

- How to round color exports like the console without slowing drivers that already do. Both the rounding
  that always runs and a startup probe of the driver's behavior are deferred.

Independent review of `c7ef0caa` passed the retained checks for #158, #19 and the depth and crop
parts of #84. The runtime and shader ABI fixtures match the versions before export rounding.
NVIDIA remains unverified.

## Later

- Strengthen the guest D16 clear check in `tests/latte_gpu_test.cpp`. Layer zero already contains
  0.5 when the guest clears it to 0.5. Seed a different value first and verify that skipping the
  guest clear fails the test.

- Unblended 8-bit color exports round as the driver chooses (#84 A, deferred).
- Blended UNORM results and multisample resolves still round as the driver chooses.
- 16-bit, 10-bit, 5/6-bit and 4-bit UNORM targets have the same tie at 0.5. The console rounds it up
  for 10 and 16 bits. No test fails on them today.
- Color clears to 8-bit UNORM targets (`clear_color`) pass 0.5 to the driver, like D16 clears did. No
  console capture covers them and no test fails.
- `Recorder::prepare` can wait for a slot in flight while unused slots remain (see #158). A sudden GPU
  backlog then stalls the CPU early. Its effect on titles is not measured.

## Friction

- Lavapipe cannot run `depth-copy-shared-page`: it stops on an unsupported sample count.
- The test Makefile exports `RECOMP_VK_READBACK_STRICT=1`. Commands copied out of it need it too.
- `gh issue view --comments` omits the issue body when piped, so each issue needs two calls.
- The memory note about the Splatoon replay names `build/scratch/softlock`, which no longer exists.
- A host build in a worktree looks for the IOSU bundle beside itself, so it has to be linked there.
- A copied NAND brings installed mods with it. They must be removed for a comparison run.
