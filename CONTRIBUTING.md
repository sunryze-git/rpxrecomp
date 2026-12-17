# Contributing

Bug reports, tests, documentation, fixes and new features are welcome. Search existing issues
and pull requests before starting. For a larger change, open an issue first to agree on the
problem, scope and how to test it. Small fixes can go straight to a pull request.

## Where to post

- [Ask a question](https://github.com/sunryze-git/rpxrecomp/discussions/categories/q-a) for help with setup or running software.
- [Open an issue](https://github.com/sunryze-git/rpxrecomp/issues/new/choose) for a bug, feature, documentation correction, performance regression or title compatibility report.
- [Report a security issue privately](SECURITY.md).

For compatibility reports, search by title and add results to the existing issue when possible.
Choose **Works** if the title boots, renders and supports basic navigation, **Partial** if it
launches with issues, or **Doesn't boot** if it fails to launch. Describe what you tested so
readers know how far you got.

## Triaging reports

New reports start with `needs triage`. Check for duplicates, add the relevant `area:` labels
and remove `needs triage` after review. Use `needs info` for a specific unanswered question
and `confirmed` once a maintainer verifies the report or someone independently reproduces it.

Use the [Next release milestone](https://github.com/sunryze-git/rpxrecomp/milestone/1) for work
selected for release. Apply the relevant labels to the PR as well as the issue. GitHub groups
generated release notes by PR labels using [the release configuration](.github/release.yml).

## Start a branch

Everyone, including maintainers, submits changes through pull requests to `main`.
Start each independent change from the latest upstream `main` to keep unrelated local work
out of the review.

If you use a fork, clone it and add the project as a remote once:

```sh
git remote add upstream https://github.com/sunryze-git/rpxrecomp.git
```

Then start a topic branch. Replace `fix-ppc-rounding` with a name for your change.
If you cloned the project directly and have write access, use `origin` in place of `upstream`.

```sh
git fetch upstream
git switch -c fix-ppc-rounding upstream/main --no-track
```

## First checks

On Linux x86_64, run the same checks as CI from the repository root:

```sh
make test-core
```

This target uses the tools on your PATH. You need current stable Rust with Cargo (edition 2024),
GCC 15 or newer, G++ with C++20 support, GNU Make, binutils, Python 3 and Pillow.
The Rust tests invoke `cc` directly to compile generated C that uses `musttail`.
With Nix, run `make shell` first. No console files, Vulkan driver or display are needed.
For a smaller first run, `cargo test --locked` runs the Rust tests, some of which compile C.

To build the graphical host without a dump, run `make host`. See the
[build guide](docs/usage.md) for host dependencies and instructions for running titles.

## Rules for content

- Keep Nintendo code, firmware, keys, dumps, generated title bundles, console-unique data
  (OTP, SEEPROM, NAND backups) and screenshots of captured assets out of commits, issues and PRs.
- Review logs and crash reports before sharing. Paste only the relevant lines and remove personal
  paths, account information, console identifiers and any private data.
- Describe the console's behavior in your own words and name the evidence, such as an address in a
  dump or a measurement on hardware.

## AI-assisted contributions

AI tools are welcome. A contribution made with one is held to the same standard as any other,
and the person who submits it is its author. That means:

- Understand the change. Be ready to explain what it does, why it is needed and how you
  tested it, in your own words and without asking the tool.
- Read the full diff before you submit it. Remove unrelated edits, filler comments and
  generated text that says nothing. Do not state results, measurements or console behavior
  you did not check yourself.
- Follow every rule in this guide: use the issue forms and the PR template, keep each PR to one
  problem, add tests and report what you ran. A tool skipping a rule is not a reason to skip it.
- Keep console files, keys, dumps and captured assets away from AI tools, as you would from
  commits and issues. See [Rules for content](#rules-for-content).
- Agents working in this repository also follow [AGENTS.md](AGENTS.md).

Maintainers may close issues and PRs that are unchecked, padded or that the author cannot
explain, and ask for a smaller, verified version instead.

## Choosing tests

Use the [source layout](docs/internals.md#layout) to find the implementation. The commands
below run from the repository root. Use `make shell` for host and graphics tests.

| Change | Focused check |
| --- | --- |
| RPX loader, analysis, code generation or command line | `cargo test --locked` |
| PowerPC instructions or helpers | `make -C tests check-ppc-helpers check-ppc-diff check-recomp-flags` |
| Texture hashing | `make -C tests check-hash` |
| Image comparisons or renderer test scripts | `make -C tests check-shot-diff check-render-gate` |
| Vulkan renderer or shader translation | `make -C tests check-vulkan` and the [graphics tests](docs/graphics.md#tests) |
| Runtime or UI | `make test` and a manual check of the affected behavior |

`make test-core` runs the first four rows. Before submitting code, run `make test` if you have
a Vulkan driver. This includes the host and graphics tests and writes a detailed log under
`build/run-output/`. If you can't run the full suite, run the core checks and say what remains
untested. The core checks do not exercise the renderer or the graphical host.

For fixes, show how to reproduce the failure on the original revision and verify the same case
after the change. Add regression coverage using synthetic inputs. Tests that need a local dump
must skip when it is absent. For performance changes, compare the same workload, settings and
cache state on both revisions and report the measurements.

## Sending a pull request

Keep each PR focused on one scope: a goal that reviewers can judge as a whole, such as
several related fixes in one subsystem. Split it into logical commits that each build and pass
tests, so the history stays easy to bisect. Open separate PRs for unrelated changes.
Match the surrounding code and use rustfmt for changed Rust code. Leave unrelated formatting
alone. Keep comments short and limited to constraints the code cannot show.

Review the commits and files that will appear in the PR, then push your branch to your fork
or the project. Use the same remote substitution as above.

```sh
git log --oneline upstream/main..HEAD
git diff --check upstream/main...HEAD
git diff upstream/main...HEAD
git push -u origin HEAD
```

Open a draft PR against the project's `main` while work is in progress. Link the issue if
there is one, explain the behavior change and include test commands and results. For a UI
change, describe the interaction and expected result so a reviewer can repeat it. Push
follow-up commits to the same branch.

## Preparing for final review

Drafts can include experiments, checkpoints and review fixes. For a correction to an
earlier commit, stage the change and run `git commit --fixup=<sha>` with that commit's ID.

Before requesting final review, clean up the branch. Coordinate with anyone sharing it
first. Use `origin` instead of `upstream` for a direct clone.

```sh
git fetch upstream
git rebase -i --autosquash upstream/main
git log --oneline upstream/main..HEAD
git diff --check upstream/main...HEAD
git diff upstream/main...HEAD
```

In the editor, fold corrections into the change they belong to and remove superseded
work. Keep separate changes you could test or revert independently. Build and test each
remaining commit, then rerun the relevant checks on the final branch. Record the results
in the PR. If you rewrote a published branch, push with `git push --force-with-lease origin HEAD`.
If the lease fails, inspect the remote changes before trying again.

Mark the PR ready only after cleanup. If review leads to more changes, repeat cleanup
and verification before requesting another final review.

## Reviewing and merging

Review the full diff, reproduce the reported behavior where possible and check the tests cover
the change. Call out blocking issues separately from optional suggestions. Keep design decisions
and the reason for any skipped checks in the PR.

Check the individual commits for leftover fixups and unrelated changes. Before merging,
confirm the PR is ready, all blocking feedback and review threads are resolved, and the
latest revision passed required CI. Check manual or hardware results outside CI coverage.
If a regression needs a revert, send it through a focused PR that links the original change.

### Maintainer fast-forward

Keep the PR open for review and CI. To preserve commit IDs and signatures, the maintainer
with the PR rule exception can push the exact reviewed head to `main`. Finish any rebasing
and signing before final review. Rewriting a commit invalidates its original signature.

From a direct clone, set `pr` to the PR number and `head` to the full reviewed commit ID.
Confirm the PR still targets `main` and the required check passed on that ID.

```sh
git fetch origin refs/heads/main:refs/remotes/origin/main &&
git fetch origin "refs/pull/${pr}/head" &&
test "$(git rev-parse FETCH_HEAD)" = "$head" &&
git merge-base --is-ancestor origin/main "$head" &&
git push origin "${head}:refs/heads/main"
```

This leaves the local checkout alone. If any step fails, stop and check the PR and
`main`. If the branches diverged, ask the author to rebase, sign again where applicable,
and repeat verification and review. Never force-push `main`. Confirm GitHub marked the
PR merged. GitHub's **Rebase and merge** remains available when preserving commit IDs
and signatures is unnecessary.
