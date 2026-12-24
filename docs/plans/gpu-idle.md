# Keep the GPU busy

**Goal:** use the hardware we have. Stop the GPU from idling while the render thread records, stop occlusion queries
from splitting render passes, and run the render thread on a fast core. No title or vendor checks.

## Done criteria
1. Queries that share targets share a render pass and still return exact counts: `gx2_vk_raster_test async-occlusion`
   asserts at most 2 scopes for 13 queries, on RADV and lavapipe, at render scale 1 and 2.
2. `make -C tests check-vulkan-raster` passes on RADV with validation on. `make test-core` passes.
3. A GPU-bound and a CPU-bound device both get shorter frames, at least 3 alternating runs per setup.
4. A fast desktop GPU shows no slowdown in Mario Kart 8 and Splatoon: CPU and GPU time per frame, alternating runs.
5. Screenshots of both titles match the base build apart from animation.
6. Every speed result also reports use: busy time and clock of each core group, of the busiest threads and of the GPU.
   A title below its frame cap needs a named limit.
7. On a machine with mixed cores only the render thread is narrowed, and its helpers may use every core.
8. **manual (user):** a title with lens flares or other occlusion effects looks right on a real display.

## Chunks
- [x] Let a render pass span occlusion counter events (`gx2_vk_raster.cpp`, `latte_gpu_test.cpp`).
- [x] Submit every 128 draws instead of 512 (`gx2_vk_raster.cpp`).
- [x] Measurements for criteria 3 to 5.
- [x] One independent review of the first two changes: no blocking defect, criterion 4 not met as written.
- [x] Keep the render thread on the fastest cores (`host_cores.h`, `latte_tcl.cpp` and the worker pools).
- [x] A short review of the core change: no blocking defect, no helper thread found that stays narrowed.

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
- The limit on the Steam Frame was sequence, not hardware. The title sends a frame, waits for the GPU to finish it,
  sends a little more, waits again, then runs its logic. The render thread's recording was the longest step, and the
  scheduler moved it between fast and slow cores.
- Steam Frame, Mario Kart 8 race, frames 2200-4240, 3 alternating runs, all changes against the 512 draw limit:
  | | before | after |
  |---|---|---|
  | FPS (cap 60) | 48.4, 48.3, 47.0 | 59.4, 60.0, 60.0 |
  | Frames over 20 ms | 30% | 1.8% |
  | Render thread CPU per frame | 11.0 ms | 7.7 ms |
  | Render thread busy | 53% | 46% |
  | GPU busy | 37% | 43% |

  Only the render thread is narrowed to core 7. All 186 raster test commands and `make test-core` pass.
- Refuted, one run each: retiring frames before pending occlusion results land gave 57.5 FPS with a lead of 2
  submissions and 54.1 with 16, against 57.3 without it. Raising the thread's minimum utilization clamp gave 58.6.

- Known limit of the core change: the cores a helper gets back are the ones the process had when rendering began. If
  something changes the process's CPU affinity later, a new helper undoes that. Cgroup limits still hold.

## Friction
- The raster suite needs `RECOMP_VK_READBACK_STRICT=1`, which only the Makefile sets; a hand-written runner fails
  `strict-readback` without it.
- Ran the raster suite outside the project shell once: the build and every case fail there.

## Later
- Small cube faces are drawn to separate targets and copied into the sampled cube every frame.
- Guest shader constants are read through buffer addresses; uniform buffers may be cheaper on some GPUs.
