# Working on rpxrecomp

Follow [CONTRIBUTING.md](CONTRIBUTING.md) for branches, commits, checks, pull requests and merging.
These are the extra rules for coding agents.

- Never commit directly to `main`. Start each branch from the project's `main`, in its own worktree
  under the ignored `.worktrees/` folder:
  `git fetch <remote> && git worktree add -b <branch> .worktrees/<topic> <remote>/main --no-track`.
  Use `upstream` on a fork or `origin` on a direct clone.
- Start titles only through `scripts/bench.py` ([guide](docs/bench.md)): `submit shots` or `submit time`,
  then `wait`. Never write a runner, benchmark script or lock of your own. If the bench cannot do
  something, use its `debug --reason` command and report the gap. Wrap other long builds and tests in
  `scripts/bench.py run --`.
- Keep daytime bench slots for builds, unit tests and short `shots` runs. Leave solo `timed` benchmarks
  and long stress loops for nights or an idle queue.
- Assume no local console files are available. Use synthetic inputs for tests.
- Before calling a feature or fix done, check each place it applies: Cafe and the command line; Linux
  x86-64, ARM64 and Windows; desktop and Steam Frame GPU drivers. In the PR, say which you tested, which
  don't apply and which are missing.
- When a CLI tool bypasses the `.github/` templates for an issue or PR, fill in the matching sections
  and labels by hand.
- Record open work as GitHub issues. Add a `docs/plans/<scope>.md` file only for large architecture work
  that spans several PRs.
