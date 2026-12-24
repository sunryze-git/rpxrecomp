# More than 60 FPS without a mod per game

**Goal:** find the best general way to show more than 60 FPS in titles whose logic is tied to 60 Hz. This scope ends
with a comparison and a small prototype. The user decides what to build.

## Done criteria
1. Three approaches compared on added delay, visible errors, cost and work: drawing in-between frames with blended
   shader constants (A), generating them from finished images (B), and extrapolating instead of interpolating (C).
2. A's riskiest assumption is measured in two titles: how many draws match between frames, and whether blended
   constants land where the title's own values do.
3. If it holds, in-between images are rendered and compared with real frames.
4. Nothing changes for a title that runs normally.

## Prototype
`cafe --latte-replay <capture>` with these variables. It needs the capture and replay work of #160 and #161, which is
rebased below this change. It does not run in a live title.

| Variable | Meaning |
|---|---|
| `RECOMP_LATTE_BLEND=<gap>:<t>[,...]` | One replay pass per entry. Constants become `a + t * (b - a)`: `b` is the frame being drawn, `a` the one `gap` frames before |
| `RECOMP_LATTE_BLEND_FRAMES=<first>:<step>:<count>` | The frames drawn blended |
| `RECOMP_LATTE_BLEND_DIR=<directory>` | Writes real and blended TV images |

`2:0.5` rebuilds the frame between two others, so it can be compared with the real one. That is 30 to 60 FPS, twice
the motion of 60 to 120. `1:0.5` is a true in-between frame, with nothing to compare it to.

- Draws match by shaders, vertex count, target formats and buffer addresses, then by the nearest constants.
- Matrices that only turn, move and scale follow a screw motion. Other floats are averaged. Integers keep the new value.

## Findings
60 frames each of a kart race start and of a third-person shooter's tutorial, RX 9070 XT, 1280x720.

**Matching.** After the first, partial frame, 0.6% and 1.3% of draws have no partner. Two details matter:
- A frame has to end where the title draws its scan buffers. Splitting at display flips broke 12 of 60 frames.
- Target size cannot be part of the key: the race switches between 1280x720 and 1024x576 from frame to frame.

**Constants.** 0.1% to 0.2% of the changed words are not plain floats. In the race, 88% of the moving draws average to
within a quarter of the real change, and 5% are off by more than half. In the shooter those are 26% and 37%, yet its
images score better. Which words cause that is not known, so this number does not predict the picture.

**Images against the real middle frame**, 12 frames per title. Wrong pixels differ by more than 24 of 255:

| | Race PSNR | Race wrong pixels | Shooter PSNR | Shooter wrong pixels |
|---|---|---|---|---|
| Repeat the old frame | 19.9 dB | 20.4% | 24.1 dB | 10.4% |
| Average the two images | 22.1 dB | 18.6% | 26.8 dB | 10.0% |
| B stand-in: ffmpeg `minterpolate` | 25.1 dB | 9.1% | 30.0 dB | 4.8% |
| **A: blended constants** | **29.0 dB** | **3.3%** | **32.3 dB** | **2.0%** |

A beat repeating the old frame in all 24. The stand-in beat A in 5 of 24: two in the race where the resolution had
just changed, and three in the shooter. The stand-in is a block matcher on the CPU, not a modern frame generator.

**C against the real next frame:** 28.2 dB in the race and 31.6 dB in the shooter, where repeating the last frame gives
20.2 and 24.3. Both scenes move steadily, which flatters extrapolation.

**Errors seen in A:**
- Averaging matrices collapsed wheels that turn about half a turn between frames. The screw motion fixes the shape.
- Draws without a partner stay at the new frame's position: parts of a wall and fence in the shooter.
- Effects that appear or vanish between the frames, such as a flash or a reticle, show in the wrong frame.
- Extrapolation changed an occlusion result, and with it which draws a title issued.

**Cost per frame**, two alternating launches of three passes:

| | Race | Shooter |
|---|---|---|
| Render thread, normal frame | 4.7 ms | 4.3 ms |
| Render thread, blended frame | 6.9 ms | 6.8 ms |
| GPU, normal or blended | 1.8 ms | 1.1 ms |
| Matching, once per 60 Hz frame | 2.7 ms | 1.1 ms |

An in-between frame is a whole frame again. At 120 Hz the render thread needs 12 to 14 ms of each 16.7 ms, matching
included, before any optimization. At 240 Hz it does not fit without reusing recorded work. The replay also turns off one vertex fetch
cache while it blends, so part of the extra time belongs to the prototype.

## Recommendation
Build A as interpolation for 120 Hz, off by default, in steps that each can stop the work:
1. Replay the last frame's draws live with nothing blended and no side effects, and check that the title is unaffected.
2. Blend, with cut detection, in about five titles.
3. Reuse recorded work to cut the render thread's cost. 144 Hz and up needs this.

Offer C only as a low delay choice after A works, since it shares everything but the blend factor. Keep B for GPUs or
titles where a second frame costs too much, after timing a real one.

The added delay of A at 120 Hz is 8.3 ms plus the time to draw the in-between frame, which has to wait for the next
real one: about 12 to 17 ms here, computed and not measured. B has the same 8.3 ms plus its own run time. C adds none.

## Before A could ship
- Keep the last frame's constants, commands and vertex data alive while the title writes the next one.
- Draw in-between frames without side effects: no guest memory writes, fences, occlusion results or stream output, and
  no changes to targets that later frames read. About 3.5% of the race's draws sample a target from an older frame.
- Take occlusion results from the real frame.
- Detect camera cuts and teleports, and show the real frame instead. Not built or tested.
- Pace the presents and let the user turn it off.

## Friction
- The local bundles were built for another ABI than `main`, so the first title run failed after a long wait.
- Runs waited up to several minutes for the shared desktop lock, and command time limits cut some off while they queued.
- The first image scores compared the wrong flip: a drawn frame is shown one or more flips later. They were discarded.
- A power cut stopped one run. It was repeated.

## Later
- Scenes with particles, a camera cut, split screen and heavy skinning.
- Blend vertex data that the CPU builds. It changed in 3.8% of the race's draws and 0.8% of the shooter's.
- Geometry shader constants are not blended.
- Time a real GPU frame generator on several vendors before choosing B.
