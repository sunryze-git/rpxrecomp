# Contributing

Bug reports, fixes and new features are welcome. For larger changes, open an issue first so the
approach can be discussed before you spend time on it.

## Rules for content

- Never commit or attach Nintendo code, firmware, keys, dumps, console-unique data (OTP, SEEPROM,
  NAND backups) or screenshots of captured assets. Tests build their inputs in code.
- Describe the console's behavior in your own words and name the evidence, such as an address in a
  dump or a measurement on hardware.

## Building and testing

[docs/usage.md](docs/usage.md) covers the build. Before sending a change, run:

```sh
make test
```

Add a test for new behavior. A test that needs a dump must skip itself when the dump is absent.

## Code style

Match the surrounding code. Rust follows `cargo fmt`. Keep comments short and limited to constraints
the code cannot show.
