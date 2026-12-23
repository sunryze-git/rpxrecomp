# Keep the GPU busy

**Goal:** stop the GPU from idling while the render thread records, and stop occlusion queries from splitting
render passes. Both are general; no title or vendor checks.

## Done criteria
1. Queries that share targets share a render pass and still return exact counts: `gx2_vk_raster_test async-occlusion`
   asserts at most 2 scopes for 13 queries, on RADV and lavapipe, at render scale 1 and 2.
2. `make -C tests check-vulkan-raster` passes on RADV with validation on. `make test-core` passes.
3. A GPU-bound and a CPU-bound device both get shorter frames, at least 3 alternating runs per setup.
4. A fast desktop GPU shows no slowdown in Mario Kart 8 and Splatoon: CPU and GPU time per frame, alternating runs.
5. Screenshots of both titles match the base build apart from animation.
6. **manual (user):** a title with lens flares or other occlusion effects looks right on a real display.

## Chunks
- [x] Let a render pass span occlusion counter events (`gx2_vk_raster.cpp`, `latte_gpu_test.cpp`).
- [x] Submit every 128 draws instead of 512 (`gx2_vk_raster.cpp`).
- [x] Measurements for criteria 3 to 5.
- [ ] One independent review.

## Progress
- With both changes, all 186 raster test commands pass on RADV with validation and no messages, `async-occlusion`
  passes on lavapipe at scale 1 and 2, and `make test-core` passes. On Turnip, without validation, the occlusion
  change alone fails the same 8 commands as main.
- Steam Frame, Mario Kart 8 race start, frames 2200-2750, mean FPS of 3 alternating runs: main 46.8, occlusion
  change 47.1, 128 draws 55.7, both 57.1. The occlusion change alone is within noise there.
- Desktop RX 9070 XT, medians of 5 rotating runs, CPU / GPU ms per frame. Other load disturbed some runs:
  | Title | main | 128 draws | both |
  |---|---|---|---|
  | Mario Kart 8 | 5.79 / 2.12 | 6.02 / 2.26 | 5.94 / 2.10 |
  | Splatoon | 4.62 / 1.37 | 4.79 / 1.50 | 4.76 / 1.43 |

  Criterion 4 is therefore not fully met: 128 draws cost about 0.15 ms of CPU time and, in Splatoon, 0.06 ms of GPU
  time per frame. Both titles stay at their 60 FPS cap with most of the frame free.
- Screenshots of both titles on the desktop, and of Mario Kart 8 on the Frame, match main apart from animation.
- A sweep of 32 to 512 draws on a slower GPU was also fastest at 128.

## Friction
- The raster suite needs `RECOMP_VK_READBACK_STRICT=1`, which only the Makefile sets; a hand-written runner fails
  `strict-readback` without it.

## Later
- Small cube faces are drawn to separate targets and copied into the sampled cube every frame.
- Guest shader constants are read through buffer addresses; uniform buffers may be cheaper on some GPUs.
