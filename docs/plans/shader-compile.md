# Shader compilation during Vulkan prewarming

## Goal

Reduce the wait for the first draw when cached pipelines are still being built.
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
4. Have a fresh reviewer check scheduling and lifetime assumptions, run focused
   cases and grade these criteria.

## Chunks

- [ ] Establish a baseline using the synthetic fixture and isolated caches.
      Use a scratch probe for the large backlog and keep measurements outside Git.
- [ ] Give requested stages and pipelines priority in `runtime/gx2_vk_raster.cpp`.
      Reuse in-flight work. Verify the old and new schedulers on the same fixture.
- [ ] Cover scheduling and rendered output in `tests/latte_gpu_test.cpp` and
      the prewarm suite. Update `docs/graphics.md` with the measured behavior.
- [ ] Run the broader checks, compare timings and review the final branch.

## Progress

- Base `d259255d`. The fast compiler queue accepts up to 224 startup recipes
  before the first draw. New stages, library tasks and requested pipelines
  share that FIFO. The separate optimization pool handles optimized links and saves.
- Logs and probes live in `~/.local/state/rpxrecomp/shader-compile/`.

## Friction

- None so far.

## Later

- Check a different driver and game workload before drawing conclusions about
  gameplay frame times. A queue change cannot shorten a driver call already running.
