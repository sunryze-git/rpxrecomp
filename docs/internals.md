# Internals and limits

How the recompiler finds and translates guest code, where the code lives, and what the runtime does not do.

| Section | Covers |
|---|---|
| [Function discovery](#function-discovery) | How the analysis finds functions and follows branches |
| [Layout](#layout) | What each source file and runtime file does |
| [Instruction semantics](#instruction-semantics) | Floating point, loads and stores, reservations, division, `setjmp` and `longjmp` |
| [devkitPPC programs](#devkitppc-programs) | Relocations, switch tables and C++ exceptions |
| [Limits](#limits) | What the runtime and the renderer do not support |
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

- [ppc.rs](../src/ppc.rs) translates instructions into C statements.
- [emit.rs](../src/emit.rs) writes those statements and the tables the loader needs.
- At run time, `bind_imports` in [core.cpp](../runtime/core.cpp) looks for a function export in the named module first, then checks the host function registry.
  coreinit's `memcpy`, `memmove`, `memset`, `OSBlockMove` and `OSBlockSet` use the host function even when coreinit is recompiled.

See [how guest addresses reach native functions](memory.md) and the [two build paths](architecture.md#build-time).

## Layout

### Recompiler

| Path | Does |
|---|---|
| `src/rpx.rs` | Loads the RPX: inflates sections, reads imports, applies relocations |
| `src/analysis.rs` | Finds functions and jump tables |
| `src/ppc.rs` | Decodes instructions and translates them to C statements |
| `src/emit.rs` | Writes the C or LLVM IR sources and the import, function and section tables |
| `src/title.rs` | Finds a title's program, libraries and ID, and copies its `vol` directory |
| `src/nand.rs` | Creates, checks and fills the virtual NAND (`rpxrecomp nand`) |
| `src/arm.rs` | Decodes ARMv5TE and Thumb instructions and translates them to C |
| `src/iosu.rs` | Loads the IOSU image, finds the functions and writes the bundle (`rpxrecomp iosu`) |

### Runtime

| Path | Does |
|---|---|
| `runtime/ppc.h` | Guest CPU state and the helpers the generated code calls |
| `runtime/arm.h` | The same for IOSU code |
| `runtime/iosu_abi.h` | Describes the IOSU bundle's tables |
| `runtime/*.cpp` | The host runtime, split as in the next table |
| `runtime/platform.h` | What the runtime needs from the host OS. Implemented by `runtime/platform_posix.cpp` (Linux) and `runtime/platform_win32.cpp` (Windows). See [Host platforms](#host-platforms) |

Parts of `runtime/*.cpp`:

| File | Does |
|---|---|
| `gx2.cpp` | GX2 command layer |
| `gx2_surface.cpp` | Surface layout and untiling |
| `gx2_shader.cpp` | Shader translator |
| `gx2_vk_renderer.cpp` | Vulkan renderer |
| `gx2_vk_host.cpp` | Window |
| `audio.cpp` | Audio |
| `input.cpp` | Input |
| `ppc_interpreter.cpp` | Runs the code a title generates ([generated code](#generated-code)) |

The rest of `runtime/*.cpp` covers guest memory, threads, heaps, the filesystem and the implemented library functions. An import with no implementation logs once and returns 0.

## Instruction semantics

These follow the IBM PowerPC 750CL user's manual where it defines a result.

### Floating point

- Floating point runs in host doubles.
- `mtfsf`, `mtfsfi`, `mtfsb0`, `mtfsb1` and `mcrfs` go through `mtfpscr_`:
  - It keeps FEX and VX as summaries of the exception and enable bits.
  - It applies FPSCR[RN] as the host rounding mode.
  - FPSCR[NI] enables SSE flush-to-zero for underflowing results. Denormal inputs remain readable.
- A write that can change RN or NI is a call boundary: registers are saved before it and reloaded after it. The C compiler reuses floating-point results across mode changes even with `-frounding-math`.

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
- `stwcx.` succeeds only if the version and the word are both unchanged.
- A `stwcx.` from another thread to the granule therefore cancels the reservation even when it restores the old word.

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
- Paired singles, `lwarx`, `stwcx.` and the GQRs are not covered, and stop the program with the
  instruction's address.
- The interpreter reads the instructions each time, so a title that rewrites them needs no cache flush.
- The area is always writable and executable. The mode `OSSwitchSecCodeGenMode` sets is only recorded.

### Guest setjmp and longjmp

Guest code that saves a stack pointer and return address and later restores them unwinds several guest frames at once. Each guest function is a C function, so the restoring function's `return` would land in its own C caller. The translator handles this pattern without knowing the library.

**setjmp.** A setjmp is a leaf function that reads LR (`mflr`) and stores it and r1 through r3.

- Each direct call to one becomes the following, with a host `jmp_buf` per call site in the calling function's frame:

  ```c
  if (!_setjmp(buf)) { ppc_guest_setjmp(c, &buf, frame); setjmp(c); }
  ```

**longjmp.** A longjmp is a function that loads r1 from memory through a register other than r1.

- It records LR and r1 on entry, and each of its returns checks them.
- Its tail transfers, fall-through included, become plain calls that check them when the callee returns, since the callee starts from the restored values.
- When either differs, `ppc_guest_longjmp` looks for the newest call site recorded with that r1 and LR whose C frame is above its own on the host stack, and `_longjmp`s to it.
- Execution continues after the setjmp call with the registers the guest restored.

**Records.**

- Records are per host thread and per bundle (`PPC_BUNDLE_STATE` in `recomp_tables.c`).
- Recording a call site drops the records of deeper C frames, which have returned.
- A function with a call site drops its records as it returns: a jump buffer is only used while its C frame is live.
- A jump that pops C frames without returning through them drops their records too: the guest longjmp itself, and the runtime when a context load resumes or restarts a host stack. The same holds for the jump buffers of `OSSaveContext`, so loading a context whose calling function has returned starts afresh at its SRR0 instead of resuming the frame.
- If nothing matches, the runtime prints a warning once and the function returns to its C caller.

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

## Limits

| Area | Covers |
|---|---|
| [Control flow](#control-flow) | Indirect jumps |
| [Threads](#threads) | Scheduling and the audio interrupt thread |
| [Textures and shaders](#textures-and-shaders) | Sampling, border colors, device features |
| [Audio](#audio) | AX mixing and resampling |
| [HOME Menu and overlay applets](#home-menu-and-overlay-applets) | HOME button, Friend List, Miiverse, eShop |
| [Internet Browser](#internet-browser) | Start page, code generation area |
| [Network](#network) | Sockets, TLS, Nintendo Network |
| [Wii U Menu saves](#wii-u-menu-saves) | The SpotPass prompt and when the Menu saves |
| [System Settings](#system-settings) | The version it shows |
| [Input and accounts](#input-and-accounts) | GamePad only, local accounts |

### Control flow

- Indirect jumps outside recognized tables require a known function entry at the target, or code in the
  [code generation area](#generated-code).

### Threads

- Guest threads run in parallel, and threads pinned to one core take turns.
- A thread gives up its core only when it blocks, so a higher-priority thread does not preempt a running one.
- The only exception is an interrupt thread, which today means the audio thread:
  - Like snd_core's AX thread, it runs at priority 14 on the core that called `AXInit`.
  - A lower-priority thread of that core hands it the core at its next runtime call and gets it back first.

### Textures and shaders

- Vertex and pixel shaders can sample tiled textures and rendered mip levels.
- Guest-memory texture uploads include the mip chain, volume textures included.

Border colors:

| Case | Result |
|---|---|
| Native | Border colors in general |
| A custom color past the device's custom border sampler limit | Not native |
| A custom color without `VK_EXT_custom_border_color` | Not native |
| A texture view with a swizzle on a device without `borderColorSwizzleFromImage` | Not native |

For the cases that are not native, the real GX2 path emulates the border of 2D textures in the shader, and other cases clamp to the edge.

Device features:

| Feature | With it | Without it |
|---|---|---|
| `samplerMirrorClampToEdge` | Mirror-clamp is native | Mirror-clamp clamps to the edge |
| `dualSrcBlend` | Draws that need dual-source blending run | Those draws are rejected |
| `logicOp` | Draws that need logic ops run | Those draws are rejected |
| `sampleRateShading` | Draws that need sample shading run | Those draws are rejected |

### Audio

- Audio mixes AX voices into the TV and GamePad buses.
- Each 3 ms AX frame passes 96 signed 32-bit samples per channel to each registered aux callback and mixes its output back at the aux return volume.
- The runtime upsamples to 48 kHz, runs final-mix callbacks, and folds both devices to stereo.
- The Wii Remote speakers, interaural delay and the GamePad's virtual surround do nothing.
- Resampling is linear unless `RECOMP_AUDIO_RESAMPLER=cubic` (or the Resampling setting) selects cubic, where the console uses a 4-tap filter.

### HOME Menu and overlay applets

- The HOME button opens the HOME Menu only from titles on the recompiled coreinit with AUXIL running. Otherwise only sysapp requests reach it.
- Without a HOME Menu bundle, or in a program run without the whole system, the HOME button opens Cafe's menu instead. The bare SDL window only logs it.
- Friend List needs a Nintendo Network ID, which the local accounts lack, and the HOME Menu says so.
- Miiverse starts, but its online features need Nintendo Network ([title compatibility](titles.md#system-titles)).
- With `wave.rpx` in the dump, setup builds the Nintendo eShop overlay:
  - The Wii U Menu starts it only for an account linked to a Nintendo Network ID.
  - Started directly, it tries to reach Nintendo's servers and stops at error 111-1809, "Could not display page".
- Only one overlay applet runs at a time, as they share the overlay's address space. Opening a second overlay applet while another stays resident in the background automatically asks the parked applet to exit before loading the new one.

### Internet Browser

- The Internet Browser reaches its start page from HOME on HLE and real GX2.
- The GamePad opens Settings and returns to the Wii U Menu when Close is tapped.
- Its page engine compiles all JavaScript to PowerPC code, which the runtime [interprets](#generated-code). It has no other way to run a script, and stops at start without the area.
- Started from the Wii U Menu, it loads `https://example.com` after its own certificate prompt (112-1820).
- Google's start page loads.

### Network

- Titles reach the internet through the host's sockets and OpenSSL, on the recompiled `nsysnet` and `nlibcurl` only.
- Nintendo Network servers are gone and need a client certificate the runtime cannot present, so online features of system titles still fail.
- IPv6 and raw sockets are not supported.
- NSSL does not read a connection's options: it always checks the server's certificate chain, and its name when the title gives one, unless `RECOMP_NSSL_VERIFY=0`.
- The titles that pass constant options (`mintU`, `wave`) ask for 3, and `NSSLGetCipherInfo` has no caller in the system titles.

### Wii U Menu saves

Online, the Wii U Menu opens on its SpotPass prompt (`PushNews`) until it saves the answer to its own save files (`BaristaCommonSaveFile.dat` and the account's `BaristaAccountSaveFile.dat`).

- Its save routine (`men.rpx` 0x02274a0c) runs when it starts a title from its icons and on orderly power-off.
- Closing the prompt or switching to the Browser leaves the answer in memory.

The power-off path in `men.rpx`:

1. Menu registers an exit callback at 0x02274824 to 0x02274898.
2. After the foreground release, ProcUI status 3 takes Menu to 0x0206a7ec, which runs the callbacks before `ProcUIShutdown`.
3. The callback at 0x02274d1c checks whether it can save and calls 0x02274a0c from 0x02274d40.

### System Settings

- System Settings shows the real system version (e.g. `5.5.6 U`) once the NAND has the version title (`00050010/10041100`) and full system title `code/app.xml` set (`rpxrecomp nand upgrade --from <dumps>`).
- Older partial dumps without `00050010/10041100/content/version.bin` show `0.0.0 U`.

### Input and accounts

- Only the GamePad is connected.
- Accounts are the NAND's local ones, which FPD keeps. None has a network account, and requests to the account server fail.
- Other system services are mostly stubs.

## Host platforms

Linux is the primary host. Windows x86-64 builds with MinGW-w64, and under Wine Cafe lists the titles and boots the Wii U Menu to its plaza (see [Windows](usage.md#windows)). It has not been tested on Windows itself.

### CPU levels

Bundles export `recomp_x86_level` or `recomp_arm64_level` so the host can check the CPU before running generated code.

| Level | Targets |
|---|---|
| ARM64 level 1 | Armv8-A |
| ARM64 level 2 | Also requires LSE atomics, which both the build probe and the loader check through Linux's `AT_HWCAP` |

On aarch64 Linux:

- The `NI` bit of FPSCR sets `FPCR.FZ` where x86 sets flush-to-zero.
- `FZ` also flushes denormal inputs, so `f32_load_` in `runtime/ppc.h` widens a denormal single by integer arithmetic.
- Other operations on denormal doubles may differ from x86 and are not audited.

### OS interface

`runtime/platform.h` holds what the runtime takes from the OS:

| Need | Linux | Windows |
|---|---|---|
| Guest memory at fixed addresses | `mmap` with `MAP_FIXED_NOREPLACE`, `MAP_NORESERVE`, `mprotect` to commit | `VirtualAlloc` reserve, committed on first touch |
| Texture write tracking | `userfaultfd` | `GetWriteWatch` |
| Reading memory that may be unmapped (crash reports) | `process_vm_readv` | `ReadProcessMemory` |
| Bundles and IOSU | `dlopen` of `.so`, symbols from the executable | `LoadLibrary` of `.dll`, linked against `cafe.exe`'s import library |
| Naming a host address | `dladdr` | module of the address, from `GetModuleHandleEx` |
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

A bad guest access is a host fault that ends the program. The handlers only write the report.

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

### Not ported yet

- Cafe's Storage page runs `rpxrecomp` and `scripts/setup.sh`, which are not built for Windows. Canceling a command there ends only the command, not the processes it started.
- Crash reports name host frames in a DLL by recompiled function and others only by module and offset.
- `src/lib.rs` and `scripts/setup.sh` read `/proc/meminfo` to size build jobs. The recompiler and setup still run on Linux.
