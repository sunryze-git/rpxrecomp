# Fast title experiments on Linux

Use an existing setup with a current host, root, IOSU and NAND. From the repository root
in the development shell, rebuild just System Settings and keep its generated sources
and objects.

```sh
scripts/setup.sh --only set
scripts/spike.py build/recomp/bundles/set/set.so --cold --seconds 20 --loading 5
```

Use the actual filename in the bundle directory. After changing the runtime, rebuild
the host with `make -f runtime/host.mk -j8`. After changing the recompiler, rerun
`scripts/setup.sh --only set`. The existing `--title` option still includes the Menu
and system prerequisites. For an arbitrary game, run the recompiler directly on its
title directory with `--keep-build`, with `RPX_SKIP_HOST=1` if the host is current.

To time both a forced bundle build and the following incremental build, then launch once:

```sh
scripts/spike.py build/recomp/bundles/set/set.so \
  --clean 'make -B -C build/recomp/bundles/set/build -j8 ../set.so' \
  --incremental 'make -C build/recomp/bundles/set/build -j8 ../set.so' --cold
```

The second command measures a no-op unless inputs changed. A forced build can still
hit compiler caches. Use `CCACHE_DISABLE=1` for an uncached ccache run. Commands use
argument splitting without shell expansion. Use `--runs 0` for builds alone, or
`--target 'env DRI_PRIME=1'` to select another GPU on a compatible Mesa system.
A target wrapper receives the host and bundle paths and must forward stderr and
the profiling environment. The runner terminates the process group at the deadline.
Use disposable save data for experiments.

## Reading the JSON lines

- Build measurements cover the supplied commands. The adjacent `*.so.build.json`
  records the last successful bundle submake, excluding code generation and host
  compilation. RSS is the maximum for one child process, in KiB, not a sum across
  parallel compilers. Sizes are in bytes. Builds use Python 3 and record
  `.text` size when GNU `size` is available.
- The runner enables `RECOMP_LATTE_FRAME_STATS`. First flip measures launch to the
  first frame log. The loading window starts at launch. Choose its end with
  `--loading` for the title and input sequence. Empty phases are null.
  `--cold` uses a fresh Latte cache per run. Driver and OS caches remain intact.
- Each phase reports mean wall interval, Linux guest execution thread CPU including
  HLE, CP thread CPU, GPU time on frames with completed timestamp batches, acquire
  and present call time, vsync thread sleep time, wakes per flip, recorder waits
  and shader waits. These overlap. GPU completion and presentation can lag a flip.
  Cold stages count shader compile requests after prewarm lookup. The first flip's
  stage count is separate because it has no preceding interval.
- Use `RECOMP_FRAME_CLOCK=1` to investigate frame-clock wakes. Keep the same clock,
  workload and device when comparing changes. These short runs guide experiments.

## Comparing renderer builds on the same work

Live runs of a title differ between launches. To compare two renderer builds, record a window once and
replay it with both, as described in [capture and replay](graphics.md#capture-and-replay). Alternate the
builds over several launches: the mean of one launch can differ from the next by more than the spread
inside it.

## Reuse and ABI changes

Generated PowerPC modules have their own chunks, declarations and import names.
The table maps each local import to its bundle index. The development shell already
uses ccache. Outside it, use `CC=clang CCACHE=ccache` or `CC=gcc CCACHE=sccache`.
A shared compiler cache reuses identical generated code across titles. Relocations,
different slots, declarations or flags can prevent reuse. ccache also hashes the
ABI header. Changing the compiler, ABI, slot, OPT, MARCH or PGO forces the bundle
submake to rebuild. Existing bundles without a `.build.json` manifest also rebuild
once to record it. Default optimization is unchanged.

Cafe skips incompatible manifested titles and offers a rebuild on the Storage page.
For direct launches the CLI reports both ABI versions. Older bundles without a
manifest still use the loader's exported ABI check. Rebuild after a runtime ABI
change and restart Cafe to replace already loaded code.
