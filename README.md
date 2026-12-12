<div align="center">

# rpxrecomp

**A static recompiler and host runtime that runs Wii U software on a Linux PC.**

[![License: GPL v2+](https://img.shields.io/badge/license-GPL--2.0--or--later-blue)](LICENSE)
![Platform: Linux](https://img.shields.io/badge/PC-Linux%20x86__64-informational)
![Status: experimental](https://img.shields.io/badge/status-experimental-orange)

</div>

rpxrecomp translates the PowerPC code of Wii U RPX executables to C and links it against a host
runtime that implements the Cafe OS libraries the program imports. The result is a native x86_64
shared object, which the host program `cafe` loads and runs. The runtime renders with Vulkan 1.3 and
uses Qt Quick for the title library and game window, with SDL3 for controllers and audio.

It also recompiles the console's own OS: `root`, the HOME Menu, the system applets and the ARM
processes of IOSU (`MCP`, `ACP`, `FPD`, `AUXIL`), running on stand-ins for the PowerPC and IOSU
kernels.

## Status

Experimental. The HOME Menu and several system applets run, other titles may not, and Nintendo Network
services are not supported, though titles can reach the internet through the host.
[Limits](docs/internals.md#limits) lists what is known to be missing.

## Features

- **Static recompiler** for PowerPC (Espresso, including paired singles) and for the ARM and Thumb
  code of IOSU. It finds functions and jump tables in RPX files that carry no symbols.
- **Host runtime** for coreinit, GX2, audio, input, the file system and the IOS device layer.
- **Real GX2 mode**: GX2 and the GPU driver's AddrLib run as recompiled code, and the hardware's
  command packets go to a Latte command processor and a Vulkan renderer.
- **Shader translation** from Latte to SPIR-V, through GLSL and shaderc or by direct emission, with a
  pipeline cache on disk.
- **Virtual NAND** that holds the storage of every title, built from your dump (`rpxrecomp nand`).
- **Whole-system boot**: root starts the HOME Menu and a title, and titles launch each other through
  MCP as on the console.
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

To run a single title, or to drive the recompiler by hand, see [Building and running](docs/usage.md).

## Documentation

| | |
|---|---|
| [Building and running](docs/usage.md) | Inputs, make targets, bundles, the `rpxrecomp` options and Windows builds |
| [System boot](docs/system.md) | Recompiled coreinit, root, the HOME Menu and how titles launch |
| [Graphics](docs/graphics.md) | GX2 modes, the Vulkan renderer, the pipeline cache and graphics tests |
| [Runtime reference](docs/runtime.md) | Virtual NAND, crash reports, environment variables, IOSU processes |
| [Internals and limits](docs/internals.md) | Source layout, instruction semantics, known limits and host platforms |

## Testing

```sh
make test
```

Runs the Rust, C++ and Vulkan tests in about a minute. It needs a Vulkan driver but no dump. Tests that
read a dump skip themselves when it is absent.

## Legal

This repository holds only original source code. It has no Nintendo code, firmware, keys or dumps. You
dump the files from your own console and build locally. The recompiled output is derived from your
dump, so do not redistribute it.

rpxrecomp is not affiliated with or endorsed by Nintendo.

## Contributing

Issues and pull requests are welcome, see [CONTRIBUTING.md](CONTRIBUTING.md). Do not attach dumps, keys
or other copyrighted files to an issue.

## License

GPL-2.0-or-later. See [LICENSE](LICENSE).

## Disclosures

- AI tools were involved in development.
