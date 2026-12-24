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
- Turns rotate between worktrees. A long timed job lets others in between pairs.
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

Menu is built in. Describe other titles in `titles.json` there:

```json
{"mygame": {"bundle": "mygame/game.so", "frames": [1500, 2100], "shots": [600],
            "env": {"RECOMP_PRESS": "8000,500;8000,700"}}}
```

`frames` is the range to time and `shots` the frames to capture. `timeout` limits one run in seconds (300 by
default), and `tolerance` takes the limits of `tests/shot_diff.py` per screen (`tv`, `drc`).

`config.json` can set `shared` (4), `turn_s` (600), `unattended_s` (3600), `other_cpu_percent` (10) and `recomp`, a
default folder with bundles. `old_lock` names two files, a gate and a lane, that older scripts lock with
`flock`. The bench then takes them too.
