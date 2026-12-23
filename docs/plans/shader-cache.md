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
  loading the archive when it creates the device. The system's own first renderer has another key and
  leaves that archive for the title.
- **One writer:** the window and the title share a driver cache file. A process saves it only after adding
  to it, compared with what the driver returned at startup, so the window no longer writes its older
  copy over the title's.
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

- [x] Archive and driver cache limits
- [x] Capture kernels in the archive
- [x] Early load from Cafe's window
- [x] Docs, measurements, review

## Progress

- Rebased onto main at 6e36e83a. The guest clock now stands still while a new capture kernel compiles.
- Criteria 1 to 3 and 6: `check-vulkan`, `cargo test --locked` and the other `test-core` checks pass on
  the rebased code (AMD RADV).
- Criterion 4: started from the library, the title's archive is opened once, on the prefetch thread.
- Criterion 5: Splatoon, 600 frames, recipes only. The worst renderer frame used 848 to 1,078 ms of CPU
  time on the old base and 117 to 210 ms with the fix. No frame waited over 8 ms for shaders. The last
  two runs shared the machine with other work.
- Not tested: other GPUs and drivers, Mario Kart 8 with the fix, and real caches over 128 MiB. The tests
  use synthetic ones.
- An independent review of ca319c5b found two save bugs, both fixed: a second save could be queued during
  a running one and skip the wait, and a failed save forgot its changes. `prewarm-capture` now covers the
  failed save. No test covers the first one. All checks passed again after the fixes.

## Friction

- The guard blocks a whole command for one in-place `sed` on a scratch file.
- `/tmp` ran out of quota several times and lost command output. Builds and logs moved to other folders.
- `harness_scorecard_test.py` fails when `TMPDIR` is inside a git checkout.
- A runner that calls the `check-vulkan` commands directly misses `RECOMP_VK_READBACK_STRICT`, which
  the Makefile exports for those targets only.
- `staged-guest-read` fails when `/tmp` is out of quota, because `tmpfile()` ignores `TMPDIR`. A private
  `/tmp` through `bwrap` avoids it.

## Later

- Two processes that both add to the driver cache keep only the last one's save.
- Remove archives of old emitters. A development machine held 158 of them, 2.6 GB.
- Compress archives. zstd level 3 shrank the largest one 4.5 times.
- Build stream-out kernels from the installed files before the first run.
