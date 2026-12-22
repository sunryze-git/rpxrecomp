# Graphics tests and brightness (#158, #84, #19)

Branch `fix/graphics-tests-and-brightness`, based on `bb11c9a2`. One PR, one commit per logical change.
Phase 1 read code, history and recorded console captures. Nothing was compiled or run, so every
cause below still needs its experiment unless it says "confirmed".

## Goal

- The zero-allocation test gives the same answer on a busy and an idle GPU, and still fails on a real leak.
- Color exports and depth clears round like the console on any conformant driver, with no tolerance
  and no vendor check.
- Splatoon's scene brightness does not depend on internal resolution, or the remaining cause is known.

## #158: zero-allocation test

### Cause

The test is wrong, not the pool. Confidence: high for the mechanism, not yet reproduced.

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

### Experiment

1. Block the queue with a host-signaled timeline semaphore, as `Probe` does in
   `tests/gx2_vk_bindings_test.cpp`, during the measured frames only. The unmodified warm-up must then
   fail every time, in `capture`.
2. Wait for the GPU after every frame, warm-up included. It must then never fail. A failure here
   means the pool leaks or keeps images too long, and the fix moves to the pool.

### Fix

Test only. Hold the GPU during warm-up for as many frames as each phase measures, release it, drain,
then measure:

- First phase: hold for 10 frames. That is at most 20 submissions, so the 24-slot ring cannot block.
  Ten measured frames that start from an idle GPU cannot need more.
- Second phase: hold for each pair of frames and release just before the wait in that pair.

The zero-allocation and zero-free assertions stay as they are.

### Test

- Fails before, passes after: the test with the GPU held during the measured frames. Keep this as a
  permanent part of the test, so a slow GPU is always covered.
- Mutation check, not committed: make `capture` never reuse an image. The test must fail.
- Then 100 runs idle and 100 runs with GPU load. The issue saw 7 of 30 fail under load.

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

So halves round up, and the tests' 128 is right. The value just above a tie rounds *down*, because
the console converts to a 16-bit float first. `floor(half(x) * 255 + 0.5)` reproduces all six
unblended RGBA8 captures, and exact rounding does not. RADV already matches all six. Turnip and
lavapipe get two of them wrong, so lavapipe can stand in for a driver that rounds differently.

Vulkan does not require the console's choice between the two neighbors, so NVIDIA's 127 is allowed.

### A. Color exports: `fragment-texture-slots` and `sample_edge`

- **Cause:** the shader exports 0.5 unchanged (`runtime/gx2_shader_spv.h:6579` and its GLSL twin
  `runtime/gx2_shader.cpp`), and the driver rounds it. Confidence: high. Both cases store exactly 0.5.
- **Experiment:** export 1.5/255 on lavapipe. It should store 2 where the console stores 1.
- **Fix:** for unblended 8-bit UNORM targets, have the shader compute the console's code and export
  `code / 255`. That value is within 0.002 of a code, so any driver stores the same byte. Choose it
  with a specialization constant beside `kSpecAlphaTest`, set where the raster code fills
  `state.colors` (`runtime/gx2_vk_raster.cpp:4465`), so shaders are not translated twice.
  Both emitters, the pipeline keys and the cache version change with it.
- **Test:** a new raster case with the six captured colors and the console's bytes. It should fail on
  lavapipe before and pass after, and pass on RADV both times. On NVIDIA the existing cases cover 0.5.
- **Cost:** a few instructions per exported channel on every driver. Measure GPU time in Splatoon and
  Mario Kart 8 before accepting it (see Open questions).

### B. Depth clears: `layered_depth_discard`

- **Cause:** the test clears a D16 layer to 0.5 (32767.5) with a raw `vkCmdClearDepthStencilImage` and
  expects 32768. Confidence: medium. The failing line is inside a helper with four callers, and the
  report has no backtrace. The 0.25 and 0.75 checks are not ties.
- The runtime has the same gap: `Raster::Impl::clear_depth` (`runtime/gx2_vk_raster.cpp:4216`) passes
  the value straight through, while its own D32F to D16 conversion rounds halves up
  (`runtime/gx2_vk_scale.cpp`, `unorm`). The two paths can disagree on one driver.
- **Experiment:** an NVIDIA backtrace (see the tester list).
- **Fix:** round D16 clear values to a D16 code in the runtime, through one helper, and make the test
  clear through it. The rounded value is within 0.00001 of a code.
- **Test:** clear to 0.5 and read 0x8000. RADV already passes, so there is no failing run here. A unit
  check of the helper covers the arithmetic.
- **Not covered:** D16 written by drawing, and D24. A 32-bit float cannot name every D24 code above 0.5.

### C. Scaled copies: `render-scale`

- **Cause:** the 2x copy is averaged back to native size with a linear `vkCmdBlitImage`
  (`runtime/gx2_vk_scale.cpp`, `blit`). Half red and half green gives 127.5. Confidence: high.
- The console has no 2x result, so neither 127 nor 128 is wrong.
- **Fix:** test only. In `scaled_crop` (`tests/latte_gpu_test.cpp:11383`) move the edge so the pixel
  averages one subpixel of four: 63.75 and 191.25, giving 64 and 191 exactly. The check that a texel
  load sees the average stays exact. The alternative, our own downsampling shader, adds a pass to
  every settled target for no console gain.
- **Test:** 2x still fails if the load returns a single subpixel (0 or 255).

### What an NVIDIA tester must run

On the PR branch, with validation layers installed:

```sh
make -C tests check-vulkan-raster
make -C tests check-vulkan-resources
RECOMP_VK_VALIDATION=1 RECOMP_LATTE_RENDER_SCALE=2 build/recomp/tests/gx2_vk_raster_test render-scale
```

If `check-vulkan-resources` still aborts, run the printed command under `gdb -batch -ex run -ex bt`
and send the backtrace. Also send:

- The driver version and the full output, including lines after the first failure is fixed. Each test
  stops at its first failure, so later ones are unknown today.
- A replay of the synthetic `packed_export` and `msaa` suites from
  `tests/conformance/gen_attachments.py`. It shows how NVIDIA rounds blends and resolves, which this
  PR does not change.

### Not verifiable here

Any NVIDIA result. RADV and lavapipe can show that the shader is console-exact and that nothing
regresses.

## #19: Splatoon brightness

### Cause

Most likely the report is about code that has since changed. Confidence: medium.

- The report's build is from 2026-12-12 10:24. At that time every target was scaled above 1x, however
  small, while below 1x targets under 128 pixels stayed native (`scale_size` in `87275aad`).
- That matches the report: 0.5x and 1x agree (small targets native), 1.5x, 2x and 4x agree with each
  other (small targets scaled).
- Titles measure exposure by shrinking the scene through small targets, with sample positions chosen
  for the native size. A scaled target makes those samples miss pixels.
- `65b7bd4d` (#60, 2026-12-15) keeps targets under 32 pixels native above 1x (`scale_size`,
  `runtime/gx2_vk_scale.cpp`). Targets from 32 to 127 pixels are still scaled above 1x only, so part
  of the difference may remain.
- #64 (front-face input) and #41 (dropped targets on shared pages) also changed Splatoon since then.
- The drift from 50 to 75 at 1x is not explained by this. It may be the title's own adaptation over
  time.

### Experiment

Same scripted run, 1x, 0.5x, 1.5x, 2x and 4x set by `RECOMP_LATTE_RENDER_SCALE`, frame-locked clock,
private NAND, several captures per run. Compare the mean luma of the report's crop.

1. Current code. If all scales agree at the same frame, go to 2. If not, go to 3.
2. Put the old threshold back (scale everything above 1x) in a scratch build. If the difference
   returns, #60 fixed it and the cause is confirmed.
3. Raise the threshold to 128 in a scratch build. If the difference goes, the 32 to 127 pixel targets
   cause it. If not, find the first target whose average differs between 1x and 2x.
4. One long 1x run without scale changes, to see whether the drift depends on time or on state.

### Fix

- If it is already fixed: no renderer change. Add the regression test and update the Splatoon row in
  `docs/titles.md`.
- If small targets still cause it: a draw into a target that stays native because of its size also
  samples native textures. That is one condition in `sample_texture`
  (`runtime/gx2_vk_raster.cpp:3101`), with nothing specific to a title.
- **Test:** a synthetic chain that shrinks a bright and dark pattern to 1x1 with guest sample
  positions, run at 0.5x to 4x. The last pixel must equal the 1x result. It must fail with the old
  threshold.

### Which brightness is right

At 1x the renderer draws the sizes the title asked for, so 1x should match the console unless another
bug darkens it. Agreement between scales does not prove that. **Console check for the user:**

1. Start a new Splatoon save and stop at "Look left and right with R". Do not move the camera.
2. Capture the TV output after about 10 seconds and again after 60 seconds, by capture card. A photo
   only works for comparing the two captures with each other.
3. Note whether the picture brightens between them. That settles the 50 to 75 drift.

### Not verifiable here

The console's brightness. Scenes after this lesson, because the scripted input cannot complete it.

## Phase 2 order and load

1. #158, then #84 C, B and A, then #19. Reproduce each before changing it.
2. Commits: zero-allocation test; `render-scale` test; D16 clears; UNORM8 exports; #19 change or test;
   docs. This plan is committed first.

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
  `runtime/gx2_vk_resources.*`. This scope plans no edits there, except `tests/Makefile` if a new
  test needs a line.
- #161 edits `runtime/gx2_vk_display.cpp` and `.h` near `Display::front`. The planned #158 fix leaves
  them alone.
- Neither touches `gx2_shader*`, `gx2_vk_raster.cpp`, `gx2_vk_scale.cpp`, `latte_gpu_test.cpp` or
  `gx2_zero_alloc_test.cpp`.
- `docs/titles.md` is ours only.

## Open questions

- Export rounding runs on every driver, including RADV, which already matches. If its GPU cost is
  measurable, choose between always on and a startup probe that draws 0.5 and checks the byte. The
  probe tests behavior, not the vendor, but the project's rule today allows only reported features
  and properties.

## Later

- Blended UNORM results and multisample resolves still round as the driver chooses.
- 16-bit, 10-bit, 5/6-bit and 4-bit UNORM targets have the same tie at 0.5. The console rounds it up
  for 10 and 16 bits. No test fails on them today.

## Friction

- `gh issue view --comments` omits the issue body when piped, so each issue needs two calls.
- The memory note about the Splatoon replay names `build/scratch/softlock`, which no longer exists.
