<div align="center">

# rpxrecomp

Experimental Wii U execution platform for Linux, built around static recompilation.

[![License: GPL v2+](https://img.shields.io/badge/license-GPL--2.0--or--later-blue)](LICENSE)
![Platform: Linux](https://img.shields.io/badge/PC-Linux%20x86__64-informational)
![Status: experimental](https://img.shields.io/badge/status-experimental-orange)

[Quick start](#quick-start) · [Compatibility](docs/titles.md) · [Documentation](#documentation) · [Contributing](CONTRIBUTING.md)

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/cafe-library-dark.png">
  <img src="docs/cafe-library-light.png" width="760" alt="Cafe's library: a grid of game covers, with the selected game and its Play button at the bottom.">
</picture>

<sub>Cafe's library, shown with invented games.</sub>

</div>

rpxrecomp translates Wii U PowerPC executables (`RPX`/`RPL`) and IOSU ARM firmware into native libraries before you
run them. The same runtime runs games, the Wii U Menu and the HOME Menu.

**Cafe** runs the compiled programs and provides the game library and setup guide. You can also use the
[`rpxrecomp` command line](docs/usage.md#command-line-tools) to set up a console, install and compile titles,
manage saves and mods, and launch a bundle in Cafe.

> [!NOTE]
> rpxrecomp is early and experimental. Out of seven commercial games tried so far, three reach gameplay (a tutorial,
> a first level and a new world); save/reload and long play have not been verified yet. See
> [Title compatibility](docs/titles.md) for current results and open regressions.

## Quick start

Before building, note what you must supply from your own Wii U console:

- its keys (`otp.bin`), with which Cafe [downloads](docs/getting-started.md#download-with-your-consoles-keys) the system
  software and firmware from Nintendo's server. This project provides no keys. A full system dump and a decrypted
  `fw.img` body work too (tested only on USA 5.5.6)
- its settings and game tickets (`system/config` and `system/rights`)
- a decrypted dump of a game you own, whose ticket is in `system/rights`

System requirements:

- Linux x86_64 with a Vulkan 1.3 driver (or Vulkan 1.2 with the extensions listed in [Graphics](docs/graphics.md);
  tested on AMD RADV, Intel ANV and Mesa lavapipe; NVIDIA proprietary drivers have open test failures in
  [#84](https://github.com/sunryze-git/rpxrecomp/issues/84))
- glibc 2.39 or newer (for example Ubuntu 24.04 or Debian 13) and `fusermount3` if running the AppImage

No prebuilt release binary is published yet. Build the self-contained Linux AppImage (requires Podman or Docker, Git,
Make, Python 3.12+, curl, zstd and binutils):

```sh
git clone https://github.com/sunryze-git/rpxrecomp.git
cd rpxrecomp
make package
```

Or build the host directly from source (`make host`) using Nix (`shell.nix`) or the host packages listed in
[Building and running](docs/usage.md#inputs). Once `Cafe-x86_64.AppImage` (or `build/recomp/host/cafe`) opens, follow
[Getting started](docs/getting-started.md) to set up your console and add a game.

## Recompiler and runtime pipeline

![Compile: rpxrecomp and a compiler turn the game, the system apps and the firmware from your console into native libraries. Play: Cafe's host runtime runs those libraries and connects them to your PC.](docs/how-it-works.svg)

Blue is the console's own software, recompiled. Orange is code written for this project.

- **Compile.** rpxrecomp discovers functions in the console's binaries and emits LLVM IR, which Clang
  compiles into native shared libraries.
- **Play.** The host runtime loads the compiled libraries and implements both kernels, storage, audio, input
  and Vulkan graphics. Cafe provides the desktop interface and runs the compiled code.

See [Architecture](docs/architecture.md) for the full breakdown of each component.

## Features

- Game library with updates, DLC, [mods, saves and per-game settings](docs/usage.md#cafe-interface)
- Recompiled system software including the Wii U Menu, the HOME Menu and [system apps](docs/titles.md#system-titles)
- [Internal resolution](docs/graphics.md#internal-resolution) scaling up to 4x, anisotropic filtering, scaling filters
  (including FSR 1.0 and CAS rewrites) and FXAA
- [Controllers](docs/runtime.md#controllers) through SDL3, keyboard and mouse, with GamePad motion and touch
- Built-in log viewer and [crash reports](docs/runtime.md#crash-reports) covering both guest and host stacks. With Cafe's Qt interface, verified guest faults return to the library while host crashes exit Cafe

Nintendo Network services are not supported, and [Known limits](docs/limits.md) lists other gaps. Linux x86_64 is the
supported platform. The [Windows cross-build](docs/usage.md#windows) is experimental and still needs testing on Windows.

## Documentation

| Page | Covers |
|---|---|
| **Play** | |
| [Getting started](docs/getting-started.md) | What to copy from your console, and the first setup |
| [Title compatibility](docs/titles.md) | Which titles have been tried, and how far they get |
| [Known limits](docs/limits.md) | What is missing or differs from the console |
| [Building and running](docs/usage.md) | Cafe's pages and settings, build targets and the `rpxrecomp` command |
| **Understand** | |
| [Architecture](docs/architecture.md) | What is recompiled, what the host provides, and how they talk |
| [System boot](docs/system.md) | How the console software starts and launches titles |
| [Graphics](docs/graphics.md) | From GX2 calls to Vulkan, picture settings and graphics tests |
| [Internals](docs/internals.md) | Source layout, and how code is found and translated |
| [Console behavior](docs/console-behavior.md) | What a Wii U does in timing and order, how it was measured, and how ours differs |
| **Develop** | |
| [Principles and goals](docs/principles.md) | What the project values, its priorities and the proof a change needs |
| [Contributing](CONTRIBUTING.md) | Branches, tests and pull requests |
| [Runtime reference](docs/runtime.md) | Console storage, crash reports, tracing, input and IOSU |
| [Environment variables](docs/environment.md) | Settings for a single run |
| [Test bench](docs/bench.md) | Comparing screenshots and timings of two builds, and timing one title |

## Contributing

You can work on the recompiler and run its tests without a Wii U, a dump or a GPU:

```sh
make test-core
```

The [contributor guide](CONTRIBUTING.md) lists the required tools, the full test suite and pull request rules. All
changes go through pull requests. For setup help, ask in
[Discussions](https://github.com/sunryze-git/rpxrecomp/discussions/categories/q-a).

## Acknowledgements

This project builds on public Wii U research and prior open-source work:

- [decaf-emu](https://github.com/decaf-emu/decaf-emu) for Wii U kernel, IPC and socket behavior references
- [Cemu](https://github.com/cemu-project/Cemu) for RPX checksum compatibility (`moduleMatches`) and graphic pack patch format conventions
- [wut](https://github.com/devkitPro/wut) for public Wii U OS headers and homebrew toolchain support used to run hardware behavior tests

## Legal and third-party notices

- This repository contains no Nintendo code, firmware, keys or dumps.
- Third-party fonts, header-only dependencies and shader algorithm attributions are listed in
  [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
- You dump the files from your own console and compile locally; do not redistribute recompiled output derived from
  your dump.

rpxrecomp is not affiliated with or endorsed by Nintendo.

## Development notes and license

Copyright (C) 2026 the rpxrecomp authors. Source code is licensed under GPL-2.0-or-later, either version 2 of the
License or, at your option, any later version (see [LICENSE](LICENSE)); the combined Linux AppImage binary is
distributed under GPL-3.0-or-later terms due to Apache-2.0 OpenSSL and LGPL-3.0 Qt (see
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)).

AI coding tools are used heavily during development for code generation, refactoring and review. Pull requests run
automated Rust, C++, ASan/UBSan, UI and host-build checks in CI, and the Vulkan suite on Mesa's CPU driver. Vulkan runs
on real GPUs (`make test`) and retail-console behavior comparisons are run locally as needed. See
[AI-assisted contributions](CONTRIBUTING.md#ai-assisted-contributions) for the review bar.
