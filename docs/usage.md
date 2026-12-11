# Building and running

## What you need

| Input | Default path | Needed for |
|---|---|---|
| System dump from your own console (`storage_mlc01/` + `system/`) | `build/dumps/console` | Virtual NAND, `root`, and system title bundles |
| Decrypted `fw.img` body, from your own console | `build/dumps/fw/fw-body.bin` | Recompiled IOSU processes (`MCP`, `ACP`, `FPD`, `AUXIL`) |
| Virtual NAND | `~/.local/share/rpxrecomp/nand` (or `RECOMP_NAND`) | Runtime storage, saves, and settings (auto-initialized on first setup) |

The host build needs SDL3, Qt 6 (Quick, Quick Controls, Wayland) for its window, the Vulkan headers and loader, Vulkan Memory Allocator, shaderc, zlib, OpenSSL's libcrypto, Rust (`cargo`), and a C++20 compiler. `Makefile` and `scripts/*.sh` automatically enter `shell.nix` via `scripts/shell.sh`.

## Build and run

```sh
# Build rpxrecomp, host/cafe, IOSU, root, and all system titles into build/recomp
# (uses local dumps; initializes ~/.local/share/rpxrecomp/nand if missing; strips build intermediates):
make system

# Boot the whole system (root -> HOME Menu + coldboot title):
make run
# or directly:
build/recomp/host/cafe

# Run a single title directly:
build/recomp/host/cafe build/recomp/bundles/menu

# Rebuild only the host binary after editing runtime/:
make

# Run Rust, C++, and Vulkan unit tests:
make test

# Open an interactive dev shell:
make shell
```

To pull fresh dumps from a live console first (explicit opt-in), run `scripts/setup.sh --pull` (add `--console <address>` if needed). To build only specific titles or keep intermediate C/object files for incremental rebuilds, pass `SETUP_ARGS="--title menu --keep-build"` to `make system` (or call `scripts/setup.sh` directly).

## Manual `rpxrecomp` usage

Run `rpxrecomp` inside `scripts/shell.sh` (or `make shell`):

```sh
# Build a single title directory (defaults to --gx2 real --coreinit all when OS title is present):
target/release/rpxrecomp build/dumps/console/storage_mlc01/sys/title/00050010/10047100 \
    -o build/recomp/bundles/set --nand --clean
build/recomp/bundles/set/set
```

A title bundle contains:

| Path | Contents |
|---|---|
| `set.so` | The recompiled program, named after the RPX (title ID compiled in) |
| `set` | Launcher script: `build/recomp/host/cafe <bundle>/set.so` |
| `vol` | Optional per-bundle `/vol` copy (omitted when `--nand` is passed) |
| `build` | Generated C, section images, objects and Makefile (removed when `--clean` is passed) |

The title ID comes from `code/app.xml`, or from the directory path (`<high>/<low>`). The storage
root is the directory four levels above the title (the one holding `sys/title`); `--storage <dir>`
names another. The title's own `.rpl` files are recompiled with the program (except in the OS
title, whose `.rpl` files are the system libraries the runtime implements), and so are
`erreula.rpl`, `swkbd.rpl`, and `nsyskbd.rpl` from the OS title's `code` directory, found in the storage
or beside it on the system volume (`system` in the dumps, `slc` in a virtual NAND); `--system-libs <dir>`
names another. Libraries from there that are PowerPC code over coreinit, or whose IOSU requests go to devices the runtime emulates (`proc_ui`,
`sysapp`, `nn_act` and the others in `src/title.rs`), are recompiled too when the title uses them.
`snd_user.rpl` supplies AXFX effects and uses the host's AX mixer for `snd_core` imports. When `--nand` is
not passed, an existing `vol` is kept since the program writes its saves there; delete it to copy fresh data.
Generated files are only rewritten when they change, so running without `--clean` only recompiles changed
objects. `--no-build` stops before `make`. On btrfs and XFS copies share data with the dump.

A bare RPX works too (builds automatically unless `--no-build` is passed):

```sh
target/release/rpxrecomp path/to/title.rpx -o build/recomp/title
build/recomp/title/app
```

The host program holds the runtime, built once by `runtime/host.mk` into
`build/recomp/host` (or `HOST=...`). It runs a bundle given its directory or `.so`:
`build/recomp/host/cafe build/recomp/bundles/set`.

Libraries the program loads with `OSDynLoad` can be recompiled with it by listing them after the
program, for example `rpxrecomp set.rpx erreula.rpl -o out`. Each library is placed after the
previous module, its entry point runs on first load, and its exports are found by name. A library
that is not listed resolves to host functions or logging stubs.

`--gx2 real` (the default for title directories when the OS title's `gx2.rpl` and `tcl.rpl` are
present; pass `--gx2 hle` to use the HLE GX2 layer instead) runs GX2 and TCL's AddrLib on the
recompiled PowerPC and routes TCL hardware calls to the host's Latte command processor and Vulkan
renderer. Rendering is enabled by default; set `RECOMP_LATTE_RENDER=0` to record CP packets
without rendering. The Vulkan renderer pulls vertex data from GPU buffers, binds sampled images by
index and compiles shaders and pipelines on a worker. Draws retain their inputs while compilation
is pending. A scan copy or a draw that samples those pixels waits for the earlier draw. Set
`RECOMP_LATTE_SYNC_SHADERS=1` to wait at each draw. Both modes use bounded in-memory stage and
program caches. On devices with fast graphics pipeline linking, the worker creates the first
pipeline from libraries and links an optimized replacement in the background.

The Vulkan fixture covers raster draws, multisampled textures, depth and stencil tests,
geometry shaders, stream out, OSScreen, foreground surface transfers and sampling BC
textures produced by a draw. The title cases cover the Menu plaza and grid, the root splash
and HOME applets.

The renderer precompiles cached pipeline recipes during GX2 initialization. The cache
is keyed by title, Vulkan device and emitter version under `$XDG_CACHE_HOME/rpxrecomp/latte`
or `~/.cache/rpxrecomp/latte`. Set `RECOMP_LATTE_CACHE_DIR` to change the directory,
or leave that variable empty to disable the disk cache.

Run `make -C tests check-vulkan` in the dev shell to check shader ABI
reflection, raster readbacks, descriptor lifetimes and both scan images offscreen.
Set `VK_DRIVER_FILES` to one ICD manifest to test a particular driver.
On a Wayland desktop, `make -C tests check-vulkan-wsi` exercises FIFO
presentation, resize, minimize, error recovery and teardown on native Wayland and
on X11 through a private Weston/Xwayland instance. Set the make variable
`VK_ICDS` to a space-separated list of manifest paths to repeat that check on each driver.

`RECOMP_LATTE_FRAME_STATS=1` logs the flip interval, drawing-thread CPU time, elapsed draw
time, draw count and deferred draw count per flip. Set `RECOMP_LATTE_STATS=/path/to/report`
to save unsupported feature counts.

`--trace-pc` makes the generated code record the guest address of each instruction in the context.

`--slot root|master|hbm|error|overlay` picks the guest process the program runs as. Each has its own
4 GiB guest address space at `(slot + 1) << 32` in the host process, which the generated code uses as a
constant. The default is `root` for `root.rpx` and `master` for every other program.

`--coreinit <export,...>` also recompiles the OS title's `coreinit.rpl` and binds the listed exports
to it, every other export staying a host function. Functions it calls that need the host scheduler,
heaps or logging (`src/overrides.rs`) become calls to `host_*` functions in
`runtime/coreinit_host.cpp`. It is for running coreinit's own process and title-switch code.
The system calls that code makes go to a host stand-in for the PowerPC kernel
(`runtime/kernel.cpp`): the foreground owner and switches between processes, kernel messages,
the 64 MiB foreground bucket and coreinit's drivers, with the runtime's audio as a driver. What
each call does is inferred from coreinit's callers. Root runs its boot this way:

```sh
C=build/dumps/console/system/title/00050010/1000400a/code
target/debug/rpxrecomp $C/root.rpx -o build/recomp/root --coreinit \
    OSGetSystemMessageQueue,OSReceiveMessage,OSSendAppSwitchRequest,OSReleaseForeground,\
OSSavesDone_ReadyToRelease,OSGetCallArgs,OSEnableHomeButtonMenu,OSLaunchTitlel,OSGetTitleID,\
__OSRecycle,__OSRootLoadShared,__OSZeroProcessMemory,__KernelGetInfo,__OSGetTransitionAudioBuffer,\
__OSSetTransitionAudioSize,OSDriver_Register,OSDriver_Deregister
```

Root draws its splash, starts the error display and the HOME Menu, and then waits for the master
title, which does not exist in a run of root alone. The error display does not run yet: a stand-in
takes the foreground from root and hands it straight back.

`build/recomp/host/cafe` without arguments, in a window, shows the title library (Return or the
controller's A launches the selected title; Escape or the Guide button opens the menu over a running
title, and B or Escape closes it); without the Qt library it runs the whole system at once: root from `build/recomp/root`,
and the titles of every bundle in `build/recomp/bundles`, on the user's NAND. Root starts the HOME
Menu (`hbm.rpx`, title `000500301001010A`, built with `--slot hbm`) as process 5 and then the
coldboot title, `system.default_title_id`. Titles run on the host coreinit, whose process functions
(`runtime/coreinit_proc.cpp`) make the same kernel requests as coreinit's own: the system message
queue, the release and acquire of the foreground on all three cores with the OSDriver callbacks,
switch requests, call arguments, and the copy data, which moves with the foreground as the
foreground bucket does. Nintendo's `proc_ui` runs on top. A tile on the Menu launches its title with
`OSLaunchTitlel`. Every other sysapp launch (`SYSLaunchMenu`, `_SYSLaunchSettings`,
`_SYSLaunchAccount`, ...) packs its arguments into the copy data and switches to the HOME Menu,
which relaunches the Menu with them. A launch tells the master to exit; once it has, root recycles
and starts the prepared title. The Wii U Menu runs as process 2 and every other title as 15, as sysapp
numbers them (`SYSGetUPIDFromTitleID`). The applets the HOME Menu opens, such as Download Management
(`000500301001810A`), share the overlay's address space and RAM partition, 4: build them with
`--slot overlay`. The kernel starts one the first time the HOME Menu switches to it. The launch sound a
title plays with `AXStartTransitionAudio` has a host stream of its own and fades out as its parameters
ask once the next title calls `AXInit`.

The Linux host uses Vulkan for rendering and SDL3 for windows, input and audio.
It translates guest shaders to GLSL and compiles them with shaderc.
Set `RECOMP_SHADER_EMITTER=direct` to try direct SPIR-V emission.
