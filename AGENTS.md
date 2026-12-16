# Working on rpxrecomp

Follow [CONTRIBUTING.md](CONTRIBUTING.md). If a rule blocks the task, stop and tell the user
instead of working around it.

## General

- Check the current branch and working tree first. Never commit directly to `main`.
- Preserve unrelated work and stage only your changes.
- Push, open a PR or merge only when asked. Ask before force-pushing a rewritten branch.
- When filing issues or opening PRs with CLI tools that bypass `.github/` templates, fill in the
  matching sections and labels by hand.
- Assume no local console files are available; use synthetic inputs for tests.

## Branches and pull requests

Use `upstream` on a fork or `origin` on a direct clone.

- **Start a branch:** `git fetch <remote> && git switch -c <branch> <remote>/main --no-track`.
  Keep one problem per PR (logical commits for dependent work; separate PRs for independent work).
- **Open a PR:** Review `git log --oneline <remote>/main..HEAD`,
  `git diff --check <remote>/main...HEAD` and `git diff <remote>/main...HEAD` before pushing.
  Use a draft PR against `main` while work is in progress.
- **Clean up before final review (and after feedback):** Record fixes to earlier commits with
  `git commit --fixup=<sha>`, then run `git fetch <remote> && git rebase -i --autosquash <remote>/main`.
  Build and test each remaining commit, rerun checks on the final branch and record results in the
  PR. Push rewritten branches with `git push --force-with-lease origin HEAD` (after asking), then
  mark the PR ready.
- **Maintainer merge:** Keep the PR open for review and CI, and finish rebasing/signing before
  final review. To preserve commit IDs and signatures on an authorized merge, fast-forward the
  exact reviewed head from a direct clone without touching the local checkout: verify
  `refs/pull/${pr}/head` matches `$head` and descends from `origin/main`, then
  `git push origin "${head}:refs/heads/main"` (never force-push `main`). Otherwise use GitHub's
  **Rebase and merge**.
