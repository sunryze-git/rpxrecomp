# Test bench

`scripts/bench.py` runs titles for screenshots and timings, one queue per machine. Several people or
agents can use it at once without disturbing each other's measurements. Linux only.

```sh
# Do two builds draw the same Menu?
scripts/bench.py submit shots menu --host new/host/cafe --base old/host/cafe --wait
# Does the new build draw a recording the same, and faster?
scripts/bench.py submit replay menu --host new/host/cafe --base old/host/cafe --wait
# Is the new build faster with the title's own code running?
scripts/bench.py submit time menu --host new/host/cafe --base old/host/cafe --wait
```

Without `--base`, a job only captures or measures one build. Without `--wait`, `submit` prints a job
name and returns. Pass it to `wait` later. A long wait can run in the background: do not poll, because
`wait` prints each change and ends with the result.

`--host` defaults to `build/recomp/host/cafe`. The bundles, IOSU and root come from the folder of that build if it
has them, or else from the `recomp` folder of `config.json`, or else from `build/recomp`. The baseline runs those
in the folder of `--base`, or the same as `--host` if that folder has no `bundles`. The result names what ran.

To run one set on both sides, name its folder with `--recomp`. `--base-recomp` names one for the baseline alone.
Without `--base`, it compares the code of two folders on the same host.

Comparing images needs Pillow, which `scripts/shell.sh` has.

## Commands

| Command | Use |
|---|---|
| `submit shots TITLE` | Capture frames with the frame-locked clock |
| `submit time TITLE` | Measure frames in real time, alone on the machine |
| `submit replay CAPTURE` | Play a recording on both sides, compare their images and measure the renderer |
| `wait JOB...` | Follow jobs until they end. With `--timeout`, exit with 4 if one is still going |
| `status` | What runs, what waits and why |
| `cancel JOB...` | Stop or drop jobs |
| `run [--timed] -- COMMAND` | Hold a place around a build or another heavy command |
| `debug --reason TEXT -- COMMAND` | Start `cafe` by hand when the work needs a live process |
| `nand` | Copy the NAND again. Later jobs use the new copy |

`wait` exits with 0 if the job finished and the images are within their limits, 1 if they differ or the job failed, and 3
if a timed comparison could not show a change of the wanted size in one of the costs. It prints the results in every case,
also those measured before a job failed.

## Test the renderer

Test renderer changes, images and speed alike, with `submit replay`. A title's own code is the same under every renderer, so
running it only adds noise. Start a title only to [record](graphics.md#capture-and-replay) a new scene.

`CAPTURE` is a path, or the name of a file in `replays` in the state folder, without `.latte`. **Recordings hold title data.
Keep them on your machine.** Each run starts a new process with empty shader and driver caches and plays the recording
six times. To compare two settings of one build, leave out `--base` and use `--host-env` and `--base-env`.

First, each side plays the recording once with its images read back. There is no speed claim if the sides show
different images in any frame, if one skips more draws, or if a build draws a frame differently each time. Those runs are not timed.
The sides then take turns, and each run gives three results:

| Result | Frames |
|---|---|
| `WARM` | The last three passes, without the first 2 frames of each. The renderer has drawn each frame before. The first frames of a pass are slow because memory starts over, which no title does |
| `NEW` | The first pass after its first 10 frames. Each frame still has things that the renderer has not seen |
| `COLD` | The first 10 frames, with empty caches |

A renderer can win one and lose another, so quote all three. `NEW` and `COLD` make no claim if a side left something out of
these frames at first and drew it in later passes.

| Row | Meaning |
|---|---|
| elapsed | Time the render thread took, with its waits for shaders and for GPU results that commands need |
| all CPU | CPU time of the whole process, so also of the threads that compile shaders |
| GPU | GPU time of these frames, at a fixed clock. See below |
| render thread CPU, instructions | What that thread alone did. Good for small warm changes. It misses waits and other threads, so it is not judged in `NEW` and `COLD` |
| worst repeatable frame | The slowest frame by its median over the warm passes, so one with more work |
| worst frame | The slowest frame of any pass, also if it was slow once. Its GPU time can include work of the frame before |

On AMD, a job holds the GPU's clock steady while it times. Otherwise the clock falls for the side that gives the GPU less
to do, and equal work takes longer there. Where the clock cannot be held, the result says so. Then compare `GPU clock MHz`
on both sides before you trust a GPU time. Turn this off with `steady_gpu_clock`.

Reading the recording, hashing images and storing the title's memory changes are in none of them.

How small a change shows differs per job, so read `would catch`. With 5 runs per side of two games on a desktop PC, it was:

| | Known frames | New frames | First 10 frames |
|---|---|---|---|
| elapsed | 0.7% to 2.1% | 1.0% to 3.2% | 0.6% to 4.7% |
| all CPU | 0.7% to 2.2% | 1.2% to 10.2% | 0.7% to 6.3% |
| GPU | 0.5% to 0.7% | 0.6% to 0.7% | 0.6% to 0.8% |

There, 12 jobs that compared a build with itself called none of 216 values changed. CPU time that was 1.1% to 2.8% too high
was found in 8 of 8 jobs, and GPU time that was 0.5% to 1.2% too high in 6 of 8. A stall of 20 to 60 ms in the first frames was
found in 13 of 16, on the render thread or on one that compiles shaders. What was missed was smaller than the job's limit.

What a replay cannot show:

- **Overlap of CPU and GPU.** It waits for the GPU before each group of memory changes, often several times per frame. Elapsed time
  is therefore no frame rate.
- **The title's threads.** Nothing competes for the CPU, stores to memory while the renderer reads it, or waits for the GPU's results.
- **Live timing.** Submissions are not batched or delayed as in a title, and no frame waits for the display.
  A title can also leave out a draw once the GPU reports that it would not be seen. A replay only takes such reports where it waits
  for the GPU, so it can draw more than the title did and then stops with a wrong number of draws.
- **The path around the renderer:** the HOME Menu, changes of title, and reads of drawn memory by the title.
  `make -C tests check-vulkan` has cases for some of these.
- **Whether the picture is right.** It only shows that both sides draw the same one. Compare a new recording with the title once.
- **Anything outside the recorded scenes.**

## Watch the queue

`scripts/bench_monitor.py` opens a page with what runs, what waits in which order and how jobs ended. It is only
reachable from this machine, reads the state folder without taking the queue lock, and stops with Ctrl+C.

- Each column is a shared place. A timed job spans all of them, because it runs alone.
- Choose a worktree to pick out its jobs. Choose a job for its command, reason and result.
- Values written as `NAME=VALUE` are hidden, with the text after them where the end of the value is not certain.
  Everything else is shown, also paths and a value after a space as in `--token VALUE`.
- The page refreshes every 5 seconds while it is visible.

## Special runs

- `--frames 2000-2590` picks the frames to time, `--frames 250,400` the frames to capture.
- `--env NAME=VALUE` changes a setting. The bench ignores settings from your shell, except the library and
  driver paths (`LD_LIBRARY_PATH`, `XDG_DATA_DIRS`, `VK_DRIVER_FILES`) and the CPUs it may use. Those are part
  of what makes two jobs identical.
- `--host-env NAME=VALUE` and `--base-env NAME=VALUE` change a setting of one side. Without `--base`, they compare a
  build with itself.
- Timed runs use the Performance renderer mode. `--env RECOMP_LATTE_RENDERER_MODE=accurate` picks the other.
- `--cold` starts without shader caches. Otherwise the first run of a build fills them for the later ones.
- `--wrap 'perf record -g -o perf.data'` runs the host under a tool.
- `--at 2000 'gdb -batch -p {pid} -ex "thread apply all bt"'` runs a tool once a frame is reached.

A tool's files land in the job's `out` folder, and its output in `at.txt`. Such runs are never reused, and the
job fails if an `--at` command does.

## How jobs take turns

- A timed job runs alone. Other jobs share the machine, four at a time.
- Shared jobs default to the available CPU count divided by `shared`, rounded down to at least one, for
  `JOBS`, `CARGO_BUILD_JOBS` and `CMAKE_BUILD_PARALLEL_LEVEL`. `VULKAN_JOBS` defaults to the smaller
  of that number and two. Setting `JOBS` updates the other three defaults; set any of them in your
  shell for `run`/`debug` (or pass `--env` to `submit shots`) to override. Timed jobs get no bench limits.
- Turns rotate between worktrees. A long timed job lets others in between pairs.
- A `debug` job with a time limit over 10 minutes counts as long. Once one is running, builds,
  tests, screenshots and shorter debug jobs can pass queued long debug jobs. If no other shared
  job is waiting, long debug jobs can fill every idle place. Running jobs keep their places.
- Before a timed job, the machine has to empty, and one long shared job then keeps the other places idle. Timed
  jobs therefore follow one another. When one ends and 10 minutes have passed, the waiting shared jobs go first.
- Split a long `run` or `debug` job into parts that do not depend on each other, at best under 10 minutes each.
- A job that nobody waits for within an hour expires. `--limit` sets how long it may run.
- Submitted jobs go on when the shell or the agent session that submitted them ends.
- Nothing that a job starts outlives it, background processes included. Only `sccache` may stay.
- `scripts/check.sh` and `spike.py` take a place by themselves once the bench has been used
  on the machine.

## What to trust

- Submitting copies the build, so you can go on editing and building. The bundle, IOSU and root are not
  copied. If they change before the job starts, it fails.
- An identical job returns the stored result. `--fresh` runs it again and needs `--reason`.
- "Within limits" is not "identical". The Menu's TV picture animates differently at each launch: two launches
  of one build differed in half of its pixels. Only its GamePad picture shows small changes. Read the numbers,
  and look at both images.
- Read a timed comparison as described [below](#read-a-timed-comparison). It never uses runs of an earlier job,
  because the same build can measure differently an hour later.

## Read a timed comparison

Each side runs 5 times, or as often as `--pairs` says. The order swaps in every pair, so that a slow change of the machine
hits both sides. The first lines give the verdict:

| Line | Meaning |
|---|---|
| `CHANGED` | The means differ by more than runs of one build do, and by at least 0.5% |
| `NO CHANGE FOUND` | Nothing of the size behind each cost showed. A smaller change can still be there |
| `INCONCLUSIVE` | The runs of one build differ so much that a change under 5% can hide. It names the cost, the noise, what other programs used and about how many pairs it takes |

Set another goal than 5% with `--detect PERCENT`, from 1 up. More than 10 pairs need `--reason`.

- **Costs of a title:** the CPU time of the thread that renders, the CPU time and instructions of all threads, and the GPU time,
  each per frame. The goal applies to these four. Missed frames, FPS and p99 are judged too, but do not make a job inconclusive.
- **Missed frames:** frames that took over 1.5 times the median frame of their run, as a number per run.
- **`noise`:** how much single runs of one build differ (the standard deviation), in percent of the baseline.
- **`would catch`:** a change of this size shows in about 4 of 5 jobs. It is a guess from a few runs.
- **False alarms:** each cost calls equal builds different in about 1 of 200 jobs, if the noise is bell-shaped. Missed frames,
  FPS and p99 often jump instead, so they only count as changed if no run of one side overlaps the other. Together that
  makes about 1 of 30 tables at 5 pairs, and more at 3. A replay has three tables. Check a small or odd change with a second job.
- **Instructions** vary least, and other programs hardly affect them. They do not show slower memory or a lower clock.
  They only count work outside the kernel, and are missing where the kernel or CPU does not count them.
- **GPU time depends on the GPU's clock**, which falls when there is less to do. Compare `GPU clock MHz` on both sides before
  you trust a small change.

Before a run, the bench waits until other programs use at most 10% of the title's CPUs and 10% of the GPU, for up to
5 minutes per job. A pair that they disturb is measured again, if most pairs were left alone. Otherwise all pairs count, and
the noise shows what that did. The bench can only see the GPU use of your own programs, and not on every driver.

A job that uses the GPU stops when the kernel log reports a GPU fault, and keeps what the kernel said in `kernel.txt`. It also
stops while a program named in `never_beside` runs.

## Agents

`AGENTS.md` tells coding agents to start titles only through the bench. Two checks back that up:

- `.agents/hooks/guard-tool.py` refuses commands and untracked scripts that launch `cafe` with a title.
- With `CAFE_BENCH_ONLY=1` in its environment, `cafe` refuses a title that the bench did not start. Set it for
  an agent's shell, not your own. It catches launches that the hook cannot see, but not older builds.

Opening the Cafe window without a title stays allowed. A headless `cafe` without one boots the default title, so it counts as a launch. To drive the window over a running title, use `debug`.

## Setup

State lives in `$XDG_STATE_HOME/rpxrecomp-bench`, or `RECOMP_BENCH_DIR`. The first job copies your NAND there. On a
file system with reflinks, such as Btrfs, that takes almost no space. Unused files go after two weeks.

Bundles record the storage that they were built from, and Cafe reads their programs there first. `submit` therefore
uses `bwrap` to show each title its own copy at that path. Without a working `bwrap`, it refuses such bundles.
Ubuntu 24.04 blocks `bwrap` by default. Titles started through `debug` or `run` still see the real storage.

Menu is built in. Describe other titles in `titles.json` there:

```json
{"mygame": {"bundle": "mygame/game.so", "frames": [1500, 2100], "shots": [600],
            "env": {"RECOMP_PRESS": "8000,500;8000,700"}}}
```

`frames` is the range to time and `shots` the frames to capture. `timeout` limits one run in seconds (300 by
default), and `tolerance` takes the limits of `tests/shot_diff.py` per screen (`tv`, `drc`).

`config.json` can set `shared` (4), `debug_slots` (1), `long_debug_s` (600), `turn_s` (600),
`unattended_s` (3600), `other_cpu_percent` (10), `other_gpu_percent` (10), `quiet_wait_s` (300), `steady_gpu_clock` (true), `never_beside`, a list
of program names that must not share the GPU with a job, and `recomp`, a default folder with bundles. `old_lock` names two files, a gate and a lane, that older scripts lock with
`flock`. The bench then takes them too.

## One title by hand

`scripts/spike.py` times the builds and short runs of a single title, for quick experiments. It takes a place in the queue
by itself once the bench has been used on the machine.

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

### Reading the JSON lines

- Build measurements cover the supplied commands. The adjacent `*.so.build.json`
  records the last successful bundle submake, excluding code generation and host
  compilation. RSS is the maximum for one child process, in KiB, not a sum across
  parallel compilers. Sizes are in bytes. Builds use Python 3 and record
  `.text` size when GNU `size` is available.
- The runner enables `RECOMP_LATTE_FRAME_STATS`. First flip measures launch to the
  first frame log. The loading window starts at launch. Choose its end with
  `--loading` for the title and input sequence. Empty phases are null.
  `--cold` uses a fresh Latte cache per run. It holds the driver's cache too. The OS cache remains intact.
- Each phase reports mean wall interval, Linux guest execution thread CPU including
  HLE, CP thread CPU, GPU time on frames with completed timestamp batches,
  vsync thread sleep time, wakes per flip, recorder waits and shader waits. These
  overlap. GPU completion can lag a flip.
  Cold stages count shader compile requests after prewarm lookup. The first flip's
  stage count is separate because it has no preceding interval.
- Use `RECOMP_FRAME_CLOCK=1` to investigate frame-clock wakes. Keep the same clock,
  workload and device when comparing changes. These short runs guide experiments.

### Comparing renderer builds on the same work

Live scenes vary between launches, so use [`submit replay`](#test-the-renderer).

### Reuse and ABI changes

Generated PowerPC modules have their own chunks and import names.
The table maps each local import to its bundle index. Changing the compiler, ABI, slot, OPT or MARCH forces the bundle
submake to rebuild. Existing bundles without a `.build.json` manifest also rebuild
once to record it. Default optimization is unchanged.

Cafe skips incompatible manifested titles and offers a rebuild on the Storage page.
For direct launches the CLI reports both ABI versions. Older bundles without a
manifest still use the loader's exported ABI check. Rebuild after a runtime ABI
change and restart Cafe to replace already loaded code.
