<div align="center">

# Roastery

**Run Wii U software natively on Linux — a whole-system static recompiler and host runtime.**

[![License: GPL v2+](https://img.shields.io/badge/license-GPL--2.0--or--later-blue)](LICENSE)
![Platform: Linux x86_64](https://img.shields.io/badge/PC-Linux%20x86__64-informational)
![Graphics: Vulkan 1.3](https://img.shields.io/badge/graphics-Vulkan%201.3-red)
![Status: experimental](https://img.shields.io/badge/status-experimental-orange)

<br>

<!-- Visual placeholder: swap docs/assets/preview-placeholder.svg for a screenshot, GIF, or clip once ready -->
<img src="docs/assets/preview-placeholder.svg" alt="Roastery preview placeholder" width="820">

</div>

Traditional emulators translate console instructions on the fly while a program runs. **Roastery**
takes the ahead-of-time route: `roast` statically compiles Wii U software—**including the console's
own OS, real GX2 graphics driver, and ARM IOSU firmware**—into native Linux x86_64 shared objects,
which the `cafe` host runtime loads and runs directly on your CPU with a Vulkan 1.3 renderer.

From the outside it behaves like a full-console emulator—booting from `root` into the Wii U Menu,
opening the HOME Menu and system applets, switching titles through MCP, and storing saves on a
virtual NAND—except both the PowerPC (`Espresso`) and ARM (`IOSU`) sides execute as compiled native
code rather than through a CPU interpreter or JIT.

## Architecture

```mermaid
flowchart LR
    subgraph dump["Your Wii U Dump (Local Only)"]
        rpx["RPX / RPL Titles & OS Libs (coreinit, gx2, tcl)"]
        sys["root, HOME Menu & System Applets"]
        fw["Decrypted fw.img (ARM / Thumb IOSU)"]
    end

    subgraph aot["Ahead-of-Time Recompiler (roast)"]
        ppc["PowerPC Espresso Lifter (C -> native .so)"]
        arm["ARMv5TE / Thumb Lifter (C -> iosu.so)"]
        nand_tool["Virtual NAND Builder (roast nand)"]
    end

    subgraph host["Native Host Runtime (cafe)"]
        exec["Native x86_64 Execution (PPC + IOSU Kernel Stand-ins)"]
        gpu["Real GX2 / TCL -> Latte Command Processor -> Vulkan 1.3"]
        ui["Qt Quick Library & Glass Overlay + SDL3 Input / AX Audio"]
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

## Status & tested software

**Experimental.** Whole-system boot (`root` → Wii U Menu → HOME Menu) and several system applets
work today. Commercial games are still early and buggy, and online services are not supported.
See [Tested software](docs/compatibility.md) for the full list and [Limits](docs/internals.md#limits)
for known missing features.

| Category | Software | Status | Notes |
|---|---|---|---|
| System OS | `root`, Wii U Menu, HOME Menu | **Works** | Full cold/warm boot, Menu plaza & grid, HOME overlay and title switching through MCP |
| System apps | System Settings, Download Management | **Works** | Reads/writes SLC config XMLs; Download Management runs as an overlay applet |
| System apps | Internet Browser | **Partial** | Reaches start page on HLE and real GX2; runtime PPC codegen & live browsing untested |
| Online apps | Friend List, Miiverse, Nintendo eShop, Wii U Chat | **Doesn't boot** | Requires NNID, online servers, or camera hardware |
| Games | New Super Mario Bros. U | **Partial** | Launches; graphical artifacts around water edges |
| Games | Mario Kart 8 | **Doesn't boot** | Currently fails to launch |

Full breakdown & per-title notes: [docs/compatibility.md](docs/compatibility.md).

## Features

- **Dual-architecture static recompiler (`roast`)** for PowerPC (`Espresso`, including paired
  singles) and for the ARMv5TE / Thumb code of IOSU. Discovers functions and jump tables in
  stripped RPX binaries without symbols.
- **Whole-system boot**: recompiles `root`, `coreinit`, the HOME Menu, system applets, and IOSU
  processes (`MCP`, `ACP`, `FPD`, `AUXIL`) on stand-ins for the PowerPC and IOSU kernels, so titles
  launch each other through MCP just as on the console.
- **Real GX2 + Latte → Vulkan 1.3**: `gx2.rpl` and `tcl.rpl` (including AddrLib) run as recompiled
  code emitting real hardware command packets into a Latte command processor and Vulkan 1.3
  renderer, with Latte-to-SPIR-V translation (via GLSL/shaderc or direct emission) and an on-disk
  pipeline cache.
- **Graphical host (`cafe`)**: built-in Qt Quick title library, frosted-glass in-game overlay,
  virtual NAND management, dual-screen TV/GamePad layout (in-window or separate window), and SDL3
  controller & AX audio support.
- **Virtual NAND**: holds MLC/SLC/RAM storage and saves for every title (`roast nand`).
- **Crash reports**: captures guest and host call stacks, registers, and thread states on faults
  or `OSPanic`.

## Quick start

You need:

- a Linux x86_64 PC with a Vulkan 1.3 GPU
- [Nix](https://nixos.org/download/), whose dev shell supplies every build and runtime dependency
- a system dump from your own Wii U (`storage_mlc01/` and `system/`)
- the decrypted `fw.img` body from the same console

```sh
# 1. Place your console dump in build/dumps/console and firmware body in build/dumps/fw/fw-body.bin

# 2. Build roast, cafe, IOSU, root, and system titles (also creates the virtual NAND if missing)
make system

# 3. Open the library and launch a title
make run
```

To build a single title or invoke `roast` directly, see [Building and running](docs/usage.md).

## Testing (no console dump required)

```sh
make test
```

Runs the Rust, C++, and Vulkan unit/raster test suites in about a minute. It needs a Vulkan driver
but **no Wii U dump**—tests that inspect real console files automatically skip when dumps are absent.

## Documentation

| | |
|---|---|
| [Tested software](docs/compatibility.md) | Compatibility status for system titles, applets, and games |
| [Building and running](docs/usage.md) | Inputs, make targets, bundles, and `roast` CLI options |
| [System boot](docs/system.md) | Recompiled `coreinit`, `root`, the HOME Menu, and how titles launch |
| [Graphics](docs/graphics.md) | Real vs. HLE GX2 modes, Vulkan renderer, pipeline cache, and GPU tests |
| [Runtime reference](docs/runtime.md) | Virtual NAND, crash reports, environment variables, and IOSU processes |
| [Internals and limits](docs/internals.md) | Source layout, instruction semantics, and known limits |

## Legal

This repository holds only original source code. It contains no Nintendo code, firmware, keys, or
dumps. You dump the files from your own console and build locally. The recompiled output is derived
from your dump, so do not redistribute it.

Roastery is not affiliated with or endorsed by Nintendo.

## Contributing

Issues and pull requests are welcome—see [CONTRIBUTING.md](CONTRIBUTING.md). Do not attach dumps,
keys, or other copyrighted files to an issue.

## License

GPL-2.0-or-later. See [LICENSE](LICENSE).

## Disclosures

- AI tools were involved in development.
