# Building and running

## Inputs

| Input | Default path | Needed for |
|---|---|---|
| System dump from your own console (`storage_mlc01/` + `system/`) | `build/dumps/console` | Virtual NAND, `root`, system title bundles |
| Decrypted `fw.img` body from the same console | `build/dumps/fw/fw-body.bin` | Recompiled IOSU processes (`MCP`, `ACP`, `FPD`, `AUXIL`) |
| Virtual NAND | `~/.local/share/rpxrecomp/nand` (or `RECOMP_NAND`) | Storage, saves and settings. Created on first setup |

The host build needs CMake, Ninja, SDL3, Qt 6 (Quick, Quick Controls, Network, Wayland), the Vulkan headers
and loader, Vulkan Memory Allocator, shaderc, zlib, OpenSSL's libcrypto, FFmpeg's libavcodec and
libavutil for H.264 video decoding, Rust (`cargo`) and a C++20
compiler. The `Makefile` and `scripts/*.sh` enter `shell.nix` on their own through `scripts/shell.sh`.

## Make targets

```sh
# Build rpxrecomp, host/cafe, IOSU, root and every system title into build/recomp.
# Uses the local dumps, creates the virtual NAND if it is missing, strips build intermediates.
make system

# Open the title library
make run                     # or build/recomp/host/cafe

# Run one title
build/recomp/host/cafe build/recomp/bundles/menu

# Build the host and the recompiler used by the NAND page
make

# Rust, C++ and Vulkan tests
make test

# Dev shell
make shell
```

The Qt Quick interface is built into `cafe`. Select a title and press Return or controller A to
boot the system with that title. Escape or Guide opens the menu during play. Stop returns to the
library. When you pass a bundle or set `RECOMP_COLDBOOT_TITLE`, Cafe boots directly and Stop exits.
Use `CAFE_UI=sdl` for a bare SDL window or `SDL_VIDEO_DRIVER=offscreen` for a headless run.

The NAND page verifies, creates and resets the virtual NAND, backs up saves, pulls a fresh dump
from the console and builds the titles in the library. A reset keeps the old NAND next to the new
one as a dated backup. Save backups are `.tar.gz` archives of `usr/save` in `backups/`, next to the
NAND; the library's Options menu backs up one title's saves.

**Add a game** on the NAND page installs a decrypted dump of a game, its update or its DLC from your
own console. Choose its folder, which holds `code`, `content` and `meta` (with `code/app.xml` and,
for a game or an update, the RPX; `code/title.tmd` is optional), or drop the folder on the Cafe
window. Cafe runs `rpxrecomp nand install`, which copies the title into the NAND and gives it a ticket
([runtime](runtime.md#virtual-nand)), then recompiles the installed copy into `bundles/<title ID>`,
inside the dev shell when Cafe runs from the source tree. The game appears in the library when the
build ends. Installing an update builds its game again, and an update whose game is not installed
yet applies once the game is added. DLC has no program, so it is installed without a build. A title
that is already installed is left as it is and built again, which is how to retry after a failed or
canceled build. A rebuilt game that Cafe has already loaded runs its old build until you restart
Cafe.

While Cafe builds titles (add, rebuild or **Build titles**), a popup shows the title, a progress bar
and an estimate of the time left. The estimate appears after a few of the generated C files have
compiled. **Hide** keeps the build running, and **Show progress** on the NAND or Mods page brings the
popup back. **Cancel** stops the build. Cafe sets `RPX_PROGRESS` for the commands it runs, which makes
`scripts/setup.sh` and `runtime/recomp.mk` print `rpx-progress:` lines for it. They print nothing
without it.

**Settings → Console** changes what the system software reads from the NAND's settings files
(`slc/proc/prefs`): language, country, initial setup, parental controls and the GamePad's rumble
setting. It writes nothing while a title runs and copies each file to `backups/console/` before it
changes. A reset starts again from the dump's files.

The NAND page uses the release build of `rpxrecomp` and the dump in `build/dumps/console`.
Set `CAFE_DUMPS` to use a different dump directory. If you built outside the default output
tree, set `CAFE_REPO` to the repository root so Cafe can find the tool and dump.

`scripts/setup.sh --pull` pulls fresh dumps from a live console. It never runs unless you ask for it.
Add `--console <address>` if it needs one. To build only some titles, or to keep the C and
object files for incremental rebuilds, pass `SETUP_ARGS="--title menu --keep-build"` to `make system`
or call `scripts/setup.sh` directly.

## Settings

The Settings tab of Cafe has seven sections. Most apply at once. The engine settings in Advanced are
read at start, and Cafe offers a restart.

| Section | Holds |
|---|---|
| Display | Fullscreen, where the GamePad screen goes (beside the TV, hidden or in its own window), and the picture's scaling filter, anti-aliasing, sharpening, brightness, contrast and saturation ([graphics](graphics.md#output-scaling)) |
| Graphics | Internal resolution, anisotropic filtering, vsync and the [performance overlay](#performance-overlay) |
| Audio | Volumes, muting and the [output choices](#audio) |
| Controls | Controller dead zones, face button layout, stick swaps, motion input, the mouse stylus and keyboard bindings ([window and input](runtime.md#window-and-input)) |
| Appearance | The menu's theme, corners, transparency and blur, and whether the guest pauses while the menu is open |
| Console | The NAND's language, country, initial setup, parental controls and GamePad rumble |
| Advanced | Compatibility mode, shader waiting, GPU texture conversion, unsigned titles, internet access, import tracing, the wireframe and draw mask [debug views](graphics.md#debug-views), [Discord Rich Presence](#discord-rich-presence) and the shader cache |

The settings are stored in `~/.config/cafe`.

## Performance overlay

Press **F3** while a title runs in the Cafe window, or turn on **Settings → Graphics →
Performance overlay**, to show the overlay. It samples guest
GX2 swaps every half second. FPS, frame time and the percentiles describe guest
rendering, independent of the window's refresh rate. The overlay does not measure when a frame
reaches the display.

The same page chooses what the overlay shows and which corner it sits in. By default it shows
FPS, average and longest frame time, the frame time graph and the details.

| Item | Shows |
| --- | --- |
| FPS | Frames per second over the sample |
| Frame time | Average and longest time between swaps over the sample |
| 1% low | The 99th percentile frame time (nearest rank) over the last 120 swaps, and the frame rate it equals. Off by default |
| Frame time graph | The time of each of the last 120 swaps |
| GPU time | Average GPU time per frame, summed over the command buffers the frame submitted, from timestamp queries. It is counted in the frame that harvests the result, so it can trail by a frame. Shown as "–" when the device has no timestamps or `RECOMP_VK_DISABLE_OPTIONAL=1` is set. Off by default |
| Details | Draw calls, transfers, shader and pipeline activity and the output size |

Showing the overlay for the first time starts the GPU timestamp queries, which then run until the
title exits.

In the details, draw count, draw-thread CPU time, elapsed draw time, recorder waits, readback
waits and submission count are averages per frame. These timings can overlap. They measure host
work and waits, not GPU execution time. The last row counts new shader stages, pipelines and
deferred draws over the sampling interval. For per-frame logs, set `RECOMP_LATTE_FRAME_STATS=1`.

## Audio

**Settings → Audio** has the volumes (master, TV and GamePad) and the muting options, and these
output choices:

| Setting | Effect |
| --- | --- |
| Latency | How much mixed audio waits in the output queue: Low keeps 25 ms queued or 20 ms plus one device buffer, whichever is more; Normal 50 ms or 45 ms plus one device buffer (the default, as before); High 100 ms or 95 ms plus one device buffer. Low answers sooner and can crackle when the host stalls; High survives stalls at the cost of delay. Applies at once |
| Resampling | How a voice played at a different rate is interpolated. Linear (the default) is what the runtime always did; Cubic follows the samples' curve more closely and delays the voice by one source sample. A voice a title sets to no interpolation stays unfiltered. Applies at once |
| Play | The TV's mix, the GamePad's mix or both summed (the default). Applies at once |
| Output device | Part of a playback device's name, in any case. Empty uses the system default, as does a name that matches nothing. The log lists the names the host finds when it opens audio. Needs a restart |

`RECOMP_AUDIO_LATENCY`, `RECOMP_AUDIO_RESAMPLER`, `RECOMP_AUDIO_DEVICE` and `RECOMP_AUDIO_OUTPUT`
set the same choices from the environment and win over the settings
([environment](runtime.md#environment-variables)).

## Discord Rich Presence

Sharing is off by default. Create an application named Cafe in the
[Discord Developer Portal](https://discord.com/developers/applications) and copy its public
Application ID from General Information. In Cafe, open **Settings → Advanced → Discord Rich Presence**,
paste the ID and enable **Share activity**. No token or client secret is needed.

Cafe connects to the local Discord desktop client and retries if it is closed. It shows
"Browsing the library" until the first frame, then the running title's name and elapsed play
time. When the guest switches titles, for example from HOME Menu, the name follows within a few
seconds. Turn off **Share activity** to disconnect immediately.

## Using `rpxrecomp` by hand

Run it inside `scripts/shell.sh` (or `make shell`).

```sh
# Build one title directory. Title directories default to --gx2 real --coreinit all
# when the OS title is present.
target/release/rpxrecomp build/dumps/console/storage_mlc01/sys/title/00050010/10047100 \
    -o build/recomp/bundles/set --nand --clean
build/recomp/bundles/set/set

# A bare RPX works too, and builds unless you pass --no-build
target/release/rpxrecomp path/to/title.rpx -o build/recomp/title
build/recomp/title/app

# Print the checksum Cemu's graphic packs name in moduleMatches, for each module
target/release/rpxrecomp checksum path/to/title.rpx
```

### What a bundle holds

| Path | Contents |
|---|---|
| `set.so` | The recompiled program, named after the RPX, with the title ID compiled in |
| `set` | Launcher script: `build/recomp/host/cafe <bundle>/set.so` |
| `vol` | Per-bundle copy of `/vol`. Left out with `--nand` |
| `build` | Generated C, section images, objects and the Makefile. Removed with `--clean` |

The host program `cafe` holds the runtime. `runtime/host.mk` builds it once into `build/recomp/host`
(or `HOST=...`). It takes a bundle directory or a `.so`.

The generated code is built for the highest x86-64 level the building CPU runs: `x86-64-v3` (AVX2,
FMA), `x86-64-v2` or the baseline. Every level gives the same results. To build bundles for another
machine, set `MARCH`, for example `MARCH=-march=x86-64 make system` for any x86-64 CPU. The host
refuses to load a program built for a level its CPU lacks.

On arm64 Linux, including the Steam Frame, the host and bundles use `-march=armv8-a+lse` when
the build CPU supports Large System Extensions (LSE). Otherwise bundles use `-march=armv8-a`
and the host uses the compiler default. For machines without LSE, build both from scratch with
`MARCH=-march=armv8-a`. Set `MARCH=` to use compiler defaults for both.

With GCC on Linux, a bundle can be rebuilt from a profile of how the title runs. Generate it with
`--no-build`, build it instrumented, run the parts that matter and quit normally, then rebuild
from the profile. Objects do not depend on `PGO`, so both builds take `-B`. The `.so` is named
after the RPX, and the host must already be built:

```sh
target/release/rpxrecomp build/dumps/console/storage_mlc01/sys/title/00050010/10047100 \
    -o build/recomp/bundles/set --nand --no-build
make -C build/recomp/bundles/set/build -j$(nproc) -B PGO=generate ../set.so
build/recomp/host/cafe build/recomp/bundles/set
make -C build/recomp/bundles/set/build -j$(nproc) -B PGO=use ../set.so
```

The instrumented program writes `.gcda` files into the `build` directory it was built in when it
exits, so do not move the bundle in between. Each further run adds to them; delete them to start a
fresh profile. `PGO=use` stops if it finds none. GCC silently ignores the profile of a function
whose code changed, so delete the `.gcda` files and train again after regenerating the bundle or
changing the compiler or `OPT`. Rebuild `../set.so` with `-B` and without `PGO` to go back.

Both builds use link-time optimization. For the Wii U Menu the instrumented build took 6 minutes and
up to 5.2 GiB of memory, and the rebuild 4 minutes, against 5 minutes for the default `-O2` build.
The instrumented program runs slower. Code the profile never reached is optimized for size, so parts
of the title the profile run did not reach can get slower. Trained on one Menu run from startup to
frame 1,500 and measured on frames 1,200-1,499 of other runs, the rebuilt Menu used 7% less guest
CPU time than the default build.

### Title directories

- The title ID comes from `code/app.xml`, or from the directory path (`<high>/<low>`).
- The storage root is the directory four levels above the title, the one that holds `sys/title`.
  `--storage <dir>` names another.
- The title's own `.rpl` files are recompiled with the program. The exception is the OS title, whose
  `.rpl` files are the system libraries the runtime implements.
- `erreula.rpl`, `swkbd.rpl` and `nsyskbd.rpl` come from the OS title's `code` directory. The build
  looks in the storage, then beside it on the system volume (`system` in the dumps, `slc` in a virtual
  NAND). `--system-libs <dir>` names another place.
- Other libraries from there are recompiled when the title uses them, if they are PowerPC code over
  coreinit or send their IOSU requests to devices the runtime emulates (`proc_ui`, `sysapp`, `nn_act`
  and the rest of the list in `src/title.rs`).
- `snd_user.rpl` supplies the AXFX effects and uses the host's AX mixer for `snd_core` imports.
- With `--coreinit all`, titles can also use the OS libraries for temporary files, NFC, USB HID,
  network sockets, curl and Wii compatibility. Network and device availability still depend on
  the emulated IOSU services. Titles importing GamePad virtual surround use the `DRCVS_` functions
  from `snd_core.rpl` alongside the host mixer. Rebuild existing bundles to include these libraries.
- Without `--nand`, an existing `vol` is kept, because the program writes its saves there. Delete it to
  copy fresh data. On btrfs and XFS the copies share data with the dump.
- Generated files are rewritten only when they change, so a build without `--clean` recompiles only
  the objects that changed. `--no-build` stops before `make`.

### Homebrew

Build a standalone devkitPPC or wut RPX into its own bundle directory. For OSScreen, include
the dumped coreinit library with `--coreinit all`. For programs using GX2, add `--gx2 real`.

```sh
target/release/rpxrecomp demo.rpx --coreinit all \
    --system-libs build/dumps/console/system/title/00050010/1000400a/code \
    -o build/recomp/bundles/demo
build/recomp/host/cafe build/recomp/bundles/demo
```

Opening Cafe without arguments also lists these bundles by RPX name. Each starts directly
without a NAND title installation. List extra RPLs after the RPX as described below.

`cargo test --test homebrew` builds and analyzes the fixtures when devkitPPC, wut and
`elf2rpl` are available. Otherwise the test skips. With `DEVKITPRO` set and the toolchain
on your PATH, run the test and build runnable copies of the fixtures with

```sh
cargo test --test homebrew
bash tests/homebrew/build.sh build/homebrew
```

If the toolchain lives in a separate Nix dev shell, set `WIIU_FLAKE` to its flake reference
when running the Cargo test. The test runs the fixture build inside that shell.

### Libraries loaded at run time

A program that loads libraries with `OSDynLoad` can have them recompiled with it. List them after the
program:

```sh
rpxrecomp set.rpx erreula.rpl -o out
```

Each library is placed after the previous module, its entry point runs on first load and its exports are
found by name. A library you leave out resolves to host functions or logging stubs.

## Options

| Option | Effect |
|---|---|
| `--nand` | Leave out `vol`. The title runs on the virtual NAND |
| `--clean` | Remove build intermediates when done |
| `--no-build` | Generate the sources and stop before `make` |
| `--storage <dir>` | Storage root, if it is not four levels above the title |
| `--system-libs <dir>` | Where to find the OS title's libraries |
| `--gx2 real\|hle` | `real` runs GX2 and TCL's AddrLib as recompiled PowerPC and sends the hardware's command packets to the host. It is the default for title directories whose OS title has `gx2.rpl` and `tcl.rpl`. `hle` uses the HLE GX2 layer. See [Graphics](graphics.md) |
| `--coreinit <export,...>` | Recompile the OS title's `coreinit.rpl` and bind the listed exports to it. `all` binds every export. See [System boot](system.md) |
| `--slot root\|master\|hbm\|error\|overlay` | The guest process the program runs as. Default: `root` for `root.rpx`, `master` for everything else. Each slot has its own 4 GiB guest address space at `(slot + 1) << 32`, which the generated code uses as a constant |
| `--trace-pc` | Make the generated code record the guest address of each instruction in the context |
| `--process <name> ...` | With `rpxrecomp iosu`: which IOSU processes to build. See [IOSU processes](runtime.md#iosu-processes) |
| `--listing <file>` | With `rpxrecomp iosu`: write the instructions the analysis reached, and build nothing |

`rpxrecomp --help` has the rest.

## Windows

Cafe and the bundles cross-compile for Windows x86-64 from Linux. `scripts/windows.sh` runs a
command with Nix's MinGW-w64 GCC and the host's libraries (Qt 6, SDL3, shaderc, OpenSSL, FFmpeg and
their dependencies) from MSYS2's `mingw64` repository, which it downloads, checks against the
repository's database and unpacks into `build/windows/sysroot` on first use. It also writes a CMake
toolchain file for Cafe's interface, whose Qt build tools come from Nix's Qt for Linux. The QML is
compiled when it loads, since Nix's Qt can be a patch release behind MSYS2's. The recompiler itself
still runs on Linux.

```sh
# The host: build/windows/host/cafe.exe and its import library libcafe.dll.a
scripts/windows.sh make -f $PWD/runtime/host.mk HOST=$PWD/build/windows/host JOBS=8 -j8

# A bundle: recompile without building, then link app.dll against the Windows host
target/release/rpxrecomp demo.rpx --coreinit all \
    --system-libs build/dumps/console/system/title/00050010/1000400a/code \
    -o build/windows/bundles/demo --no-build
scripts/windows.sh make -C build/windows/bundles/demo HOST=$PWD/build/windows/host app.dll

# Run it under Nix's Wine, with the MSYS2 DLLs on its path
scripts/windows.sh wine build/windows/host/cafe.exe build/windows/bundles/demo
```

System titles build the same way: generate IOSU, root and each title's sources with `--no-build`
next to the host, as in `build/recomp`, then run `scripts/windows.sh make -C <directory>
HOST=$PWD/build/windows/host` in each. With no argument, `cafe.exe` lists the titles in `bundles`
beside its own folder. Under Wine, Qt's Windows platform plugin calls `WcsCreateIccProfile`, which
Wine's `mscms.dll` does not implement, so Cafe's window needs a stand-in for it; the bare SDL window
(`CAFE_UI=sdl`) does not. Nix's Wine does not pass `SDL_*` or `QT_*` variables to the program, so
`SDL_VIDEO_DRIVER=offscreen` has no effect there: for a headless run, use a virtual compositor.

To run on Windows, copy `cafe.exe` with the DLLs it imports from `build/windows/sysroot/mingw64/bin`
and `libmcfgthread-2.dll` from Nix's mcfgthread, and keep `bin` and `share/qt6` together as in the
sysroot: Qt finds its plugins and QML modules from where `Qt6Core.dll` is. The NAND, logs and caches
default to folders under `%LOCALAPPDATA%\rpxrecomp`. What differs from Linux and what is not ported
is listed in [Host platforms](internals.md#host-platforms).
