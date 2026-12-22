# Replay captured Latte command streams

## Goal

Record a window of real GPU work once, then replay it without the title, so that every renderer
change is measured on identical input. Use it to decide whether splitting command decoding from
draw translation and recording is worth building.

## Why

Current comparisons run live titles. Scenes differ between launches (MK8's AI racers, the Menu
plaza camera), so recent renderer work had to pair frames by draw count, and milestone 3 could not
separate its changes from run-to-run variation.

## Design

`latte::Processor` already takes its memory map, clock and submissions from outside, and
`cp_worker` in `runtime/latte_tcl.cpp` is the only live consumer. Capture and replay sit there.

**Capture** (`RECOMP_LATTE_CAPTURE=<file>`, with a start frame and a frame count):

- At the start frame, wait for submitted GPU work, then save the CP registers and the guest memory
  the CP can map. Skip zero pages.
- Before each submission is consumed, save its bytes and flags, plus the pages the guest changed
  since the last one. Also save register writes, flips and clock samples, in order.
- Find changed pages by comparing with a shadow copy. This is slow, but it does not disturb the
  renderer's own write tracking. Capture speed does not matter.

**Replay** (`cafe --latte-replay <file>`):

- Map guest memory at the usual base, restore the snapshot, and run the real CP and renderer
  offscreen.
- Apply each submission's page writes outside the timed region, through normal stores, so the
  write trackers see them. Then time the CP on that submission.
- Loop the window: the first pass warms caches, later passes are measured. Restore the snapshot
  between passes, outside the timed region.
- Print the existing frame statistics per frame, and optionally a hash of each scan-out image.

**Details settled from the code:**

- `Processor` keeps state outside its registers (shadow banks, load and shadow enables, index type,
  instance count, predicate, sampled clock). Give it a save and restore pair for all of it, valid
  only while the CP is idle: no queued submissions, no open indirect buffers, no pending writebacks.
  Start the capture at the first such point after the start frame.
- Scan-out comes from `avm::scan_buffers`. Record its result with each presented frame, and let
  replay supply it.
- Record guest memory changes in 64-byte pieces, not whole pages, so replay does not store bytes
  the guest never wrote. CP and GPU writebacks also show up as changes. Replay repeats them, which
  is harmless for results but can mark extra pages dirty.
- A wait ends in replay exactly where it ended in the recording. Each `WAIT_REG_MEM` that passes is
  recorded, after a scan of guest memory, and replay lets no wait pass without that record.
- While capturing, a frame ends only when the CP is blocked or out of work, so replay can stop at the
  same command. Replay fails if a frame's draw or retired total differs from the recording.
- Targets are loaded again between passes, outside the timed region. Targets that a title first
  draws inside the window are created again in every pass, as in the live run.

**Limits to state in the docs:**

- Guest writes that race with the CP are applied at the next submission boundary.
- Replay removes contention from guest threads, so it measures renderer cost, not whole-title
  frame rate. Confirm any kept change in a live title.
- Render targets drawn before the window are written to guest memory when the capture starts, and
  their layouts are recorded. Every replay pass drops its targets and loads these again. Multisampled
  targets keep one sample per pixel, and multisampled depth is only kept when it is uniform.
- Captures contain title data. Keep them outside the repository and never publish them. Repository
  tests use synthetic streams only.

## Done criteria

1. A synthetic stream (register state, draws, a guest write between submissions, an end-of-pipe
   write) captured and replayed gives the same retired count, draw count, memory writes and image.
   Check: a new test in `make -C tests check-vulkan`.
2. A truncated or altered file, or one from another format version, is rejected with a clear error.
   Check: the same test.
3. With capture off, the live path adds one branch to each drained batch, clock sample, wait packet and
   direct register access, and nothing else.
   Check: review, plus `check-vulkan-zero-alloc`.
4. Captures of 300 frames from Menu, an MK8 race and Splatoon replay without a CP fault, with the
   same draw count per frame in every pass.
5. Across 5 replays of each capture, the spread (max minus min) of mean CP time is at most 2%.
   This is the point of the tool. If it fails, find the source before building on it.
6. Replayed images match across passes and launches, checked by hash.
7. **Manual (user):** the replayed Menu, MK8 and Splatoon images look right.
8. `make test-core` and `make test` pass.

## Chunks

- [x] 1. File format, reader and writer, with rejection tests.
- [x] 2. Capture in `cp_worker`, tested with a synthetic stream.
- [x] 3. Replay entry point and per-frame statistics.
- [x] 4. Real captures and the spread measurement (done by the planner).
- [x] 5. `docs/graphics.md`, `docs/spikes.md` and `docs/runtime.md`.

## Decision after this scope

Prototype two threads as its own scope: one decodes PM4 and resolves state, the other looks up
resources and records Vulkan. Keep it only if replay shows at least 25% less time per frame on the
slower of the two threads than on today's single thread, on two of the three titles.

Known hard parts: predicated draws and memory waits that need GPU results, guest writes between
decode and record, and render targets later sampled as textures.

## Progress

All chunks are done, in two pull requests: recording first, then replay. Open: criterion 5, on an idle
machine.

| Title, 300 frames | Instructions/frame, two launches |
|---|---|
| Menu | 33.13 M, 33.17 M |
| MK8, before the race starts | 37.16 M, 37.17 M |
| Splatoon, title screen | 42.35 M, 42.35 M |

- Criteria 1, 2 and 8: met.
- Criterion 3: met by review. The wording first allowed one branch in total. The cost of the four was not
  measured. `check-vulkan-zero-alloc` passes, but fails intermittently on a busy GPU, on `main` too (#158).
- Criterion 4: met, except that the MK8 window ends before the race is under way.
- Criterion 5: **not met yet**. With an earlier capture format, four of six launches were between 3.29%
  and 8.61%. The final format has only been timed while other programs used the machine.
- Criterion 6: met, in five passes of two launches of each title.
- Criterion 7: met. 60 replayed images are identical to screenshots of the live titles, and the user
  confirmed that they look right.
- The titles ran on a host built from an older commit with the same capture and replay code, because the
  local title bundles do not match the ABI of `main`.

**Why timings vary:** the replayed work does not. On a busy machine CP time was up to twice as high, but
instructions differed by at most 0.07% between the passes of a launch and 0.25% between launches. Slow
passes had bursts of 50 to 100 slower frames, at a different place each time. Compare small changes by
instructions. They do not show cache misses or time in the kernel, so check CP time on an idle machine.

Differences from the design:

- Memory is scanned once per drained batch, and again whenever a wait ends, not before each submission.
  GPU work is finished before each scan, so fences match what replay has published.
- Replay runs each submission separately. It does not reproduce live batching, guest-requested flushes or
  the 500 us deferral, so flush and submit counts can differ from the live run.

Known gaps:

- No test fails if capture stops finishing GPU work before a scan, and none covers a failed read of the
  instruction counter.
- The images on screen at the start are drawn again from their targets. If a title drew over such a
  buffer without showing it again, replay shows the new content until the output's next flip.
- If the last buffer an output asked for before the window could not be shown, replay starts that output
  empty, not with the older image that the title still showed.
- The HOME overlay taking or releasing the GPU during a capture is not handled.
- An occlusion query already open at the start frame may not replay.
- A draw predicated without waiting depends on GPU timing, so replay can decide it differently. The frame
  check then stops the replay.
- The cost of scanning a title's guest memory is not measured.

## Later

- Share a synthetic capture for use in CI.
