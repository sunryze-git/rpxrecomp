# Mario Kart 8 first launch

## Goal

Mario Kart 8 starts on the first launch, when no shader cache exists yet.

## Done criteria

1. The cause of the null read on a launch with empty shader caches is known, with evidence. Proof: written under Progress.
2. 10 of 10 launches with empty caches pass the point of the crash, against 3 of 3 crashes before. Proof: headless runs of the same recipe on both builds.
3. The fix handles the general cause, not this title. Launches with warm caches and one other title behave as before. Proof: a regression test with synthetic inputs where the cause allows, and headless runs.

`make test` passes on the final branch.

## Progress

The cause is known and reproduced. No fix has landed: the approaches that work change how guest time
runs for every title, so they need a decision (see Options).

### Cause

The guest keeps running while the command processor waits for the host to compile pipelines, and the
GPU's late writes to guest memory then land on top of new CPU data.

1. Mario Kart 8 renders a scene with a depth buffer at `377CC000` (size `40000`), then ends the frame with
   `GX2DrawDone`. One submission clears that depth buffer five times.
2. While the main thread waits in `GX2DrawDone`, its Prepare Thread wakes from an `OSSleepTicks` poll of
   about 10 ms, reuses the memory and builds the next scene's parameters there. That thread does not wait
   for the GPU. It relies on the GPU finishing first.
3. With warm caches the five clears run within about 4 ms. With empty caches the command processor waits
   about 40 ms for pipelines between the first and second clear.
4. The second clear writes zeros over the new parameters. The next scene passes a null pointer from that
   block to `GX2SetPixelUniformReg` (`fn_0432F754`), which reads address 0.

Evidence: at the entry of `fn_029D1F40` the first scene's parameter block is the same cold and warm. The
second scene's block at `37802E58` is all zero when cold and filled when warm. With temporary logging,
the word at `37802EC4` held `37814938` at the second clear and 0 at the third, in 3 of 3 cold runs.

Commit 40da95d3 already keeps CPU writes made during such a stall. It misses this launch for two reasons:

- It only compares pages that a target watched when the submission began. Here those pages were not
  watched yet: the submission is the first to use the target.
- With that gap closed, a later submission stalls for about 70 ms and a color target at `3780C000` is
  stored over the same memory. The CPU wrote that page after the submission began, but the bytes equal
  the recorded baseline, so comparing contents cannot tell that they are new.

### Runs

Headless, one private NAND copy per run, each cold run with its own empty `XDG_CACHE_HOME`, on one AMD
GPU (RADV) with the dummy audio driver. A pass is a run still alive at the 20 s timeout.

| Build | Cold runs that passed |
|---|---|
| Unchanged | 0 of 5 |
| Unchanged with `RECOMP_FRAME_CLOCK=1` (guest time follows frames) | 3 of 3 |
| Prototype A: pause the guest during a compile wait | 10 of 10 |
| Prototype B: freeze only the guest clock during a compile wait | 10 of 10 |
| Prototype C: also watch pages from a target's first GPU write in the submission | 0 of 10, the crash moves to other data |

Prototype B also ran Mario Kart 8 warm (2 of 2) and Splatoon cold and warm (1 of 1 each). Its clock stood
still for 0.5 s in total in a cold Mario Kart 8 run (longest 58 ms) and for 2.1 s in a cold Splatoon run
(longest 171 ms). Nobody listened to the sound or looked at the picture in these runs.

### Options

- **A. Pause the guest during compile waits.** Reuses the pause behind the Cafe menu, which stops guest
  threads, time and sound together. Every compile hitch would then also interrupt the sound.
- **B. Freeze only the guest clock.** Sleeping threads and timers wait, while running threads and the
  audio pacing continue. This is the smallest change that removes the crash. Guest time falls behind real
  time by the length of the waits, so a title that syncs video to audio could drift. A thread that is
  already running can still reuse memory early. It has to nest with the menu pause.
- **C. Extend the ordering from 40da95d3.** Leaves timing alone. The first gap has a small fix with a test
  that fails without it. The second needs a way to see CPU writes that do not change the bytes, so C does
  not start the title on its own.

Recommendation: B plus the fix for the first gap in C, after checking sound in a title that streams music.

`make test` was not run, since only this plan changed.

## Friction

- The null pointer's own code says nothing about who cleared it. A hardware watchpoint on the null word
  found the writer at once.
- gdb breakpoints on `fn_XXXXXXXX` miss direct calls, which enter at `direct_XXXXXXXX`.
- Running under gdb slows the title enough to cause related crashes with warm caches. The runs above did
  not use it.
- The Vulkan tests only compile inside `scripts/shell.sh`.

## Later

- Decide between the options, then finish done criteria 2 and 3.
