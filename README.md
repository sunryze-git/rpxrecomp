<div align="center">

# rpxrecomp

A static recompiler and host runtime that runs Wii U software on a PC.

[![License: GPL v2+](https://img.shields.io/badge/license-GPL--2.0--or--later-blue)](LICENSE)
![Platform: Linux](https://img.shields.io/badge/PC-Linux%20x86__64-informational)
![Status: experimental](https://img.shields.io/badge/status-experimental-orange)

</div>

rpxrecomp turns a game you dumped from your own Wii U into a native program for your PC. Its app, Cafe, sets
up the console's files, compiles your games and starts them. It is experimental, and not every game runs
yet ([compatibility](docs/titles.md)).

## Quick start

You need:

- a Linux x86_64 PC with a Vulkan 1.2 GPU or newer (the AppImage requires glibc 2.39 or newer,
  as in Ubuntu 24.04 or Debian 13, and `fusermount3`)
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

rpxrecomp translates the PowerPC code of Wii U RPX executables to LLVM IR and C, and links it against a host
runtime that implements the Cafe OS libraries the program imports. The result is a native x86_64
shared object that the host program `cafe` loads and runs. Rendering uses Vulkan. The game
library, settings and game windows are Qt Quick, and SDL3 handles controllers and audio.

The console's own software is recompiled too: `root`, the HOME Menu, the system applets and the ARM
processes of IOSU (`MCP`, `ACP`, `FPD` and `AUXIL`). They run on host stand-ins for the PowerPC and
IOSU kernels, so a title boots and launches other titles the way it does on the console.

## Status

Experimental.

- **Running:** some games, the Wii U Menu, the HOME Menu and several system apps. Others have faults or do not start
  ([compatibility](docs/titles.md)).
- **Not supported:** Nintendo Network services, though games can reach the internet through the host.
- **Known gaps:** the [limits](docs/internals.md#limits) list what is known to be missing.
- **Host:** Linux x86_64 is the supported host. Cafe and the bundles also cross-compile for Windows and run
  under Wine, but that port is less complete ([host platforms](docs/internals.md#host-platforms)).

## Features

- A recompiler for PowerPC (Espresso, with paired singles) and for the ARM and Thumb code of IOSU.
  It finds functions and jump tables in RPX files that carry no symbols.
- A host runtime for coreinit, GX2, audio, input, the file system and the IOS device layer.
- A real GX2 mode, in which GX2 and the GPU driver's AddrLib run as recompiled code and the hardware's
  command packets go to a Latte command processor and a Vulkan renderer.
- A shader translator from Latte to SPIR-V, through GLSL and shaderc or by direct emission, with a
  pipeline cache on disk.
- Console storage that holds your games, saves and settings, built from your dump with `rpxrecomp nand`.
- Cafe, the Qt Quick front end: a game library, mods and saves for each game, a storage page, a log viewer and settings for the
  display, graphics, audio, controls, console and engine. Graphics settings include internal
  resolution up to 4x, anisotropic filtering, scaling filters, FXAA, sharpening and color correction.
- Controller support through SDL3, with GamePad motion from a controller's gyro, the mouse or a stick.
- Crash reports with guest and host call stacks, registers and thread states.

## Contributing

- All changes go through pull requests to `main`. Start with a [topic branch](CONTRIBUTING.md#start-a-branch)
  and keep each PR focused on one change.
- You can work on the recompiler and run the core tests without a Wii U, a dump or a GPU.
  - **Needs:** Linux x86_64 with current Rust, GCC 15 or newer, G++, GNU Make, binutils and Python 3 with Pillow.
  - **Run:** `make test-core`. If you use Nix, run `make shell` first to get the tools.
- The [contributor guide](CONTRIBUTING.md) maps changes to tests and explains how to report a
  problem.
- The [source layout](docs/internals.md#layout) is a good place to start reading the code.

## Documentation

| | |
|---|---|
| [Getting started](docs/getting-started.md) | What to copy from your console, the firmware file, game tickets and the first setup |
| [Architecture](docs/architecture.md) | Which parts of the Wii U software run as recompiled code and which the host implements |
| [Building and running](docs/usage.md) | Inputs, make targets, bundles, the `rpxrecomp` options and Windows builds |
| [System boot](docs/system.md) | Recompiled coreinit, root, the HOME Menu and how titles launch |
| [Graphics](docs/graphics.md) | GX2 modes, the Vulkan renderer, picture settings, the pipeline cache and graphics tests |
| [Runtime reference](docs/runtime.md) | Console storage (virtual NAND), crash reports, tracing, environment variables, window and input, IOSU processes |
| [Title compatibility](docs/titles.md) | Which titles run, their status and known faults |
| [Internals and limits](docs/internals.md) | Source layout, instruction semantics, known limits and host platforms |
| [Test bench](docs/bench.md) | Queued screenshot comparisons and timings of title runs |
| [Fast title experiments](docs/spikes.md) | Single-title rebuilds, short timed runs, build telemetry and ABI checks |
| [Forced MSAA](docs/msaa-investigation.md) | A study of forcing MSAA on guest render targets, which is not implemented |

## Testing

GitHub Actions runs `make test-core` on pull requests. For the full suite, run

```sh
make test
```

- **Runs:** the Rust, C++ and Vulkan tests.
- **Needs:** a Vulkan driver but no dump. Tests that read a dump skip themselves when it is absent.
- **See also:** the renderer regression gate and the PowerPC instruction harness are described in
  [Graphics](docs/graphics.md#tests).

## Legal

- This repository holds only original source code. It has no Nintendo code, firmware, keys or dumps.
- You dump the files from your own console and build locally.
- The recompiled output is derived from your dump, so do not redistribute it.

rpxrecomp is not affiliated with or endorsed by Nintendo.

## License

Copyright (C) 2026 the rpxrecomp authors. Licensed under GPL-2.0-or-later, either version 2 of
the License or, at your option, any later version. See [LICENSE](LICENSE).

AI tools were involved in development.
