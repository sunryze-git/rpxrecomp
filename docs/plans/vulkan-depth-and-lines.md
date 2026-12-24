# Use the right Vulkan path for depth and lines

## Goal

Sample bound depth without a copy on every supported driver, and make polygon offset and line coverage
rest on what the driver reports instead of extra conditions. Remove the Vulkan paths nothing uses.

## Decisions

- **Baseline:** Vulkan 1.2 stays required. Each change branches only on reported features.
- **Sampling bound depth:** use `DEPTH_STENCIL_READ_ONLY_OPTIMAL`, which core Vulkan allows as an
  attachment and a sampled image at once. We only take this path when the draw writes neither depth nor
  stencil, so the feedback loop extensions are not needed. Remove both, their dynamic state and the image
  usage bit. Keep splitting passes at depth writes, and keep running a pending clear before the pass.
- **Polygon offset:** keep the float representation where the driver has it. Otherwise use
  `LEAST_REPRESENTABLE_VALUE_FORCE_UNORM` with `depthBiasExact`, which fixes the unit at 2^-24 on D32F.
  Drivers with neither keep today's fallback. Guest float depth buffers keep their current path.
- **Lines:** enable Bresenham lines from `bresenhamLines` alone. `strictLines` describes only the default
  line mode. If ANV stops matching the console, keep the condition and record why in the code.
- **Host memory import:** remove it, its environment variable and `VK_EXT_external_memory_host`. Only a
  test reaches it. Keep the staging upload tests from the same file.
- **HASVK:** say in the docs that it is rejected, not untested.

## What we know about lines

The console's geometry suite has 52 cases, 26 of them ordinary draws. On commit 7a3f4bcf, direct emitter,
Mesa 26.3.1:

| Driver | Bresenham off | Bresenham on |
|---|---|---|
| RADV | exact (today) | exact |
| lavapipe | 6 cases differ, 6 pixels each | exact (today) |
| ANV (UHD 630, Mesa 26.1.8) | exact (today) | exact |

So the change is not expected to alter RADV. It matters for drivers whose default lines differ from the
console's. The suite covers thin, single-sample lines only.

## Done criteria

1. A draw that samples its bound depth stays in one pass and uses the read-only layout, on RADV and
   lavapipe, at Vulkan 1.3 and 1.2: `gx2_vk_raster_test tbdr-extended` with validation, alone and with
   `RECOMP_VK_HIDE=Vulkan1.3`. The test must also cover a pending clear before such a draw, and a depth
   write after it.
2. No feedback loop or host import code is left:
   `rg -i 'feedback_loop|external_memory_host|import_host|UMA_HOST_MEMORY' runtime tests docs --glob '!docs/plans/**'`
   finds nothing.
3. Polygon offset on a D32F buffer is exact with the float form hidden, on RADV and lavapipe:
   `RECOMP_VK_HIDE=floatRepresentation gx2_vk_raster_test polygon-offset` with validation. The existing
   `depthBiasControl` and `RECOMP_VK_DISABLE_OPTIONAL=1` runs still pass.
4. All 52 geometry cases match the console on RADV and lavapipe with Bresenham lines on.
5. The same 52 cases match on ANV (UHD 630). Otherwise the `strictLines` condition stays.
6. Mario Kart 8 and Splatoon report how many draws sample bound depth, and GPU time on RADV is no worse
   than the base build. A count of zero is a valid result and goes in the PR.
7. `make -C tests check-vulkan` and `make test-core` pass.
8. **Manual (user):** a title with depth effects looks right on the Steam Frame, once the frame-perf work
   no longer needs it.

## Chunks

Run in this order, one commit each. They touch the same files.

- [x] **1. Count and baseline.** Temporary counter for draws that sample bound depth, saved as a patch
      outside the repository. Headless runs of both titles on RADV. No commit.
- [x] **2. Read-only depth layout.** `gx2_vk_device`, `gx2_vk_pipeline`, `gx2_vk_raster`,
      `gx2_vk_recorder`, `gx2_vk_resources`, `tests/latte_gpu_test.cpp`. Extend `tbdr-extended` first.
- [x] **3. Exact depth bias.** `gx2_vk_device`, `gx2_vk_pipeline`, `gx2_vk_raster`, `tests/Makefile`.
      Add `floatRepresentation` to `hide_features` and the failing test first.
- [x] **4. Bresenham lines.** `gx2_vk_device`, then the geometry suite on RADV, lavapipe and ANV.
- [x] **5. Remove host import.** `gx2_vk_uma.*`, `gx2_vk_recorder`, `gx2_vk_device`,
      `tests/gx2_vk_uma_test.cpp`, `tests/latte_gpu_test.cpp`, `tests/Makefile`.
- [x] **6. Docs, full checks, before and after timing, review.**

## Risks

- **Pending clears:** a clear folded into a read-only pass would be lost. Criterion 1 covers it.
- **Shader cache:** the feedback bit is part of the dynamic state mask. Removing it may discard saved
  pipeline recipes once.
- **Honeykrisp and NVK:** we have no hardware. RADV and lavapipe test our depth bias code, not those
  drivers.

## Progress

- Plan written on 7a3f4bcf. Line comparison run before the plan. Outputs are in
  `~/.local/state/rpxrecomp-vulkan-matrix/lines`.
- Chunks 2 to 5 done. ANV matches all 52 line cases with Bresenham on and off, so the `strictLines`
  condition is gone.
- All 209 commands of `check-vulkan` pass on RADV, and `make test-core` passes. The commands ran six at a
  time from `make -n`, with the suite's own environment.
- An independent review of 11ccb4ed found no runtime defects and three test gaps, all fixed: the polygon
  offset test now works out from the driver's features which form it must use, runs on D32F on lavapipe
  too by hiding D24, and `tbdr-extended` checks that the write after a sample lands. The suite has 210
  commands since, all passing on RADV.
- On the base build, Mario Kart 8 (race start, frames 2500 to 2899) samples bound depth in 3.85 draws a
  frame, and Splatoon (tutorial balloons, 1500 to 2599) in 2.07. Neither takes the snapshot copy.
- Median GPU time per frame on RADV (RX 9070 XT), three alternating runs of 7a3f4bcf and 11ccb4ed. The
  later commits change only tests, this plan and a `RECOMP_VK_HIDE` name. No measurable difference:

  | Title | Base (ms) | New (ms) |
  |---|---|---|
  | Splatoon | 1.368, 1.362, 1.359 | 1.358, 1.358, 1.357 |
  | Mario Kart 8 | 1.921, 1.906, 1.876 | 1.924, 1.882, 1.935 |

- Turnip (Steam Frame, Mesa 27.0.0-devel), no validation layer: 5 of 188 renderer test commands fail,
  against 8 of 186 on `main`. The three fixed cases are `polygon-offset`. Mario Kart 8 race screenshots
  match by eye. One Mario Kart 8 run froze while loading, and 61 later runs did not. The cause is unknown.
- The results above are from before the rebase onto c152df36. After it, `check-vulkan` passes on RADV for
  each code commit (212 commands at the end), `make test-core` passes, and the 52 line cases still match
  on RADV and lavapipe. ANV and Turnip were not run again.
- Timed again after the rebase while other work used the GPU, without the host import removal: Splatoon
  1.17 to 1.21 ms before and 1.20 to 1.21 ms after, Mario Kart 8 1.61 to 1.89 ms and 1.82 to 1.93 ms.
- Criterion 8, the look check in the headset, is still open.
- On lavapipe, which the suite does not normally run on, 7 of the original 209 fail. The same 7 fail on 7a3f4bcf.

## Friction

- `nix-shell` fails without `NIX_PATH`. The runs pinned nixpkgs from the flake lock.
- Validation runs outside `nix-shell` abort with VkResult -6, since the layer is missing there.
- Other sessions' games and tests loaded the GPU, so the first Mario Kart 8 timing set was discarded and
  repeated.
- The saved Splatoon input script stalled in the intro with the frame clock and needed later inputs.
- A Nix-built test binary cannot load the system's RADV. It needs the Nix store's Mesa.

## Later

- Check host image copy's cost: it turns off image compression on several drivers.
- GPU-generated draws for geometry shaders.
- Local read for same-pixel color feedback.
- `SignedZeroInfNanPreserve` against the console math vectors.
