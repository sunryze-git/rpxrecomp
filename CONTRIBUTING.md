# Contributing

Bug reports, tests, documentation, fixes and new features are welcome. Search existing issues
and pull requests before starting. For a larger change, open an issue first to agree on the
problem, scope and how to test it. Small fixes can go straight to a pull request.

## First checkout

Fork the repository, clone your fork and create a branch from an up-to-date `main`.
On Linux x86_64, run the same checks as CI from the repository root:

```sh
make test-core
```

This target uses the tools on your PATH. You need current stable Rust with Cargo (edition 2024),
GCC and G++ with GNU C2x and C++20 support, GNU Make, binutils, Python 3 and Pillow.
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

Keep each PR focused on one problem and split independent changes into separate commits.
Match the surrounding code and use rustfmt for changed Rust code. Leave unrelated formatting
alone. Keep comments short and limited to constraints the code cannot show.

Target `main`. Link the issue if there is one, explain the behavior change and include test
commands and results. For a UI change, describe the interaction and expected result so a reviewer
can repeat it. Check the diff for accidental files before pushing.
