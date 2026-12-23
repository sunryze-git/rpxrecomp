# Keep compiled shaders between runs (#181)

## Goal

Shaders compiled in one run are ready in the next, for large archives, full driver caches, titles
started from Cafe's window and stream-out captures. Compiling before the first run is shelved (#10).

## Decisions

- **Recipe archive:** raise the size cap to 512 MiB, so the limit of 4,096 recipes applies first at the
  95 KiB per recipe seen in practice. Log a failed save. Saves rewrite the whole file, so leave at
  least 20 times the length of the last save before the next one.
- **Driver cache:** always save it. When the file on disk is over 128 MiB, start an empty one. That drops
  entries of old emitters, and the recipes rebuild what the title uses.
- **Early load:** Cafe's window starts a title's process with its title ID, so that process can start
  loading the archive when it creates the device.
- **Stream-out:** store the SPIR-V of each capture kernel in the archive and build its compute pipeline
  on the workers at startup. Count the remaining waits in `shader_wait`.

## Done criteria

1. An archive over 128 MiB saves and loads: `gx2_vk_raster_test archive-size`.
2. A driver cache over its cap is replaced at the next start, not kept full: `gx2_vk_prewarm_test.py`.
3. A capture pipeline from an earlier run is built before its first draw, and the draw builds no other:
   `gx2_vk_raster_test prewarm-capture`.
4. A title started through Cafe's Qt path reads its archive on the prefetch thread: system call trace.
5. Splatoon with recipes only no longer spends 0.7 s compiling its capture kernel on the renderer
   thread: headless runs against the base build.
6. `make -C tests check-vulkan` and `make test-core` pass.

## Chunks

- [ ] Archive and driver cache limits
- [ ] Capture kernels in the archive
- [ ] Early load from Cafe's window
- [ ] Docs, measurements, review

## Progress

## Friction

- The guard blocks a whole command for one in-place `sed` on a scratch file.

## Later

- Remove archives of old emitters. A development machine held 158 of them, 2.6 GB.
- Compress archives. zstd level 3 shrank the largest one 4.5 times.
- Build stream-out kernels from the installed files before the first run.
