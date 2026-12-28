# Working on rpxrecomp

Follow [CONTRIBUTING.md](CONTRIBUTING.md). If a rule blocks the task, stop and tell the user
instead of working around it.

## General

- Check the current branch and working tree first. Never commit directly to `main`.
- Preserve unrelated work and stage only your changes.
- Push, open a PR or merge only when asked. Once asked to push a feature branch, you may
  update it with `--force-with-lease` after a rewrite. Ask before any other force-push.
- When filing issues or opening PRs with CLI tools that bypass `.github/` templates, fill in the
  matching sections and labels by hand.
- Start titles only through `scripts/bench.py` ([guide](docs/bench.md)): `submit shots` or `submit time`,
  then `wait`. Never write a runner, benchmark script or lock of your own. If the bench cannot do
  something, use its `debug --reason` command and report the gap. Wrap other long builds and tests in
  `scripts/bench.py run --`. Keep daytime bench slots for builds, unit tests and short `shots` runs;
  defer solo `timed` benchmarks and long multi-dozen-start stress loops to nights or an idle queue.
- Assume no local console files are available; use synthetic inputs for tests.
- Wait for a job by its PID (`tail --pid=<pid> -f /dev/null`) or by your tool's own completion notice, and
  give the wait a time limit. Never loop on `pgrep -f <pattern>`: the waiting shell's own command line
  matches the pattern, so the loop never ends. Avoid a fixed `sleep` for a job that can report its end.

## Branches and pull requests

Use `upstream` on a fork or `origin` on a direct clone.

- **One worktree per thread:** Reuse your thread's worktree rather than creating nested worktrees.
  If `git worktree list` shows more than one entry and you are in the shared main checkout, leave its
  branch alone and work in your own worktree instead, in the ignored `.worktrees/` folder, with
  `git fetch <remote> && git worktree add -b <branch> .worktrees/<topic> <remote>/main --no-track`.
  If a side-by-side comparison needs a temporary checkout, remove it as soon as the comparison ends,
  and prune merged local branches and worktrees when wrapping up.
  Keep one scope per PR: related fixes or features toward one goal go in one PR as logical commits.
  Unrelated work gets its own PR.
- **Plans and backlog:** Keep routine scope plans in chat and the PR body; check in
  `docs/plans/<scope>.md` only for large multi-PR architecture work. Record open work and findings
  for later as GitHub issues using the templates.
- **Develop, fold once, rebase once:** Develop on your starting base without mid-work rebases.
  Keep commits self-contained and buildable, run fast targeted checks as you go, and run the full
  suite once on the final PR head. Record fixes to earlier commits with `git commit --fixup=<sha>`,
  then fold them once before final review with `git rebase --autosquash` (no `-i`, so no editor is
  needed). Rebase onto `<remote>/main` once right before merge. If `main` only gained unrelated
  files and `git range-diff` is identical, let CI verify it instead of rerunning full local suites.
- **Open a PR:** Review `git log --oneline <remote>/main..HEAD`,
  `git diff --check <remote>/main...HEAD` and `git diff <remote>/main...HEAD` before pushing.
  Use a draft PR against `main` while work is in progress; push rewritten branches with
  `git push --force-with-lease origin HEAD`, record verification results in the PR and mark it ready.
- **Maintainer merge:** Keep the PR open for review and CI, and finish rebasing/signing before
  final review. To preserve commit IDs and signatures on an authorized merge, fast-forward the
  exact reviewed head from a direct clone without touching the local checkout: verify
  `refs/pull/${pr}/head` matches `$head` and descends from `origin/main`, then
  `git push origin "${head}:refs/heads/main"` (never force-push `main`). If that is not possible,
  stop and ask the user.
