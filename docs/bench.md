# Test bench

`scripts/bench.py` runs titles for screenshots and timings, one queue per machine. Several people or
agents can use it at once without disturbing each other's measurements. Linux only.

```sh
# Do two builds draw the same Menu?
scripts/bench.py submit shots menu --host new/host/cafe --base old/host/cafe --wait
# Is the new build faster?
scripts/bench.py submit time menu --host new/host/cafe --base old/host/cafe --wait
```

Without `--base`, a job only captures or measures one build. Without `--wait`, `submit` prints a job
name and returns. Pass it to `wait` later. A long wait can run in the background: do not poll, because
`wait` prints each change and ends with the result.

`--host` defaults to `build/recomp/host/cafe`. The bundles, IOSU and root come from the folder of that build if it
has them, or else from `build/recomp`. Name another with `--recomp`. Comparing images needs Pillow, which
`scripts/shell.sh` has.

## Commands

| Command | Use |
|---|---|
| `submit shots TITLE` | Capture frames with the frame-locked clock |
| `submit time TITLE` | Measure frames in real time, alone on the machine |
| `wait JOB...` | Follow jobs until they end. With `--timeout`, exit with 4 if one is still going |
| `status` | What runs, what waits and why |
| `cancel JOB...` | Stop or drop jobs |
| `run [--timed] -- COMMAND` | Hold a place around a build or another heavy command |
| `debug --reason TEXT -- COMMAND` | Start `cafe` by hand when the work needs a live process |
| `nand` | Copy the NAND again. Later jobs use the new copy |

`wait` exits with 0 if the job finished and the images are within their limits, 1 if they differ or the job failed, and 3
if other programs disturbed every attempt at a timed run.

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
- `scripts/check.sh`, `render-gate.py` and `spike.py` take a place by themselves once the bench has been used
  on the machine.

## What to trust

- Submitting copies the build, so you can go on editing and building. The bundle, IOSU and root are not
  copied. If they change before the job starts, it fails.
- An identical job returns the stored result. `--fresh` runs it again and needs `--reason`.
- "Within limits" is not "identical". The Menu's TV picture animates differently at each launch: two launches
  of one build differed in half of its pixels. Only its GamePad picture shows small changes. Read the numbers,
  and look at both images.
- Timed comparisons alternate the builds, 3 runs each. Baseline runs from the last 24 hours are used again
  if the machine, driver and settings match and one new run confirms them.
- "Changed" means a difference between the means of at least 0.5% that equal builds rarely show. It can
  still be wrong, most likely when single runs stand out, and a table has seven rows. Check a small change with
  a second comparison. "No clear change" does not prove that two builds are equal: look at the ranges.
- A timed run is repeated if other programs used more than 10% of the CPU. The table names those programs.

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
`unattended_s` (3600), `other_cpu_percent` (10) and `recomp`, a
default folder with bundles. `old_lock` names two files, a gate and a lane, that older scripts lock with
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
  HLE, CP thread CPU, GPU time on frames with completed timestamp batches, acquire
  and present call time, vsync thread sleep time, wakes per flip, recorder waits
  and shader waits. These overlap. GPU completion and presentation can lag a flip.
  Cold stages count shader compile requests after prewarm lookup. The first flip's
  stage count is separate because it has no preceding interval.
- Use `RECOMP_FRAME_CLOCK=1` to investigate frame-clock wakes. Keep the same clock,
  workload and device when comparing changes. These short runs guide experiments.

### Comparing renderer builds on the same work

Live scenes vary between launches. [Record a window once](graphics.md#capture-and-replay)
and replay it with both builds. Alternate the builds over several launches. Compare instructions
per frame as well as CPU time, which can vary more between launches than between passes.

### Reuse and ABI changes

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
