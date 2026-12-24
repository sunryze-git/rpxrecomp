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
  `scripts/bench.py run --`.
- Assume no local console files are available; use synthetic inputs for tests.
- Wait for a job by its PID (`tail --pid=<pid> -f /dev/null`) or by your tool's own completion notice, and
  give the wait a time limit. Never loop on `pgrep -f <pattern>`: the waiting shell's own command line
  matches the pattern, so the loop never ends. Avoid a fixed `sleep` for a job that can report its end.

## Branches and pull requests

Use `upstream` on a fork or `origin` on a direct clone.

- **Start a branch:** `git fetch <remote> && git switch -c <branch> <remote>/main --no-track`.
  If `git worktree list` shows more than one entry, other sessions may share this checkout:
  leave its branch alone and work in your own worktree instead, with
  `git fetch <remote> && git worktree add -b <branch> ../rpxrecomp-<topic> <remote>/main --no-track`.
  Keep one scope per PR: related fixes or features toward one goal (for example, several
  PowerPC analysis fixes) go in one PR as logical commits. Unrelated work gets its own PR.
- **Plans and backlog:** Keep an active scope's plan in `docs/plans/<scope>.md` on its branch.
  Record open work and findings for later as GitHub issues using the templates.
- **Open a PR:** Review `git log --oneline <remote>/main..HEAD`,
  `git diff --check <remote>/main...HEAD` and `git diff <remote>/main...HEAD` before pushing.
  Use a draft PR against `main` while work is in progress.
- **Clean up before final review (and after feedback):** Record fixes to earlier commits with
  `git commit --fixup=<sha>`, then run
  `git fetch <remote> && git rebase --autosquash <remote>/main` (no `-i`, so no editor is needed).
  Build and test each remaining commit, rerun checks on the final branch and record results in the
  PR. Push rewritten branches with `git push --force-with-lease origin HEAD`, then mark
  the PR ready.
- **Maintainer merge:** Keep the PR open for review and CI, and finish rebasing/signing before
  final review. To preserve commit IDs and signatures on an authorized merge, fast-forward the
  exact reviewed head from a direct clone without touching the local checkout: verify
  `refs/pull/${pr}/head` matches `$head` and descends from `origin/main`, then
  `git push origin "${head}:refs/heads/main"` (never force-push `main`). If that is not possible,
  stop and ask the user.
