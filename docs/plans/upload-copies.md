# Eliminate redundant renderer uploads and WC double copies

Branch `perf/upload-copies`, base commit `2091719`.

## Goal

Remove redundant guest-to-GPU texture/target uploads and write-combining (WC) staging double copies on the renderer CP thread across all titles and GPUs, while preserving exact render-target aliasing, CPU-write ordering (`cpu_writes_after_gpu`), and steady-state zero allocations.

## Measured baseline (`2091719`, Ryzen 7 7800X3D + RX 9070 XT, RADV)

All runs used `run.sh` (warm caches, performance mode, serialized under `flock /tmp/rpxrecomp-bench.lock`). Windows: frames 1200-1499 for Menu and Splatoon (30 FPS native), frames 2200-2499 for MK8 race (60 FPS native). Zero runs stalled.

### Unmodified `cafe_fix2` baseline (2 runs per title)

| Run | Draws | Interval (ms) | CP CPU (ms/fr) | Draw (ms/fr) | Submit (ms/fr) | GPU (ms/fr) | Submits/fr | Upload (B/fr) | Readback (B/fr) |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| menu-1 | 1189.9 | 16.667 | 6.253 | 2.811 | 0.259 | 0.967 | 4.04 | 3,614,343 | 707 |
| menu-2 | 1186.1 | 16.667 | 6.577 | 2.962 | 0.265 | 0.953 | 4.01 | 3,609,298 | 0 |
| **menu avg** | **1188.0** | **16.667** | **6.415** | **2.887** | **0.262** | **0.960** | **4.02** | **3,611,820** | **353** |
| mk8-1 | 1216.8 | 16.778 | 11.873 | 5.081 | 0.799 | 1.180 | 14.16 | 10,162,634 | 0 |
| mk8-2 | 1233.5 | 16.667 | 10.942 | 4.507 | 0.761 | 1.222 | 14.14 | 10,173,431 | 0 |
| **mk8 avg** | **1225.1** | **16.722** | **11.408** | **4.794** | **0.780** | **1.201** | **14.15** | **10,168,032** | **0** |
| splatoon-1 | 1005.5 | 33.333 | 10.194 | 6.260 | 1.078 | 2.550 | 3.27 | 21,542,898 | 0 |
| splatoon-2 | 1038.6 | 33.333 | 9.939 | 6.064 | 1.077 | 2.704 | 3.47 | 21,622,496 | 0 |
| **splatoon avg** | **1022.1** | **33.333** | **10.067** | **6.162** | **1.078** | **2.627** | **3.37** | **21,582,697** | **0** |

### Diagnostic probe upload breakdown (calls / bytes per frame)

Note: probe timings include instrumentation overhead (especially MK8) and are used for counters only.

| Caller | Menu | MK8 race | Splatoon plaza | In scope? |
|---|---:|---:|---:|---|
| `reserve_stage` (StageData / UBO / inline blocks) | 2041 / 2.57 MB | 1859 / 1.85 MB | 1863 / 2.22 MB | No (`perf/retained-draw-state`) |
| `texel_upload_merge_reconciled` (`texels->upload`) | 0 | **2.0 / 6.94 MB** | **2.0 / 7.37 MB** | **Yes (Chunk 1)** |
| `texel_merge_reconciled` (`texels->merge`) | 0 | 0.043 / 80 KB | **2.0 / 11.06 MB** | **Yes (Chunk 2)** |
| `texel_upload_texture` (`sample_fast` `by_level`) | **6.0 / 983 KB** | **4.0 / 696 KB** | **6.0 / 829 KB** | **Yes (Chunk 3)** |
| `color_fast` `remapped` mips | 0 | 0 | 0 | Not triggered (mis-attributed lead) |
| `raster_other` (fetch, indices, jobs) | 615 / 73 KB | 828 / 105 KB | 882 / 121 KB | Bulk WC only if >= 64 KB |
| `resources_other` + `immutable_data` | 0.02 / 268 B | 86.9 / 85 KB | 30.1 / 10 KB | Bulk WC only if >= 64 KB |

Upload size distribution (`upload_bytes` + `reserve_stage`, calls / bytes per frame):
- `< 256 B`: 706 / 86 KB (Menu), 1199 / 177 KB (MK8), 1339 / 212 KB (Splatoon)
- `256 B - 4 KB`: 1795 / 1.91 MB (Menu), 1525 / 1.62 MB (MK8), 1369 / 1.86 MB (Splatoon)
- `4 KB - 64 KB`: 157 / 714 KB (Menu), 50 / 263 KB (MK8), 70 / 328 KB (Splatoon)
- `>= 64 KB`: 4.0 / 918 KB (Menu), 4.06 / 7.68 MB (MK8), 7.0 / 19.2 MB (Splatoon)

## Verified root causes

### 1. `fill_depth_words` single-span cache and `merge_reconciled` missing uniform-clear fast path
- In `fill_depth_words` (`runtime/gx2_vk_resources.cpp:4744`), `whole` requires `plane->guest.addr == span.addr && plane->guest.size == span.size`. For 2-layer depth surfaces (`1280x720x2` on MK8/Splatoon, `640x368x2` on MK8), `plane->guest` covers both layers while `span` covers one layer, so `whole` is always `false` (`0/2` hits on MK8 and Splatoon). That forces CPU `memcmp` on **6.94 MB/fr** (MK8, `0.145 ms/fr`) and **7.37 MB/fr** (Splatoon, `0.072 ms/fr`), finding guest memory already equal to `0x00000000` on 100% of calls.
- Those 1-layer raw zero clears (`clear_depth_words`, `word=0x00000000`) clear 2-layer `fmt=0x16` (`R16G16_SFLOAT`) color targets (`f52a0000` and `f54e6800` in MK8, `f4cdd000` in Splatoon). Because each layer covers only half the target, `guest_changed` leaves `!covered`, keeping the target alive with `reload = 3` and `owned = empty`.
- When the next draw binds the color target (`color_fast`), `reload_reconciled` runs `merge_reconciled` before `reload_target`. Unlike `reload_target`, `merge_reconciled` has no uniform-word/zero-fill GPU clear fast path, so it uploads **6.94 MB/fr** (MK8) and **7.37 MB/fr** (Splatoon) of all-zero bytes through staging and `TexelPipe::upload` just to clear the image to zero.

### 2. Full-surface `DB_RENDER_CONTROL` depth clear routed as a normal draw (`discard_reload = false`)
- In Splatoon, `f4958800` (`2048x2048x2`, `fmt=5` D16) overlaps `f4cdd000` (`1280x720x2`) in MEM1, so `depth_words_written` marks `f4958800.reload = 0x3` (both layers).
- On frame 1250, the very first uses of `f4958800` are two full-surface, un-scissored `DB_RENDER_CONTROL` clear rectangles (`db_render=0x801`, `special=1`, `target_mask=0`, `rectangle=1`, `window_xy=1`, `count=4`, vertices `(0,0)-(2048,2048)`, `scissor=[0,0,8192,8192]`, `depth_write=1`, `depth_func=7`, `z=1.0`, slices 0 and 1).
- `latte_render.cpp:902-915` rewrites draw state and emits a normal `draw(...)`, so `Raster::resolve_targets` calls `resources.depth_fast(..., discard_reload=false)`. That forces `merge_reconciled` -> `texels->merge` on both layers (**8.39 MB + 2.67 MB = 11.06 MB/fr**, plus two full `2048x2048` GPU tile/detile passes) right before the draw overwrites every texel of both layers with `1.0f`.
- Routing full-surface un-scissored `DB_RENDER_CONTROL` clears to `Raster::clear_depth` passes `discard_reload = true` (when every active aspect of the format is cleared), so `discard_plane` drops the pending reload per layer with zero uploads and zero tile/detile passes. Partial/scissored clears (such as the DRC `854x480` clear on a `864x480` surface) remain on the rasterized draw path.

### 3. `sample_fast` `by_level` re-uploads unchanged non-zero mips every frame (actual source of Lead 3)
- `color_fast`'s `remapped` path (`runtime/gx2_vk_resources.cpp:734-753`) fired **0 times/frame** across all three titles.
- The reported `0.98 / 0.70 / 0.83 MB/fr` actually come from `sample_fast` (`runtime/gx2_vk_resources.cpp:3890-3931`) on MEM1 render-to-mip bloom/downsample pyramids (`by_level=1`, `reuse_image=1`, `why=alias_rev_changed`, `guest_dirty=0`, `cached_guest_levels=0`, `mip >= 1`):
  - Menu: 6.0 calls/fr, **983 KB/fr** (`1800/1800` identical bytes: `0xf49d1000`, `0xf4b57800`, `0xf4413800`).
  - MK8 race (frames 2200-2499): 4.0 calls/fr, **696 KB/fr** (`1200/1200` identical bytes: `0xf4d59000`, `0xf4958800`).
  - Splatoon: 6.0 calls/fr, **829 KB/fr** (`1800/1800` identical bytes: `0xf4958800`, `0xf4abf000`).
- Every frame, after mip 0 is rendered (while mips 1..N are not yet owned by render targets at their level addresses), the downsample pass binds the mipmapped texture while `cached.guest_levels == 0` (cleared at the end of the previous frame when mips 1..N were copied from GPU targets at line 3905). `sample_fast` then re-uploads unchanged guest bytes for mips 1..N via `TexelPipe::upload`.
- Three complementary, general fixes eliminate this cleanly:
  1. In `Raster::sample_texture`, when the shader/sampler provably reads only the base view mip (`!use.size_query && !use.lod_query` and either `use.level_zero_only` or a bound sampler with `ci.minLod == 0 && ci.maxLod == 0`, i.e., `mip_filter == 0 && min_lod == 0` or `min_lod == 0 && max_lod == 0`), clamp `view_num_mips` to `1` for `sample_fast`. That lets level-0 downsample reads hit the direct zero-copy `color_pixels` render-target path directly (skipping both mip 1..N uploads and mip 0 copies).
  2. In `sample_fast`, when `by_level` is active, inspect and update only levels in `view_levels` (and maintain `cached.levels` accurately when `alias_revision` moves) so unviewed mips are never uploaded.
  3. On `Resources::Cached`, cache per-mip `zero_checked` and `zero_levels` bitmasks (cleared whenever `GuestWatch::changed_levels` reports a mip dirty, on `!refresh_guest`, or on image/guest reset). When a guest mip of a zero-invariant raw color format (`!update && !use_host_copy && raw_color_transfer(s) && !comparison && !decode_bc && !compressed`) is all-zero, emit `vkCmdClearColorImage(0)` instead of `TexelPipe::upload` in O(1) without re-scanning guest memory.

### 4. Write-combining double copy in `Recorder::Chunk` (discrete GPUs)
- On RX 9070 XT, `Chunk` allocates ReBAR `DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT` without `HOST_CACHED` (`props=0x7`, `is_uma=0`). Every upload chunk allocates an equal-sized RAM `write_combining` bounce buffer (1 MiB up to 32 MiB) and copies every uploaded byte a second time in `Recorder::submit()`: `0.159 ms/fr` (Menu), `0.444 ms/fr` (MK8), `0.964 ms/fr` (Splatoon, ~90% of `submit()`).
- A direct WC-bypass A/B probe (`write_combining` disabled globally) confirmed **why the bounce buffer exists**:
  - MK8 and Splatoon improved (`-0.61 ms` / `-0.32 ms` CP CPU, `submit` down `-0.47 ms` / `-0.97 ms`), because their 7.7-19.2 MB/fr of bulk `>= 64 KB` uploads no longer copy twice or thrash CPU caches.
  - Menu regressed (`+0.41 ms` CP CPU, `+0.19 ms` draw despite `-0.16 ms` submit), because Menu emits ~2,500 small `< 4 KB` `reserve_stage`/`upload_data` writes/frame where scattered writes into uncached WC VRAM stall write-combining buffers.
- Fix: keep RAM `write_combining` batching for `reserve_stage` and small `upload_bytes` (`< 64 KiB`), and route contiguous bulk `upload_bytes` (`>= 64 KiB`) to a separate per-slot `bulk_uploads` chunk list allocated with `batch_writes = false` (direct sequential `memcpy` to WC `mapped`, zero duplicate RAM allocation, zero second copy in `submit()`, chunks reused across frames to preserve zero steady-state allocations).

### Scope boundaries (other work in flight)
- Stay out of `runtime/gx2_texture_tracker.h`, `Resources::submission_draw()`, `invalidate_textures_only()`, `GuestWatch::changed_levels()` scanning internals, and uffd registration (`perf/write-tracking`).
- Stay out of `runtime/latte_tcl.cpp`, IH/timer/scheduler waits (`perf/event-driven-waits`).
- Stay out of `runtime/latte_cp.cpp` PM4 shadow/register writes and `Raster::Impl::stage()` UBO/StageData/`inline_blocks` caches (`perf/retained-draw-state`).

## Done criteria

1. **Synthetic regression tests** in `tests/` (no console files) for each fix, each verified to fail when its fix is reverted and pass with it:
   - Multi-layer `fill_depth_words` uniform-span hit without `memcmp` (preserving prefix/submission-order safety) and `merge_reconciled` uniform-clear GPU fast path (0 upload bytes for disowned zero-filled color slice and uniform depth slice; exact pixels on readback; partial CPU writes still merge accurately).
   - Full-surface un-scissored `DB_RENDER_CONTROL` depth clear on a multi-layer depth target with pending `reload` discards the reload (0 upload bytes, exact cleared depth on readback), while a partial or scissored `DB_RENDER_CONTROL` clear preserves pixels outside the rect.
   - `sample_fast` `by_level` / single-level sampler LOD clamp and `GuestWatch::zero_levels` avoid re-uploading unchanged non-zero mips across frames (0 upload bytes on steady-state resample; CPU write to a guest mip still invalidates and uploads the new bytes).
   - `Recorder::upload_bytes` bulk direct-WC path (`>= 64 KiB`) produces exact uploaded bytes, skips the `write_combining` bounce allocation on bulk chunks while keeping it for small uploads on uncached WC mappings, and handles `discard()` and non-coherent flush safely.
2. **Core and Vulkan test gates pass** on the final branch (and build/test cleanly per commit):
   - `make test-core` passes.
   - `make -C tests check-vulkan` passes with **zero Vulkan validation VUIDs** (note: the intentional negative fixture inside `gx2_vk_validation_test.py` is expected to pass its own check and exit 0).
   - `make host` succeeds cleanly.
   - `latte_tcl_test` passes **100 consecutive runs** (0/100 failures).
3. **Zero-allocation invariant holds:** `gx2_zero_alloc_test` reports 0 allocations, 0 frees, and 0 readback bytes in steady state.
4. **Desktop before/after benchmark** (RX 9070 XT, RADV, warm caches, `run.sh` under `flock /tmp/rpxrecomp-bench.lock`, at least 2 alternating baseline/new runs per title on Menu 1200-1499, MK8 race 2200-2499, Splatoon plaza 1200-1499, excluding and reporting any stalled runs):
   - Report per-thread CPU ms/frame (CP thread and total process) and `upload_bytes/frame` before and after for all three titles.
   - Upload bytes per frame drop substantially on all three titles (eliminating the redundant `merge_reconciled` and `by_level` mip uploads), and no title regresses CP CPU ms/frame beyond run-to-run noise.
5. **Fresh-context cross-model review** by Claude Sonnet 5.5 (`claudeAgent`, medium effort, `isolation: "worktree"`) grading every done criterion with command evidence and zero blocking findings.
6. **Visual check** of desktop screenshots (`shot_tv.png`, `shot_drc.png`) for rendering defects across Menu, MK8, and Splatoon. **Manual (user).**

## Chunks

Each chunk lands as one logical commit on `perf/upload-copies` after the user gives the go.

1. **`fill_depth_words` per-span uniform cache + `merge_reconciled` uniform-clear fast path** (worker: `claude-sonnet-5-5`, medium).
   - Files: `runtime/gx2_vk_resources.h`, `runtime/gx2_vk_resources.cpp`, `tests/latte_gpu_test.cpp`.
   - Skills: `test-driven-development`, `vulkan-encyclopedia`.
   - Verify: new tests fail without fix and pass with it; `make -C tests check-vulkan` (0 VUIDs), `gx2_zero_alloc_test`.
2. **Full-surface `DB_RENDER_CONTROL` depth clear fast path** (worker: `claude-sonnet-5-5`, medium).
   - Files: `runtime/gx2.h`, `runtime/gx2_vk_renderer.cpp`, `runtime/latte_render.cpp`, `tests/latte_gpu_test.cpp`.
   - Skills: `test-driven-development`, `vulkan-encyclopedia`.
   - Verify: new tests fail without fix and pass with it; `make -C tests check-vulkan` (0 VUIDs), `latte_test`, `gx2_zero_alloc_test`.
3. **Avoid redundant `sample_fast` `by_level` mip uploads** (worker: `claude-sonnet-5-5`, medium).
   - Files: `runtime/gx2_vk_resources.h`, `runtime/gx2_vk_resources.cpp`, `runtime/gx2_vk_raster.cpp`, `tests/latte_gpu_test.cpp`.
   - Skills: `test-driven-development`, `vulkan-encyclopedia`.
   - Verify: new tests fail without fix and pass with it; `make -C tests check-vulkan` (0 VUIDs), `gx2_zero_alloc_test`.
4. **Direct-WC bulk upload chunks in `Recorder`** (planner inline or worker: `claude-sonnet-5-5`, medium).
   - Files: `runtime/gx2_vk_recorder.cpp`, `tests/latte_gpu_test.cpp` (or `tests/gx2_vk_uma_test.cpp`).
   - Skills: `test-driven-development`, `vulkan-encyclopedia`.
   - Verify: new test fails without fix and passes with it; `make test-core`, `make -C tests check-vulkan` (0 VUIDs), `make host`, `gx2_zero_alloc_test`, 100 runs of `latte_tcl_test`.
5. **Before/after measurement and fresh-context review.**
   - Measurement worker (`claude-sonnet-5-5`, medium): alternating before/after runs on Menu, MK8, Splatoon under `flock /tmp/rpxrecomp-bench.lock` (CP CPU, per-thread CPU via lightweight schedstat snapshot or external `/proc` sampling, `upload_bytes`, `submit`, `gpu`, screenshots).
   - Reviewer (`claude-sonnet-5-5`, medium, `isolation: "worktree"`): grades all done criteria against `docs/plans/upload-copies.md`, `git diff 2091719...HEAD`, and `git log --oneline 2091719..HEAD`.

## Progress

- **2026-12-17: Research and baseline measurement complete (`8cebd16`).**
  - Raw logs, summary scripts, and temporary probe patches (`probe.patch`, `probe2.patch`, `nowc.patch`) are stored outside the repo in `$XDG_STATE_HOME/rpxrecomp-bench/upload-copies/`.
  - All 6 unmodified baseline runs, 3 probe-1 runs, 3 WC-bypass A/B runs, and 3 probe-2 trace runs exited 0 without stalls.
- **2026-12-17: Implementation landed in 4 logical commits plus test hardening after initial Claude review.**
  - `fc57124` `gx2: cache per-span depth fills and clear uniform slices in merge_reconciled`
  - `0fa9ea4` `latte: route full DB_RENDER_CONTROL depth clears to Raster::clear_depth`
  - `2341d5d` `gx2: skip unviewed and zero guest mips in by-level sampling`
  - `627b946` `gx2: stream bulk uploads directly to write-combined chunks`
  - `a2670ae` `tests: harden upload-copies regression coverage` (addresses blocking findings B1-B3 and observations 1d/O3 from the first fresh-context Claude Sonnet 5.5 review; zero runtime logic changes).
- **2026-12-17: Verification suite passed at `627b946`, strengthened tests and mutations verified at `a2670ae`:**
  - `make test-core`: PASS (127 Rust unit tests + all C core checks).
  - `make -C tests check-vulkan`: PASS with zero VUIDs (only the intentional `Fixture-UnrelatedValidationRule` negative test inside `gx2_vk_validation_test.py`).
  - `gx2_zero_alloc_test`: PASS (10 frames, 700 draws, 0 allocations, 0 frees, 0 descriptor updates, 0 readback bytes; 10 async StreamOut frames, 0 allocations, 0 frees).
  - `latte_tcl_test`: 100/100 consecutive runs PASS.
  - `make host`: PASS (`build/recomp/host/cafe`).
  - Mutation verification on all 4 chunks: reverting `find_uniform_word` fails `layered-depth-reconcile-clear`; reverting `full_rect` fails `db-clear-discards-reload`; reverting each Chunk 3 sub-fix (zero-clear, `view_levels` gating, `resident`, sampler clamp) fails `by-level-mip-uploads`; setting `kBulkUploadBytes = 1<<40` fails `gx2_vk_uma_test`.
- **2026-12-17: Final alternating before/after desktop benchmarks (`2091719` `cafe_fix2` vs `627b946` `cafe`, warm caches, `run.sh` under `flock /tmp/rpxrecomp-bench.lock`, zero stalls):**

| Title (window) | Variant | Draws | CP CPU (ms/fr) | Draw (ms/fr) | Submit (ms/fr) | GPU (ms/fr) | Upload (B/fr) | Process CPU (ms/fr) |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| Menu (1200-1499) | base avg (3 runs: 1,2,3) | 1197.4 | 6.329 | 2.854 | 0.260 | 0.998 | 3,635,391 | 14.036 |
| Menu (1200-1499) | new avg (2 clean: 2,3; excl. outlier new-1) | 1208.9 | **6.215 (-0.114)** | 2.763 | **0.215 (-0.045)** | 0.967 | **2,670,378 (-26.5%)** | **13.830 (-0.206)** |
| Menu (1200-1499) | new avg (all 3 runs incl. outlier new-1) | 1201.1 | 6.790 (+0.461) | 3.080 | 0.223 (-0.037) | 0.966 | 2,653,988 (-27.0%) | 15.803 (+1.767) |
| MK8 race (2200-2499) | base avg (2 runs) | 1202.9 | 10.342 | 4.190 | 0.742 | 1.238 | 10,119,278 | 19.511 |
| MK8 race (2200-2499) | new avg (2 runs) | 1209.8 | **9.935 (-0.407)** | **3.788 (-0.402)** | **0.388 (-0.354)** | 1.237 | **2,113,389 (-79.1%)** | **19.259 (-0.252)** |
| Splatoon plaza (1200-1499, 30 FPS) | base avg (2 runs) | 1021.4 | 9.549 | 5.725 | 1.067 | 3.272 | 21,581,966 | 22.088 |
| Splatoon plaza (1200-1499, 30 FPS) | new avg (2 runs) | 1021.2 | **7.639 (-1.910)** | **3.973 (-1.752)** | **0.206 (-0.861)** | **2.448 (-0.824)** | **2,319,377 (-89.3%)** | **18.873 (-3.215)** |

  - Note on Menu `new-1`: exited 0 with full window, but hit a host CPU spike slowing every thread by ~1.4x (CP 7.940 ms, process total 19.748 ms, interval 16.889 ms). A 3rd alternating Menu pair (`base-3`: CP 6.414, total 14.284; `new-3`: CP 6.261, total 13.944) matched `base-2`/`new-2` (`6.328 -> 6.168`, `14.006 -> 13.716`), confirming zero Menu regression.
  - Per-thread CPU breakdown (top 4 threads by `/proc/<pid>/task/*/schedstat` over exact 300-frame spans):
    - Menu (clean avg): CP `6.364 -> 6.233`, #2 `2.841 -> 2.879`, #3 `1.162 -> 1.168`, #4 `1.053 -> 1.036` ms/fr.
    - MK8 race: CP `10.367 -> 9.956`, #2 `2.663 -> 2.757`, #3 `1.404 -> 1.472`, #4 `1.299 -> 1.360` ms/fr.
    - Splatoon plaza: CP `9.566 -> 7.662`, #2 `4.569 -> 4.088`, #3 `2.073 -> 1.808`, #4 `1.793 -> 1.580` ms/fr.
  - Visual check of `shot_tv.png` / `shot_drc.png` remains **manual (user)**.
- **2026-12-17: Fresh-context Claude Sonnet 5.5 re-review at `b885a44`: PASS (0 blocking findings).**
  - Confirmed B1, B2, B3 and 1d/O3/O6 closed; all four updated synthetic tests and `gx2_zero_alloc_test` passed under `RECOMP_VK_VALIDATION=1` with 0 errors and 0 warnings; independently killed Chunk 3 sampler-clamp and `view_levels` mutants; verified benchmark tables against raw `ab-final` logs.
  - Full `make test-core`, `make -C tests check-vulkan`, `make host`, and 100x `latte_tcl_test` ran at `627b946` (only test additions, 1 comment line in `runtime/gx2_vk_resources.cpp`, and plan updates landed after `627b946`).

## Friction

- 2026-12-17: Heavy contention on `/tmp/rpxrecomp-bench.lock` across parallel benchmark threads caused measurement builds and runs to queue for extended wall time (flock is non-FIFO).
- 2026-12-17: Each `host.mk` build into a fresh `HOST=` directory performs a full rebuild (3 to 5 minutes). Reusing a dedicated incremental `HOST=` directory per worktree avoids repeated full rebuilds.
- 2026-12-17: `run.sh` requires an absolute output path (it `cd`s into its own directory before redirecting to `$out/run.log`) and leaves reflinked `nand-*` directories in the shared `scan-bench` directory (29 directories across probe and final A/B passes).
- 2026-12-17: In probe 2's worker summary, MK8's window 0 (frames 1200-1499) and window 1 (frames 2200-2499) were swapped in the worker's text table; checking the raw log caught the swap (window 1 is 1200 calls / 696 KB/fr, 100% identical bytes).
- 2026-12-17: `t3_background_wait` returned immediately for child workers waiting on long `flock` commands, forcing capped polling loops inside workers.
- 2026-12-17: Editing `tests/Makefile` triggers a full rebuild of `vk-objects` because `$(BUILD)/vk-objects/%.o` depends on `Makefile`; deferring `tests/Makefile` registration until after TDD green saved rebuild time.
- 2026-12-17: First fresh-context Claude review caught that `by_level_mip_uploads` passed `instances = 0` to `Raster::draw` (making the sampler-clamp draw a no-op) and missed D24S8 clear-mode and `uniform_clears` staleness tests. Hardened in `a2670ae` and verified with mutation tests.
- 2026-12-17: All `cafe` threads share the process binary name in `/proc/<pid>/task/*/comm`, so the CP thread was matched by rank and agreement with the logged `Latte frame` `cpu` field.
- 2026-12-17: Building Vulkan tests directly with `make -C tests` outside `./scripts/shell.sh` fails (missing `vk_mem_alloc.h`), and a scratch copy for mutation testing also needs `ui/` because `runtime/gx2_frame_stats.h` includes `../ui/performance.h`.

## Later

- Rebase `perf/upload-copies` onto `perf/write-tracking` (or `main`) once both land, reconciling any context overlap in `runtime/gx2_vk_resources.cpp`.
- If any title later triggers `color_fast`'s `remapped` non-zero mip upload loop on real workloads, add a `TargetWatch` check before re-uploading unchanged remapped mips.
- Evaluate lowering the bulk direct-WC threshold below `64 KiB` (e.g., `16 KiB` or `32 KiB`) if future titles show significant `4-64 KiB` contiguous uploads after `perf/retained-draw-state` reduces `reserve_stage` volume.
- Clean up the temporary `nand-uc-*` reflink directories in `scan-bench` once final before/after benchmarking is finished.
