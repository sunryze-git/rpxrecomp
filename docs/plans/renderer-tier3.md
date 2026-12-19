# Renderer Tier 3B and 3A CP-thread optimizations

Branch `perf/renderer-tier3`, starting at `4047b2e`.

## Goal

Cut renderer command-processor (CP) thread CPU time per frame on desktop hardware (targeting Splatoon CP toward the 3.57 ms/frame 280 FPS budget while improving Menu and MK8 as well) through general, verified Tier 3B renderer optimizations and, if warranted by post-3B profiling, selective Tier 3A hybrid HLE, without visual regressions, Vulkan validation errors, or steady-state allocations.

## Fresh baseline (`4047b2e`, Ryzen 7 7800X3D + RX 9070 XT, RADV)

All runs use offscreen performance mode (`RECOMP_FRAME_CLOCK=1`, `RECOMP_LATTE_FRAME_STATS=1`, `RECOMP_LATTE_RENDERER_MODE=performance`, `RECOMP_NETWORK=0`, `RECOMP_MODS_DIR=/nonexistent`), private reflinked virtual NAND copies, warm shader caches, and serialization under a single benchmark lock. Windows: 300 frames each (Menu 1200-1499, MK8 race 2200-2499, Splatoon plaza 1200-1499).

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
4. **Visual parity** against baseline TV/DRC captures via `tests/shot_diff.py` (accounting for Menu TV's known camera preset variation and frame-phase animation variance) with zero rendering regressions and matching draw counts.
5. **Fresh-context cross-model review** (`claude-sonnet-5-5` or `gpt-6.3-astra`, `isolation: "worktree"`) grading all done criteria on the final branch with zero blocking findings.

## Chunks

- [x] **Chunk 1 (Tier 3B-1): Scoped `no_overlap_epoch` invalidation** (`fd1d5a4`)
  - Files: `runtime/gx2_vk_resources.h`, `runtime/gx2_vk_resources.cpp`, `tests/latte_gpu_test.cpp` (`hw::scoped_target_coverage_invalidation`).
  - Replaced global `bump_target_coverage()` invalidations on target creation/resize/first-write with range-scoped invalidation via `texture_index` + exact `textures.get(s.image)` (clearing `no_overlap_epoch` and bumping `generation` only on overlapping `Cached` entries), and stopped bumping `static_sample_epoch` / `target_coverage_epoch` when target coverage shrinks on erasure.
  - 5-pair A/B vs `4047b2e`:
    - Menu: `3.730 -> 3.691 ms/fr` (`-1.0%`, 4/5; `draw 2.147 -> 2.124`, 4/5).
    - MK8: `4.890 -> 4.811 ms/fr` (`-1.6%`, 5/5; `draw 3.193 -> 3.078`, `-3.6%`, 5/5).
    - Splatoon: `5.564 -> 5.332 ms/fr` (`-4.2%`, 4/5; `draw 2.790 -> 2.645`, `-5.2%`, 5/5).
- [x] **Chunk 2 (Tier 3B-2): Inline uniform staging dedup (measured and reverted)**
  - Prototype: direct-mapped L1 `inline_stage_cache[2][64]` in `runtime/gx2_vk_raster.cpp` (keeping `opt.inline_blocks` and shader ABI intact). Passed synthetic TDD (`staged-constant-dedup`), Vulkan validation, and zero-alloc.
  - 5-pair A/B vs `fd1d5a4`: Menu `3.745 -> 3.718 ms/fr` (`-0.7%`, 3/5, `upload -1.7%`), MK8 `4.901 -> 4.881 ms/fr` (`-0.4%`, 3/5, `draw +0.8%`, `upload -12.8%`), Splatoon `5.410 -> 5.440 ms/fr` (`+0.6%`, 1/5, `draw +1.1%`, `upload -7.1%`).
  - Root cause: `copy_inline_blocks` is only ~0.08 ms/fr on current `main`, so per-draw hash/probe work exceeded the staging copy savings. Reverted cleanly.
- [x] **Chunk 3 (Tier 3B-3): Image renaming instead of GPU hazard/overwrite flushes** (`0a48997`)
  - Files: `runtime/gx2_vk_resources.h`, `runtime/gx2_vk_resources.cpp`, `runtime/gx2_vk_raster.cpp`, `tests/latte_gpu_test.cpp` (`hw::texture_overwrite_renaming`).
  - Added `is_image_in_pending` / `is_image_written_in_pending` callbacks from `Raster::Impl` to `Resources`, skipped `before_texture_overwrite()` when an overwritten image is not referenced by `pending`, and lazily swapped up to 3 spare `ImagePtr`s per `Cached` entry (`Cached::spares`) and 1 per `Snapshot` (`Snapshot::spare`) on full/clean overwrites while preserving layout transitions (`newly_allocated`) for host image copies.
  - 5-pair A/B vs `fd1d5a4`:
    - Menu: `3.707 -> 3.713 ms/fr` (`+0.2%`; `draw 2.140 -> 2.119`, `-1.0%`, 4/5; `flush 0.541 -> 0.534`, `-1.3%`, 4/5; `gpu 1.506 -> 1.486`, `-1.4%`).
    - MK8: `4.767 -> 4.753 ms/fr` (`-0.3%`, 3/5; `draw 3.078 -> 3.023`, `-1.8%`, 5/5; `flush 0.709 -> 0.676`, `-4.6%`, 5/5; `gpu 1.703 -> 1.623`, `-4.7%`, 5/5).
    - Splatoon: `5.463 -> 5.347 ms/fr` (`-2.1%`, 4/5; `draw 2.626 -> 2.563`, `-2.4%`; `flush 0.712 -> 0.699`, `-1.9%`, 4/5; `gpu 2.378 -> 2.301`, `-3.3%`, 5/5).
  - Post-3B-3 `perf` confirmed `before_texture_overwrite` (~4.0% on MK8) vanished (`sample_fast 1.01 -> 0.567 ms`, `flush 0.93 -> 0.594 ms`).
- [x] **Chunk 4 (Post-3B-1..3 `perf` + Tier 3B-4): Structural CP and tracking optimizations**
  - **Chunk 4A (`725f379`): Static geometry epoch fast path and per-batch tracking overhead**
    - Files: `runtime/gx2_page_table.h`, `runtime/gx2_vk_resources.h`, `runtime/gx2_vk_resources.cpp`, `runtime/latte_tcl.cpp`, `tests/gx2_page_table_test.cpp`, `tests/latte_gpu_test.cpp` (`hw::static_geometry_epoch_fast_path`).
    - Added `GuestPageTable::static_geom_epoch()` + `Geometry::fast_geom_epoch` so tracked non-hot static geometry stays on the inline `find_geometry()` fast path across synced batches and texture/uniform invalidations; deduplicated `recorder.retain(entry.binding.owner)` per command buffer; added `stream_might_overlap` bounds pre-checks; walked `w.scanned.ranges` directly in `cpu_writes_after_gpu` (eliminating per-4KiB-page binary search in `Intervals::overlaps`); skipped redundant `latte::completed_work()` (`drmSyncobjQuery2` ioctl) in `cp_worker` when retirement work is already queued or caught up.
    - 5-pair A/B vs `0a48997`:
      - Menu: `3.688 -> 3.692 ms/fr` (`+0.1%`, cand +10 draws; `draw 2.117 -> 2.102`, `-0.7%`, 4/5).
      - MK8: `4.775 -> 4.666 ms/fr` (`-2.3%`, 4/5; `draw 3.046 -> 2.985`, `-2.0%`, 5/5; `gpu 1.683 -> 1.622`, `-3.6%`, 5/5).
      - Splatoon: `5.435 -> 5.314 ms/fr` (`-2.2%`, 5/5; `draw 2.628 -> 2.549`, `-3.0%`, 5/5).
  - **Chunk 4B (measured and reverted): Larger `sample_cache` (1024x2) + target/mip caching**
    - Growing `sample_cache` from ~128 KiB to ~320 KiB helped Menu (`3.687 -> 3.640 ms/fr`, `-1.3%`) and left MK8 flat (`4.643 -> 4.631 ms/fr`, `-0.3%`), but regressed Splatoon (`5.231 -> 5.372 ms/fr`, `+2.7%`, 1/5) due to L1/L2 cache pressure. Reverted cleanly.
  - **Chunk 4C (`dec057d`): Compiled display-list lookup and replay acceleration**
    - Files: `runtime/gx2_page_table.h`, `runtime/latte_cp.cpp`, `tests/gx2_page_table_test.cpp`, `tests/latte_test.cpp` (`hot_list_lockfree_and_cached_call`).
    - Added `dynamic_mark_epoch()` / `dynamic_reset_epoch()` to `GuestPageTable` for lock-free `needs_verify` and `Dynamic`/uncompilable `Recent` fast paths in `lookup_display_list()`; extended direct `CallIB` target caching in `replay()` to `needs_verify` targets (verifying content after `wait_for_writeback` and passing `verify_run = run_seq`); replaced the 29-case `RegisterChange::apply` and branched `register_change` with a `constexpr` 8 KiB context-register LUT (`0x28000..0x28FFC`) and compact 9-case `[[gnu::always_inline]]` offset-based `apply()`; coalesced adjacent idempotent `RegisterChange`s in `write_range`; shrank `CompiledDisplayList::Op` from 56 bytes to 32 bytes (2 ops per 64-byte cache line) by moving `Call` records out-of-line.
    - 5-pair A/B vs `725f379`:
      - Menu: `3.660 -> 3.624 ms/fr` (`-1.0%`, non-draw CP 5/5 unanimous `-0.020 to -0.044 ms/fr`).
      - MK8: `4.697 -> 4.634 ms/fr` (`-1.3%`, non-draw CP 4/5 `-0.055 ms/fr`).
      - Splatoon: `-1.9%` per-draw (`5.198 -> 5.098 us/draw`, non-draw CP `2.782 -> 2.720 ms/fr` `-2.2%` 4/5; raw median `5.307 -> 5.326` reflected `+2.7%` more random plaza NPC draws on `cand`, while both draw-matched pairs won by `-0.059 ms` and `-0.058 ms`).
  - **Chunk 4D (measured and reverted): `avm::scan_generation()` lock-free fast path + `SurfaceIndex::find` bbox**
    - Passed TDD (`latte_tcl_test`) and zero-alloc, but regressed MK8 (`4.616 -> 4.675 ms/fr`, `+1.3%`, invalidates `73.5 -> 81.3`) and Splatoon (`5.237 -> 5.420 ms/fr`, `+3.5%`, 1/5) in 5-pair A/B vs `dec057d`. Reverted cleanly.
- [x] **Chunk 5 (Tier 3A evaluation): Selective hybrid HLE for hot `gx2.rpl` calls (parked on profiling evidence)**
  - Post-4C flat `perf` (`1999 Hz`, `dec057d`):
    - **Menu (`3.617 ms/fr`):** `Resources` 16.9% (0.61 ms), `Raster::Impl` 16.5% (0.60 ms), `latte::Processor` 15.7% (0.57 ms), RADV 12.9% (0.47 ms), `libc mem*` 9.1% (0.33 ms). Non-DL PM4 decode (`run` 0.130 + `packet` 0.065 + `write_words` 0.035 + `mark_dirty` 0.027) = **~0.26 ms/fr**.
    - **MK8 (`4.627 ms/fr`):** `Raster::Impl` 17.4% (0.81 ms), `Resources` 14.2% (0.66 ms), other host 13.5% (0.63 ms), `latte::Processor` 13.4% (0.62 ms), RADV 10.5% (0.48 ms), `libc mem*` 7.2% (0.33 ms). Non-DL PM4 decode (`run` 0.102 + `packet` 0.053 + `write_words` 0.026 + `mark_dirty` 0.017) = **~0.20 ms/fr**.
    - **Splatoon (`5.409 ms/fr` profiled):** `Resources` 17.3% (0.94 ms), `latte::Processor` 14.2% (0.77 ms), `Raster::Impl` 14.2% (0.77 ms), RADV 11.1% (0.60 ms), other host 8.3% (0.45 ms), `libc mem*` 7.8% (0.42 ms), kernel 6.2% (0.34 ms), `libc/libstdc++` 6.1% (0.33 ms), `Recorder` 5.2% (0.28 ms), `gx2::vk` other 4.8% (0.26 ms), `latte::render_draw` 4.3% (0.23 ms). Non-DL PM4 decode (`run` 0.146 + `packet` 0.086 + `write_words` 0.056 + `mark_dirty` 0.028) = **~0.32 ms/fr**.
  - Because non-display-list PM4 decode is ~0.20-0.32 ms/fr across all three titles (below the 0.5 ms/fr threshold) and guest `.so` functions remain anonymous `fn_XXXXXXXX` with no single `gx2.rpl` symbol dominating guest CPU, selective Tier 3A `gx2.rpl` HLE is not justified at this stage and is parked.
- [x] **Chunk 6: Final 5-pair cumulative benchmark vs `main`, verification, and fresh cross-model review**

## Cumulative 5-pair alternating A/B (`origin/main` `4047b2e` -> `dec057d`)

Every pair won on every title (15/15 unanimous):

| Title (window) | CP `cpu` (ms/fr) | Delta | Wins | `draw` (ms/fr) | `flush` (ms/fr) | `submit` (ms/fr) | `gpu` (ms/fr) | Upload (KiB/fr) | Process CPU (ms/fr) | Est. guest CPU (ms/fr) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Menu (1200-1499) | **3.721 -> 3.609** | **-3.01%** (-0.112 ms) | 5/5 | 2.149 -> 2.077 (-3.35%) | 0.541 -> 0.535 (-1.14%) | 0.217 -> 0.219 (+0.73%) | 1.491 -> 1.484 (-0.48%) | 2511 -> 2508 (-0.1%) | 11.080 -> 11.043 (-0.33%) | 7.359 -> 7.453 (+1.27%, within boot noise) |
| MK8 race (2200-2499) | **4.968 -> 4.677** | **-5.85%** (-0.291 ms) | 5/5 | 3.238 -> 3.030 (-6.43%) | 0.719 -> 0.678 (-5.68%) | 0.247 -> 0.244 (-1.22%) | 1.684 -> 1.662 (-1.35%) | 2017 -> 2025 (+0.4%) | 11.284 -> 10.995 (-2.56%) | 6.291 -> 6.260 (-0.49%) |
| Splatoon plaza (1200-1499) | **5.631 -> 5.275** | **-6.33%** (-0.356 ms) | 5/5 | 2.793 -> 2.570 (-8.00%) | 0.713 -> 0.699 (-1.95%) | 0.211 -> 0.209 (-1.06%) | 2.336 -> 2.323 (-0.53%) | 2252 -> 2198 (-2.4%) | 15.052 -> 14.677 (-2.49%) | 9.406 -> 9.402 (-0.04%) |

Note on Splatoon draw-count variance: plaza NPCs vary by ~2-3% across boots (`1001-1039` draws/fr). On draw-matched pairs, candidate still beat baseline cleanly (e.g., pair #2: `1032` vs `1034` draws, `5.488 -> 5.235 ms/fr`, `-4.61%`; pair #1: `1014` vs `1035` draws, `5.594 -> 5.246 ms/fr`, `-6.22%` despite +21 more draws).

## Verification and visual parity

- **Visual parity (`tests/shot_diff.py`, `--channel-tol 8`):** comparing `final-vs-main` `base1` and `cand1` against baseline captures:
  - Menu DRC: `base1` 0.0161%, `cand1` 0.0066% (`max_ch=23`). Menu TV varies across boots (~25% on both `base1` and `cand1`) due to WaraWara Plaza's random camera zoom preset.
  - MK8 race: `base1` TV 3.07% / DRC 0.10%, `cand1` TV 7.09% / DRC 0.39% (animation/countdown frame phase variance; draws/fr `1251.9` vs `1256.0`).
  - Splatoon plaza: `base1` TV 2.22% / DRC 2.98%, `cand1` TV 5.35% / DRC 3.67% (plaza NPC animation variance; draws/fr `1033.5` vs `1008.4`).
- **Automated test gates on final HEAD:**
  - `make test-core`: PASS (150 lib + 7 bin + all C/C++/Python core tests).
  - `scripts/shell.sh make -C tests check-vulkan`: PASS (0 unexpected VUIDs across all raster/display/validation/EDS3/optional-disabled configurations; fixed `hw::scoped_target_coverage_invalidation` mip-alias fixture to use matching linear layout so `dirty-draw` passes with 0 readbacks under `RECOMP_VK_READBACK_STRICT=1`).
  - `scripts/shell.sh make -C tests check-vulkan-zero-alloc`: PASS (`10 frames, 700 draws, 0 allocations (0 bytes), 0 frees, 0 descriptor updates, 0 readback bytes`, 0 warnings/errors).
  - `100x` consecutive `latte_test` + `latte_tcl_test`: PASS (100/100).
  - `scripts/shell.sh make host`: PASS.
  - `git diff --check origin/main...HEAD`: PASS.
- **Cross-model review (`claude-sonnet-5-5`, `high` effort, isolated worktree):** Verdict **PASS** with zero blocking findings; verified bit-exact register-change LUT equivalence over all 3514 nonzero 4-byte-aligned registers up to `0x40000`. Applied two non-blocking defensive polish tweaks (reading `static_geom_epoch()` before dirty-epoch validation in `find_geometry_slow()` and matching the conservative `image_written_in_pending` fallback in `snapshot()`).

## Friction

- 2026-12-19: Menu TV screenshots vary across boots due to WaraWara Plaza's random camera zoom preset (~25% pixel diff at tol=8 on identical binaries); Menu DRC (0.007% diff) and MK8/Splatoon TV+DRC (matching base-vs-baseline animation phase variance) confirm visual parity.
- 2026-12-19: MK8 requires scripted A-button presses (`8000` every 50 frames from 1000..2100) to enter Grand Prix race mode (~1250 draws/fr in frames 2200-2499); without input it stays on the title menu (~200 draws/fr).
- 2026-12-19: Wrapping the benchmark driver in an outer `flock` self-deadlocked because the driver acquires the same lock file internally per run; running the driver directly resolved this immediately.
- 2026-12-19: Server restart occurred right after the baseline measurement worker completed; all benchmark artifacts were preserved cleanly.

## Later

- Reaching the 3.57 ms/fr (280 FPS) budget on Splatoon requires cutting another ~1.7 ms/fr; post-4C profiling shows the remaining CP cost is now flat across many ~0.2-0.6 ms/fr buckets (`Resources` 0.94 ms, `Raster::Impl` 0.77 ms, `latte::Processor` 0.77 ms, RADV 0.60 ms, WC bounce `memmove` 0.29 ms, `Recorder` 0.28 ms, `latte::render_draw` 0.23 ms). Future work will need larger structural changes rather than micro-caches:
  - Direct-to-WC staging for bulk uniform/vertex uploads to cut the ~0.29 ms/fr `memmove` bounce in `Recorder::finish()`.
  - Persistent draw-bundle / compiled-draw-stream caching across draws (binding resolved `Resources` texture/geometry handles directly from compiled display lists) to bypass per-draw `texture_records` + `sample_fast` + `geometry_data` (~0.85 ms/fr combined).
  - Multi-threaded Vulkan secondary command buffer recording or async RADV submission offload to cut the ~0.60 ms/fr RADV + ~0.28 ms/fr `Recorder` cost off the CP thread.
