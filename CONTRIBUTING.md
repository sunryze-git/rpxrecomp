# Contributing

Bug reports, tests, documentation, fixes and new features are welcome.

- Search existing issues and pull requests before starting.
- Read [Principles and goals](docs/principles.md) to see what the project values.
- For a larger change, open an issue first to agree on the problem, scope and how to test it.
- Small fixes can go straight to a pull request.

| Section | Covers |
|---|---|
| [Where to post](#where-to-post) | Questions, issues and security reports |
| [Triaging reports](#triaging-reports) | Labels and the release milestone |
| [Start a branch](#start-a-branch) | Remotes and topic branches |
| [First checks](#first-checks) | Tools and `make test-core` |
| [Rules for content](#rules-for-content) | What stays out of commits, issues and PRs |
| [AI-assisted contributions](#ai-assisted-contributions) | The standard for work made with AI tools |
| [Choosing tests](#choosing-tests) | Which check fits which change |
| [Sending a pull request](#sending-a-pull-request) | Scope, commits and the draft PR |
| [Preparing for final review](#preparing-for-final-review) | Fixups, rebase and push |
| [Reviewing and merging](#reviewing-and-merging) | Review checks and the maintainer fast-forward |

## Where to post

- [Ask a question](https://github.com/sunryze-git/rpxrecomp/discussions/categories/q-a) for help with setup or running software.
- [Open an issue](https://github.com/sunryze-git/rpxrecomp/issues/new/choose) for a bug, feature, documentation correction, performance regression or title compatibility report.
- [Report a security issue privately](SECURITY.md).

For compatibility reports, search by title and add results to the existing issue when possible.
Describe what you tested so readers know how far you got, using the milestones in
[Title compatibility](docs/titles.md):

| Milestone | Reached when |
|---|---|
| **Boots** | The title shows its first screen or menu |
| **Gameplay** | The player controls the game itself, past menus and movies |
| **Save and reload** | A save made in the game loads after a restart |
| **Long play** | An hour or more without a restart |

## Triaging reports

New reports start with `needs triage`. Check for duplicates, add the relevant `area:` labels
and remove `needs triage` after review.

| Label | Use |
|---|---|
| `needs triage` | Set on new reports. Remove it after review |
| `area:` labels | Add the relevant ones |
| `needs info` | A specific question is unanswered |
| `confirmed` | A maintainer verified the report, or someone independently reproduced it |

- Use the [Next release milestone](https://github.com/sunryze-git/rpxrecomp/milestone/1) for work
  selected for release.
- Apply the relevant labels to the PR as well as the issue.
- GitHub groups generated release notes by PR labels using [the release configuration](.github/release.yml).

## Start a branch

Everyone, including maintainers, submits changes through pull requests to `main`.
Start each independent change from the latest upstream `main` to keep unrelated local work
out of the review.

1. If you use a fork, clone it and add the project as a remote once:

   ```sh
   git remote add upstream https://github.com/sunryze-git/rpxrecomp.git
   ```

2. Start a topic branch. Replace `fix-ppc-rounding` with a name for your change.

   ```sh
   git fetch upstream
   git switch -c fix-ppc-rounding upstream/main --no-track
   ```

> [!NOTE]
> If you cloned the project directly and have write access, use `origin` in place of `upstream`.

## First checks

On Linux x86_64 and ARM64, pull request CI runs formatting, the lints, core tests and a host build:

```sh
scripts/format.sh --check
make lint
make test-core
make host
```

On x86_64 it also runs the other suites, which need the host's build dependencies:

```sh
make test-host                      # runtime and UI
make -C tests check-vulkan          # on lavapipe, Mesa's CPU driver
```

CI sets `WERROR=1`, which makes warnings in the host's C++ code and its tests fail. Without it, they are only printed.
The small C++ programs that the Rust tests compile never warn.

`make test-core` uses the tools on your PATH and needs no GPU, Qt installation or console dump.

- **Needs:** current stable Rust with Cargo and Clippy (edition 2024), Clang, a C++20 compiler, GNU Make, binutils, Python 3, NumPy, Pillow and Ruff.
- **Compilers:** the Rust tests compile the generated LLVM IR with `clang` and what runs it with `c++`.
- **Nix:** run `make shell` first.
- **Not needed:** console files, a Vulkan driver or a display.
- **Smaller first run:** `cargo test --locked` runs the Rust tests, some of which compile and run generated code.
- **Graphical host:** to build it without a dump, run `make host`. See the
  [build guide](docs/usage.md) for host dependencies and instructions for running titles.

## Rules for content

- Keep Nintendo code, firmware, keys, dumps, generated title bundles, console-unique data
  (OTP, SEEPROM, NAND backups) and screenshots of captured assets out of commits, issues and PRs.
  `make lint` only catches known console file names, private keys and binary files that
  `scripts/lint_repo.py` does not list.
- Review logs and crash reports before sharing. Paste only the relevant lines and remove personal
  paths, account information, console identifiers and any private data.
- Describe the console's behavior in your own words and name the evidence, such as an address in a
  dump or a measurement on hardware.

### Reading console code

This project does not enforce a formal two-team clean-room separation. Test the console from the outside first.
If that cannot answer a question about the system software, you may disassemble the smallest part that does,
from your own dump.

- Record the behavior in your own words, with the library, its version and the address. Do not
  commit, paste or translate the code.
- Write the implementation from those notes, and add a test that checks the behavior.
- Never use leaked source code or SDKs.
- AI tools may read such an excerpt only after a maintainer approves the question. Never give them
  keys, certificates, account data or whole dumps.
- For a game's own code, ask a maintainer first, with or without AI tools.
- Delete the disassembly once the question is answered.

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
  commits and issues. The only exception is an approved excerpt of system software, as described in
  [Reading console code](#reading-console-code).
- Agents working in this repository also follow [AGENTS.md](AGENTS.md).

Maintainers may close issues and PRs that are unchecked, padded or that the author cannot
explain, and ask for a smaller, verified version instead.

## Choosing tests

Use the [source layout](docs/internals.md#layout) to find the implementation. The commands
below run from the repository root. Use `make shell` for host and graphics tests.

| Change | Focused check |
| --- | --- |
| RPX loader, analysis, code generation or command line | `make lint` and `cargo test --locked` |
| PowerPC instructions or helpers | `make -C tests check-ppc-helpers check-ppc-diff` |
| Texture hashing | `make -C tests check-hash` |
| Image comparisons or renderer test scripts | `make -C tests check-shot-diff check-conformance-tools` |
| Console behavior test or its comparison | `make -C tests check-behavior` |
| Test bench, agent hooks and repository lints | `make -C tests check-bench check-guard-tool check-lint-repo` |
| Vulkan renderer or shader translation | `make -C tests check-vulkan check-shader-hashes` and the [graphics tests](docs/graphics.md#tests) |
| Runtime or UI | `make test` and a manual check of the affected behavior |
| Documentation | `scripts/lint_repo.py`, which checks links and headings |

For local iteration, `scripts/check.sh --changed` checks the diff from the merge base with
`origin/main` (or `HEAD` without that ref), including untracked files. Pass a revision
such as `scripts/check.sh --changed HEAD` to check only your working changes. It reports
the targets it chose, skips doc-only edits (`docs/`, `README.md`, `AGENTS.md`,
`CONTRIBUTING.md`) without waiting for the bench, and runs the full suite for shared or
unknown code. Run `make test` before submitting.

For faster UI iteration, run `make test-ui`. It builds and runs the Qt unit and interaction
tests, including label scale cases and modstore, through `scripts/shell.sh`. It needs no
display, GPU or console data. Use `make test` for the full Rust, runtime and Vulkan suite.
Limit either build with `make -j4 test-ui` or `make -j4 test`. An explicit `JOBS` takes precedence.

The development shell compiles C and C++ through a ccache (20 GB by default) that all worktrees
share. Test binaries use `-g1` by default (line numbers without full local variables) to keep
relinks fast; pass `DEBUG_FLAGS=-g` to `make -C tests` when inspecting locals in GDB. Debug info
in a shared object names the worktree that compiled it first. If a debugger opens the wrong copy of
a source file, rebuild with `RECOMP_NO_CACHE=1` set before entering the shell.

`make test-core` runs the first six rows.

- **Before submitting code:** run `make test` if you have a Vulkan driver. This includes the host
  and graphics tests and writes a detailed log under `build/run-output/`.
- **No full suite:** run the core checks and say what remains untested. The core checks do not
  exercise the renderer or the graphical host. CI covers both without a real GPU, so it cannot show faults
  of a GPU or its driver.

### Fixes and performance changes

- **Fixes:** show how to reproduce the failure on the original revision and verify the same case
  after the change.
- **Regression coverage:** use synthetic inputs. Tests that need a local dump must skip when it is absent.
- **Performance:** compare the same workload, settings and cache state on both revisions and report
  the measurements.

## Sending a pull request

- Keep each PR focused on one scope: a goal that reviewers can judge as a whole, such as
  several related fixes in one subsystem.
- Split it into logical commits that each build and pass tests, so the history stays easy to bisect.
- Open separate PRs for unrelated changes.
- Run `scripts/shell.sh scripts/format.sh` before committing. It formats C, C++, Rust and Python, and CI checks the result.
  In QML, match the surrounding code.
- Write Rust by the rules in [Writing Rust here](docs/rust.md).
- Keep comments short and limited to constraints the code cannot show.

Review the commits and files that will appear in the PR, then push your branch to your fork
or the project. Use the same remote substitution as above.

```sh
git log --oneline upstream/main..HEAD
git diff upstream/main...HEAD
git push -u origin HEAD
```

Open a draft PR against the project's `main` while work is in progress. In it:

- Link the issue if there is one.
- Explain the behavior change.
- Include test commands and results.
- For a UI change, describe the interaction and expected result so a reviewer can repeat it.

Push follow-up commits to the same branch.

## Preparing for final review

Drafts can include experiments, checkpoints and review fixes. For a correction to an
earlier commit, stage the change and run `git commit --fixup=<sha>` with that commit's ID.

Before requesting final review, clean up the branch. Coordinate with anyone sharing it
first. Use `origin` instead of `upstream` for a direct clone.

```sh
git fetch upstream
git rebase -i --autosquash upstream/main
git log --oneline upstream/main..HEAD
git diff upstream/main...HEAD
```

After the rebase:

1. In the editor, fold corrections into the change they belong to and remove superseded work.
   Keep separate changes you could test or revert independently.
2. Build and test each remaining commit, then rerun the relevant checks on the final branch.
3. Record the results in the PR.
4. If you rewrote a published branch, push with `git push --force-with-lease origin HEAD`.
   If the lease fails, inspect the remote changes before trying again.
5. Mark the PR ready only after cleanup.

If review leads to more changes, repeat cleanup and verification before requesting another final review.

## Reviewing and merging

Reviewers:

- Review the full diff, reproduce the reported behavior where possible and check the tests cover the change.
- Call out blocking issues separately from optional suggestions.
- Keep design decisions and the reason for any skipped checks in the PR.
- Check the individual commits for leftover fixups and unrelated changes.

Before merging, confirm that:

- The PR is ready.
- All blocking feedback and review threads are resolved.
- The latest revision passed required CI.
- Manual or hardware results outside CI coverage are checked.

If a regression needs a revert, send it through a focused PR that links the original change.

### Maintainer fast-forward

Keep the PR open for review and CI. To preserve commit IDs and signatures, the maintainer
with the PR rule exception can push the exact reviewed head to `main`.

> [!IMPORTANT]
> Finish any rebasing and signing before final review. Rewriting a commit invalidates its original signature.

From a direct clone, set `pr` to the PR number and `head` to the full reviewed commit ID.
Confirm the PR still targets `main` and the required check passed on that ID.

```sh
git fetch origin refs/heads/main:refs/remotes/origin/main &&
git fetch origin "refs/pull/${pr}/head" &&
test "$(git rev-parse FETCH_HEAD)" = "$head" &&
git merge-base --is-ancestor origin/main "$head" &&
git push origin "${head}:refs/heads/main"
```

This leaves the local checkout alone.

- If any step fails, stop and check the PR and `main`.
- If the branches diverged, ask the author to rebase, sign again where applicable, and repeat
  verification and review.
- Confirm GitHub marked the PR merged.
- GitHub's **Rebase and merge** remains available when preserving commit IDs and signatures is unnecessary.

> [!CAUTION]
> Never force-push `main`.
