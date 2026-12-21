# First-draw shader compilation

## Goal

Reduce first-draw shader compilation stalls during Vulkan startup and texture upload.
Keep shader output, draw order, cache keys, worker counts and failure handling intact.

## Done criteria

1. Compare the same synthetic Vulkan archive and draw on the original and changed
   renderer. Count unrelated pipeline builds ahead of the draw and measure time
   through the first flush for both a new shader and a queued cache hit. Check an
   idle queue as a control. Keep the change only if it removes material waiting.
2. A requested pipeline can pass unrelated speculative builds. A queued hit uses
   the existing result and builds once. Add a deterministic regression to the
   Vulkan raster tests that checks ordering, work counts and pixels without a
   wall-clock speed threshold.
3. Preserve failure retry, teardown, prewarm retention and parallel library
   creation. Run the focused raster cases, `python3 tests/gx2_vk_prewarm_test.py
   build/recomp/tests/gx2_vk_raster_test`, `make test` and `git diff --check`.
   Record any missing coverage.
4. For texture upload, compare the first textured draw with
   identical inputs before and after the change. Verify fixed kernels use the
   existing shader generators, the output matches and no runtime shaderc call
   remains for them in native builds. Run tiled upload and texel parity tests,
   build the native host, and exercise the runtime fallback separately.
5. Have a fresh reviewer check scheduling and lifetime assumptions, run focused
   cases and grade these criteria.

## Chunks

- [x] Establish a baseline using the synthetic fixture and isolated caches.
      Use a scratch probe for the large backlog and keep measurements outside Git.
- [x] Give requested stages and pipelines priority in `runtime/gx2_vk_raster.cpp`.
      Reuse in-flight work. Verify the old and new schedulers on the same fixture.
- [x] Cover scheduling and rendered output in `tests/latte_gpu_test.cpp` and
      the prewarm suite. Update `docs/graphics.md` with the measured behavior.
- [x] Generate the five fixed texel compute shaders at build time with the
      existing shaderc code.
      Feed them to `runtime/gx2_vk_texel.cpp` in native builds. Keep runtime
      generation where target executables cannot run on the build machine.
      Verify the driver trace, first textured draw, and texel and tiling parity.
- [x] Run the broader checks, compare timings and review the final branch.

## Progress

- At base `d259255d` the compiler queued up to 224 startup recipes ahead
  of the first draw. New stages, library tasks and requested pipelines
  shared that FIFO. A separate pool handles optimized links and saves.
- Logs and probes live in `~/.local/state/rpxrecomp/shader-compile/`.
- `d012513c` prioritizes draw work on the existing workers. A ticket moves a
  queued recipe into the draw queue under the pool mutex. Once a worker has
  claimed the ticket, the draw waits on its original future. The archive can
  lock the pool. Workers release the pool lock before touching the archive.
- The new ordering fixture failed at the sample-mask assertion with the baseline
  renderer. Both queued and missing shader paths passed on the candidate with
  zero Vulkan validation errors or warnings.
- The prewarm suite, asynchronous draw and failure fixtures, program retention
  and pipeline libraries with optional features enabled and disabled passed.
- The native Qt host built with `make -f runtime/host.mk -j4 JOBS=4`. The final
  Nix shell run of `JOBS=8 make test` passed, including the Vulkan suite.
  Homebrew tools, local shader captures and real UCDB data were unavailable.
  The validation fixture injects a warning and the mods fixture rejects two
  intentionally invalid manifests.
- A separate link-time probe reported 0, 6, 8 and 12 logical CPUs to exercise
  pools of 2, 3, 4 and 6 workers. The ordering and parallel-library tests
  passed at each size with clean validation. See `worker-count.patch`.
- A separate GDB trace of the first textured draw identified a synchronous
  `DetileToLinear` compile in `TexelPipe::kernel`. In the untraced control the
  shaderc call alone took 68.2 ms of 72.3 ms through the first flush.
- `9a64523b` links a native generator with the existing shader objects. This
  embeds 115,168 bytes of SPIR-V in the native Linux build. Vulkan pipeline
  creation is still lazy. The shader archive version and keys are unchanged.
- The host and test builds generated identical files. A separate comparison
  against the original five builder calls matched every SPIR-V word. All five
  modules passed `spirv-val` for Vulkan 1.2 and 1.3. Make dry runs confirmed
  regeneration on changes to the shader code, ABI, mapping and generator.
- `texel-pipe-parity` matched 928 cases and 1,012 dispatches in each build.
  The native fixture observed no shaderc calls during that case. Linking the
  old texel implementation into the new fixture failed the compile-count check.
  Tiled upload, tiling parity and texel parity passed with clean validation.
- The software Vulkan driver (llvmpipe) matched 1,006 texture cases and 1,162
  dispatches, including D24_UNORM_S8_UINT which RADV skipped. The priority
  fixture and the texture tests passed with clean validation on that driver.
- A separate Linux test build forced the runtime fallback with a mismatched
  `TEXEL_TARGET`. MinGW also compiled the changed raster and texel sources
  to Windows objects without running a target tool. No Windows executable
  was linked or run.
- `e61d55a0` compares each embedded module with the corresponding runtime
  builder in the ABI test. The check rejected a one-word change to a scratch
  copy of the detile shader and passed with the actual generated file. A
  clean native build and a fallback build both passed the ABI test.
- Fresh reviews of the scheduler, native build and test-only follow-up found
  no blockers. The timing runs used the final production code at `9a64523b`.
  Only tests and this plan changed afterward.

### New shader and texture in the same draw

The combined probe compares `d259255d` with both optimizations enabled. It
uploads a 64 by 64 integer texture and requests a new pixel shader that rotates
the four channels. The 224-recipe runs have the vertex shader available. A
fully empty cache needs both stages. All 44 pairs produced the expected 16,384
words. The final renderer won every pair through both flush and GPU completion.

| Cache at launch | Original (ms) | Final (ms) | Original through GPU completion (ms) | Final through GPU completion (ms) |
| --- | ---: | ---: | ---: | ---: |
| Empty | 72.06 | 9.01 | 72.82 | 9.83 |
| Two recipes and driver cache | 65.41 | 2.35 | 66.10 | 3.12 |
| 224 recipes only | 75.53 | 11.14 | 76.22 | 11.84 |
| 224 recipes and driver cache | 66.05 | 2.26 | 66.91 | 2.98 |

The first two timing columns end at flush. Each row gives medians of eleven
alternating pairs from `alu/actual/combined01`. Shader compilation and texture
upload can overlap. These timings already include both effects.

### Scheduling measurements

The synthetic case uses the test build on a Radeon RX 9070 XT with RADV.
The same fixture linked against each renderer draws a literal color immediately
after raster creation. The archive contains 224 recipes generated by the ALU
suite and a literal shader. One draw requests the final recipe. Another uses a
different literal and must compile a pixel shader. Mesa's separate disk cache is
disabled. Each run starts from the same files and the pair order alternates.
Times below are median milliseconds from draw through flush, excluding archive
loading, raster construction, readback and draining the other jobs on exit.

| Cache at launch | Request | Baseline | Final | Faster pairs |
| --- | --- | ---: | ---: | ---: |
| Recipes only | Last recipe | 33.54 | 2.20 | 9/9 |
| Recipes only | New pixel shader | 34.38 | 2.34 | 9/9 |
| Recipes and driver cache | Last recipe | 1.95 | 1.06 | 9/9 |
| Recipes and driver cache | New pixel shader | 2.60 | 1.63 | 9/9 |
| Two recipes and driver cache | New pixel shader | 1.99 | 2.01 | 4/9 |
| Empty | New vertex and pixel shaders | 2.94 | 2.94 | 5/9 |

With recipes alone, the median number of base pipeline creations started by
the first flush fell from 224 to 6 for a hit and from 225 to 7 for a miss.
Final counts and all readback words matched in every pair. The small-cache
controls varied in both directions over repeated runs. The scheduling benefit
depends on there being a backlog. Final data is in `alu/actual/all-final01`.
The scheduler-only runs are in `alu/actual/pairs01` and `alu/actual/controls01`,
with the scratch fixture changes in `probe.patch`.

With `VK_EXT_graphics_pipeline_library` hidden, seven more pairs per case
exercised monolithic pipelines. With recipes alone, the hit changed from 62.75
to 3.11 ms and the miss from 64.52 to 3.16 ms, each faster in all seven pairs.
With the driver cache present, the hit changed from 1.30 to 1.27 ms (4/7) and
the miss from 3.07 to 2.73 ms (6/7). Pixels and final build counts matched in
all 28 pairs in `alu/mono/mono01`.

### Fixed texture shader measurements

The same probe sampled a 64 by 64 unsigned integer texture. Each run compared
all 16,384 output words with the identity shader's input. The baseline here
already includes the scheduling change. The two columns give median milliseconds
through the first flush. Each row has eleven alternating pairs.

| Cache at launch | Runtime compilation | Embedded SPIR-V |
| --- | ---: | ---: |
| Empty | 71.97 | 8.79 |
| Two recipes and driver cache | 64.20 | 2.30 |
| 224 recipes only | 71.02 | 12.52 |
| 224 recipes and driver cache | 65.65 | 2.17 |

All 44 pairs in `alu/actual/embed-final01` finished the first draw faster,
including the GPU completion wait. Pixels, total graphics builds and guest
stage counts matched throughout. The synchronous compute shader compilation
was outside the renderer's `shader_wait` counter. The fixture now also reports
the first tiled upload separately from steady uploads.

### Concurrency checks

An isolated ThreadSanitizer stress test used the compiler class extracted from
the renderer. It promoted jobs concurrently, ran nested library work, tested
exception propagation and drained the queues during teardown. All 35,840 jobs
ran once across 2, 3, 4 and 6 workers. The RADV ordering test passed under
ThreadSanitizer with Mesa's disk cache disabled. Full Vulkan sanitizer coverage
is inconclusive. Both the original and changed renderer reported races in
RADV's `record_key_compare` during the parallel library and cache-seeding
tests, including with Mesa's disk cache disabled. Other reports involved Mesa
disk workers and software driver fences. See `tsan/` for the unsuppressed logs.

## Friction

- The first retention run omitted `RECOMP_VK_TEST_SMALL_CACHE=1`. It passed with
  the Makefile settings. The initial benchmark workers stopped before obtaining
  valid results. Two extra ALU gap cases used unsupported opcodes, so the final
  probe uses the supported main suite and two known literal patterns.
- In the stock timing mode an untimed setup draw could drain the prewarm queue.
  The scratch fixture removes it and samples the first draw immediately after
  constructing the raster. The empty unsupported-feature heading is normal.
  The probe checks notes, counters and every output word.
- The first review also needed the Makefile's small-cache and shaderc settings.
  GPU checks shared a lock with the full suite. The Make dry run for a changed
  generator needed the same relative path spelling as the prerequisite.
- The baseline sanitizer build also needed the UI headers referenced by the
  renderer. A reviewer used a fresh directory after the guard blocked a
  variable-based cleanup command.

## Later

- Check a game workload before drawing conclusions about gameplay frame times.
  A queue change cannot shorten a driver call already running. Sustained demand
  can delay speculative recipes.
- A shaderc library upgrade alone does not trigger regeneration in an existing
  build directory. Use a clean build to compare different compiler versions.
