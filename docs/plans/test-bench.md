# Shared test bench

Status: approved, in progress. Base: `c3272c89`.

## Goal

Give every session on a machine one way to run a title for screenshots or timing. Runs queue
fairly, never disturb a timed run, and leave a result others can trust and reuse. Then make coding
agents use it instead of writing their own runners.

## Evidence

- A tool call history from 2026-12-11 to 2026-12-24 holds about 49 h of game runs, captures and
  benchmarks. Most of that is real run time. A queue saves time only through reused results, shared
  baselines and fewer spoiled runs.
- In a rough pattern count of that history, about 115 calls launched `cafe` in the command itself,
  330 went through a private runner script, 55 used the tools in `scripts/`, and 20 ran over SSH.
  **A hook that reads only the command text misses most launches.**
- The private runners repeat one recipe: a copy of the NAND, a clean environment, shader caches, frame
  statistics, screenshots, and CPU and GPU samples. They differ in small extras: `perf`, `strace`,
  `gdb`, pinned CPUs or a preloaded library. The bench needs an answer for each, or agents will go
  around it.
- `scripts/spike.py` and `scripts/render-gate.py` run titles without any lock.

## Design

`scripts/bench.py`, Python standard library only, Linux only. There is no server: each job has its
own small supervisor process, and all state is in `$XDG_STATE_HOME/rpxrecomp-bench`.

### Commands

| Command | Does |
|---|---|
| `submit shots TITLE --host A [--base B]` | Capture chosen frames with the frame-locked clock. With `--base`, compare the images |
| `submit time TITLE --host A [--base B] [--pairs 3]` | Real-time runs. With `--base`, alternate the two builds |
| `wait JOB...` | Print each change of state and its reason, then the result. The exit status is the verdict |
| `status` | Who runs, who waits, for how long and why |
| `cancel JOB` | Stop or drop a job |
| `run [--timed] -- COMMAND` | Hold a lane around any command, such as a build |
| `nand [--source DIR]` | Take a new NAND snapshot for later jobs |
| `debug --reason TEXT -- COMMAND` | The way out: a supervised interactive launch, logged with its reason |

`submit --wait` does both steps. `--env NAME=VALUE` passes a setting, `--wrap 'perf record ...'`
prefixes the host, and `--at FRAME 'COMMAND'` runs a tool on the live process. All are part of the
job's record.

### Jobs

- **Fixed input.** Submitting copies the host binary and settings into the job, and records hashes of the
  bundle, IOSU and root libraries. If a library has changed when the job starts, the job fails and says so.
  A build made for another ABI fails at once with the
  host's own message.
- **Fixed NAND.** Jobs use a named snapshot, not the live NAND, which changes when someone plays. Each
  run gets its own copy.
- **Titles.** Menu is built in. Other titles, with their input and frame ranges, come from a `titles.json` in
  the state folder, never from the repository.

### Queue

- **Lanes.** A timed run is alone. Builds and screenshot jobs share, up to a limit (default 4).
- **Order.** Turns rotate between worktrees, so one long series cannot hold back everyone else. A timed
  job that is next holds back new shared jobs. A timed job gives up the lane after 10 minutes if
  another job waits, and only between pairs.
- **Limits.** Every job has a time limit. A queued job that nobody has waited on for 60 minutes expires.
- **Recovery.** The supervisor holds its lane with a file lock, which the kernel releases if it dies. The
  host is killed with its supervisor. Everything a job starts carries the job's ID in its environment, and
  what is left of a job is killed before the next one starts.
- **Lifetime.** A submitted job runs in its own systemd scope, so it survives the end of the agent session
  that submitted it.

### Results

- Every result records machine, CPU, GPU, driver, kernel, build hashes, settings, CPU and GPU use, the
  busiest thread, and the CPU time other programs used.
- A timed run during which other programs used more than 10% of the CPU is marked disturbed and
  repeated, at most twice. After that the verdict is "inconclusive", never a number without a warning.
- **Reuse.** An identical screenshot job returns the stored result. An identical comparison does too.
  `--fresh` forces a run and needs `--reason`.
- **Baselines.** Stored baseline timings are reused only with the same machine, driver, kernel and
  settings, for 24 hours, and only if one fresh baseline run agrees with them. Otherwise the baseline is
  measured again. Queued jobs with the same baseline share it.
- **Verdict.** A metric counts as changed only if Welch's t test and a 0.5% floor both say so.
- **Repeat cap.** 3 pairs by default and 5 at most. More needs `--reason`.

### Existing tools

`render-gate.py` and `spike.py` keep their command lines and take a lane themselves. `scripts/check.sh`
takes the shared lane when the bench has been set up on the machine, so a full check never overlaps a
timed run. None of them waits when already inside a bench job.

### Record and replay (#160, #161): do not depend on them

Both are 317 commits behind `main`, and #161 conflicts with it in two test files. #161 is a draft
because CPU time still varied by up to 8.61% between passes, against a goal of 2%. Its instruction counts
barely changed on a busy machine, so replay could later run in the shared lane. A job has a
kind, so `submit replay` can be added when both are merged, and become the default for renderer changes.

## Enforcement

| Layer | Stops | Does not stop |
|---|---|---|
| Rule in `AGENTS.md` | Nothing by itself. Tells agents what to use | An agent that ignores it |
| Hook `guard-tool.py` | `cafe` with a title in a command, also behind `timeout`, `env`, `perf` and similar. An untracked script that launches `cafe` with bench-style settings | A launcher split over several files or built at run time. Launches over SSH |
| Check in `cafe` itself | Any title launch below an agent's shell, however nested, when `CAFE_BENCH_ONLY=1` is set and the bench did not start it | Builds older than the check. A runner that clears its environment. Removing the variable on purpose |

- The check in `cafe` is off unless the variable is set, so players and contributors never see it. An
  agent's harness sets it. It is about six lines in `runtime/core.cpp`.
- Opening the Cafe window without a title stays allowed, because interface work needs it. Playing a title
  from that window is not blocked. Without a display, `cafe` boots a title by default, so that is refused.
- Every message names the bench command to use, with the path of a checkout that has it.
- Whether a benchmark was needed, or its conclusion is sound, stays guidance.

## Done criteria

1. Timed jobs never overlap another job, and shared jobs overlap up to the limit: `make -C tests check-bench`.
2. Turns rotate between owners, and `status` gives a reason for every waiting job: `check-bench`.
3. Killing a supervisor with `SIGKILL` frees its lane and leaves no host running. A job over its time
   limit ends as failed: `check-bench`.
4. Replacing the host file after submit does not change what runs: `check-bench`.
5. An identical job is reused. A changed host, setting, driver or NAND snapshot is not: `check-bench`.
6. A disturbed timed run is repeated, then reported as inconclusive: `check-bench`.
7. The hook blocks direct and scripted launches, and allows bench commands, builds, repository tests,
   text searches and the Cafe window: `make -C tests check-guard-tool`.
8. The hook, run over the recorded command history offline, blocks no command that a manual look finds
   legitimate. The history stays out of the repository. Report the counts.
9. With `CAFE_BENCH_ONLY=1`, `cafe` refuses a title outside the bench and starts it inside. Without the
   variable nothing changes: `check-bench` for the marker, plus one real launch of each kind.
10. Menu through `submit shots` and `submit time`, with a build against itself: images pass and timing
    shows no difference beyond its own spread.
11. An old lock holder and a bench job exclude each other in both directions: `check-bench`.
12. `make test` and `make host` pass.
13. **manual (user):** a fresh Codex, Claude and Antigravity session is each refused a direct launch.

Tests use a stand-in host and synthetic data.

## Chunks

Two pull requests, so the bench is in use before anything is blocked.

**First: the bench**
- [x] Queue, lanes, recovery, `run`, `status`, `cancel`: `scripts/bench.py`, `tests/bench_test.py`
- [x] Title runs, snapshots, results, reuse and comparison: same files
- [x] Lanes for `render-gate.py`, `spike.py` and `check.sh`. Guide in `docs/bench.md`
- [x] Trial on this machine with Menu
- [ ] Move from the old lock, once merged

**Second: enforcement**
- [x] Hook rules, `tests/guard_tool_test.py`, history replay
- [x] Check in `runtime/core.cpp`
- [x] Rule in `AGENTS.md`, after rebasing onto #212, #213, #217 and #218
- [ ] Harness changes outside this repository, once merged

## Moving from the old lock

1. A setting in the state folder names the old lock files. The bench takes them in the same order as the old
   scripts, so old and new jobs exclude each other from the first day.
2. The old scripts are replaced, by an atomic rename, with one-line calls to `bench.py run`. Jobs that
   already wait keep the old script and finish normally.
3. When nothing holds the old files any more, the setting is removed.

## Progress

- 2026-12-24: plan approved, with the check in `cafe` and two pull requests.
- Bench written and tested with a stand-in host. Eight deliberately broken copies each fail the tests.
- `make host` and `make test` pass on the enforcement branch, rebased onto #212, #213, #217 and #218.
- Menu with one build on both sides: GPU and render CPU times agreed to within 0.6%. The first version called
  one of seven metrics different, so the verdict now uses a t test. Two launches differ in 51% of the TV
  pixels, so only the GamePad picture is a sensitive check for Menu.
- The hook ran over 37,900 recorded commands. It flags 291 of them. Reading results by hand found 9
  false alarms, which are now fixed and tested. Scripts deleted since then could not be checked.
- An independent review found ten blocking problems, among them processes that outlived their job, a race on
  the first NAND copy and a verdict that was too sure. All are fixed and have tests. A second review of the
  fixes found one more, a child that clears its environment, and four small ones, also fixed and tested.
- Fifteen deliberately broken copies of the reviewed version each fail the tests.
- The full test run then showed that ended orphans of a job stayed as zombies until it finished. Fixed and tested.
- Known limits: if a supervisor is killed with `SIGKILL`, a child that cleared its environment is not found.
  The hook misses some launches from Python, which the check in `cafe` refuses.
- With `CAFE_BENCH_ONLY=1`, the new build refuses Menu outside the bench and ran it inside.

## Friction

- The secrets guard blocked two harmless read-only checks: a synthetic hook test and a `jq` filter for
  `.env` keys in a settings file.
- Restarting an agent session killed a job it had submitted, because T3 Code runs each session in its own
  systemd scope.

## Later

- `submit replay` after #160 and #161.
- Runs on other machines over SSH, with a queue on each.
- Limited hardware profiles from the weak PC test branch.
- Fold `spike.py` and `render-gate.py` into the bench once nothing calls them directly.
