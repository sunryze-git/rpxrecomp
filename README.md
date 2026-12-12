<div align="center">

# Roastery

**Run Wii U software natively on Linux through static recompilation.**

[![License: GPL v2+](https://img.shields.io/badge/license-GPL--2.0--or--later-blue)](LICENSE)
![Platform: Linux](https://img.shields.io/badge/PC-Linux%20x86__64-informational)
![Graphics: Vulkan 1.3](https://img.shields.io/badge/graphics-Vulkan%201.3-red)
![Status: experimental](https://img.shields.io/badge/status-experimental-orange)

<!-- Replace docs/assets/preview-placeholder.svg with a screenshot or clip when ready -->
<img src="docs/assets/preview-placeholder.svg" alt="Roastery screenshot placeholder" width="800">

</div>

Roastery runs Wii U titles and system software on a Linux PC without a CPU interpreter or JIT.
Instead of translating PowerPC and ARM code at runtime like an emulator, `roast` compiles Wii U
executables ahead of time to C and links them into native x86_64 shared objects. The host program
`cafe` loads those binaries and supplies the runtime: kernel stand-ins, a virtual NAND, a Latte
command processor over Vulkan 1.3, Qt Quick for the library and window, and SDL3 for controllers
and audio.

Because `roast` also compiles the console's own OS (`root`, `coreinit`, `gx2`, `tcl`, the HOME
Menu, system applets and the ARM processes of IOSU), a session boots and switches titles through
MCP much like a console or full-system emulator.

## How it works

```mermaid
flowchart LR
    subgraph dump["Console dump"]
        rpx["RPX / RPL titles and OS libraries"]
        sys["root, HOME Menu and applets"]
        fw["Decrypted fw.img (IOSU)"]
    end

    subgraph aot["roast (build time)"]
        ppc["PowerPC to C to .so"]
        arm["ARM / Thumb to C to iosu.so"]
        nand_tool["roast nand"]
    end

    subgraph host["cafe (runtime)"]
        exec["Native x86_64 execution and kernel stand-ins"]
        gpu["GX2 / TCL to Latte CP to Vulkan 1.3"]
        ui["Qt Quick UI and SDL3 input / audio"]
        nand["Virtual NAND (MLC / SLC / RAM)"]
    end

    rpx --> ppc
    sys --> ppc
    fw --> arm
    dump --> nand_tool

    ppc --> exec
    arm --> exec
    nand_tool --> nand
    exec <--> nand
    exec --> gpu
    gpu --> ui
    exec <--> ui
```

## Status

Experimental. `root`, the Wii U Menu, the HOME Menu and several system applets run. Games are early
and buggy, and online services are not supported. [Tested software](docs/compatibility.md) tracks
what has been tried and [Limits](docs/internals.md#limits) lists what is known to be missing.

| Software | Status | Notes |
|---|---|---|
| `root`, Wii U Menu, HOME Menu | Works | Boots, draws the Menu plaza and grid, opens HOME and switches titles via MCP |
| System Settings, Download Management | Works | Reads and writes SLC config; Download Management runs as an overlay applet |
| Internet Browser | Partial | Reaches its start page on HLE and real GX2; runtime codegen and browsing untested |
| New Super Mario Bros. U | Partial | Launches; graphical artifacts around edges of water |
| Mario Kart 8 | Doesn't boot | Does not launch |
| Friend List, Miiverse, eShop, Wii U Chat | Doesn't boot | Needs NNID, online services or camera |

See [docs/compatibility.md](docs/compatibility.md) for the rest of the system titles and game notes.

## Features

- **Static recompiler (`roast`)** for PowerPC (Espresso, including paired singles) and for the ARM
  and Thumb code of IOSU. It finds functions and jump tables in RPX files that carry no symbols.
- **Host runtime (`cafe`)** for coreinit, GX2, audio, input, the file system and the IOS device
  layer, with a Qt Quick library and window.
- **Real GX2 mode**: GX2 and the GPU driver's AddrLib run as recompiled code, and the hardware's
  command packets go to a Latte command processor and a Vulkan 1.3 renderer.
- **Shader translation** from Latte to SPIR-V, through GLSL and shaderc or by direct emission, with
  a pipeline cache on disk.
- **Virtual NAND** that holds the storage of every title, built from your dump (`roast nand`).
- **Whole-system boot**: `root` starts the HOME Menu and a title, and titles launch each other
  through MCP as on the console.
- **Crash reports** with guest and host call stacks, registers and thread states.

## Quick start

You need:

- a Linux x86_64 PC with a Vulkan 1.3 GPU
- [Nix](https://nixos.org/download/), whose dev shell supplies every dependency
- a system dump from your own Wii U (`storage_mlc01/` and `system/`)
- the decrypted `fw.img` body from the same console

```sh
# 1. Put the dump in build/dumps/console and the firmware body in build/dumps/fw/fw-body.bin

# 2. Build everything from the dump (also creates the virtual NAND if it is missing)
make system

# 3. Open the library and choose a title
make run
```

To run a single title, or to drive `roast` by hand, see [Building and running](docs/usage.md).

## Testing

```sh
make test
```

Runs the Rust, C++ and Vulkan tests in about a minute. It needs a Vulkan driver but no dump. Tests
that read a dump skip themselves when it is absent.

## Documentation

| | |
|---|---|
| [Tested software](docs/compatibility.md) | System titles, applets and games tried so far |
| [Building and running](docs/usage.md) | Inputs, make targets, bundles and the `roast` options |
| [System boot](docs/system.md) | Recompiled coreinit, root, the HOME Menu and how titles launch |
| [Graphics](docs/graphics.md) | GX2 modes, the Vulkan renderer, the pipeline cache and graphics tests |
| [Runtime reference](docs/runtime.md) | Virtual NAND, crash reports, environment variables, IOSU processes |
| [Internals and limits](docs/internals.md) | Source layout, instruction semantics and known limits |

## Legal

This repository holds only original source code. It has no Nintendo code, firmware, keys or dumps.
You dump the files from your own console and build locally. The recompiled output is derived from
your dump, so do not redistribute it.

Roastery is not affiliated with or endorsed by Nintendo.

## Contributing

Issues and pull requests are welcome, see [CONTRIBUTING.md](CONTRIBUTING.md). Do not attach dumps,
keys or other copyrighted files to an issue.

## License

GPL-2.0-or-later. See [LICENSE](LICENSE).

## Disclosures

- AI tools were involved in development.
