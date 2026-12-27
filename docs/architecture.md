# Architecture

A Wii U title runs on the PowerPC side of the console, under Cafe OS. It asks IOSU,
the software on the ARM processor, for services such as opening files and launching
other titles.

rpxrecomp translates the title, its libraries and selected IOSU processes into LLVM IR and C.
The runtime loads the compiled code and implements both kernels. For example,
the console's own management process (MCP) handles title launches, while host code
handles filesystem requests.

In the diagrams, blue marks recompiled code, orange marks host code and gray marks
data or build steps.

![The Cafe OS and IOSU stacks: console code is recompiled, and each side's kernel, the devices and the graphics, audio and input are host code. The stacks talk over IPC.](architecture.svg)

[System boot](system.md#booting-the-whole-system) · [Process memory](memory.md) ·
[Guest threads](threading.md) · [IOSU and IPC](iosu.md) · [AX audio](audio.md)

## Frontends and shared services

Cafe is the official desktop frontend. A second frontend should be able to install, compile and run
a title without starting Cafe. The [command line](usage.md#using-the-platform-without-cafe) does this today.

| Component | Responsibility | Entry point |
|---|---|---|
| Rust compiler | Translate PowerPC and IOSU programs and publish native bundles | [`compiler::PowerPc` and `compiler::iosu`](../src/compiler.rs) |
| Console services | Manage persistent storage, installs, build policy, saves, settings, mods and shader caches | [Rust console operations](../src/platform.rs), [NAND](../src/nand.rs) and [Qt Core services](../platform/) |
| Runtime | Load bundles, run guest code, implement the kernels and devices, and render frames | [`runtime_main`](../runtime/core.cpp) |
| Desktop frontend | Present the library and guest screens, take input, ask for decisions and integrate with the desktop | [Cafe](../ui/) |
| Command line | Parse options, invoke the same operations and report results | [`rpxrecomp`](../src/main.rs) |

For example, when you add an update, the installer reports the base game that needs compiling, if
one is present. The [console service](../src/platform.rs) selects its installed code, overlay, system
libraries, enabled mods and output directory. Cafe can show progress and offer to cancel. Neither
frontend needs to select the libraries or infer an ID from a log message. On Linux the compiler
records the selected code mods in the bundle's build report. Both clients can tell when the
patches, hooks or presets have changed since the last successful build.

The Rust library builds a bundle without building a frontend by default. The command line also
supports the original combined build for raw RPX files and title directories. The C++ management
library uses Qt Core and Network. Only the desktop client registers its services with QML and opens
folders in the file manager.

The runtime accepts a [frontend callback table](../runtime/frontend.h) for the window, input and
event loop. Cafe supplies it at startup. With a null table the runtime uses SDL3 and has no Qt
dependency. [Title and bundle information](../runtime/title_source.h) is available separately from
graphics. Both hosts export the runtime functions that compiled bundles call. The callback headers
are built together with the clients in this repository.

## Build time

![RPX and RPL files and the decrypted fw.img body become LLVM IR and C, then set.so and iosu.so, which cafe loads.](architecture-build.svg)

A [bundle](usage.md#what-a-bundle-holds) contains a compiled program and the files it needs.
The recompiler writes a Makefile for each bundle, with C for the ARM processes and LLVM IR or C
([`--backend`](usage.md#options)) for PowerPC programs. Clang and the C compiler build:

| Output | Holds |
|---|---|
| `set.so`, named after the RPX | A PowerPC program |
| `iosu.so` | The ARM processes |

### One function, before and after

![A small function in PowerPC and in x86-64. The load and the store swap bytes, the add stays an add and blr becomes ret.](one-function.svg)

The Wii U is big-endian and a PC is little-endian, so each load and store swaps bytes. `r8` holds the base of
the program's [memory](memory.md) and `r9` the guest address. The picture shows matching instructions from real
compiler output. `mr` copies the address to another register, which needs no instruction of its own here because the
address is already in `r9`. The function also loads and stores the guest registers it uses and checks the address of the
load and the store.

Further reading:

- [PowerPC function discovery](internals.md#function-discovery)
- [Build options](usage.md)
- [IOSU process selection](runtime.md#iosu-processes)

## Recompiled code and host implementations

| Layer | Recompiled | Host code |
|---|---|---|
| PowerPC programs | The title, root, the HOME Menu, system applets and the libraries they use | Library exports not bound to a recompiled library |
| coreinit | The exports named by `--coreinit` (`all` for every export) | The remaining exports (`runtime/coreinit.cpp`, `runtime/hle_*.cpp`) |
| GX2 and TCL | GX2 and TCL’s address library (AddrLib) with `--gx2 real` | TCL hardware calls in real mode, or the GX2 layer in `runtime/gx2.cpp` with `--gx2 hle` |
| IOSU processes | MCP, ACP, FPD and AUXIL by default, others with `--process` | Processes the bundle leaves out, such as NET, PAD, FS and NIM |
| Kernels | None | The PowerPC kernel and the IOSU kernel |
| Devices | None | `/dev/fsa`, `/dev/bsp`, `/dev/crypto`, `/dev/socket`, the offline nodes and the rest of `runtime/ios_*.cpp` |

## The kernels

During [system boot](system.md#booting-the-whole-system), the PowerPC supervisor
`root` starts the HOME Menu and the first title.

| Kernel | Does |
|---|---|
| Host PowerPC kernel | Tracks which process owns the foreground and passes messages between processes. When the foreground changes hands, it copies [shared data](memory.md) to the new owner. [Guest threads](threading.md) share three PowerPC cores. |
| IOSU kernel | Runs [one ARM thread at a time](threading.md#iosu-scheduling) by priority. Manages queues, timers, heaps, semaphores and access to services. |

## How the two sides talk

PowerPC programs use interprocess communication (IPC) to call IOSU services.

1. A client opens a device by name.
2. It sends requests through the handle it receives.

For an installed title, the PowerPC kernel itself acts as a client of `/dev/mcp`.

![For an installed title, the PowerPC kernel sends PartitionTitles, PrepareTitle and LaunchTitle to MCP. PrepareTitle returns the memory layout. The kernel maps code generation memory if requested.](architecture-launch.svg)

MCP returns the memory layout when it prepares the title. If any request fails,
the kernel stops the launch sequence.

Further reading:

- [One request and its reply](iosu.md)
- [How root replaces a running title](system.md#launching-titles)

## Graphics, audio and input

![The graphics path: with --gx2 real, recompiled GX2 writes Latte packets for the command processor and Vulkan renderer. With --gx2 hle, the host GX2 layer feeds the renderer.](architecture-graphics.svg)

GX2 is the Wii U graphics API. Latte is the Wii U GPU.

| Mode | Path |
|---|---|
| `--gx2 real` | Recompiled GX2 generates commands for Latte. The host handles [TCL hardware calls](../runtime/latte_tcl.cpp) and decodes the commands. |
| `--gx2 hle` | The host implements GX2 calls directly. |

Both paths use the [Vulkan renderer](graphics.md#renderer).

The host mixes [AX audio](audio.md) for the TV and GamePad and takes [input](runtime.md#window-and-input)
from the Qt Quick or SDL3 window.

## Storage

![Guest storage volumes map to mlc and slc. Title content and saves use the title ID under mlc. IOSU also maps system volumes to slc, ram and slccmpt.](architecture-storage.svg)

The [virtual NAND](runtime.md#virtual-nand) holds multiple titles in one directory tree.
Follow [a save request](runtime.md#following-a-save-request) to see how the runtime chooses
a directory for the current title and user.
