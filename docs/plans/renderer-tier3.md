# Renderer Tier 3B and 3A CP-thread optimizations

Branch `perf/renderer-tier3`, starting at `4047b2e`.

## Goal

Cut renderer command-processor (CP) thread CPU time per frame on desktop hardware (targeting Splatoon CP well below the 3.57 ms/frame 280 FPS budget while improving Menu and MK8 as well) through general, verified Tier 3B renderer optimizations and, if warranted by post-3B profiling, selective Tier 3A hybrid HLE, without visual regressions, Vulkan validation errors, or steady-state allocations.

## Fresh baseline (`4047b2e`, Ryzen 7 7800X3D + RX 9070 XT, RADV)

All runs use offscreen performance mode (`RECOMP_FRAME_CLOCK=1`, `RECOMP_LATTE_FRAME_STATS=1`, `RECOMP_LATTE_RENDERER_MODE=performance`, `RECOMP_NETWORK=0`, `RECOMP_MODS_DIR=/nonexistent`), private reflinked virtual NAND copies, warm shader caches, and serialization under `flock /tmp/rpxrecomp-bench.lock`. Windows: 300 frames each (Menu 1200-1499, MK8 race 2200-2499, Splatoon plaza 1200-1499).

### 5-run baseline medians (300-frame window means per run)

| Title (window) | CP `cpu` (ms/fr) | `draw` (ms/fr) | `flush` (ms/fr) | `submit` (ms/fr) | `gpu` (ms/fr) | Draws/fr | Upload (KiB/fr) | Process CPU (ms/fr) | Est. guest CPU (ms/fr) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Menu (1200-1499) | **3.698** (3.676-3.711) | 2.131 | 0.541 | 0.219 | 1.500 | 1196 | 2507 | 10.99 | ~7.29 |
| MK8 race (2200-2499) | **5.059** (4.819-5.479) | 3.279 | 0.719 | 0.251 | 1.654 | 1252 | 2014 | 11.87 | ~6.81 |
| Splatoon plaza (1200-1499) | **5.571** (5.478-5.912) | 2.866 | 0.727 | 0.210 | 2.317 | 1030 | 2244 | 14.98 | ~9.41 |

### Baseline CP-thread `perf` profile (`cpu-clock`, 1999 Hz flat + 499 Hz dwarf)

- **Menu (`3.70 ms/fr`):** `Raster::Impl` 18.0%, `latte::Processor` 16.1%, `Resources` 16.0%, RADV 12.9%, `libc mem*` 9.6%. Inclusive: `draw` 56%, `replay` 47%, `texture_records` 19.6%, `flush` 15.3%, `sample_fast` 8.9% (0.34 ms), `stage` 5.9% (0.22 ms).
- **MK8 race (`5.06 ms/fr`):** `Resources` 16.3%, `latte::Processor` 15.4%, `Raster::Impl` 15.0%, other host 11.4% (incl. `add_stripes_avx2` 3.5%), RADV 10.5%, `libc mem*` 7.7%. Inclusive: `draw` 65%, `replay` 39%, `texture_records` 24.4% (1.52 ms), `sample_fast` 16.3% (1.01 ms, incl. `before_texture_overwrite` flush ~4.0%), `flush` 14.9% (0.93 ms), `find_geometry` 8.1%, `stage` 4.2% (0.26 ms, `copy_inline_blocks` 1.6%).
- **Splatoon plaza (`5.57 ms/fr`):** `Resources` 19.9%, `latte::Processor` 15.5%, `Raster::Impl` 14.8%, RADV 10.6%, `libc mem*` 7.5%. Inclusive: `draw` 49%, `replay` 24.5% (1.48 ms), `texture_records` 19.1% (1.15 ms), `sample_fast` 12.7% (0.77 ms, `GuestWatch` + `SurfaceIndex` + `Intervals`), `flush` 10.5% (0.63 ms), `find_geometry` / `geometry_data` 4.2% (`find_geometry_slow` 2.4% self), `stage` 3.7% (0.22 ms, `copy_inline_blocks` 1.35%), `lookup_display_list` 3.1% self.

## Done criteria

1. **Synthetic fail-first regression tests** in `tests/` (no console files) for every kept optimization, each verified to fail with the optimization reverted and pass with it enabled.
2. **Core and Vulkan test gates pass** on each kept commit and on final HEAD (exit 0 throughout):
   - `make test-core`
   - `scripts/shell.sh make -C tests check-vulkan` with zero unexpected Vulkan validation VUIDs
   - `scripts/shell.sh make -C tests check-vulkan-zero-alloc` with zero steady-state allocations, frees, and readback bytes
   - `scripts/shell.sh make host`
   - `git diff --check origin/main...HEAD`
3. **5-pair alternating benchmarks** per kept change vs its base on Menu (1200-1499), MK8 race (2200-2499), and Splatoon plaza (1200-1499), reporting median CP `cpu` ms/fr, `draw`/`flush`/`submit`/`gpu` ms/fr, upload KiB/fr, and guest/process CPU ms/fr. Every kept change must beat run-to-run noise without regressing guest CPU or other titles; any experiment that does not beat noise is reverted and documented.
4. **Visual parity** against baseline TV/DRC captures via `tests/shot_diff.py` (accounting for Menu TV's known camera preset variation) with zero rendering regressions and matching draw counts.
5. **Fresh-context cross-model review** (`claude-sonnet-5-5` or `gpt-6.3-astra`, `isolation: "worktree"`) grading all done criteria on the final branch with zero blocking findings.

## Chunks

- [ ] **Chunk 1 (Tier 3B-1): Scoped `no_overlap_epoch` invalidation**
  - Files: `runtime/gx2_vk_resources.h`, `runtime/gx2_vk_resources.cpp`, `tests/latte_gpu_test.cpp`.
  - Replace global `bump_target_coverage()` invalidations on target creation/resize/first-write with range-scoped invalidation via `texture_index` + exact `textures.get(s.image)` (clearing `no_overlap_epoch` and bumping `generation` only on overlapping `Cached` entries), and stop bumping `static_sample_epoch` / `target_coverage_epoch` when target coverage shrinks on erasure.
  - Skills: `test-driven-development`, `vulkan-encyclopedia`.
- [ ] **Chunk 2 (Tier 3B-2): Smaller constant staging and inline uniform dedup**
  - Files: `runtime/gx2_vk_raster.cpp`, `tests/gx2_vk_raster_test.cpp` / `tests/latte_gpu_test.cpp`.
  - Eliminate redundant per-draw copies of unchanged inline uniform blocks (~1.2-1.5 MiB/fr) so `ubo_cache`, `block_ref_cache`, and `stage_data_cache` deduplicate static uniform blocks across draws while keeping `ubo_active_slots` sized for the higher UBO cache occupancy and verifying GPU timing does not regress.
  - Skills: `test-driven-development`, `vulkan-encyclopedia`.
- [ ] **Chunk 3 (Tier 3B-3): Image renaming instead of GPU hazard/overwrite flushes**
  - Files: `runtime/gx2_vk_resources.h`, `runtime/gx2_vk_resources.cpp`, `runtime/gx2_vk_raster.cpp`, `tests/latte_gpu_test.cpp`.
  - Replace `before_texture_overwrite()` queued-draw flushes in `sample_fast` and `snapshot` (when an image is overwritten while earlier queued draws may still sample it) with zero-steady-state-allocation ping-pong image renaming, keeping flushes only where a GPU source target must actually be written before a copy/transcode reads it.
  - Skills: `test-driven-development`, `vulkan-encyclopedia`.
- [ ] **Chunk 4 (Post-3B-1..3 `perf` + Tier 3B-4): Re-profile CP thread and attack top remaining structural cost**
  - Re-profile Menu, MK8, and Splatoon with `perf` after Chunks 1-3.
  - Target the dominant remaining CP costs (e.g., compiled display-list draw streams / fast replay / `find_geometry_slow` / `lookup_display_list` / `queue_occlusion` / mutex contention).
- [ ] **Chunk 5 (Tier 3A evaluation): Selective hybrid HLE for hot `gx2.rpl` calls (if warranted)**
  - Only pursue if post-3B profiling shows non-display-list PM4 pack + decode is still >= 0.5 ms/fr.
- [ ] **Chunk 6: Final 5-pair cumulative benchmark vs `main`, fresh cross-model review, and verification**

## Progress

- **2026-12-19: Baseline established (`4047b2e`).** Built `host-base/cafe`, created reusable benchmark and `perf` drivers under `~/.local/state/rpxrecomp-tier3/`, ran 5 baseline runs + flat and call-graph `perf` profiles on Menu, MK8, and Splatoon, and saved baseline TV/DRC reference shots.

## Friction

- 2026-12-19: Menu TV screenshots vary across boots due to WaraWara Plaza's random camera zoom preset (29% pixel diff at tol=8 on identical binaries); Menu DRC and MK8/Splatoon TV+DRC remain deterministic parity checks.
- 2026-12-19: MK8 requires scripted A-button presses (`8000` every 50 frames from 1000..2100) to enter Grand Prix race mode (~1250 draws/fr in frames 2200-2499); without input it stays on the title menu (~200 draws/fr).
- 2026-12-19: Server restart occurred right after the baseline measurement worker completed; all artifacts were preserved cleanly under `~/.local/state/rpxrecomp-tier3/`.

## Later

- Evaluate lowering bulk direct-WC upload threshold once Tier 3B-2 reduces per-draw constant staging volume.
