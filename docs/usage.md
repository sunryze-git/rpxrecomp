# Building and running

Inputs, build targets, the Cafe interface, settings, and the `rpxrecomp` command line. To set up Cafe for the
first time, start with [Getting started](getting-started.md).

| Section | Covers |
|---|---|
| [Linux AppImage](#linux-appimage) | Installing and updating the packaged Cafe, and where it keeps files |
| [Inputs](#inputs) | The dumps and the console storage a build needs, and the host's build requirements |
| [Make targets](#make-targets) | Building and running from `make`, the Cafe interface, the Storage page and adding a game |
| [Command-line tools](#command-line-tools) | Setup, titles, console services and launching Cafe |
| [Settings](#settings) | The seven sections of the Settings page |
| [Performance overlay](#performance-overlay) | FPS, frame time and GPU time while a game runs |
| [Audio](#audio) | Latency, resampling, play mix and output device |
| [Discord Rich Presence](#discord-rich-presence) | Sharing the running game |
| [Using `rpxrecomp` by hand](#using-rpxrecomp-by-hand) | Bundles, CPU levels, title directories, homebrew and run-time libraries |
| [Options](#options) | The `rpxrecomp` flags |
| [Windows](#windows) | Cross-compiling Cafe and bundles from Linux |

## Linux AppImage

Keep the AppImage in a permanent folder. Allow execution in its file properties and open it.
Cafe offers to add itself to the applications menu. To update, close Cafe and replace the file.
If you move it, open it once from its new location so the shortcut follows it.

No prebuilt release binary is published yet; [build the AppImage](#build-the-appimage) from source. Once releases
are published, you can verify a download with `sha256sum --check Cafe-x86_64.AppImage.sha256`. If nothing
opens, install your distribution's `fuse3` package, or run the file in a terminal with
`--appimage-extract-and-run`. The AppImage needs glibc 2.39 or newer.

Pass `--cli` to run any `rpxrecomp` command from the same package, for example
`./Cafe-x86_64.AppImage --cli console status`. This skips the desktop shortcut prompt.

The version is at the bottom of each Settings section, on the first line of Logs, and printed by `--version`.
Give it when you report a problem.

Your console storage and saves live in `$XDG_DATA_HOME/rpxrecomp/nand` by default
(`~/.local/share/rpxrecomp/nand`). Compiled programs go in
`$XDG_CACHE_HOME/rpxrecomp/recomp` (`~/.cache/rpxrecomp/recomp`). The app uses its own
compiler, so the source build requirements below apply only to developers.

You choose the dump folder and the firmware file in Cafe, and they can be anywhere. Until you do, Cafe looks
for them in `dumps/console` and `dumps/fw/fw-body.bin` in `$XDG_DATA_HOME/rpxrecomp`
(`~/.local/share/rpxrecomp`).

The launcher sets `CAFE_PACKAGE_ROOT` to the bundled resources and `CAFE_BUILD_ROOT` to the
writable build cache. The package takes precedence over `CAFE_REPO`. Leave these unset when
running from source. For a scripted install or removal of the menu entry, use
`--install-desktop` or `--remove-desktop` on the AppImage.

### Controls

Select a game and press Return or controller A. Escape or the controller's Guide button opens the
menu during play.

### Build the AppImage

Install Git, Make, Podman or Docker, Python 3.12+, curl, zstd and binutils, then run:

```sh
git clone https://github.com/sunryze-git/rpxrecomp.git
cd rpxrecomp
make package
```

The result is `build/appimage/Cafe-x86_64.AppImage`. The compile happens in a container with pinned packages.
Whoever gives the file to others also has to offer the source of the GPL and LGPL programs in it.
`packaging/linux/build.sh --sources` writes that beside it.

For development, install [Nix](https://nixos.org/download/) and run `make run` to build and open Cafe from source.

## Inputs

| Input | Default path in a checkout | Needed for |
|---|---|---|
| System dump from your own console (`storage_mlc01/` + `system/`) | `build/dumps/console` | Console storage, `root`, system title bundles |
| Decrypted `fw.img` body from the same console | `build/dumps/fw/fw-body.bin` | Recompiled IOSU processes (`MCP`, `ACP`, `FPD`, `AUXIL`) |
| Console storage (virtual NAND) | `~/.local/share/rpxrecomp/nand` (or `RECOMP_NAND`) | Storage, saves and settings. Created on first setup |

The host build needs:

- CMake and Ninja
- SDL3
- Qt 6 (Quick, Quick Controls, Network, D-Bus, Wayland)
- The Wayland client library and `wayland-scanner`, on Linux
- The Vulkan headers and loader, and Vulkan Memory Allocator
- shaderc
- zlib
- OpenSSL (`libssl` and `libcrypto`)
- FFmpeg's libavcodec and libavutil, for H.264 video decoding
- Rust (`cargo`)
- A C++20 compiler

Building titles from source also needs Clang, which compiles the LLVM IR that the recompiler writes.

The `Makefile` and `scripts/*.sh` enter `shell.nix` automatically through `scripts/shell.sh` when Nix is
installed. On Linux systems without Nix, `scripts/shell.sh` runs directly when the required build tools and
`pkg-config` packages above are installed on your `PATH`.

## Make targets

```sh
# Build rpxrecomp, host/cafe, IOSU, root and every system title into build/recomp.
# Uses the local dumps, creates the console storage if it is missing, strips build intermediates.
make system

# Open the library
make run                     # or build/recomp/host/cafe

# Run one title
build/recomp/host/cafe build/recomp/bundles/menu

# Build the host and the recompiler used by the Storage page
make

# Build the individual Linux components without the desktop
make recompiler             # Rust compiler and command line
make services               # Console management, Qt Core and Network

# Rust, C++ and Vulkan tests
make test

# Dev shell
make shell
```

### Cafe interface

The Qt Quick interface is built into `cafe`. Its sidebar has the Library, Storage, Settings and Logs.

- **Library** shows the games as covers or a list. The strip at the bottom has the selected game's **Play**
  and **Game settings**.
- **Game settings** holds that game's [options](#options-for-one-game), mods, save data, [update](#update-a-game) and
  folder. Add a mod there with **Add mod**, or drop its folder on the window.
  A Cemu graphic pack can be added too. Its presets become options under it, with the pack's default chosen, and
  more than four start folded. Changing one needs compiling again if the pack's code patches use it. Cafe uses the
  pack's files, code patches and refresh rate, but not its shaders or texture rules. A patch that calls a system
  function, or has a line that Cafe does not understand, stops the build with the file and the line.
  A mod that gives itself an ID replaces the installed copy, stays on or off as that was, and keeps the old
  `mod.toml`, with any settings in it, as `mod.toml.previous` if the new one differs.
  The page says when a mod was made for another version of the game.
  A mod with native code can access Cafe's process memory and files. Linux guest-thread restrictions are not a security boundary against native
  code. So it is imported turned off, and Cafe asks before it turns one on. An update of such a mod that changes any file but `mod.toml` is
  turned off again.
- **Find mods**, beside Add mod, lists the mods for this game in the
  [mod catalog](https://github.com/sunryze-git/rpxrecomp-mods) and installs or updates them. An installed mod is on.
  Opening that page is the only time Cafe itself connects to the internet. It loads the list and the mods you
  choose from GitHub, which sees your address and those files, and sends nothing about you or your games. The
  setting for a game's own internet access does not change this. A download stops when a game or a storage task starts.
- While a game runs, a strip under the page's name shows it with **Resume** and **Stop game**. Play on another
  game asks before it stops the running one. Mods and storage can change only after it stops.
- While a game starts, **Cancel** beside Play stops it without a question.
- After compiling a game, Cafe also prepares its shaders, so that the first run stutters less. **Cancel** then keeps the
  compiled game and the finished shaders. Adding or compiling the game again continues them. Turn this off with
  **Settings → Advanced → Prepare shaders**. It needs a graphics driver with fast pipeline linking, and is skipped without one.
- Choosing a dump, firmware, a game or a mod opens a file dialog in your home folder. The AppImage uses your
  desktop's own dialog where there is one. If it returns a folder inside the dump, or `code`, `content` or
  `meta` inside the game, Cafe takes the folder around it.

| Action | Result |
|---|---|
| Select a game and press Return or controller A | Starts that game. One that is not compiled yet, needs compiling again or has changed mods is compiled first. A game needs compiling again when its build was made for another version of Cafe or before the game's files changed |
| Press Up or Down, or Left or Right | Goes from row to row on a page, or along the controls of one row |
| Press Y on a controller, or the Menu key | Opens the selected game's **Game settings**, or those of a game that is starting |
| Escape, Guide or L3 + R3 during play | Opens the menu. The game does not see L3 or R3 if both go down within 50 ms |
| HOME during play | Opens the console's HOME Menu. When it is not compiled, opens Cafe's menu and says so |
| A game opens an app that is not compiled, such as the Internet Browser from the HOME Menu | Cafe names the app, and the game goes on |
| The Wii U Menu or a game opens something that needs the HOME Menu, which is not compiled | Cafe says that it needs the HOME Menu, with the app's name if the request has one, and does not open its own menu. The Wii U Menu or game goes on |
| The Wii U Menu starts an uncompiled system app such as System Settings | Cafe names the app and restarts the Wii U Menu |
| A game starts a game that is not compiled, such as from the Wii U Menu | The running game waits while Cafe compiles the game, which then starts. When that is canceled or fails, the Wii U Menu starts instead, or the run ends without one |
| A game starts another that Cafe cannot compile that way | The run ends, and a dialog names it |
| Close Software in the HOME Menu, when the Wii U Menu is not compiled | Returns to the library |
| Stop game, or the window's close button while a game runs | Asks first, then returns to the library |
| Quit Cafe while a game runs | Asks first, then stops the game and quits |
| A game stops because of an error | A dialog says why, with **Open Logs** and **Copy**. **Restart game** (**Try again** if it never started) is there when the library can start that game, which leaves out the HOME Menu, and the console software did not just refuse it |
| **Restart** in the sidebar | Opens Cafe again on the same page and game. It appears when a setting needs it, or when you built another Cafe while this one is open. It waits for running builds and for a starting game |
| `make` built another Cafe while one is open | No game starts until you restart Cafe, since games run with the new build. Play says so and offers **Restart Cafe**. A setting that waits for a restart, or a rebuilt game, does not stop Play |
| Pass `--boot`, a bundle or set `RECOMP_COLDBOOT_TITLE` | Cafe boots directly. Stop game asks, then exits |
| `SDL_VIDEO_DRIVER=offscreen` | A headless run |

### First-time setup

An empty library, and the Storage page while the storage is missing or incomplete, ask for `otp.bin` and for the folder
with the console's settings and tickets. **Download and create storage** then runs
[`rpxrecomp nus system`](#downloads-from-nintendos-server) and creates the console storage from the result.

| Item | Behavior |
|---|---|
| Downloaded files | A dump of Cafe's own in `download-<region>`, next to the [default dump](#inputs), with the firmware body and a copy of your settings and tickets. Cafe uses it as its dump from then on. Your own folder is not changed |
| `otp.bin` | Cafe remembers its path and makes no copy. Only `rpxrecomp` reads it, during the download |
| Region | Read from `product_area` in `system/config/sys_prod.xml`, or from the only Wii U Menu in the folder. You can change it |
| Cancel, a lost connection or failed titles | Complete titles stay. The next run gets the rest |
| Incomplete console storage | Kept next to the new one as a dated backup |

**Use a full dump** takes a complete dump and a decrypted firmware body instead, and downloads nothing. Cafe checks both,
and says what is missing or wrong.

After that, **Add game…** copies the first game into the console storage and compiles it, with the system files that every
game needs (IOSU and root).

The HOME Menu and the other system apps are optional. Without the HOME Menu, HOME opens Cafe's menu.
Build them on the Storage page or use **Rebuild apps** in the library after an update. Cafe looks for
each program in the dump first, then in the console storage. It builds only the Wii U Menu that the
storage starts and chooses the other apps for that region. A stopped build resumes with the missing apps.

[Getting started](getting-started.md) lists what a complete dump holds, what the firmware body is and which
games can be added.

### Storage page

The Storage page shows what is in the console storage. It adds games, backs up saves, checks the storage for damage,
resets it, and builds the HOME Menu and the other system apps. **Console files…** opens the page for the dump, the
firmware body and the game tickets.

| Item | Behavior |
|---|---|
| Reset | Needs a complete dump, including `system/title/00050010/1000400a/code/root.rpx`. Asks first, and another button confirms. Creates and checks the new storage, then keeps the old one next to it as a dated backup |
| Console files, Console dump and Firmware | The dump folder and firmware body that Cafe uses. A storage made from another dump changes only after a reset |
| Console files, Game tickets | Adds the tickets of games, updates and DLC that you got after the dump was made, from the same Wii U. Choose a dump, its `system` or its `system/rights` folder, or [copy them over the network](#pull-from-console). It runs [`rpxrecomp nand tickets`](runtime.md#nand-tickets). Games, saves and settings stay |
| Save backups | `.tar.gz` archives of `usr/save` in `backups/`, next to the console storage |
| Backing up one game's saves | Game settings, under Save data |
| Restoring a game's saves | Game settings, under Save data, lists the backups that hold saves of that game, also those of every game. **Restore…** replaces all saves of the game, for every user. Cafe first makes a backup of the current ones, which is then in the list too. Stop the running game first. If a restore is interrupted, the game has either its old saves or the restored ones, complete |
| A save that may not have reached the disk | Cafe says so over the game and again when the game has ended, with the cause. A game started from the command line gives a line in the terminal |
| Tool and dump | The release build of `rpxrecomp`, and the dump folder chosen under Console files ([default](#inputs)) |
| `CAFE_DUMPS` | Use a different dump directory when Cafe starts |
| `CAFE_REPO` | Set to the repository root if you built outside the default output tree, so Cafe can find the tool and dump |

#### Pull from console

**Copy over network…** copies files from the console:

- In the setup guide, it copies the system files, without the firmware body.
- Under Console files, it copies only the game tickets and adds them to the storage. Your dump does not change.

It needs [cafe-debug](https://github.com/sunryze-git/cafe-debug) on your PATH, or its path in `CAFE_DEBUG`, and
cafe-debug's agent running on a console with Aroma. It uses the `cafe-debug sd pull` command, which cafe-debug
0.4.1 does not have. Without it, [copy the folders yourself](getting-started.md#system-files).

### Add a game

**Add game…** in the library or on the Storage page installs a decrypted dump of a game, its update or its DLC from your
own console.

1. Choose the game's folder, or drop one or more folders on the Cafe window. The folder holds `code`,
   `content` and `meta`. A game needs its RPX in `code`. `code/app.xml` holds the title ID.
   Without it, the folder has to be named as on the console, such as `00050000/10101234`.
   `code/title.tmd` is optional.
2. Cafe runs `rpxrecomp nand install`, which copies it into the console storage when its signed ES
   ticket is present in `slc/rights` ([runtime](runtime.md#virtual-nand)). The ticket comes from the console
   dump ([which games qualify](getting-started.md#games)).
3. Cafe recompiles the installed copy into `bundles/<title ID>`, inside the dev shell when Cafe runs
   from the source tree.
4. The game is in the library from step 2 on. If the build fails or is canceled, Play tries again.

| Case | Result |
|---|---|
| Installing an update | Builds its game again |
| An update whose game is not installed yet | Applies once the game is added |
| DLC | Has no program, so it is installed without a build |
| Another version of an installed game, update or DLC | Replaces it completely. Saves stay. Except for DLC, the game is built again. If it fails, the installed one stays |
| The same files as the installed ones | Copies nothing and says so. A game is built again, which retries a build that failed |
| An update that is added but not compiled yet | Play compiles the game with it first |
| A mod with code patches or hooks that was added, removed, turned on or off, or given other options | The game needs compiling again. **Compile** on its Mods page or the next Play compiles it. Undoing the change ends the need |
| A folder that is no decrypted game | Cafe says what to choose instead |
| A rebuilt game | The next Play uses the new build. A running game keeps the old one until it stops |

### Update a game

**Update and files** in a game's settings shows its installed version. **Check for update** asks Nintendo's server for the
newest one. Cafe never asks by itself. The request names the game and has none of your data in it.

**Update** then downloads the update, installs it with its ticket and compiles the game again. It needs the
[`otp.bin`](getting-started.md#download-with-your-consoles-keys) of your Wii U. While the download runs, the
storage needs free space for about two copies of the update.

| Case | Result |
|---|---|
| Canceled or failed before it is installed | The installed version stays. The next try downloads the update from the start |
| Compiling is canceled or fails | The new version is installed. Play compiles it |
| A game runs | The update waits until it stops |
| DLC | Not downloaded. Dump your own |

In a terminal, `rpxrecomp nus update <game-id> --otp otp.bin` does the same without compiling.

### Build progress

Open **Tasks** in the sidebar to see what Cafe is preparing and what is waiting. The library shows
each game's progress. Cafe runs one build at a time. A game that is ready can start while a different
game compiles. Copying into console storage and replacing shared system files must finish first.

Press **Play** to move a waiting game to the front or use its build in progress. Only the last game
you requested starts automatically. If another game is running, Cafe offers **Play** when the build
finishes and asks before switching games.

During play, Cafe lowers the CPU priority of background builds and starts new ones with one compiler
job. A build already in progress keeps its worker count. The lower priority lasts until that command
ends. Builds requested by the running game can start with the usual parallelism. Imports wait until
you stop playing.

| Item | Behavior |
|---|---|
| **Prioritize** | Moves a task to the front of the queue, after the active task |
| **Cancel launch** | Keeps the build and clears the request to start the game |
| **Play now** | Ends shader preparation early and starts the game after the helper exits. Finished shaders are kept |
| **Show progress** | Opens details for the active build. The time estimate appears after a few generated files have compiled |
| **Hide** | Closes the details. The build and any automatic launch continue |
| **Cancel** | Removes a queued task or stops the active one. Finished system files and apps stay. An unfinished game starts over next time |
| Quit, or the window's close button | Asks before stopping an active build. Queued tasks last only until you quit Cafe |
| Cafe itself | Stays open and is not rebuilt. After you update the source tree, builds stop with a message until you run `make` and restart Cafe, if games built from the new sources would not run in the open one |
| `RPX_PROGRESS` | Cafe sets it for the commands it runs. It makes `scripts/setup.sh` and `runtime/recomp.mk` print `rpx-progress:` lines for Cafe. They print nothing without it |
| `RPX_SKIP_HOST=1` | Cafe sets it for the commands it runs. `scripts/setup.sh` and the bundle builds then use the `cafe` that is there instead of building it |

### Console settings

**Settings → Console** changes what the system software reads from the settings files in the console storage
(`slc/proc/prefs`): language, country, initial setup, parental controls and the GamePad's rumble
setting.

- It writes nothing while a game runs.
- It copies each file to `backups/console/` before it changes.
- A reset starts again from the dump's files.

### `scripts/setup.sh`

| Use | Command or setting |
|---|---|
| Pull fresh dumps from a live console, with [cafe-debug](#pull-from-console). It never runs unless you ask for it | `scripts/setup.sh --pull` |
| Download the newest system titles and the firmware body with [your console's keys](getting-started.md#download-with-your-consoles-keys) first. A new dump also needs `--region` | `scripts/setup.sh --otp <otp.bin>` |
| Name the console, if it needs an address | `--console <address>` |
| Build only some titles, or keep the sources and object files for incremental rebuilds | `SETUP_ARGS="--title menu --keep-build"` with `make system`, or call `scripts/setup.sh` directly |
| Build exactly the named parts, repeating the option as needed | `--part <name>` for `iosu`, `root` or a system app. Use it on its own, without `--title`, `--only` or `--skip` |
| Rebuild the installed HOME Menu without a dump | `scripts/setup.sh --part hbm` |
| Leave a part as it is (`iosu`, `root`, `menu` or another title) | `--skip <name>` |

After each part it checks that a usable build is there, new or kept from before, and stops if not.

## Settings

The Settings page of Cafe has seven sections. Most apply at once. The engine settings in Advanced,
the output device and the shader arithmetic apply the next time a game starts. Vsync
needs Cafe itself to restart, which it offers, as does every one of these when Cafe boots one game
directly. The settings are stored in `~/.config/cafe`.

| Section | Holds |
|---|---|
| Display | Fullscreen, where the GamePad screen goes (beside the TV, hidden or in its own window), and the picture's scaling filter, anti-aliasing, sharpening, brightness, contrast and saturation ([graphics](graphics.md#output-scaling)) |
| Graphics | Renderer mode, internal resolution, anisotropic filtering, Vsync, the [performance overlay](#performance-overlay), exact multiply-add ([graphics](graphics.md#multiply-add-rounding)) and Fast shader math ([graphics](graphics.md#hacks)) |
| Audio | Volumes, muting and the [output choices](#audio) |
| Controls | The connected controllers with a live view, button bindings, stick and trigger tuning and vibration strength for each model, setup of unknown controllers, motion input, the mouse stylus and keyboard bindings ([window and input](runtime.md#window-and-input)) |
| Appearance | Light or Dark, the accent color (a preset, a custom color or its hex code), the corners, whether the game pauses while the menu is open, and the menu hint at launch |
| Console | The console's language, country, initial setup, parental controls and GamePad rumble |
| Advanced | Compatibility mode, shader waiting, GPU texture conversion, the games' own internet access (off by default), running games without [isolation](runtime.md#isolation), traces for bug reports, the wireframe and draw mask [debug views](graphics.md#debug-views), [Discord Rich Presence](#discord-rich-presence) and the shader cache |

### Options for one game

**Options** in a game's settings gives that game its own value for the renderer mode, internal resolution, Compatibility mode,
exact multiply-add, Fast shader math, the GamePad screen or motion input. Everything else is the same for every game.

- **Shared**, the first choice of each, follows Settings. **Share all** goes back to it for every option.
- Another choice stays when Settings changes, also if both are the same at first.
- Compatibility mode and the two shader options apply the next time the game starts, the others at once.
- While a game with its own value runs, that setting in Settings says so.
- If a running title starts another, as the HOME Menu does, the options that apply at once follow the new title. The others stay
  those of the title that Cafe started.
- For a title given on the command line, Compatibility mode and the shader options are always those of Settings.

## Performance overlay

Show the overlay in either of two ways:

- Press **F3** while a game runs in the Cafe window.
- Turn on **Settings → Graphics → Performance overlay**.

It samples guest GX2 swaps every half second. FPS, frame time and the percentiles describe guest
rendering, independent of the window's refresh rate. The overlay does not measure when a frame
reaches the display.

While it is on, the same page chooses what the overlay shows and which corner it sits in. By default it shows
FPS, average and longest frame time, the frame time graph and the details.

| Item | Shows |
| --- | --- |
| FPS | Frames per second over the sample |
| Frame time | Average and longest time between swaps over the sample |
| 1% low | The 99th percentile frame time (nearest rank) over the last 120 swaps, and the frame rate it equals. Off by default |
| Frame time graph | The time of each of the last 120 swaps |
| GPU time | Average GPU time per frame, summed over the command buffers the frame submitted, from timestamp queries. Off by default |
| Details | Draw calls, transfers, shader and pipeline activity and the output size |

GPU time notes:

- It is counted in the frame that harvests the result, so it can trail by a frame.
- It shows a dash when the device has no timestamps or `RECOMP_VK_DISABLE_OPTIONAL=1` is set.
- Showing the overlay for the first time starts the GPU timestamp queries, which then run until the
  title exits.

### Details rows

These are averages per frame:

- Draw count
- Draw-thread CPU time
- Elapsed draw time
- Recorder waits
- Readback waits
- Submission count

These timings can overlap. They measure host work and waits, not GPU execution time. The last row
counts new shader stages, pipelines and deferred draws over the sampling interval. For per-frame
logs, set `RECOMP_LATTE_FRAME_STATS=1`.

## Audio

**Settings → Audio** has the volumes (master, TV and GamePad), the muting options, and these output
choices:

| Setting | Effect |
|---|---|
| Latency | How much mixed audio waits in the output queue. See the table below. Applies at once |
| Resampling | How a voice without an explicit AX SRC type is interpolated. Console (the default) uses the Wii U's first four-tap filter bank; Linear and Cubic override untyped voices. Voices that call `AXSetVoiceSrcType` always use the requested AX mode. Applies at once |
| Play audio on | The TV's mix, the GamePad's mix or the average of both (the default). With both, a sound that only one device plays comes out at half its level. Applies at once |
| Output device | Part of a playback device's name, in any case. Empty uses the system default, as does a name that matches nothing. The log lists the names the host finds when it opens audio. Applies the next time a game starts |

Latency levels:

| Level | Queued audio |
|---|---|
| Low | 25 ms, or 20 ms plus one device buffer, whichever is more |
| Normal (the default) | 50 ms, or 45 ms plus one device buffer |
| High | 100 ms, or 95 ms plus one device buffer |

Low answers sooner and can crackle when the host stalls. High survives stalls at the cost of delay.

`RECOMP_AUDIO_LATENCY`, `RECOMP_AUDIO_RESAMPLER`, `RECOMP_AUDIO_DEVICE` and `RECOMP_AUDIO_OUTPUT`
set the same choices from the environment and win over the settings
([environment](environment.md)).

## Discord Rich Presence

Sharing is off by default. To turn it on, open **Settings → Advanced → Discord Rich Presence** and
enable **Share activity**.

Cafe uses its own built-in application ID, so no setup in the Discord Developer Portal, token or
client secret is needed.

Cafe connects to the local Discord desktop client and retries if it is closed.

| State | Shown |
|---|---|
| Until the first frame | "Browsing the library" |
| After the first frame | The running game's name and elapsed play time |
| The guest switches titles, for example from HOME Menu | The name follows within a few seconds |
| The game ends | "Browsing the library" |
| **Share activity** turned off | Disconnects immediately |

Discord shows the game's Wii U icon with a small Cafe badge when the title ID is in the
[WiiUPresence-Icons collection](https://github.com/gamalamzizz-dev/WiiUPresence-Icons/tree/363f357397b7/icons).
The library and unlisted titles use the Cafe icon. Discord loads the images from GitHub. The game
icon URL includes the title ID. Cafe never uploads your local icons or screenshots.

## Command-line tools

On Linux, `make services` builds the command line and console services without Qt Quick.
Use `make host` to build Cafe for running games. Use `make recompiler` alone for compilation with
`--no-host`. A source build puts the command in `target/release/rpxrecomp`. The AppImage bundles
Cafe, console services and the compiler.

Run the following from a checkout with your own [inputs](#inputs). For other locations, pass
`--dumps` and `--fw` to `setup`. Set `RECOMP_NAND` to use another console across commands.

```sh
tool=target/release/rpxrecomp
"$tool" setup
"$tool" title import "/path/to/Game Folder"
"$tool" title list --json
"$tool" console status
```

`setup` uses the [setup script](#scriptssetupsh) and keeps the installed host. `title import`
installs a game, update or DLC. It builds the game when one is available and leaves an update
waiting if its game is missing. A failed build leaves the installed copy in place. To retry,
use the 16-digit game ID from `title list`, for example `0005000012345678`.

```sh
"$tool" title build 0005000012345678
"$tool" console backup 0005000012345678 "My game"
"$tool" console mods list 0005000012345678
"$tool" run build/recomp/bundles/0005000012345678
```

`title build` uses the installed update and enabled code mods. `--out` on `setup`, `title import`
and `title build` names the build root, which holds `iosu`, `root` and `bundles`. It differs from
`-o` on a raw RPX build, which names one bundle. The source build defaults to `build/recomp`.
For a custom source build, use `make OUT=/path/to/build host` and set
`CAFE_BUILD_ROOT=/path/to/build` for the CLI and Cafe to use the same helpers and bundles.
`title list` prints one ID per line. With `--json` it includes names, product codes, update
versions and DLC presence.

`run` starts Cafe with the named bundle. Without a bundle it runs `cafe --boot` to start the system
directly. Set `SDL_VIDEO_DRIVER=offscreen` for a windowless run. To prepare shaders separately,
use `run --prepare-shaders <bundle> [workers]`.

### Console commands

`rpxrecomp console --help` lists commands. Successful queries and changes write JSON to standard
output. Errors go to standard error and return a nonzero status.

| Command after `console` | Operation |
|---|---|
| `status` | Check storage and firmware, and list installed and buildable system apps |
| `settings [key value]` | Read settings or set one integer value. Keys are `language`, `country`, `setupDone`, `parental` and `rumble` |
| `backup [title-id [label]]` | Archive one title's saves or all saves. Use `rpxrecomp nand backups` and `nand restore-save` to inspect and restore archives |
| `mods list [title-id]` | Inspect mods, warnings, presets and games that need recompilation |
| `mods import <folder> [title-id]` | Install a local mod or graphic pack |
| `mods enable <id>`, `mods disable <id>`, `mods remove <id>` | Change the installed mod by ID. Enabling a native plugin requires explicit consent with `--agree-plugin <pluginHash>` from the listing |
| `mods choose <id> [option preset]` | Choose a preset using the option and preset numbers, or omit both to restore defaults |
| `cache [clear]` | Measure or clear the default shader cache. A custom cache is left alone |

For installation alone, `rpxrecomp nand install <folder> [<nand>] --json` returns a version 1
report with `id`, `name` and `action` (`installed`, `replaced` or `unchanged`). The optional `game`
field names the game to compile. IDs are lowercase hexadecimal strings with 16 digits.

### Downloads from Nintendo's server

`rpxrecomp nus` downloads titles from Nintendo's update server and decrypts them with an OTP dump
([guide](getting-started.md#download-with-your-consoles-keys)).

| Command after `nus` | Operation |
|---|---|
| `system --otp <file> --to <dump>` | Bring the system titles in a dump to the newest version and write the firmware body |
| `title <title-id> --otp <file> --to <dir>` | Download one title to `<dir>/<high>/<low>` |
| `newest <title-id>` | Print the newest version of a title and its size in bytes, or `none`. Needs no keys |
| `update <game-id> --otp <file> [--nand <dir>]` | Install the newest update of a game that is in the console storage, with the ticket that the server gives everyone for it. The game then needs compiling again. `--json` prints the result like `nand install --json` |

| Option | Meaning |
|---|---|
| `--region jpn\|usa\|eur` | Region of the system titles. Defaults to that of the only Wii U Menu in the dump, and has to match it |
| `--settings <dump>` | Copy `system/config`, `system/rights` and `system/proc/prefs` from another dump first, in place of those in `--to`. Neither folder can be inside the other, `--to` must not have links in the places that are written, and `otp.bin` must not be in the folders that are copied or replaced |
| `--fw <file>` | Where the firmware body goes. Defaults to `fw-body.bin` in the dump. Another file there is never replaced |
| `--server <url>` | Another server with the same files, such as a local mirror. Only `http://` |

- **Trust:** the server has no TLS. The metadata has to carry Nintendo's signature, and every byte that is written
  has to match the hashes in it. A title is put in place only when it is complete,
  and never replaces a newer version.
- **Repeat runs:** a title of the newest version is skipped if all its files have the right size. Their contents are
  not compared.
- **Console storage:** `rpxrecomp nand upgrade --from <dump>` adds missing files but does not replace a title by a newer
  version. Reset the storage on the Storage page for that.
- **Failures:** if the first title, the OS title, fails, `system` stops, since wrong keys or no network would fail
  every other one too. After that it goes on with the other titles, names those that failed and returns a
  nonzero status.

## Using `rpxrecomp` by hand

Run it inside `scripts/shell.sh` (or `make shell`).

```sh
# Build one title directory
target/release/rpxrecomp build/dumps/console/storage_mlc01/sys/title/00050010/10047100 \
    -o build/recomp/bundles/set --nand
build/recomp/bundles/set/set

# Without -o it goes to the cache, and appears in Cafe's library
target/release/rpxrecomp ~/.local/share/rpxrecomp/nand/mlc/usr/title/00050000/1010ec00

# A bare RPX works too, and builds unless you pass --no-build
target/release/rpxrecomp path/to/title.rpx -o build/recomp/title
build/recomp/title/app

# Print the checksum Cemu's graphic packs name in moduleMatches, for each module
target/release/rpxrecomp checksum path/to/title.rpx

# Print the program that a title's build is made from: its one .rpx, or the one its cos.xml names
target/release/rpxrecomp program path/to/title

# Print what a mod's mod.toml says, as the recompiler reads it, and check its patch files
target/release/rpxrecomp mod path/to/mod
```

### What a bundle holds

| Path | Contents |
|---|---|
| `set.so` | The recompiled program, named after the RPX, with the title ID compiled in. A space or other character that make or the shell could act on is written as `_` and its hex code, as in `My_20Game.so` |
| `set.sources` | The SHA-256 and path of each RPX and RPL the bundle was built from |
| `set` | Launcher script: `build/recomp/host/cafe <bundle>/set.so` |
| `vol` | Per-bundle copy of `/vol`. Left out with `--nand` |
| `build` | A list of the files the recompiler made, so it never replaces others. With `--keep-build`, also the generated LLVM IR, objects and Makefile |

Cafe is built by `runtime/host.mk` in `build/recomp/host` (or `HOST=...`). It accepts a bundle directory or a `.so`.

### Where bundles go

Cafe lists the bundles in `bundles` beside its own folder, then the ones in the cache:

- Without `-o`, a build goes to `$XDG_CACHE_HOME/rpxrecomp/programs` (or `~/.cache/rpxrecomp/programs`).
- Each title has one entry there, which its next build replaces, whatever the options. A bare RPX has one
  entry per path.
- Cached titles always run on the virtual NAND, as with `--nand`, so deleting the cache loses no saves.
- A title in both places runs its newer build.
- `RECOMP_BUNDLES` replaces both places.

Generated sources are compiled in a private directory inside the output and removed when the build
ends, fails or is interrupted. The bundle there changes only when a build succeeds.

For a Linux game build, Cafe and the CLI keep up to 1 GiB of compiled objects in
`$XDG_CACHE_HOME/rpxrecomp/objects` (or `~/.cache/rpxrecomp/objects`), shared across builds of
the same game. They regenerate the sources with the current updates and mods, verify each matching
object against its checksum and link a fresh bundle. The build record (`*.so.build.json`) reports
`objects_reused` when the cache was used. A new recompiler, ABI, compiler or build flags can force
a full rebuild. Set `RECOMP_NO_CACHE=1` to skip reuse. The cache is disposable and contains compiled
game code. Keep it private. Windows and `--keep-build` builds use their existing build directories
without this cache.

Cafe skips a bundle that was built for another version of the runtime or without the console's
`coreinit.rpl`, and one it cannot load. The log says why, and the Storage page offers a rebuild.

### Original files

A bundle holds no data from the title, only the SHA-256 of each RPX and RPL. The host reads the data
from the original files each time the program starts, and uses a file only if its hash matches.
It looks in this order:

1. `RECOMP_DUMP_DIR` (a title directory or its `code`), then `RECOMP_SYSTEM_LIBS` (the OS title's `code`)
2. the paths in `<name>.sources`
3. the NAND: the title's update, the title, then the OS title
4. `vol/code` and `code` in the bundle or its parent directory, then the bundle itself

Installed titles run without the dump. Cafe can also recompile `root` from `slc/title` and system apps
from `mlc/sys/title` in the NAND. If no file matches at launch, the program stops and names the module.
The library still opens.

`iosu.so` needs the decrypted `fw.img` body in the same way, from `RECOMP_FW_IMG`, `RECOMP_DUMP_DIR`,
`iosu.sources` or `fw-body.bin` beside it. The system titles in the NAND have only the encrypted `fw.img`. Cafe
passes the file chosen on the Storage page as `RECOMP_FW_IMG`. Without that file it passes its own copy,
`firmware/fw-body.bin` in the NAND, unless `FW_BODY` is set.

### CPU levels

The generated code is built for the highest x86-64 level the building CPU runs:

| Level | Features |
|---|---|
| `x86-64-v3` | AVX2, FMA |
| `x86-64-v2` | |
| Baseline | |

- Every level gives the same results.
- `cafe` is built for the same level and does not run on a CPU that lacks it.
- To build `cafe` and bundles for another machine, set `MARCH`, for example `MARCH=-march=x86-64 make system`
  for any x86-64 CPU.
- The host refuses to load a program built for a level its CPU lacks.

On arm64 Linux, including the Steam Frame:

- The host and bundles use `-march=armv8-a+lse` when the build CPU supports Large System Extensions
  (LSE). The host adds `+rcpc` when the CPU also supports LRCPC, which has faster acquire loads.
- Otherwise bundles use `-march=armv8-a` and the host uses the compiler default.
- For machines without LSE, build both from scratch with `MARCH=-march=armv8-a`.
- Set `MARCH=` to use compiler defaults for both.

### Title directories

- **Title ID.** It comes from `code/app.xml`, or from the directory path (`<high>/<low>`).
- **Storage root.** The directory four levels above the title, the one that holds `sys/title`.
  `--storage <dir>` names another.
- **Title libraries.** The title's own `.rpl` files are recompiled with the program. The exception is
  the OS title, whose `.rpl` files are the system libraries the runtime implements.
- **Console libraries.** A build takes `coreinit.rpl` from the OS title's `code` directory, and for
  a title that uses GX2 also `gx2.rpl` and `tcl.rpl`. It stops with a message if one is missing.
- **Keyboard libraries.** `erreula.rpl`, `swkbd.rpl` and `nsyskbd.rpl` come from the OS title's `code`
  directory. The build looks in the storage, then beside it on the system volume (`system` in the
  dumps, `slc` in a virtual NAND). `--system-libs <dir>` names another place.
- **Other OS libraries.** Other libraries from there are recompiled when the title uses them, if they
  are PowerPC code over coreinit or send their IOSU requests to devices the runtime emulates
  (`proc_ui`, `sysapp`, `nn_act` and the rest of the list in `src/title.rs`). These include the
  libraries for saves, temporary files, NFC, USB HID, network sockets, curl and Wii compatibility.
  Network and device availability still depend on the emulated IOSU services.
- **Sound.** `snd_user.rpl` supplies the AXFX effects and uses the host's AX mixer for `snd_core`
  imports. Titles importing GamePad virtual surround use the `DRCVS_` functions from `snd_core.rpl`
  alongside that mixer.
- **`vol` without `--nand`.** An existing `vol` is kept, because the program writes its saves there.
  Delete it to copy fresh data. On btrfs and XFS the copies share data with the dump.
- **Rebuilds.** With `--keep-build` and `-o`, generated LLVM IR, objects and the Makefile stay in the
  output, so the next build can recompile only changed objects. Linux game builds also reuse verified
  objects from the shared cache described above. `--no-build` stops before `make`.

### Homebrew

Build a standalone devkitPPC or wut RPX into its own bundle directory.

- The build takes the dumped `coreinit.rpl`, and for a program that uses GX2 also `gx2.rpl` and
  `tcl.rpl`, from the `--system-libs` directory, or else from the RPX's own.
- A program that uses `nn_save` needs `nn_save.rpl` [listed after it](#libraries-loaded-at-run-time).

```sh
target/release/rpxrecomp demo.rpx \
    --system-libs build/dumps/console/system/title/00050010/1000400a/code \
    -o build/recomp/bundles/demo
build/recomp/host/cafe build/recomp/bundles/demo
```

Opening Cafe without arguments also lists these bundles by RPX name. Each starts directly
without a NAND title installation, root or IOSU. Without IOSU, a program cannot read console settings
such as the language, or turn off screen dimming and auto power-down.

List extra RPLs after the RPX as described in
[Libraries loaded at run time](#libraries-loaded-at-run-time).

#### Homebrew tests

`cargo test --test homebrew` builds and analyzes the fixtures when devkitPPC, wut and
`elf2rpl` are available. Otherwise the test skips.

With `DEVKITPRO` set and the toolchain on your PATH, run the test and build runnable copies of the
fixtures with:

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

- Each library is placed after the previous module.
- Its entry point runs on first load.
- Its exports are found by name.
- A library you leave out resolves to host functions or logging stubs.

## Options

| Option | Effect |
|---|---|
| `--nand` | Leave out `vol`. The title runs on the virtual NAND |
| `--keep-build` | Compile in the output and keep the generated sources and objects. Needs `-o` |
| `--no-host` | Build a PowerPC bundle without building the desktop host |
| `--no-build` | Generate the sources and stop before `make`. Needs `-o` |
| `--storage <dir>` | Storage root, if it is not four levels above the title |
| `--system-libs <dir>` | Where to find the OS title's libraries |
| `--slot root\|master\|hbm\|error\|overlay` | The guest process the program runs as. Default: `root` for `root.rpx`, `master` for everything else. Each slot has its own 4 GiB guest address space at `(slot + 1) << 32`, which the generated code uses as a constant |
| `--trace-pc` | Make the generated code record the guest address of each instruction in the context |
| `--strict` | Fail with a non-zero exit status if any relocations are skipped, branches leave known code, or unsupported instructions are encountered |
| `--process <name> ...` | With `rpxrecomp iosu`: which IOSU processes to build. See [IOSU processes](runtime.md#iosu-processes) |
| `--listing <file>` | With `rpxrecomp iosu`: write the instructions the analysis reached, and build nothing |

`rpxrecomp --help` has the rest.

## Windows

Cafe and bundles cross-compile for Windows x86-64 from Linux. The recompiler and console setup
still run on Linux. Use Nix with `nix-command` enabled, CMake 3.24 or newer, Ninja, Make,
curl, GNU tar and zstd. Packaging also needs Python 3.11 or newer.

`scripts/windows.sh` pairs Nix's Clang and MinGW-w64 UCRT compiler with MSYS2's `ucrt64` libraries.
Clang compiles the bundles (`RPX_TARGET=x86_64-w64-windows-gnu`), and MinGW's GCC builds the host and links.
[tools.nix](../packaging/windows/tools.nix) pins the compilers, pkgconf and Linux Qt tools. Both sides
use Qt 6.12.1 so `qmlcachegen` can compile the interface ahead of time. The first run downloads
the [locked packages](../packaging/windows/ucrt64.lock) into `build/windows/packages` and
checks their SHA-256 sums before unpacking them under `build/windows/sysroot/<lock hash>`.
A changed lock starts a new sysroot. If a cached download fails verification, remove that archive
and retry.

```sh
# The host: build/windows/host/cafe.exe and its import library libcafe.dll.a
scripts/windows.sh make -f $PWD/runtime/host.mk HOST=$PWD/build/windows/host JOBS=8 -j8

# A bundle: recompile without building, then link app.dll against the Windows host
target/release/rpxrecomp demo.rpx \
    --system-libs build/dumps/console/system/title/00050010/1000400a/code \
    -o build/windows/bundles/demo --no-build
scripts/windows.sh make -C build/windows/bundles/demo HOST=$PWD/build/windows/host app.dll

# Run it under Nix's Wine, with the MSYS2 DLLs on its path
scripts/windows.sh wine build/windows/host/cafe.exe build/windows/bundles/demo
```

To test the socket and memory layers on their own, run `platform_test`, which `make -C tests check`
runs on Linux:

```sh
scripts/windows.sh make -C tests BUILD=../build/windows/tests ../build/windows/tests/platform_test.exe
scripts/windows.sh wine build/windows/tests/platform_test.exe
```

### System titles

System titles build the same way:

1. Generate IOSU, root and each title's sources with `--no-build` next to the host, as in
   `build/recomp`.
2. Run `scripts/windows.sh make -C <directory> HOST=$PWD/build/windows/host` in each.

With no argument, `cafe.exe` lists the titles in `bundles` beside its own folder.

### Running under Wine

- Qt's Windows platform plugin calls `WcsCreateIccProfile`, which Wine's `mscms.dll` does not
  implement, so Cafe's window needs a stand-in for it.
- Nix's Wine does not pass `SDL_*` or `QT_*` variables to the program, so
  `SDL_VIDEO_DRIVER=offscreen` has no effect there. For a headless run, use a virtual compositor.

### Running on Windows

For an unsigned test build, run `scripts/windows.sh package` on Linux. It builds Cafe and
`platform_test.exe`, follows the Qt imports and DLL dependencies, and writes these files and
their SHA-256 checksums in `build/windows`:

- `Cafe-x86_64.zip` contains `Cafe/bin/cafe.exe` and `Cafe/bin/platform_test.exe`. Extract the
  whole directory so Qt can find its plugins and QML modules.
- `Cafe-x86_64-setup.exe` installs Cafe for the current user in `%LOCALAPPDATA%\Programs\Cafe`
  by default and adds a Start menu shortcut. Uninstall it through Installed apps. The uninstaller leaves
  added bundles and the NAND, logs and caches under `%LOCALAPPDATA%\rpxrecomp` alone.

Bring Windows bundles built on Linux. Put `bundles`, `root` and `iosu` beside `bin`.
The package does not include the recompiler, console setup tools or any console data.

On a Windows x86-64 PC, run the ZIP's `bin\platform_test.exe` in a terminal and check for
`platform_test: ok`. This exercises Winsock with a full send queue and a nonzero linger time.
Wine accepts the first close, so it cannot verify the Windows retry. Test the installer on a
machine without Qt or MSYS2, open the library, start a title, stop it and start it again. With
`RECOMP_LATTE_FRAME_STATS=1`, check for nonzero `cycles=` values on consecutive frames. Check
Ctrl+Break crash reports for named host frames, then uninstall and verify the user data remains.

What differs from Linux and what is not ported is listed in
[Host platforms](internals.md#host-platforms).
