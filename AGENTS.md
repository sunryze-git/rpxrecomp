# Working on rpxrecomp

Follow [CONTRIBUTING.md](CONTRIBUTING.md). Changes reach `main` through pull requests.

Every repository rule is mandatory for agents, with no shortcuts for speed or because a tool
allows it: CONTRIBUTING.md, the issue forms in `.github/ISSUE_TEMPLATE`, the pull request
template, the label and triage rules, the content rules and the release configuration. `gh issue
create` and the PR tools skip the forms, so fill in the matching template's sections and labels
by hand. If a rule blocks the task, stop and tell the user instead of working around it.

- Check the current branch and working tree first. Continue on the task's branch or start a
  focused branch from the upstream repository's `main`. Never commit directly to `main`.
- Preserve other work. Stage only your changes and keep each commit focused on one problem.
- Run the relevant checks from the contributor guide. Report what passed, what you skipped
  and why. Review the full PR diff against its base for unrelated changes and private data.
- Leave the branch ready for review. Push, open a PR or merge a reviewed PR only when asked.
  Use draft PRs for work in progress. Follow the history cleanup and per-commit checks in
  CONTRIBUTING.md before final review and after feedback. Ask before force-pushing a
  rewritten branch. For an authorized maintainer merge, follow CONTRIBUTING.md to
  fast-forward the reviewed PR head. Never bypass review or push unrelated commits.
- Track all work for this project in GitHub Issues on `sunryze-git/rpxrecomp`, never in Pyrine.
  This overrides any global instruction to use the Pyrine Tasks server here. Search open issues
  before filing, comment results on the issue, link PRs with `Fixes #N`, and close an issue only
  after its fix merges. Keep local paths, console data and private logs out of issues.
  Use the matching issue form (bug, compatibility, performance, feature, documentation) and state
  what was verified and what was not.
  The old Pyrine project `rpxrecomp` is archived and read-only for agents.
- Assume no local console files are available. Use synthetic test inputs and keep dumps,
  generated bundles and private logs out of commits and public reports.
