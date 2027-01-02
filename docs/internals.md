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

- [emit_llvm.rs](../src/emit_llvm.rs) and its [modules](../src/emit_llvm) translate each function to LLVM IR.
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
| `ui/` | Cafe's window and Qt interface. `cafe_ui.cpp` starts it |
| `src/rpx.rs` | Loads the RPX: inflates sections, reads imports, applies relocations |
| `src/analysis.rs` | Finds functions and jump tables |
| `src/ppc.rs` | Decodes instructions |
| `src/emit_llvm.rs`, `src/emit_llvm/`, `src/llvm_helpers.ll`, `src/llvm_arithmetic.ll` | Translate PowerPC functions to LLVM IR, with the helpers that the IR calls |
| `src/emit.rs`, `src/emit_tables.rs` | Write the LLVM IR files, and the import, function and section tables |
| `src/title.rs` | Finds a title's program, libraries and ID, and copies its `vol` directory |
| `src/nand.rs` | Creates, checks and fills the virtual NAND (`rpxrecomp nand`) |
| `src/nus.rs`, `src/nus/` | Download titles from Nintendo's update server, check and decrypt them (`rpxrecomp nus`) |
| `src/arm.rs` | Decodes ARMv5TE and Thumb instructions and translates them to LLVM IR |
| `src/iosu.rs` | Loads the IOSU image, finds the functions and writes the bundle (`rpxrecomp iosu`) |

### Runtime

`runtime/` holds the host program. The start of a name says what a file belongs to:

| Prefix | Belongs to |
|---|---|
| `latte_` | The console GPU's command stream |
| `gx2_`, `gx2_vk_` | The renderer. `gx2_vk_` marks its Vulkan part |
| `hle_` | Cafe OS library functions written for the host |
| `ios_` | IOSU devices written for the host |
| `iosu` | The recompiled IOSU processes |
| `display`, `pad_` | The window's pictures and its input |

`.*` below stands for the `.h` and `.cpp` files of that name.

#### Recompiled code and builds

| File | Does |
|---|---|
| `ppc.h`, `ppc_support.cpp` | Guest CPU state, and the helpers that recompiled code calls |
| `ppc_interpreter.cpp` | Runs the code a title generates ([generated code](#generated-code)) |
| `recomp_abi.h` | The tables in a program bundle |
| `recomp_mod_abi.h` | The interface of native mods |
| `arm.h`, `iosu_abi.h` | CPU state for IOSU code, and the tables in an IOSU bundle |
| `bundle_status.h` | Finds bundles and checks whether this host can load them |
| `rpx_source.*` | Finds the original RPX and RPL files of a bundle |
| `recomp.mk`, `iosu.mk` | Compile a program bundle and the IOSU bundle |
| `host.mk`, `target.mk`, `march.mk` | Build the host program, and choose the target and CPU level |
| `texel-shaders.mk` | Compiles the texel kernels during the build |
| `bundle_build.py`, `object_cache.py` | Run a bundle's build and reuse objects from earlier ones |

#### Process, memory and diagnostics

| File | Does |
|---|---|
| `core.cpp` | Process startup, guest memory and import binding |
| `runtime.h` | Declarations shared by the host's library functions |
| `platform.h`, `platform_posix.cpp`, `platform_win32.cpp` | What the runtime needs from Linux and Windows ([host platforms](#host-platforms)) |
| `package.h` | Where an installed Cafe finds its files |
| `isolation.*`, `title_rules.*` | Restrict what a title can reach on the host |
| `mods.*` | Finds mods, applies their data patches and passes them input |
| `clock.h` | The optional frame-locked guest clock |
| `host_cores.h`, `host_workers.h`, `keep_awake.h` | Place busy threads, split loops and avoid slow clocks |
| `inline_vector.h` | A vector that keeps its first elements in place |
| `crash.cpp`, `guest_fault.h` | Crash reports, and recovery from faults in guest code |
| `import_trace.h`, `frame_timeline.h`, `logs.cpp` | Record imports, measure thread time and write the console's logs |

#### Kernel, threads and coreinit

| File | Does |
|---|---|
| `kernel.*` | Processes, the foreground and the PowerPC kernel's system calls |
| `contexts.cpp` | Switches contexts for the recompiled coreinit |
| `threads.cpp` | Guest threads and synchronization |
| `memory.cpp` | Heaps |
| `coreinit.cpp`, `coreinit_proc.cpp` | Logging, time, caches and process functions |
| `coreinit_host.cpp` | Host functions that replace parts of the recompiled coreinit |
| `hle_coreinit.cpp`, `hle_libc.cpp`, `hle_mptask.cpp`, `hle_osinfo.cpp` | The rest of coreinit, its C library state, multiprocessor tasks and boot state |

#### Other Cafe OS libraries

| File | Does |
|---|---|
| `audio.cpp` | Sound mixing and output |
| `avm.*` | TV output settings and scan buffers |
| `h264.cpp` | H.264 video decoding |
| `input.cpp` | GamePad input for titles |
| `services.cpp` | Wii mode, amiibo, launch arguments and settings |
| `swkbd.*` | Typing from the host into the software keyboard |
| `hle_drc.cpp`, `hle_wpad.cpp` | GamePad hardware services, and Wii Remotes that are never connected |
| `hle_mcp.cpp`, `hle_misc.cpp` | Installed titles and system information, and the list of system apps |
| `hle_netsvc.cpp`, `hle_sock.cpp` | The connection library (`nn_ac`), and offline network libraries for titles that do not recompile the originals |

#### Storage and settings

| File | Does |
|---|---|
| `nand.*` | The virtual NAND and its mounts |
| `fs.*` | coreinit's filesystem client |
| `ucdb.*` | The system settings (UC) |

#### IOSU and network

| File | Does |
|---|---|
| `iosu.*`, `iosu_kernel.h`, `iosu_ipc.cpp` | Run the recompiled IOSU processes, with their kernel calls and messages |
| `ios.*` | Calls from the PowerPC side to IOSU |
| `ios_startup.cpp` | Startup state of processes missing from the IOSU bundle |
| `ios_fsa.cpp`, `ios_crypto.cpp`, `ios_bsp.cpp` | The filesystem, cryptography and board devices |
| `ios_socket.cpp`, `ios_nssl.cpp`, `ios_ncl.cpp` | Sockets, TLS and network settings |
| `net.h`, `net_host.h` | What the network files share, and the host's sockets |
| `ios_ccr.cpp`, `ios_offline.cpp`, `ios_nodev.cpp` | GamePad radio commands, services that stay offline, and hardware that is missing |

#### GPU commands

| File | Does |
|---|---|
| `latte_tcl.cpp` | Receives GPU work from the recompiled driver and runs it on its own thread |
| `latte_cp.*` | The command processor |
| `latte_pipe.h` | Where each core's writes to the GPU go |
| `latte_render.*` | Turns GPU registers into renderer state for each draw |
| `latte_indices.h`, `latte_formats.h` | Index expansion and packed formats |
| `latte_capture.*`, `latte_replay.*` | [Record and replay](graphics.md#capture-and-replay) GPU work |
| `latte_stats.h` | Counts unsupported features |

#### Renderer

| File | Does |
|---|---|
| `gx2.*` | Owns the renderer, and defines its state |
| `gx2_fetch.h`, `gx2_surface.cpp` | Read vertex layouts, and lay out and untile surfaces |
| `gx2_page_table.h`, `gx2_texture_tracker.h`, `gx2_hash.h` | Know which guest pages are in use and which have changed |
| `gx2_flat_map.h`, `gx2_frame_arena.h`, `render_lock.h` | Containers, memory and the lock used for each draw |
| `gx2_shader.*` | Reads the console's shaders and finds what each one uses |
| `gx2_shader_spv.h` | Translates them to SPIR-V directly |
| `gx2_shader_abi.h`, `gx2_shader_vk.cpp` | What shaders and renderer agree on, and shader compilation |
| `shader_files.*`, `gx2_vk_prepare.cpp`, `gx2_vk_prepared.*` | Find a title's shaders in its files, compile them in advance and store the result |
| `gx2_vk_renderer.cpp` | Connects the command stream to the Vulkan renderer |
| `gx2_vk_raster.*` | Draws |
| `gx2_vk_resources.*` | Textures, render targets and buffers, and their copies in guest memory |
| `gx2_vk_recorder.*`, `gx2_vk_plan.h` | Record, order and submit Vulkan commands, uploads and readbacks |
| `gx2_vk_pipeline.*`, `gx2_vk_prewarm.*` | Pipelines, and the disk cache that rebuilds them at the next start |
| `gx2_vk_bindings.*` | Descriptors |
| `gx2_vk_device.*`, `gx2_vk_vma.cpp` | The Vulkan device and its memory |
| `gx2_vk_texel.*`, `gx2_vk_texel_shaders.h`, `gx2_vk_bc.*` | Compute kernels that convert guest texels and decode BC textures |
| `gx2_vk_scale.*`, `gx2_vk_filter.*` | Internal resolution, and filters for the shown picture |
| `gx2_vk_debug.*`, `gx2_frame_stats.h`, `performance.h` | Debug views and measurements |

#### Window and input

| File | Does |
|---|---|
| `frontend.h`, `title_source.h` | The callbacks between Cafe and the runtime, and the list of titles and bundles |
| `gx2_vk_host.cpp` | The Vulkan session, Cafe's callbacks and the display loop without a window |
| `display.h`, `display_selection.h`, `display_geometry.h` | Which frames the window shows, and where |
| `gx2_vk_display.*`, `gx2_vk_scan.*` | Hand finished frames to the window |
| `display_controls.h`, `display_gamepad.h` | Keyboard, mouse and controllers as GamePad input |
| `pad_input.h`, `pad_profile.h`, `pad_setup.h` | GamePad samples, settings for each controller, and setup of unknown controllers |
| `pad_script.h`, `input_recording.h` | Scripted and recorded input |

By default, the runtime logs each missing import once.
Filesystem calls that return a status report an unsupported command. Other missing imports return 0.
Set `RECOMP_FAIL_ON_UNIMPLEMENTED=1` to abort on the first missing import. See [known limits](limits.md).

## Instruction semantics

These follow the IBM PowerPC 750CL user's manual where it defines a result.

### Floating point

- Registers hold host doubles. Single-precision and paired arithmetic runs in host floats where the operands are singles:
  - One float operation gives the bits of the double operation rounded to single. Fused ones
    [round once](console-behavior.md#single-precision-results), so the detour through double would be wrong for them.
  - The recompiler tracks which lanes hold singles through the branches of a function (`Singles` in
    `src/emit_llvm/float.rs`). Such a lane stays a float, and its double is stored before code that may read it.
  - A lane of unknown content, such as an argument, is converted where an instruction first needs its single, and a
    block reuses that. If it changes the value, a cold path computes in double. Results of double-precision
    instructions stay in double.
  - An interrupt in a loop saves the registers and gives them back as they were. In what it saves, an FP register that the
    loop overwrites before reading it can hold an older value.
  - Direct calls pass f1 to f4 in registers where the callee reads them, also as singles if its scalar arithmetic may
    take those. Of f1 and f2, a result that travels in a register does so as a float if it is always a single.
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

- `lwarx` reads the word and a slot from a table of 4096, indexed by the 32-byte reservation granule.
  Host atomics and spin lock ownership changes use the same table. Bit 0 of a slot is a claim, bits 1
  to 7 count the writers in progress, and the rest count the atomic stores made.
- Usually nothing between `lwarx` and `stwcx.` reaches memory. The `stwcx.` is then an atomic compare
  and exchange: if the word has its old value, the `lwarx` might as well have run just before it. Such
  a writer adds itself to the slot, waits while the slot is claimed, tries the exchange, and leaves. It
  counts a store only if the exchange worked.
- With a load, a store, a call or a label in between, other memory can depend on the reservation. That
  `stwcx.` fails if any atomic store to the granule was made or in progress since `lwarx`, even one
  that restored the old word. It claims the slot during its own exchange, which makes writers wait.
  The interpreter always does this.
- The emitter chooses between the two. A lock taken with the second one can starve: each time another
  core takes and releases the lock, the attempt fails.
- Ordinary stores count only through the value of the reserved word. Two ordinary stores that restore
  the value can go undetected.

### Addresses that are not plain memory

Loads and stores become single host instructions, with the displacement in the instruction. Two ranges would
give wrong results that way:

| Guest addresses | What they are |
|---|---|
| `0xFC2A0000` to `0xFC2FFFFF` | The write-gather pipe: each store appends to the GPU's command stream |
| From `0xFFFFFF00` | The per-core words: each core sees its own copy, stored from `PPC_CORE_AREA` on |

- Only modules that use them test each address: `gx2`, and modules that name a per-core word by its address, as
  `coreinit` does (`special_memory` in [emit.rs](../src/emit.rs)).
- Nothing is mapped at either range, so an access from another module faults. The report names the guest address.
  If a program needs such an access, add its module to `special_memory`.
- A displacement does not wrap at 4 GiB, unlike on the console. `PPC_MEM_GUARD` bytes on both sides of both ends
  of the address space are never mapped, so an address that leaves it faults too.
- Stores outside the stack are volatile: other cores and the GPU can read them in order.

### Interrupts

A backward branch tests whether an interrupt is pending. The code around the test keeps its registers in host
registers, so the test costs a compare and a branch.

- Before it takes an interrupt, the code stores the registers that differ from the context and are read again
  later. The others can be out of date in the interrupted thread's `OSContext`.
- It does not read those registers back. If a program changes the registers in the `OSContext` of an interrupted
  thread, the thread can miss the change, and the runtime prints a warning once. With another SRR0, the thread
  starts there with the registers of its `OSContext`.
- The runtime can call the program from an interrupt, so `r1`, `r2` and `r13` are always up to date.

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
- Single-precision arithmetic tests loaded singles for denormals and computes those in double.
- For `fctiw`, a nonzero denormal is promoted to a tiny normal of the same sign before rounding.
  Otherwise `FZ` would turn it into zero even when rounding toward positive or negative infinity.
- Guest rounding setup clears default-NaN mode so a single NaN operand keeps its payload.
  Invalid operations such as the square root of a negative number can still produce a different
  NaN sign on the two CPUs. Operations with multiple NaNs can select different payloads.
- A division sets ZX only for a divisor that is zero, not for a denormal one that `FZ` flushes.
- Other arithmetic on denormal doubles can differ from x86 when `NI` is set.

### OS interface

`runtime/platform.h` holds what the runtime takes from the OS:

| Need | Linux | Windows |
|---|---|---|
| Guest memory at fixed addresses | `mmap` with `MAP_FIXED_NOREPLACE`, `MAP_NORESERVE`, `mprotect` to commit | `VirtualAlloc` reserve, committed on first touch |
| Texture write tracking | `userfaultfd`, else `mprotect` and a `SIGSEGV` handler | `GetWriteWatch` |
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

The `mprotect` tracker (`runtime/fault_watch.h`) needs only POSIX and takes host pages larger than 4 KiB. On Linux it
steps in where `userfaultfd` is missing or refused, or with `RECOMP_WRITE_TRACKER=mprotect`. Faults that it did not
cause go on to the crash handler, which has to be installed first.

Verified faults in direct translated guest execution are reported as guest crashes and can end a guest session while Cafe continues. Faults in
host code or unsafe native callbacks still end Cafe after writing a host crash report. See [guest isolation](runtime.md#isolation).

### Other differences on Windows

- **Guest memory base.** Generated code reaches guest memory at a compile-time base. The slots sit 1 TiB higher than on Linux (`GUEST_BASE` in `runtime/recomp.mk`, `IOS_MEM_BASE` in `runtime/arm.h`), because MinGW DLLs prefer image bases between 4 and 16 GiB, inside the Linux slots.
- **No overcommit.** Fixed mappings commit 64 KiB at a time from a vectored exception handler when first touched. A system call that reads or writes untouched pages fails instead of faulting. `platform::read_memory`, which crash reports use, commits them first. Code that hands guest memory to the C runtime calls `platform::prepare_access` first, as `ios_fsa.cpp` does around `fread` and `fwrite`.
- **Files.** Files open in binary mode (`_set_fmode`). `platform::remove_path` removes empty directories, which the C runtime's `remove` does not.
- **`setjmp`.** It takes a null frame (`runtime/ppc.h`), so `longjmp` does not unwind through SEH, like `_longjmp` on Linux.
- **Bundles and IOSU images.** They are COFF. Only `recomp_bundle`, the CPU level (`recomp_x86_level` or `recomp_arm64_level`) and `iosu_bundle` are exported.
- **`-march`.** It defaults to `x86-64`, since the level probe cannot run a Windows program on the build host.
- **Texture invalidation.** It asks the write watch of guest memory (`MEM_WRITE_WATCH`) which pages were written. If a range cannot be watched, it counts as written each time it is checked, which is correct but slower.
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
