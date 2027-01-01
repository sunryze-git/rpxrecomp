# Internals

How the recompiler finds and translates guest code, and where the code lives. [Known limits](limits.md) lists what
the runtime does not do.

| Section | Covers |
|---|---|
| [Function discovery](#function-discovery) | How the analysis finds functions and follows branches |
| [Layout](#layout) | What each source file and runtime file does |
| [Instruction semantics](#instruction-semantics) | Floating point, loads and stores, reservations, division, `setjmp` and `longjmp` |
| [devkitPPC programs](#devkitppc-programs) | Relocations, switch tables and C++ exceptions |
| [Host platforms](#host-platforms) | Linux and Windows differences, ARM64 levels |

## Function discovery

![The PowerPC analysis starts with entry points and relocated code pointers. It tracks reachable branches and switch cases within a function and treats call targets as separate entries.](internals-discovery.svg)

System titles have no function symbols. After the loader applies relocations,
[analysis.rs](../src/analysis.rs) collects possible function starts from:

- the program's entry point
- call targets
- pointers to code

For each entry, the analysis follows the instructions it can reach:

| Instruction | What the analysis does |
|---|---|
| Conditional branch | Saves the target for later and continues with the next instruction |
| Indirect jump | Follows any cases it found in a jump table |

A path ends at any of these:

- a return
- an instruction already visited
- the start of another known function

A branch target that several functions reach becomes a function of its own, so each instruction
ends up in one function.

After analysis:

- [emit_llvm.rs](../src/emit_llvm.rs) translates each function to LLVM IR.
- [emit.rs](../src/emit.rs) writes those functions and the tables the loader needs.
- At run time, `bind_imports` in [core.cpp](../runtime/core.cpp) looks for a function export in the named module first, then checks the host function registry.
  coreinit's `memcpy`, `memmove`, `memset`, `OSBlockMove` and `OSBlockSet` use the host function in place of the recompiled one.

See [how guest addresses reach native functions](memory.md) and the [two build paths](architecture.md#build-time).

## Layout

### Recompiler

| Path | Does |
|---|---|
| `src/main.rs`, `src/commands.rs` | Parse the command line and start the selected operation |
| `src/compiler.rs` | Build PowerPC title directories, standalone programs and IOSU bundles from Rust |
| `src/platform.rs` | Choose installed games, update overlays, mods and build destinations |
| `platform/` | Share the title catalog, settings, storage jobs, mod management and shader cache between clients |
| `src/rpx.rs` | Loads the RPX: inflates sections, reads imports, applies relocations |
| `src/analysis.rs` | Finds functions and jump tables |
| `src/ppc.rs` | Decodes instructions |
| `src/emit_llvm.rs`, `src/llvm_helpers.ll` | Translate PowerPC functions to LLVM IR, with the helpers that the IR calls |
| `src/emit.rs`, `src/emit_tables.rs` | Write the LLVM IR files, and the import, function and section tables |
| `src/title.rs` | Finds a title's program, libraries and ID, and copies its `vol` directory |
| `src/nand.rs` | Creates, checks and fills the virtual NAND (`rpxrecomp nand`) |
| `src/nus.rs`, `src/nus/` | Download titles from Nintendo's update server, check and decrypt them (`rpxrecomp nus`) |
| `src/arm.rs` | Decodes ARMv5TE and Thumb instructions and translates them to LLVM IR |
| `src/iosu.rs` | Loads the IOSU image, finds the functions and writes the bundle (`rpxrecomp iosu`) |

### Runtime

| Path | Does |
|---|---|
| `runtime/frontend.h`, `runtime/title_source.h` | Describe the callbacks between Cafe and the runtime, and the inventory of titles and bundles |
| `ui/cafe_ui.cpp` | Start Cafe and its Qt event loop |
| `runtime/ppc.h` | Guest CPU state and the helpers the generated code calls |
| `runtime/arm.h` | The same for IOSU code |
| `runtime/iosu_abi.h` | Describes the IOSU bundle's tables |
| `runtime/*.cpp` | The host runtime, split as in the next table |
| `runtime/platform.h` | What the runtime needs from the host OS. Implemented by `runtime/platform_posix.cpp` (Linux) and `runtime/platform_win32.cpp` (Windows). See [Host platforms](#host-platforms) |

Parts of `runtime/*.cpp`:

| File | Does |
|---|---|
| `gx2.cpp` | Owner of the renderer |
| `gx2_surface.cpp` | Surface layout and untiling |
| `gx2_shader.cpp` | Shader translator |
| `gx2_vk_renderer.cpp` | Vulkan renderer |
| `gx2_vk_host.cpp` | Vulkan session, Cafe callbacks and headless display loop |
| `audio.cpp` | Audio |
| `input.cpp` | Input |
| `ppc_interpreter.cpp` | Runs the code a title generates ([generated code](#generated-code)) |

The rest of `runtime/*.cpp` covers guest memory, threads, heaps, the filesystem and the implemented library functions. By default, the runtime logs each missing import once.
Filesystem calls that return a status report an unsupported command. Other missing imports return 0.
Set `RECOMP_FAIL_ON_UNIMPLEMENTED=1` to abort on the first missing import. See [known limits](limits.md).

## Instruction semantics

These follow the IBM PowerPC 750CL user's manual where it defines a result.

### Floating point

- Floating point runs in host doubles.
- `mtfsf`, `mtfsfi`, `mtfsb0`, `mtfsb1` and `mcrfs` go through `mtfpscr_`:
  - It keeps FEX and VX as summaries of the exception and enable bits.
  - It applies FPSCR[RN] as the host rounding mode.
  - FPSCR[NI] enables flush-to-zero for underflowing results. On x86-64, SSE leaves denormal inputs readable.
- `fres`, `frsqrte`, `ps_res` and `ps_rsqrte` ignore FPSCR[RN]. They divide, and take the square root, in round to nearest,
  which is more precise than the console's estimate.
- A write that can change RN or NI is a call boundary: registers are saved before it and reloaded after it.

### Single-precision loads and stores

| Instruction | Behavior |
|---|---|
| `lfs`, `psq_l` type 0 | Keep a single's bits, signaling NaNs included |
| `stfs` | Stores the high bits of a double in single range, denormalizes a smaller one, and stores a signed zero for a double denormal (manual table 2-44) |
| `psq_st` type 0 | Stores zero where the single would be denormal |
| `ps_mr`, `ps_neg`, `ps_abs`, `ps_nabs`, `ps_sel`, the `ps_merge` forms | Copy both lanes as raw doubles |
| `ps_sum0`, `ps_sum1` | Round their pass-through lane, as Dolphin's interpreter does |

### Reservations

- `lwarx` reads a version from a table of 4096 counters indexed by the 32-byte reservation granule.
- `stwcx.` claims the version before comparing and exchanging the word. Host atomics and spin lock
  ownership changes use the same table. An odd version means a writer has claimed the granule.
- A successful atomic write cancels earlier reservations even when it restores the old word.
  Ordinary stores still count only through the value of the reserved word. Two ordinary stores
  that restore the value can go undetected.

### Division and link register

- The manual leaves `divw` by zero or `0x80000000 / -1` and `divwu` by zero undefined. Both give 0.
- A conditional `bcl`, `bclrl` or `bcctrl` sets LR whether or not it branches.

### Generated code

A title whose `cos.xml` asks for a code generation area can write PowerPC code there and call it. The
runtime reserves the area from MCP's prepare reply, and `ppc_lookup` sends a call into it to the
interpreter in [ppc_interpreter.cpp](../runtime/ppc_interpreter.cpp).

- Generated code calls the recompiled functions outside the area as usual. It goes on at the LR the
  function returned with, which WebKit's runtime calls change to reach an exception handler.
- A jump out of the area is interpreted until it reaches the caller's return address, or a copy of the
  caller's code from there to its `blr` in the caller's own stack frame. WebKit leaves through such a copy when no handler catches an
  exception. Any other return past the caller stops the program.
- Paired singles and the GQRs stop the program with the instruction's address.
- The interpreter reads the instructions each time, so a title that rewrites them needs no cache flush.
- The area is always writable and executable. The mode `OSSwitchSecCodeGenMode` sets is only recorded.

### Guest setjmp and longjmp

Guest code that saves a stack pointer and return address and later restores them unwinds several guest frames at once. Each guest function is a host function, so the restoring function's return would land in its own host caller. The translator handles this pattern without knowing the library.

**setjmp.** A setjmp is a leaf function that reads LR (`mflr`) and stores it and r1 through r3.

- Each direct call to one gets a jump buffer in the calling function's frame. The function saves the host
  registers there with `ppc_save_jump`, which returns twice, records the buffer and calls the setjmp.

**longjmp.** A longjmp is a function that loads r1 from memory through a register other than r1.

- It records LR and r1 on entry, and each of its returns checks them.
- Its tail transfers, fall-through included, become plain calls that check them when the callee returns, since the callee starts from the restored values.
- When either differs, `ppc_guest_longjmp` looks for the newest call site recorded with that r1 and LR whose host frame is above its own on the host stack, and `_longjmp`s to it.
- Execution continues after the setjmp call with the registers the guest restored.

**Records.**

- Records are per host thread or fiber (`runtime/ppc_support.cpp`).
- Recording a call site drops the records of deeper host frames, which have returned.
- A function with a call site drops its records as it returns: a jump buffer is only used while its host frame is live.
- A jump that pops host frames without returning through them drops their records too: the guest longjmp itself, and the runtime when a context load resumes or restarts a host stack. The same holds for the jump buffers of `OSSaveContext`, so loading a context whose calling function has returned starts afresh at its SRR0 instead of resuming the frame.
- If nothing matches, the runtime prints a warning once and the function returns to its caller.

**Not handled:**

- A loop of tail transfers through such a function grows the host stack on each pass.
- A jump across runtime C++ frames skips their destructors.
- Indirect calls to a setjmp.
- Coroutine switches to a context saved on another host stack.

## devkitPPC programs

### Relocations and switch tables

- `elf2rpl` splits a relative word into `R_PPC_GHS_REL16_HI` and `R_PPC_GHS_REL16_LO`. Each half uses its own relocation address and addend.
- In read-only data, consecutive pairs identify GCC switch tables.
- References to the table bases separate adjacent tables.
- The translator follows the indexed load and add before `bctr`, or keeps the destinations callable when GCC schedules the dispatch across blocks.
- Function symbols distinguish branch thunks from the inline branch tables used by GHS.

### C++ exceptions

- `src/exception.rs` reads the devkitPPC `zPLR` frame records and ULEB128 call-site tables.
- Protected calls record the caller's stack pointer and landing pad using the same host stack mechanism as setjmp.
- The guest unwinder selects the handler and restores the registers.
- GCC's `add r1,r1,r10` followed by `blr` resumes the matching landing pad.
- Other exception table encodings are ignored.

## Host platforms

Linux is the primary host. Windows x86-64 builds with MinGW-w64, and under Wine Cafe lists the titles and boots the Wii U Menu to its plaza (see [Windows](usage.md#windows)). It has not been tested on Windows itself.

### CPU levels

On Linux, Cafe checks the ELF machine type of program and IOSU bundles before loading them.
Rebuild a bundle on the destination architecture if it differs. Program bundles also export
`recomp_x86_level` or `recomp_arm64_level` so the host can check the CPU before running generated code.

| Level | Targets |
|---|---|
| ARM64 level 1 | Armv8-A |
| ARM64 level 2 | Also requires LSE atomics, which both the build probe and the loader check through Linux's `AT_HWCAP` |

On aarch64 Linux:

- The `NI` bit of FPSCR sets `FPCR.FZ` where x86 sets flush-to-zero.
- `FZ` also flushes denormal inputs, so `f32_load_` in `runtime/ppc.h` widens a denormal single by integer arithmetic.
- For `fctiw`, a nonzero denormal is promoted to a tiny normal of the same sign before rounding.
  Otherwise `FZ` would turn it into zero even when rounding toward positive or negative infinity.
- Guest rounding setup clears default-NaN mode so a single NaN operand keeps its payload.
  Invalid operations such as the square root of a negative number can still produce a different
  NaN sign on the two CPUs. Operations with multiple NaNs can select different payloads.
- Other arithmetic on denormal doubles can differ from x86 when `NI` is set.

### OS interface

`runtime/platform.h` holds what the runtime takes from the OS:

| Need | Linux | Windows |
|---|---|---|
| Guest memory at fixed addresses | `mmap` with `MAP_FIXED_NOREPLACE`, `MAP_NORESERVE`, `mprotect` to commit | `VirtualAlloc` reserve, committed on first touch |
| Texture write tracking | `userfaultfd` | `GetWriteWatch` |
| Reading memory that may be unmapped (crash reports) | `process_vm_readv` | `ReadProcessMemory` |
| Bundles and IOSU | `dlopen` of `.so`, symbols from the executable | `LoadLibrary` of `.dll`, linked against `cafe.exe`'s import library |
| Naming a host address | `dladdr` | module from `GetModuleHandleEx`, executable exports matched by unwind entry |
| Executable path | `/proc/self/exe` | `GetModuleFileName` |
| File times | `st_mtim` (ns) | `st_mtime` (s) |
| Replacing a file | `rename` | `MoveFileEx` with `MOVEFILE_REPLACE_EXISTING` |
| NAND lock | `flock` | `LockFileEx` |
| Default directories | `XDG_DATA_HOME`, `XDG_STATE_HOME`, `XDG_CACHE_HOME`, else under `HOME` | `%LOCALAPPDATA%` |
| Guest sockets | BSD sockets | Winsock |
| Cafe restarting itself | `execv` | `CreateProcess`; the new process waits until the old one has exited |
| Making a rename durable | `fsync` of the directory | nothing (NTFS journals metadata) |
| Timed waits | condition variables on `CLOCK_MONOTONIC` | winpthreads' relative timed wait |
| Crash reports | signal handlers on an alternate stack, `SIGQUIT` for a dump | unhandled exception filter, `SIGABRT`, `Ctrl+Break` for a dump |

Verified faults in direct translated guest execution are reported as guest crashes and can end a guest session while Cafe continues. Faults in
host code or unsafe native callbacks still end Cafe after writing a host crash report. See [guest isolation](runtime.md#isolation).

### Other differences on Windows

- **Guest memory base.** Generated code reaches guest memory at a compile-time base. The slots sit 1 TiB higher than on Linux (`GUEST_BASE` in `runtime/recomp.mk`, `IOS_MEM_BASE` in `runtime/arm.h`), because MinGW DLLs prefer image bases between 4 and 16 GiB, inside the Linux slots.
- **No overcommit.** Fixed mappings commit 64 KiB at a time from a vectored exception handler when first touched. A system call that reads or writes untouched pages fails instead of faulting. `platform::read_memory`, which crash reports use, commits them first. Code that hands guest memory to the C runtime calls `platform::prepare_access` first, as `ios_fsa.cpp` does around `fread` and `fwrite`.
- **Files.** Files open in binary mode (`_set_fmode`). `platform::remove_path` removes empty directories, which the C runtime's `remove` does not.
- **`setjmp`.** It takes a null frame (`runtime/ppc.h`), so `longjmp` does not unwind through SEH, like `_longjmp` on Linux.
- **Bundles and IOSU images.** They are COFF. Only `recomp_bundle`, the CPU level (`recomp_x86_level` or `recomp_arm64_level`) and `iosu_bundle` are exported.
- **`-march`.** It defaults to `x86-64`, since the level probe cannot run a Windows program on the build host.
- **Texture invalidation.** It asks the write watch of guest memory (`MEM_WRITE_WATCH`) which pages were written. Without `userfaultfd` or the write watch, every texture range counts as written each time it is checked, which is correct but slower.
- **Sockets.** `runtime/net_host.h` maps the socket calls to Winsock. What it cannot match:
  - `SO_RCVLOWAT` and `SO_SNDLOWAT` do not exist. Setting `SO_RCVLOWAT` or reading either fails with "no such option".
  - Bytes waiting to be sent are counted only in the extended TCP statistics, which take administrator rights to turn on, so `SO_TXDATA` reads as 0.
  - `SO_LINGER` holds at most 65535 seconds. A longer time becomes that, and reads back as that. Closing never waits: when Winsock would have to linger, unsent data goes out in the background with no time limit.
- **Frame CPU.** With `RECOMP_LATTE_FRAME_STATS=1`, `cycles=` is the change in
  [`QueryThreadCycleTime`](https://learn.microsoft.com/windows/win32/api/realtimeapiset/nf-realtimeapiset-querythreadcycletime)
  between successive swaps on the same thread. Cycle frequency can vary. The separate `cpu=` field
  remains the thread CPU clock in milliseconds.

### Not ported yet

- Cafe's Storage page runs `rpxrecomp` and `scripts/setup.sh`, which are not built for Windows. Canceling a command there ends only the command, not the processes it started.
- Crash reports name recompiled functions in bundles and exported functions in Cafe. Other frames, including private functions, show only the module and offset.
- `src/lib.rs` and `scripts/setup.sh` read `/proc/meminfo` to size build jobs. The recompiler and setup still run on Linux.
