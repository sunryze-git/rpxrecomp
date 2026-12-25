# Test bench monitor

Status: approved on 2026-12-25, in progress. Base: `32f2ddff`.

## Goal

One local page that shows what the test bench is doing on this machine: what runs, what waits and why, which
worktree each job belongs to, and how finished jobs ended. It only watches, and it must not disturb timed runs.

## Evidence

From the real state folder, read on 2026-12-25 with 43 jobs queued or running:

- Almost all waiting jobs gave one of two reasons, both about the same two jobs. The reason belongs above
  the queue, not on every row.
- Labels such as `nice`, `shell.sh` and `debug` do not say what a job does. The command is not stored, but a live
  job's supervisor has it in `/proc/PID/cmdline`, and `debug.log` has the reason for a debug job.
- `active()`, which `status` and `wait` use, takes the queue lock, kills what a dead job left and rewrites its state.
  A monitor must not call it. `state.json` is replaced atomically, so reading it needs no lock.
- Each supervisor already stores its current reason in `state.json`. Showing that needs no second copy of the
  queue rules, and works across versions of `bench.py`.
- Reading the state of all active jobs took under 1 ms.
- The 29 supervisors found in one 10 s sample used 0.18 cores together, because each checks the queue four times
  a second. That is outside this scope. The bench thread should know.

## Design

- **A page, not a terminal view.** A terminal view costs less while open, but 43 jobs do not fit one, and details and
  results need a second view. The page also fits beside a chat in the T3 Code preview panel.
- **Start:** `scripts/bench_monitor.py` serves the page on `127.0.0.1` until Ctrl+C and opens it. Python standard
  library only. If a monitor already runs, it opens that one.
- **Cost:** the server reads only when a page asks. The page asks every 5 s while visible and stops when hidden.
  No animation.
- **Layout:** four columns, one per shared place. A timed job spans all four, because it runs alone. Below that,
  finished jobs with their outcome and FPS change. Choosing a worktree dims the other jobs and keeps their places.
- **Time:** elapsed time and the job's time limit. "Earlier jobs like it took" appears only with three or more
  finished jobs of the same title, kind and number of runs. No estimate of when a job will start.
- **Privacy:** values in `NAME=VALUE` words are removed on the server, and the home folder becomes `~`. Everything is
  set as text, never as HTML. The server answers only its page and one JSON address, refuses other `Host`
  headers, which stops DNS rebinding, and serves no files from the state folder.
- **Versions:** missing or unknown fields never break the page. A job that cannot be read is counted and named.
- **Change to `bench.py`:** `hold()` also stores the command in `state.json`, so that finished commands have a
  useful name. One line, away from the lines that the unmerged bench branches change.

## Done criteria

1. The page shows the running and waiting jobs of `bench.py status`, in the same order, and finished jobs by their end.
   Proof: a test compares both on a synthetic state folder.
2. Watching changes nothing. Proof: a test hashes the state folder before and after requests, holds `queue.lock`
   during a request, and includes a job whose supervisor died.
3. Jobs with missing, extra or damaged fields do not break it. Proof: test.
4. Only `127.0.0.1` is reachable, other `Host` headers and paths are refused, setting values never leave the server,
   and a label with HTML shows as text. Proof: tests, and one browser check for the label.
5. With 40 jobs and the page open, the server and the browser together add less than 0.05 cores on average over
   60 s, and nothing measurable when hidden. Proof: CPU time from `/proc`, recorded here.
6. It reads well at 1280, 728 and 390 px, light and dark, by keyboard, with an empty bench and with 40 jobs.
   Proof: captures. Final look: **manual (user)**.
7. `docs/bench.md` explains it. `tests/bench_test.py`, the new tests and `scripts/check.sh` pass.

## Chunks

- [ ] `scripts/bench_monitor.py`: reader and server, with `tests/bench_monitor_test.py`. Test first.
- [ ] The page, from the approved mockup. Check criterion 6 on synthetic folders.
- [ ] The command in `bench.py`, the guide, and the cost measurement.
- [ ] One review by another model family against these criteria.

## Progress

- Mockup built from a read-only snapshot. It holds private paths, so it stays outside the repository.

## Friction

- None yet.

## Later

- Images of `shots` jobs in their details.
- Cancel and reorder.
