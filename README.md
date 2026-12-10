<div align="center">

# rpxrecomp

**A static recompiler and host runtime that runs Wii U software on a Linux PC.**

[![License: GPL v2+](https://img.shields.io/badge/license-GPL--2.0--or--later-blue)](LICENSE)
![Platform: Linux](https://img.shields.io/badge/PC-Linux%20x86__64-informational)
![Status: experimental](https://img.shields.io/badge/status-experimental-orange)

</div>

rpxrecomp translates the PowerPC code of Wii U RPX executables to C and links it against a host
runtime that implements the Cafe OS libraries the program imports. The result is a native x86_64
shared object, which the host program `cafe` loads and runs. The runtime renders through Vulkan 1.3
and uses SDL3 for the window, input and audio.

It goes beyond single titles. It can also recompile the console's own OS: `root`, the HOME Menu, the
system applets, and the ARM processes of IOSU (`MCP`, `ACP`, `FPD`, `AUXIL`), running on stand-ins for
the PowerPC and IOSU kernels.

## What is and is not in this repository

This repository holds only original source code. It contains no Nintendo code, firmware, keys or
dumps. To use it you dump the files from your own console and build locally. The recompiled output
is derived from your dump, so do not redistribute it.

rpxrecomp is not affiliated with or endorsed by Nintendo.

## Features

- **Static recompiler** for PowerPC (Espresso, including paired singles) and for the ARM and Thumb
  code of IOSU, with jump table and function discovery for RPX files that carry no symbols.
- **Host runtime** for coreinit, GX2, audio, input, the file system and the IOS device layer.
- **Real GX2 mode** that runs GX2 and the GPU driver's AddrLib as recompiled code and sends the
  hardware's command packets to a Latte command processor and a Vulkan renderer.
- **Shader translation** from Latte shaders to SPIR-V, through GLSL and shaderc or by direct emission, with pipeline caching on disk.
- **Virtual NAND** that holds the storage of every title, built from your dump
  (`rpxrecomp nand`).
- **Whole-system boot**: root starts the HOME Menu and a title, and titles launch each other
  through MCP as on the console.
- **Crash reports** with guest and host call stacks, registers and thread states.

## Quick start

You need a Linux x86_64 PC with a Vulkan 1.3 GPU, [Nix](https://nixos.org/download/) (the dev shell
supplies every dependency), a system dump from your own Wii U (`storage_mlc01/` and `system/`), and
the decrypted `fw.img` body from the same console.

1. Put the dump in `build/dumps/console` and the firmware body at `build/dumps/fw/fw-body.bin`.
2. Build everything from the dump. This also creates the virtual NAND if it is missing:

   ```sh
   make system
   ```

3. Boot the system:

   ```sh
   make run
   ```

To run one title, or to use the recompiler by hand, see [Building and running](docs/usage.md).

## Documentation

| | |
|---|---|
| [Building and running](docs/usage.md) | Inputs, build commands, bundles and the `rpxrecomp` options |
| [Runtime reference](docs/runtime.md) | Virtual NAND, crash reports, environment variables, IOSU processes |
| [Internals and limits](docs/internals.md) | Source layout, instruction semantics and known limits |

## Testing

```sh
make test
```

This runs the Rust, C++ and Vulkan tests in about a minute and needs a Vulkan driver but no dump.
The tests that read a dump skip themselves when it is absent.

## Status

Experimental. The HOME Menu and several system applets run; other titles may not. Online services are not supported.
[Limits](docs/internals.md#limits) lists what is known to be missing.

## Contributing

Issues and pull requests are welcome. See [CONTRIBUTING.md](CONTRIBUTING.md). Do not attach dumps,
keys or other copyrighted files to an issue.

## License

GPL-2.0-or-later. See [LICENSE](LICENSE).

## Disclosures

- AI tools were involved in development.
