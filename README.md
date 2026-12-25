<div align="center">

# rpxrecomp

Runs Wii U games and system software as native programs on a PC.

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

rpxrecomp is a static recompiler: it translates a game's code into a program for your PC before you play. Its app,
**Cafe**, sets up the console's files, compiles your games and starts them. The console's own software, such as
the Wii U Menu and the HOME Menu, runs the same way.

> [!NOTE]
> rpxrecomp is experimental, and not every game runs yet. [Title compatibility](docs/titles.md) lists what has been tried.

## Quick start

You need:

- a Linux x86_64 PC with a graphics driver for Vulkan 1.3 (one for 1.2 works if it has the extensions
  Cafe needs, and Cafe names what is missing)
- glibc 2.39 or newer, as in Ubuntu 24.04 or Debian 13, and `fusermount3` for the AppImage
- a dump of the system files of your own Wii U
- the decrypted `fw.img` body from the same console
- a decrypted dump of a game you own, whose ticket is in the system dump

[Getting started](docs/getting-started.md) says which folders to copy from the console and what the firmware
file is.

There is no download yet, so build the AppImage yourself. Install Git, Make, Podman or Docker, Python 3.12+,
curl, zstd and binutils, then run:

```sh
git clone https://github.com/sunryze-git/rpxrecomp.git
cd rpxrecomp
make package
```

The result is `build/appimage/Cafe-x86_64.AppImage`. Save it where you want to keep it. In your file manager,
allow it to run as a program and open it. Accept the shortcut prompt to launch Cafe from the
applications menu. The AppImage includes the tools to compile games offline. If nothing opens, install your
distribution's `fuse3` package, or run the file in a terminal with `--appimage-extract-and-run`.

For development, install [Nix](https://nixos.org/download/) and run `make run` to build and open Cafe from source.

Cafe asks for your files in three steps and compiles the game, which takes
a while the first time. The [usage guide](docs/usage.md) covers the rest, such as the HOME Menu and the other
system apps.

Select a game and press Return or controller A. Escape or the controller's Guide button opens the
menu during play.

## How it works

![Compile: rpxrecomp and a compiler turn the game, the system apps and the firmware from your console into native libraries. Play: Cafe's host runtime runs those libraries and connects them to your PC.](docs/how-it-works.svg)

Blue is the console's own software, recompiled. Orange is code written for this project.

- **Compile.** rpxrecomp finds the functions in the console's programs and translates them to LLVM IR and C. A
  compiler turns that into native code.
- **Play.** Cafe loads the result next to its host runtime, which stands in for the console's kernels and hardware.
  Graphics go through Vulkan.

[Architecture](docs/architecture.md) follows each part in more detail.

## Features

- **Library:** games with their updates and DLC, and [mods, saves and settings](docs/usage.md#cafe-interface) for each game
- **System software:** the Wii U Menu, the HOME Menu and [several system apps](docs/titles.md#system-titles)
- **Picture:** [internal resolution](docs/graphics.md#internal-resolution) up to 4x, anisotropic filtering, scaling filters and FXAA
- **Controls:** [controllers](docs/runtime.md#controllers) through SDL3, keyboard and mouse, with GamePad motion and touch
- **Problem reports:** a log viewer and [crash reports](docs/runtime.md#crash-reports) that cover both the game and the runtime

Nintendo Network services are not supported. [Known limits](docs/limits.md) lists other gaps. Linux x86_64 is
the supported platform, and a [Windows build](docs/usage.md#windows) exists but is less complete.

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
| [Contributing](CONTRIBUTING.md) | Branches, tests and pull requests |
| [Runtime reference](docs/runtime.md) | Console storage, crash reports, tracing, input and IOSU |
| [Environment variables](docs/environment.md) | Settings for a single run |
| [Test bench](docs/bench.md) | Comparing screenshots and timings of two builds, and timing one title |

## Contributing

You can work on the recompiler and run its tests without a Wii U, a dump or a GPU:

```sh
make test-core
```

The [contributor guide](CONTRIBUTING.md) lists the tools this needs, the full test suite and how to send a change. All
changes go through pull requests. For help with setup, ask in
[Discussions](https://github.com/sunryze-git/rpxrecomp/discussions/categories/q-a).

## Legal

- This repository holds only original source code. It has no Nintendo code, firmware, keys or dumps.
- You dump the files from your own console and build locally.
- The recompiled output is derived from your dump, so do not redistribute it.

rpxrecomp is not affiliated with or endorsed by Nintendo.

## License

Copyright (C) 2026 the rpxrecomp authors. Licensed under GPL-2.0-or-later, either version 2 of
the License or, at your option, any later version. See [LICENSE](LICENSE).

AI tools were involved in development.
