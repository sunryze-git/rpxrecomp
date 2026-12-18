# Cut per-draw rebuild cost on the renderer (CP) thread

Branch `perf/retained-draw-state`, based on `2091719`.

## Goal

Cut per-draw CPU rebuild cost on the renderer (CP) thread across PM4 replay, register-to-state
translation, `Raster::Impl::draw` state/resource resolution, and UBO/`StageData` staging, keeping
every change general across titles and GPUs and strictly out of the paths owned by
`perf/event-driven-waits`, `perf/write-tracking`, and `perf/upload-copies`.

## Measured baseline (commit `2091719`)

All runs used `cafe_fix2` (`2091719`) via `run.sh` (warm shader cache, private reflinked NAND,
under `flock /tmp/rpxrecomp-bench.lock`) over the fixed 300-frame steady-state windows: Menu
(1200-1499), MK8 race (2200-2499), and Splatoon title/plaza (1200-1499, native 30 FPS).

### Uninstrumented baseline (per-frame means, 300 frames)

| Run | Interval ms | CP `cpu` ms | `draw` ms | `flush` ms | `submit` ms | Draws/fr | Upload MB | Inval / Scans | CP schedstat ms/fr | Total process CPU ms/fr |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| menu-1 | 16.67 | 6.27 | 2.80 | 0.54 | 0.26 | 1186 | 3.61 | 82 / 76 | 6.264 | 13.80 |
| menu-2 | 16.67 | 7.06 | 3.30 | 0.64 | 0.28 | 1202 | 3.64 | 82 / 76 | 7.057 | 15.46 |
| mk8-1 | 16.89 | 12.02 | 5.06 | 0.91 | 0.80 | 1188 | 10.08 | 187 / 40 | 12.016 | 24.43 |
| mk8-2 | 16.67 | 10.79 | 4.49 | 0.81 | 0.76 | 1209 | 10.12 | 186 / 40 | 10.780 | 20.41 |
| splatoon-1 | 35.49 | 11.35 | 7.04 | 0.93 | 1.11 | 1008 | 21.5 | 73 / 47 | 11.350 | 30.22 |
| splatoon-3 | 33.33 | 10.60 | 6.50 | 0.85 | 1.12 | 1036 | 21.6 | 73 / 47 | 10.601 | 23.88 |

*Note: `splatoon-2` degraded heavily (interval 50.60 ms, CP 14.53 ms, total process 60.43 ms) and
is excluded from baseline averages; no runs stalled (`EXIT=0` on all runs). Next busiest threads
(guest PPC cores): Menu ~2.8-3.1, 1.1-1.2, 1.0-1.1 ms/fr; MK8 ~2.8-3.8, 1.4-2.1, 1.3-2.0 ms/fr;
Splatoon-3 ~4.9, 1.9, 1.8 ms/fr.*

### CP-thread `perf` breakdown (`cpu-clock`, 1999 Hz plain + 499 Hz dwarf)

| CP-thread bucket (self ms/fr, plain) | Menu (6.87 ms) | MK8 (11.51 ms) | Splatoon (10.98 ms) |
|---|---:|---:|---:|
| Kernel (`PAGEMAP_SCAN`, ioctl, VMAs - out of scope) | 2.37 | 4.36 | 2.28 |
| `gx2::vk` Resources/Recorder/other | 1.04 | 1.78 | 2.20 |
| `latte::Processor` (CP decode/replay/shadow/lookup) | 0.87 | 0.98 | 1.04 |
| `Raster::Impl` self | 0.76 | 0.97 | 1.01 |
| `latte::render_draw` self | 0.23 | 0.30 | 0.27 |
| libc `mem*` (`memmove`, `memcmp`) | 0.48 | 1.13 | 2.44 |
| RADV / Mesa | 0.49 | 0.63 | 0.68 |

Top in-scope self symbols (Menu | MK8 | Splatoon, ms/fr):
- `Processor::replay`: 0.294 | 0.191 | 0.248
- `Raster::Impl::draw`: 0.286 | 0.274 | 0.278
- `latte::render_draw`: 0.194 | 0.223 | 0.181 (plus `level_info` 0.092 in Splatoon)
- `Resources::sample_fast`: 0.104 | 0.219 | 0.308
- `Raster::Impl::texture_records`: 0.117 | 0.191 | 0.211
- `Processor::run`: 0.105 | 0.181 | 0.147
- `Processor::lookup_display_list`: 0.094 | 0.127 | 0.131 (plus `hash_bytes` 0.100 in Splatoon)
- `Processor::write_words`: 0.109 | 0.104 | 0.125
- `copy_shadow`: 0.079 | 0.089 | 0.107 (plus `memmove`)
- `Raster::Impl::stage`: 0.080 | 0.117 | 0.097
- `Resources::geometry_data` + `find_geometry_slow`: 0.113 | 0.104+ | 0.281
- `Resources::materialize_stream_outputs`: 0 | 0.090 | 0.094
- `Raster::Impl::program`: 0.050 | ~0.07 | 0.112

### Diagnostic probe key counters (per frame, 300-frame window; Menu | MK8 | Splatoon)

| Area / Counter | Menu | MK8 | Splatoon |
|---|---:|---:|---:|
| Register words written (replay / inline / packet) | 67.0k / 57.5k / 54.7k | 30.3k / 69.9k / 39.2k | 28.1k / 87.7k / 43.0k |
| Register words unchanged (no-ops) | 147.9k (83%) | 114.2k (82%) | 128.1k (81%) |
| `LOAD_*_REG` no-op words (`packet()` path) | 53.4k / 54.7k (97.5%) | 38.2k / 39.2k (97.5%) | 41.9k / 43.0k (97.4%) |
| `copy_shadow` calls (identical-memory calls) | 34.7k (58%) | 29.3k (58%) | 33.5k (59%) |
| `mark_all_dirty()` (`CONTEXT_CONTROL` + `LOAD_*_REG`) | 110 (26 + 84) | 78 (18 + 60) | 87 (21 + 66) |
| `CALL_IB` compiled / uncompiled | 1686 / 95 | 1267 / 1083 | 1223 / 1212 |
| Uncompiled reason: `recent` first sighting / gate | 68 / 0 | 296 / **774** | **1197** / 0 |
| `advance_batch` total (of which `sync_surface`) | 147 (94) | 145 (71) | 130 (68) |
| `effective_address_sf` calls / memo hits | 10918 / 3458 (32%) | 10082 / 4367 (43%) | 11610 / 4059 (35%) |
| `update_tex_slot` calls / full `texture()` decode | 1222 / 255 | 1442 / 545 | 1778 / 778 |
| `Raster::Impl::draw` `same_program` / `can_reuse(1)` | 269 / 188 (22% / 15%) | 396 / 430 (33% / 36%) | 258 / 183 (25% / 18%) |
| `fast_programs` hits / calls | 240 / 943 (25%) | 416 / 808 (51%) | 291 / 769 (38%) |
| `fast_programs` misses: `color/tex` / `regs_gen` / `batch` | **410** / 176 / 65 | 6 / 135 / 119 | 37 / 144 / 130 |
| `FetchInputs::decode` 1-slot hit / calls | 338 / 1206 (28%) | 501 / 1201 (42%) | 311 / 1025 (30%) |
| `FetchInputs::fast_cache` hits / calls | 229 / 884 (565 `>2 bufs`) | **0 / 893** (890 `streamout`) | **0 / 952** (949 `streamout`) |
| `sample_fast` calls / `sample_cache` hits / slow path | 2521 / 2043 / 473 | 3316 / 1726 / 1525 | 4209 / 2067 / 2059 |
| `sample_cache_epoch` bumps (`invalidate_textures` / total) | 84 / 143 | 195 / 223 | 81 / 107 |
| `fast_samp_memo` hits / misses (`sampler_fast` calls) | 1450 / 1063 | 1098 / 2207 | 1372 / 2823 |
| `stage_needs_soft_border` calls / true | 1676 / 0 | 1290 / 0 | 1343 / 0 |
| `find_geometry` calls / slow (`checked_batch` only) | 3470 / 2318 (1382) | 3859 / 3187 (2255) | 4760 / 4506 (2740) |
| `sync_cb_caches` new CB / batch-only flushes | 4.0 / 38.8 | 14.2 / 31.3 | 3.4 / 38.0 |
| `ubo_cache` hits / lookups (`block_ref_cache` lookups) | 0 / 180 (0) | 35 / 140 (0) | 86 / 151 (0) |
| `stage()` upload bytes: inline blocks / ALU / total | 1481k / 733k / 2.61M | 1182k / 243k / 1.86M | 1457k / 290k / 2.21M |
| Inline block reuse sim: exact `(addr,size,hash)` bytes | 1.12M / 1.47M (76%) | 0.97M / 1.20M (81%) | 1.15M / 1.42M (81%) |
| Inline block reuse sim: whole-stage matched bytes | 1.12M (63% calls) | 0.36M (41% calls) | 0.30M (48% calls) |
| Inline block reuse sim: `> 256 B` copies / bytes | 1545 / 1.20M (81% B) | 1038 / 0.82M (69% B) | 1532 / 1.08M (76% B) |
| Inline block reuse sim: mutated same `(addr,size)` in CB | 0 | 0.17 (across batches) | 0.003 |

## Root causes

1. **Redundant register writes, shadow copies, `mark_all_dirty()` storms, and display-list cache
   gaps (`latte_cp.cpp`, `latte_render.cpp`).**
   - 81-83% of all register words written are no-ops (97.5% in `LOAD_*_REG`, 78% in `replay()`),
     yet `replay()` and `write_words()` unconditionally write every word and loop per-word.
   - `copy_shadow()` runs 29k-35k times/fr (58-59% identical bytes) via a non-inlined `memmove`
     even in `replay()` where `list.source` is host memory that cannot overlap guest shadow RAM.
   - `CONTEXT_CONTROL` and `LOAD_*_REG` call `mark_all_dirty()` 78-110 times/fr even though
     `CONTEXT_CONTROL` modifies zero registers and `LOAD_*_REG` immediately runs `write_words()`,
     forcing `render_draw` to re-decode 5k-6k UBO slots, 1.2k-1.8k texture slots, and 10k-11.6k
     `effective_address_sf` lookups per frame. `tex_cache[256]` and `resolved[512]` thrash under
     this load.
   - In Splatoon, the 512-entry direct-mapped `recent` table in `DisplayListCache` thrashes on
     1,197 uncompiled `CALL_IB`s/fr (re-hashing every list = 0.10 ms/fr). In MK8, 774 `CALL_IB`s/fr
     bypass compiled display lists at the `lookup_display_list` gate (`predicate.active`), even
     though `replay()` already routes every draw through `Processor::draw()` -> `predicated_out()`.

2. **Spurious `batch_epoch` and `sample_cache_epoch` invalidation storms (`latte_cp.cpp`,
   `gx2_vk_resources.*`, `gx2_vk_raster.cpp`).**
   - `advance_batch()` fires 130-147 times/fr (non-CPU `SURFACE_SYNC` 68-94x, `stack.empty()`
     18-28x, `run()` budget-resume 8-26x, unblocked register `WAIT_REG_MEM` 10-12x, tiny 4-8 byte
     writebacks 8-19x), and `Resources::invalidate()` bumps `batch_epoch` 73-187 times/fr.
   - This flushes `ubo_cache` 31-39 times/fr (Menu 0% hit rate), drops `find_geometry` fast-slot
     hit rates to 5-33% (1,382-2,740 slow calls/fr missed solely on `checked_batch`), breaks
     `fast_programs` and `FetchInputs` caching, and breaks `Raster::Impl::draw` `continuous`.
   - `Resources::invalidate_textures(address, bytes)` bumps `sample_cache_epoch` unconditionally
     before checking whether `changed_textures` is empty (81-195 times/fr), repeatedly wiping the
     256-entry `sample_cache`.
   - Correctness rule: guest CPU writes become visible only on new submission arrival, memory or
     blocking `WAIT_REG_MEM`, overlapping bounded `SURFACE_SYNC`, overlapping CP writeback, or
     StreamOut publication. The 0.17/fr MK8 inline-UBO mutations within a Vulkan CB occur across
     these CPU-visibility boundaries (a Vulkan CB spans multiple submissions and waits), so gating
     `ubo_cache` and `batch_epoch` on real CPU-visibility boundaries is both necessary and sound.

3. **Inline UBOs bypass `ubo_cache` and `stage_data_cache` (`gx2_vk_raster.cpp`).**
   - `abi::inline_blocks()` packs up to 256 vectors (4 KB) after `StageData` on ~1,630-1,660 stage
     calls/fr, uploading 1.18-1.48 MB/fr (copied twice on discrete GPUs with WC bounce buffers).
   - 76-81% of those bytes (0.97-1.15 MB/fr) are exact `(addr, size, content)` duplicates within
     the same CB, and 70-98% of stages bind 2+ blocks (e.g., shared scene UBO + per-draw UBO), so
     whole-stage dedup recovers only 0.30-0.36 MB/fr on MK8/Splatoon while per-block dedup via
     `ubo_cache` recovers 0.97-1.15 MB/fr. Blocks `> 256 B` are 28-32% of copies but 69-81% of
     bytes.
   - Menu also uploads 733 KB/fr of ALU constants because `alu_cache` caps at 64 words (256 B).

4. **Broken fast paths and single-slot reuse in `Raster::Impl::draw` (`gx2_vk_raster.cpp`,
   `gx2_vk_resources.cpp`).**
   - Persistent GPU-resident StreamOut buffers keep `has_stream_outputs()` true on 99.7% of draws
     in MK8 and Splatoon, completely disabling `FetchInputs::fast_cache` (0/893 MK8, 0/952
     Splatoon), disabling `share_range` (0 hits), and forcing `materialize_stream_outputs` on
     every `sample_fast` call (0.09 ms/fr). On Menu, 565/884 draws exceed `used_buf_count <= 2`.
   - `fast_programs` hits only 25-51% because it keys on raw `surface.format` instead of
     `ViewClass`/`NumericClass` (410 misses/fr in Menu), checks global `regs_gen` (135-176
     misses/fr when shaders alternate), and is 1-way direct-mapped (49-166 misses/fr).
   - `fast_samp_memo` has only 2 slots, missing 1,063-2,823 times/fr into `sampler_fast`.
   - `FetchInputs::decode` has only 1 slot (28-42% hit rate).
   - `can_reuse(1)` (PS textures) requires matching `previous.program` and only checks the single
     previous draw, hitting only 15-36% of draws, and `stage_needs_soft_border` runs 1,290-1,676
     times/fr while returning true 0 times/fr.

## Done criteria

1. Every fix has a synthetic regression test in `tests/` (no console files) that fails with the fix
   reverted and passes with it applied.
2. `make test-core`, `make -C tests check-vulkan` (validation on, zero VUIDs), `make host`,
   `latte_test`, and `latte_tcl_test` (100 consecutive runs) pass on the final branch (and build +
   unit tests pass on each commit). Note: `nandstore_test` is a known failure on base `2091719`;
   run the remaining tests in `scripts/check.sh` individually and record each result.
3. `gx2_zero_alloc_test` still reports 0 allocations, 0 frees, and 0 readback bytes.
4. Before-and-after measurements under `flock /tmp/rpxrecomp-bench.lock` on Menu (1200-1499), MK8
   race (2200-2499), and Splatoon title/plaza (1200-1499), at least two alternating runs each
   (excluding any stalled runs, with exclusions noted):
   - Per-thread CPU ms/frame (CP thread and guest threads via `schedstat`) and total process CPU
     ms/frame, showing a clear CP-thread reduction on all three titles with no GPU time regression.
   - Before-and-after cache hit rates (`ubo_cache`, `stage_data_cache`, `fast_programs`,
     `FetchInputs::fast_cache`, `sample_cache`, `fast_samp_memo`, `find_geometry`, display lists)
     and stage upload bytes.
5. Screenshot visual check of Menu, MK8 race, and Splatoon title/plaza for rendering defects.
   **Manual (user).**
6. Fresh-context review by Claude Sonnet 5.5 (`claude-sonnet-5-5`, medium effort, via
   `delegate_task` on `claudeAgent` in an isolated worktree) grading every done criterion with
   evidence, with all blocking findings resolved.

## Chunks

Each chunk lands as one logical commit on `perf/retained-draw-state` (no push or PR). Keep out of
`latte_cp.cpp` wait/wake paths (`perf/event-driven-waits`), uffd/pagemap/`changed_levels`/
`submission_draw`/`invalidate_textures_only` (`perf/write-tracking`), and reconcile/remapped/WC
bounce copies (`perf/upload-copies`).

1. **CP register writes, shadow copies, `mark_all_dirty`, display-list cache, and `render_draw`
   caches** (worker: `claude-sonnet-5-5`, medium).
   - Skip unchanged register runs in `Processor::replay` (`WriteRange` fast equality check before
     stores/dirty loop, pre-flagged `0x288E0` side effect) and `Processor::write_words` (skip
     stores/dirty marks on unchanged words; fast-skip unchanged `LOAD_*_REG` runs while preserving
     `feature_stats_enabled()` counts and `0x288E0` / `0x3F40` / `0xC128` side effects).
   - Inline fast `memcpy` shadow updates in `replay()` (where `list.source` cannot overlap guest
     RAM) and avoid unnecessary shadow writes when bytes match, preserving `stream_save_range()`
     resolution and overlapping shadow `memmove` in the interpreter.
   - Remove redundant `mark_all_dirty()` from `CONTEXT_CONTROL` and `LOAD_*_REG` (relying on
     `write_words` dirty tracking; update `dirty_registers()` in `latte_test.cpp` to verify exact
     changed-register dirtying and add a test that `CONTEXT_CONTROL` / no-op `LOAD_*_REG` do not
     dirty unrelated state).
   - Widen `DisplayListCache::recent` (e.g. 2048x2 set-associative) and allow compiled display-list
     replay when `predicate.active` is set (since `replay()` invokes `draw()` -> `predicated_out()`
     and `SET_PREDICATION` is never compiled; verify exact parity with interpreter on predicated
     occluded and visible draws and update `list_bypasses`).
   - Widen `Surfaces::tex_cache` (512x2) and `Surfaces::resolved` (1024x2) in `latte_render.cpp`.
   - Files: `runtime/latte_cp.cpp`, `runtime/latte_render.cpp`, `tests/latte_test.cpp`.
   - Skills: `test-driven-development`.
   - Verify: `make -C tests latte_test && ./tests/build/latte_test`, `make -C tests check-vulkan`,
     `gx2_zero_alloc_test`, `latte_tcl_test` (100 runs).

2. **CPU-visibility `batch_epoch` discipline and empty-range `sample_cache_epoch` preservation**
   (worker: `claude-sonnet-5-5`, medium).
   - Only advance `Processor::batch_epoch` at real CPU-visibility or memory-mutation boundaries:
     - `Processor::run()`: only when `sync_pages` is true (new submissions or `list_writes`), not
       on budget-resume iterations; remove redundant `advance_batch()` at `stack.empty()`.
     - `WAIT_REG_MEM`: only when `rescan` is true (memory wait or blocked register wait).
     - `sync_surface()`: do not advance `batch_epoch` on unbounded non-CPU GPU cache syncs. For
       bounded `SURFACE_SYNC` (`control & 0x18C00000u`), keep the existing targeted page scan and
       only advance/invalidate when the range overlaps tracked static/UBO/shader memory (or notify
       the exact range).
     - `writeback()` / `publish_completed_writes()`: pass ranged invalidation instead of globally
       bumping `batch_epoch` for unrelated 4-8 byte timestamp/occlusion/read-pointer writes.
   - In `Resources::invalidate(address, bytes, published)`: only call `bump_batch()` when
     `bytes == 0` or `[address, address+bytes)` overlaps `StaticGeom` or tracked host-cached ranges
     (keep `invalidate_textures_only()` untouched for `perf/write-tracking`).
   - In `Resources::invalidate_textures(address, bytes)`: when `bytes != 0`, query `texture_index`
     first and only bump `sample_cache_epoch` when `!changed_textures.empty()`.
   - Add synthetic tests in `tests/latte_test.cpp` and `tests/latte_gpu_test.cpp` proving:
     (a) a non-overlapping `SURFACE_SYNC` / writeback does not reset `batch_epoch` or
     `sample_cache_epoch`; (b) a CPU write to a UBO/shader/geometry across a new submission,
     `WAIT_REG_MEM`, or overlapping bounded `SURFACE_SYNC` IS observed (not stale in `ubo_cache` or
     `find_geometry`).
   - Files: `runtime/latte_cp.h`, `runtime/latte_cp.cpp`, `runtime/latte_render.cpp`,
     `runtime/gx2_vk_resources.h`, `runtime/gx2_vk_resources.cpp`, `runtime/gx2_vk_raster.cpp`,
     `tests/latte_test.cpp`, `tests/latte_gpu_test.cpp`.
   - Skills: `test-driven-development`, `concurrency-debugging`.
   - Verify: `make -C tests latte_test && ./tests/build/latte_test`, `make -C tests check-vulkan`,
     `gx2_zero_alloc_test`, `latte_tcl_test` (100 runs).

3. **UBO, `StageData`, inline-block, and ALU staging deduplication**
   (worker: `claude-sonnet-5-5`, medium).
   - Gate `opt.inline_blocks` in `Raster::Impl::request_pipeline` (`gx2_vk_raster.cpp`, without
     modifying `gx2_shader*.h/.cpp` so `GX2_EMITTER_ID` stays unchanged) to small stages (e.g.
     `layout.vectors <= 16`, 256 bytes) so stages with large shared UBOs use `ubo_cache` and
     `block_ref_cache` instead of re-copying 1.0-1.2 MB/fr per frame.
   - For remaining small inline-block stages (`layout.mask != 0`), support `stage_data_cache` hits
     keyed by `(StageData, inline block (addr, size) bindings)` within the same
     `(stage_dedup_epoch, ubo_cache_epoch)` so repeated inline stages copy 0 bytes.
   - Extend `alu_cache` to cover larger ALU constant blocks (e.g. a small 64-entry secondary cache
     up to 256 words / 1 KB, zero steady-state allocations) to cut Menu's 733 KB/fr ALU uploads.
   - Add synthetic tests in `tests/latte_gpu_test.cpp` proving: (a) shared UBOs > 256 B hit
     `ubo_cache` and still observe guest updates across CPU-visibility boundaries; (b) repeated
     small inline-block stages hit `stage_data_cache` and still observe guest updates across
     boundaries; (c) > 64-word ALU constant reuse produces identical rendering and observes updates.
   - Files: `runtime/gx2_vk_raster.cpp`, `tests/latte_gpu_test.cpp`.
   - Skills: `test-driven-development`.
   - Verify: `make -C tests check-vulkan`, `gx2_zero_alloc_test`, plus quick check on warm GPU time
     and upload bytes.

4. **`Raster::Impl::draw` fast paths and wider state reuse**
   (worker: `claude-sonnet-5-5`, medium).
   - Track a StreamOut dirty address bounding box `[stream_lo, stream_hi)` in `Resources`:
     - Skip `materialize_stream_outputs` in `sample_fast` when a texture does not overlap
       `[stream_lo, stream_hi)`.
     - Allow `FetchInputs::fast_cache` and `share_range` when the draw's bound buffers do not
       overlap `PageKind::StreamOut` (instead of disabling whenever `has_stream_outputs()` is
       globally true), and expand `used_bufs` from 2 to 4.
   - Widen `FetchInputs::decode` from 1 slot to a 16-entry direct-mapped cache.
   - Upgrade `fast_programs` to 2-way set-associative (`[128][2]`), keyed by canonical
     `NumericClass` and `ViewClass` (instead of raw `surface.format`) and a compact shader-register
     digest (instead of global `regs_gen`).
   - Widen `fast_samp_memo` from 2 slots to a 64-entry direct-mapped table; widen `sample_cache` in
     `Resources` from 256 1-way to 512 2-way; add a fast-skip for `stage_needs_soft_border` via
     per-stage sampler feature bits tracked in `render_draw`; add a multi-slot (16-entry) per-stage
     resolved texture-record cache in `Raster::Impl` (keyed by program uses + texture/sampler state
     digest + `sample_version`/`target_version`/`retain_epoch`, reusing `TextureRecord`s and
     `RawView`s while still calling `r.reuse_slot` and handling feedback/scaled targets).
   - Add synthetic tests in `tests/latte_gpu_test.cpp` covering: StreamOut non-overlap fast fetch
     vs overlap materialization, `fast_programs` alternating shaders and differing formats of the
     same `ViewClass`, multi-slot texture-record cache invalidation on texture/target change, and
     `stage_needs_soft_border` fast-skip vs active border mode.
   - Files: `runtime/latte_render.cpp`, `runtime/gx2.h`, `runtime/gx2_vk_resources.h`,
     `runtime/gx2_vk_resources.cpp`, `runtime/gx2_vk_raster.cpp`, `tests/latte_gpu_test.cpp`.
   - Skills: `test-driven-development`.
   - Verify: `make -C tests check-vulkan`, `gx2_zero_alloc_test`, `make test-core`, `make host`,
     `latte_tcl_test` (100 runs).

5. **Re-measure, evaluate Chunk 6 (display-list draw templates), and cross-model review**
   (measurement worker: `claude-sonnet-5-5`, medium; reviewer: `claude-sonnet-5-5`, medium, fresh
   isolated worktree).
   - Run alternating before/after benchmarks (`cafe_fix2` vs new `cafe`) on Menu, MK8 race, and
     Splatoon title/plaza under `flock /tmp/rpxrecomp-bench.lock` (at least 2 clean runs each,
     recording per-thread `schedstat` CPU ms/fr, `Latte frame` metrics, and probe cache hit rates).
   - Only if Chunks 1-4 leave a large in-scope remainder (> ~0.8 ms/fr in `latte_cp.cpp` +
     `Raster::Impl::draw`), propose and implement a full display-list draw-template compiler;
     otherwise keep it in Later.
   - Run full verification suite (`make test-core`, `make -C tests check-vulkan` with zero VUIDs,
     `make host`, `latte_tcl_test` 100 runs, `gx2_zero_alloc_test`).
   - Run fresh-context review with Claude Sonnet 5.5 (`claude-sonnet-5-5`, medium) graded against
     all done criteria, fix any findings, and re-verify.

## Progress

- Step 1 (Research & baseline/probe measurement) complete (2026-12-17).
  - Raw logs, `schedstat.json`, `perf.data`, summaries, and `probe1.patch` stored outside the repo
    at `~/.local/state/rpxrecomp-retained-draw-bench/` (subdirs `rds-base-*`, `rds-perf-*`,
    `rds-probe-*`, `rds-probesim-*`).
  - Waiting for user's "go" before committing this plan and starting Chunk 1.

## Friction

- 2026-12-17: Shared `flock /tmp/rpxrecomp-bench.lock` queue had several concurrent threads
  waiting, delaying baseline/probe runs by tens of minutes.
- 2026-12-17: The measurement worker's first Part 1 background job hit a 30-minute timeout after 3
  of 6 runs and had to be split/resumed.
- 2026-12-17: Hardware LBR (`perf record --call-graph lbr`) is unavailable on this host ("Failure
  to open any events"); fell back to `-F 1999` plain + `-F 499 --call-graph dwarf,8192` (~83%
  unwind recovery).
- 2026-12-17: Splatoon baseline run 2 (`splatoon-2`, CP 14.53 ms, interval 50.60 ms) and first
  Splatoon probe run (`rds-probe-splatoon-1`) degraded under variance/load and required extra clean
  runs (`splatoon-3`, `rds-probe-splatoon-2`).
- 2026-12-17: `run.sh` creates `nand-<basename>` reflinked directories inside the sibling
  `scan-bench` directory.
- 2026-12-17: Guard hook blocked an in-place `sed` in the worker's own helper script (worked around
  with file write/edit).

## Later

- Full display-list draw-template compiler (pre-decoded register deltas coalesced per draw + cached
  draw templates pointing directly to `Program`, `PipelineSlot`, `FetchInputs::Layout`, and
  resolved textures): only build if Chunks 1-4 leave > ~0.8 ms/fr of in-scope CP cost.
- `mk8` sim run uploaded less (8.3 MB vs 10.1 MB baseline); verify why during final A/B if
  observed again.
- Clean up `~/.local/state/rpxrecomp-retained-draw-bench/probe-host` once final measurements are
  complete.
