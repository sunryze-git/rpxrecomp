# Compile shaders before the first run (#10)

## Goal

Compile a title's shaders from its installed files, so that a first run never waits more than 8 ms for a shader.

Stages: (1) draw every cube as a cube array and keep the alpha test on in the stopgap pipelines, (2) a command
that prepares a title's shaders, (3) use the set by default when a title has one, (3b) prepare it when Cafe's window
compiles a game. Stage 3 is on by default, but its
cold runs (criterion 5) are not done.

## Done criteria

1. Images stay bit for bit the same, and neither change of stage 1 costs more than 2% GPU time once a scene is warm.
2. `cafe --prepare-shaders` shows progress, can be stopped and continued, limits its workers and memory, and reads
   damaged files safely. Unknown files are skipped and counted.
3. The set has its own file with a size limit, and keeps the translated SPIR-V.
4. A set that is incomplete, damaged or missing never makes a run slower than no set.
5. Stage 3: no shader wait over 8 ms in three cold runs of two titles.

## What can be predicted

A test scored predicted libraries against those that cold runs of Splatoon and Mario Kart 8 built.

- The vertex layout is never in the files, so no specialized vertex library can be predicted (0 of 216
  and 0 of 233). The generic vertex shader, which reads the layout from the fetch records, can. So draws use it
  as a stopgap until the specialized one is ready.
- Texture instructions give the view type, except for cube against cube array and volume against cube.
- They do not say whether a texture is a depth buffer. Only multisampled loads get different code for that, so the
  stage key ignores it for all others.
- A few shaders are not in the files that are scanned. 8 draws of Mario Kart 8 used some.
- The alpha test is a specialization constant with two useful values. Keeping it on in the stopgap leaves one.
- Integer color targets were only used with pixel shaders that contain an integer OR. Under 2% of the
  pixel shaders in the files do. This rule was found on the same runs it is scored on.
- One capture kernel in Splatoon and three in Mario Kart 8 were used, and all four were predicted.

## Design

- Each stage has a driver cache of its own. It is written with the SPIR-V as soon as it is compiled and then released,
  so the memory of the preparation does not depend on the size of the set or of the driver's cache.
- A title has two files. The data only grows. The index names each stage's place, size and digest, and is replaced as
  a whole every 30 seconds and at the end. Data the index does not cover is overwritten by the next preparation.
- The data is synced to the disk before an index names it. The replacing of the index is not synced, so a power loss
  can cost the last part of the preparation.
- A title reads only the index when it starts, and a stage when it needs it. A stage outside the data file is missing
  from the start, and a damaged one from the moment it is read. Intact SPIR-V is used even when the driver data
  next to it is damaged, also with the option off. The driver then compiles it again.
- The index holds up to 131,072 stages and the data up to 1 GiB. A set at a limit starts over at the
  next preparation if the last one left more than an eighth of its stages unused, because the title may not have
  those any more. So once a stage has no place, a preparation compiles no more but still looks up the rest, and one
  that was stopped does not count.
- The index also notes stages that are too large or failed, so a run can say why a draw waits.
- A stopgap is used only when both its stages are in the set. Any other draw waits for its exact pipeline, as
  without the option. The exact pipeline is queued once the stages were read: behind the draws if they are good, and
  as a draw's own if they are damaged, because the draw uses it then.
- A draw asks for its exact pipeline in the title's archive before it takes a stopgap.
- Exact pipelines for draws that have a stopgap compile in the order the draws came, ahead of optimized links and
  cache saves. A stopgap itself gets no optimized link.
- Shaders share a budget of 1 MiB of SPIR-V in the driver. Larger ones are left to the title.
- The compiling threads never report or save. When one is still in the driver two seconds after a stop, the command
  saves the finished work and ends the process.

## Stage 1

- 231 images sampled with cube and with cube array views are equal, in both shader emitters. They cover implicit
  gradients, seams, borders and LOD. Explicit gradients on a cube are rejected with either view.
- A separate test draws every alpha comparison, with NaN on either side, through the stopgap and the exact pipeline.
- Warm runs, 3 alternating pairs: GPU time -0.8% (Splatoon) and +1.0% (Mario Kart 8), render CPU time +0.6%
  and -1.1%. None is a clear change.
- Devices without `imageCubeArray` keep the old path.

## Stage 2

Measured on an AMD RX 9070 XT with RADV and 6 workers, beside other jobs:

| | Splatoon | Mario Kart 8 |
|---|---|---|
| Items (pairs and capture kernels) | 8,038 | 8,408 |
| Failed | 2 | 53 |
| Stages too large | 2 | 24 |
| Time | 82 s | 60 s |
| Peak memory | 0.7 GB | 1.0 GB |
| Set on disk | 320 MB | 331 MB |

- Compiling takes under 0.4 GB in Splatoon. The peak of Mario Kart 8 comes from reading the game's files.
- An earlier version kept one driver cache for all stages. It needed over 6 GB in one test and never finished there.
  Loading such a set also delayed the start by 7 s.
- Without the size budget several large shaders compiled at once and needed 5.1 GB. Compiled alone, 17 of the 24
  that are now left out took 18 to 43 s each, with 1.3 to 1.6 MB of SPIR-V.
- A stop ended the command after 0.3 s. A stop while the driver hangs is a test. Continuing the stopped set needed
  no more memory than a full run.
- Memory of Mario Kart 8 up to frame 900: 1.50 GB with a set and without one. The earlier single file took 2.05 GB.
- Of the 53 failures, 52 are pixel shaders with a texture unit the translator does not support.
- Capture kernels go into the title's pipeline archive, which builds them as the title starts. Without a set they
  are translated and compiled on the drawing thread at their first use.

One run each with the option on, before it was the default, on the same machine. FPS is at the titles' caps of 30 and 60:

| | Total wait | Longest wait in a frame | Frames over 8 ms |
|---|---|---|---|
| Splatoon, first run, set | 62 ms | 29 ms | 2 |
| Mario Kart 8, first run, set | 120 ms | 17 ms | 3 |
| Mario Kart 8, first run, no set | 2,820 ms | 472 ms | 37 |
| Mario Kart 8, filled caches, set | 8 ms | under 8 ms | 0 |

- Only the first run of Mario Kart 8 with a set was repeated after the last changes to reading and syncing the set.
  It took 114 ms before them. After a rebase onto 630f5c40 it took 110 ms, with 14 ms as the longest wait.
  Preparing the title again took 81 s on a busier machine, with 0.9 GB.
- The frame that loads a race costs about 210 ms of render CPU with or without a set, and uploads 80 MB.

## Stage 3

- Stopgaps are on when the title's set has at least one usable stage as the title starts.
  `RECOMP_LATTE_GENERIC_FIRST=0` turns them off. A title without a set skips the extra archive lookup.
- `RECOMP_LATTE_SYNC_SHADERS=1` turns them off as well, also with `RECOMP_LATTE_GENERIC_FIRST=1`. It is for waiting for
  the exact pipeline at each draw.
- No title was measured with the new default yet.

## Stage 3b

- Cafe's window runs the command after it compiled a game (add, rebuild or play). **Settings → Advanced → Prepare
  shaders** turns that off. It is on by default.
- The window shows it as a part of its own, from the `read` and `compile` lines.
- The command gets the settings the game will run with, also its own, because some are part of the set's name. Under
  Compatibility mode it is skipped: the title then has no fast pipeline linking and cannot use the set.
- A failure is logged and the game is ready all the same. That covers drivers without fast pipeline linking and a disk
  cache that is off.
- Cancel sends SIGTERM, so the command saves what is done. The game stays compiled, but it does not start. Closing Cafe
  does the same and waits up to 5 s. Windows has no such signal, so there only the regular saves are kept.
- It is skipped for a title that is running, because both would write the title's pipeline archive.
- Tests use a script in place of the command. The window was not yet run with a real game and GPU.

## Friction

- Overlapping shared locks starved timed runs, and later runs waited up to an hour or more for their turn.
- A power cut stopped one timed run and the first full test run. Both were repeated.
- Copied object files had dependency lists for another folder, so make kept old objects after a header
  change. The mixed host crashed inside the driver in every run. All its results were thrown away and
  repeated with a clean build.
- The first version let several very large shaders compile at once. Without enough free memory that ended in
  swapping, and the command could not be stopped.

## Later

- Prepare the shaders of games that were compiled before Cafe did it by itself, or whose preparation was canceled, without compiling them again.
- A title and a preparation that save at the same time can lose each other's changes to the title's pipeline archive.
- Find the shaders that are not in the scanned files.
- Queueing the stage jobs of about 95 new programs took 22 ms of the drawing thread. Find out why.
- A stage from the set whose library needs state the preparation did not use is compiled again in every run,
  unless the driver has a cache of its own.
- Test other titles, longer routes and other drivers.
