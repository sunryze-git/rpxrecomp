# Working on rpxrecomp

Read [docs/principles.md](docs/principles.md) for what the project values and where it is going.
Follow [CONTRIBUTING.md](CONTRIBUTING.md) for branches, commits, checks, pull requests and merging.
These are the extra rules for coding agents.

- Never commit directly to `main`. Start each branch from the project's `main`, in its own worktree.
  If you were not given one, make it under the ignored `.worktrees/` folder:
  `git fetch <remote> && git worktree add -b <branch> .worktrees/<topic> <remote>/main --no-track`.
  Use `upstream` on a fork or `origin` on a direct clone.
- Start titles only through `scripts/bench.py` ([guide](docs/bench.md)): `submit shots` or `submit time`,
  then `wait`. Test renderer changes with `submit replay`, not with running titles. Never write a runner,
  benchmark script or lock of your own. If the bench cannot do
  something, use its `debug --reason` command and report the gap. Wrap other long builds and tests in
  `scripts/bench.py run --`.
- Write Rust by the numbered rules in [docs/rust.md](docs/rust.md). Before final review of a Rust change, have
  a fresh agent check it with each brief in [docs/rust-review.md](docs/rust-review.md) that fits, and fix
  or answer every finding that blocks.
- Before calling a feature or fix done, check each place it applies: Cafe and the command line; Linux
  x86-64, ARM64 and Windows; desktop and Steam Frame GPU drivers. In the PR, say which you tested, which
  don't apply and which are missing.
- When a CLI tool bypasses the `.github/` templates for an issue or PR, fill in the matching sections
  and labels by hand.
- Record open work as GitHub issues. Add a `docs/plans/<scope>.md` file only for large architecture work
  that spans several PRs.
