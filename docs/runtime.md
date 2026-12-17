# Runtime reference

## Virtual NAND

One tree can hold the storage of every title instead of a `vol` per bundle:

```sh
target/debug/rpxrecomp nand init --from build/dumps/console [<nand>]
target/debug/rpxrecomp nand install <title-dir> [<nand>]
target/debug/rpxrecomp nand migrate build/recomp/bundles [<nand>]
target/debug/rpxrecomp nand verify [<nand>]
target/debug/rpxrecomp nand upgrade [--from <dumps>] [<nand>]
```

`<nand>` defaults to `${XDG_DATA_HOME:-$HOME/.local/share}/rpxrecomp/nand`, where the programs
look when neither `RECOMP_NAND` nor `RECOMP_VOL` is set. Saves made there are the only copy.

- `init` needs a directory that holds `storage_mlc01` with `system` beside it. It refuses a directory that is
  not empty. The tree it builds:
  - `mlc` is the MLC: the storage's `sys` and `usr`, and the volume's other directories as the console
    formats them.
  - `slc` is the SLC: the OS title from `system/title`, and `config` and `proc/prefs` from
    `system/config` and `system/proc/prefs`, which hold the console's own settings. The tree is created
    owner-only because of them.
  - `system/rights` becomes `slc/rights`, the ES tickets and certificates MCP requires before it
    launches a title.
  - `slccmpt`, the vWii's SLC, starts empty.
  - `usr/save/system/act` stays empty. FPD creates the first account when it finds none.
  - Each system title whose `meta.xml` declares a common save size gets its `user/common` save
    directory, as an installed title has it.
  - MCP lists a title by its `code/app.xml`, which the dumps leave out of data titles. The EULA title
    (`0005001b/10051000`), whose version the Wii U Menu reads, gets one with its ID and app type and the
    other values zero.
  - Settings missing from the dump (`cafe.xml`, `caffeine.xml`) get the runtime's first-run values.
    `init` sets `cafe.initial_launch` to 0 even on a configured dump. The Menu runs initial setup,
    which can format the virtual NAND and clear preferences and user data. Finish setup before
    migrating saves. Setting 1 starts after the format, and 2 skips setup with the dump's settings
    but without its accounts.
  - `nand.json` records the layout version, the dump and a sha256 of every file seeded.

  Files are copied with shared data where the file system allows.
- `install` adds a decrypted game, update or DLC dump (`code`, `content` and `meta`, with
  `code/app.xml` and, except for DLC, an RPX) to `mlc/usr/title`. `code/title.tmd` is optional. A
  title that is already installed is left as it is.
  Dumps carry no ticket, so it writes one for MCP in `slc/rights/ticket/apps`, at the file ES derives
  from the SHA-1 of the title ID, and adds the title to `slc/rights/sys/title.list`. A ticket the
  NAND has, such as the console's own, is kept. The new one has no signature, title key or console
  ID, which the host accepts while Allow unsigned titles is on; for DLC it includes a v1
  content-index rights section covering the dump's installed packs. `install` records the title's
  files in `nand.json`, and the bundle is built from the installed copy, as in
  [Building and running](usage.md#title-directories). An installed update (`0005000e`) applies to
  the game with the same low ID: the build takes the update's `code` files over the game's, and
  `/vol/content` shows the update's files over the game's, with directories merged, names matched
  ignoring case. DLC (`0005000c`) is installed as its own title. A title that imports `nn_aoc` gets
  the recompiled library, which asks MCP; MCP checks the ticket's content-index rights, links the
  owned packs under an ephemeral directory on the RAM volume and mounts it at `/vol/aoc<title ID>`,
  read-only. MCP lists and opens DLC only for a game whose `meta.xml` names the add-on's unique ID
  (`add_on_unique_id0` and on) and whose `cos.xml` permissions include the AOC capability (`0x80`).
- `migrate` copies saves out of the `vol` directories of the bundles in a directory. It reads
  `storage_mlc01/usr` only and never writes into a bundle. A file the NAND lacks, or still holds
  as seeded, is taken from the bundle with the newest copy. Other differing copies are kept under
  `migrated-conflicts/<bundle>/`. Running it again copies nothing.
- `verify` checks the layout and that no file under `sys/title`, `usr/title` or `slc/title`
  changed or went. Seeded saves and settings may change, as programs write them. It needs the tree
  free of running programs.
- `upgrade` brings a NAND of layout 1 to layout 2: it moves the OS title from `mlc/sys/title` to
  `slc/title`, creates `slccmpt` and writes the fallback `app.xml` if no version title is present.
  The other commands refuse an older layout. On any layout it fills missing `mlc/sys/title` files
  (including the version title `00050010/10041100` and overlay applets' `code/app.xml`) from the
  dump the NAND came from or `--from`, and replaces the synthetic `0005001b/10051000/code/app.xml`
  fallback (app type 0x10000015) with the dump's real one (0x1800001c) once a real version title is
  present, so MCP `GetSystemVersion` and ACP `ACPGetSystemInformation` read `version.bin` cleanly.

Build a title with `--nand` to leave out its `vol`; it then runs on the NAND, whose
`mlc/sys/title/<high>/<low>/content` holds its content.

## Crash reports

When the program faults, aborts, or stops on a fatal error such as `OSPanic`, the runtime prints
the reason with the guest and host call stacks. Host frames in the program's `.so` are named by
the recompiled function they are in (`fn_<guest address>`). It also writes
`recomp-crash-<time>-<pid>.txt`, which adds the guest registers, hex dumps of the stack and of the
memory each register points at (an `OSPanic`'s message and arguments), the last 16 imports the thread
called, and each guest thread's state (running, sleeping, or the mutex, event or queue it waits
on), call stack and last imports. Guest registers are as of the thread's last call into the
runtime, since translated code keeps some in host registers in between. SIGQUIT (`Ctrl+\`, or
`Ctrl+Break` on Windows) writes the same report as `recomp-dump-...` and lets the program continue,
which helps with hangs.

## Tracing intermittent bugs

In Settings → Advanced → Diagnostics, enable **Async import tracing** and restart Cafe.
Launch a title and quit soon after the bug appears. Look for a new `trace-<time>-<pid>`
folder beside the crash reports, usually in `build/run-output`. Turn tracing off and
restart when finished. Each run keeps its own files.

To choose a new trace directory from the command line, run

```sh
RECOMP_TRACE_DIR="build/run-output/splatoon-$(date +%s)" build/recomp/bundles/splatoon/Gambit
```

Keep the whole directory. Start with `frames.csv`, which covers the run even when
the import logs rotate. Each Vulkan flip records time since trace startup (`us`),
frame number, flip interval, CPU and draw time, waits, upload and readback bytes,
shader and pipeline activity, and memory invalidations. Durations ending in `_ns`
are nanoseconds. The first interval is zero. Skip rows marked `after_pause` when
looking for hitches. `gpu_ms` sums completed GPU batches collected at that flip,
which can include work submitted earlier. Zero batches means no timing sample.

The background writer alternates between `0.log.gz` and `1.log.gz` at about
128 MiB of compressed data per file. Use `gzip -cd 0.log.gz | less` to read one.
Check the first timestamps to put the files in order. Each event gives microseconds
since trace startup, the most recent display frame (`f`) and a host thread number
(`t`). Match calls (r3 through r6 and link register) and returns (r3) on the same thread.
The root process keeps a sample of repeated nonblocking receives and yields each
frame. Successful receives stay in the log. The CSV counts omitted empty receives
and yields per flip in `empty_polls` and `yields`.

If the 524,288-event queue fills, the runtime skips events and reports `# dropped`
in the log. The CSV tracks cumulative `dropped_events` and `missed_frames` separately.
Delaying import capture with `RECOMP_TRACE` leaves frame recording enabled from startup.
Normal exit drains both queues. A crash or forced exit can lose the last batch
and leave a partial gzip stream.

## Environment variables

| Variable | Effect |
|---|---|
| `RECOMP_VOL` | Host directory that stands in for `/vol` |
| `RECOMP_NAND` | Host directory of a virtual NAND tree (`mlc`, `slc`, `ram`) that stands in for the console's volumes. The program takes the tree's lock and `ram` is emptied at start. `rpxrecomp nand init` creates one |
| `RECOMP_TRACE` | Trace imported calls and returns to stderr. A value above 1 starts tracing at that display frame |
| `RECOMP_TRACE_DIR` | Enable asynchronous import tracing to a new directory. Combine with `RECOMP_TRACE` to delay capture |
| `RECOMP_TRACE_ASYNC` | Set to `1` to create a trace directory beside the crash reports. An explicit `RECOMP_TRACE_DIR` takes precedence |
| `RECOMP_SUMMARY` | Print call counts per imported function at exit |
| `RECOMP_CRASH_DIR` | Directory for crash reports, the default IOSU log and screenshots (default: `build/run-output` when `build/` exists in the working directory, else `${XDG_STATE_HOME:-$HOME/.local/state}/rpxrecomp/logs`) |
| `RECOMP_SHOT_DIR` | Directory for `RECOMP_GX2_SHOT` screenshots (default: `RECOMP_CRASH_DIR`, `build/run-output` when `build/` exists in the working directory, else `${XDG_STATE_HOME:-$HOME/.local/state}/rpxrecomp/logs`) |
| `RECOMP_TITLE_ID` | Hexadecimal title ID returned by `OSGetTitleID`, instead of the compiled-in one |
| `RECOMP_GX2_LOG` | Log every GX2 command and surface size query |
| `RECOMP_GX2_LISTS` | Log display lists as they are recorded and replayed |
| `RECOMP_GX2_SHOT` | Capture both displays at a flip and exit. Written to `RECOMP_SHOT_DIR` (or the default output directory). For several captures, give increasing frame numbers separated by commas. Intermediate images use `shot_<frame>_tv.png` and `shot_<frame>_drc.png`. The final pair is `shot_tv.png` and `shot_drc.png`. |
| `RECOMP_LATTE_RENDER` | Enabled by default for `--gx2 real` bundles; set to `0` to record Latte CP packets without rendering |
| `RECOMP_LATTE_RENDERER_MODE` | `accurate` (`0`, the default) or `performance` (`1`), overriding the Renderer mode setting. Performance mode enables tighter feedback snapshots, fast cube maps and bounded frame-ahead sync |
| `RECOMP_LATTE_FRAME_AHEAD` | `1` enables bounded frame-ahead GPU submission retirement, `0` disables it, overriding Renderer mode |
| `RECOMP_LATTE_FRAME_STATS` | Log flip interval, CPU, elapsed draw and completed GPU timestamp time (`gpu`), draw counts and new shader stages, programs and pipelines. `deferred` counts draws queued behind compilation. |
| `RECOMP_LATTE_SHADER_TIMES` | Log shaderc time and GLSL byte count once for each newly compiled vertex or fragment module. |
| `RECOMP_LATTE_SYNC_SHADERS` | Set to `1` to wait for shader and pipeline creation at each draw. The default records pending draws in guest order. |
| `RECOMP_LATTE_FAST_MATH` | Set to `1` to multiply with IEEE rules in shaders, as the Fast shader math setting does ([fast shader math](graphics.md#fast-shader-math)) |
| `RECOMP_LATTE_EXACT_MULADD` | Set to `1` to round MULADD and DOT4 in shaders like the console instead of with the driver's multiply-add and dot product, as the Exact multiply-add setting does. It costs 3 to 4 times the GPU time ([multiply-add rounding](graphics.md#multiply-add-rounding)) |
| `RECOMP_LATTE_ANISOTROPY` | Filter mipmapped textures with up to 1, 2, 4, 8 or 16 anisotropic samples, overriding the Anisotropic filtering setting ([anisotropic filtering](graphics.md#anisotropic-filtering)) |
| `RECOMP_LATTE_WIREFRAME` | `1` draws guest triangles as lines, `0` keeps them filled, overriding the Wireframe debug setting ([debug views](graphics.md#debug-views)) |
| `RECOMP_LATTE_FAST_CUBE_MAPS` | `1` turns the Fast cube maps hack on, `0` off, overriding the setting ([hacks](graphics.md#hacks)) |
| `RECOMP_LATTE_MASK_DRAWS` | `<first>[-<last>]`: draw those draws of each frame, counted from 0, without color, overriding the Draw without color debug setting ([debug views](graphics.md#debug-views)) |
| `RECOMP_LATTE_RENDER_SCALE` | Draw guest render targets at 0.5 to 4 times their size, in steps of 0.5, overriding the Internal resolution setting ([internal resolution](graphics.md#internal-resolution)) |
| `RECOMP_OUTPUT_FILTER` | `nearest`, `bilinear`, `sharp-bilinear`, `bicubic` or `fsr`: how the TV and GamePad pictures are scaled to the window, overriding the Scaling setting ([output scaling](graphics.md#output-scaling)) |
| `RECOMP_OUTPUT_AA` | `off` or `fxaa`: anti-aliasing on each picture before scaling, overriding the Anti-aliasing setting ([picture effects](graphics.md#picture-effects)) |
| `RECOMP_OUTPUT_SHARPEN` | 0 (off) to 1: AMD CAS sharpening after scaling, overriding the Sharpening setting |
| `RECOMP_OUTPUT_COLOR` | `brightness,contrast,saturation`, such as `1.1,1,1.2` (0.5 to 1.5, 0.5 to 1.5, 0 to 2; 1 is neutral), overriding the color settings |
| `RECOMP_OUTPUT_HDR` | `off`, `on`, or paper white in nits (80 to 480) with an optional highlight boost (0 to 1), such as `203` or `250,0.5`: HDR output for the `CAFE_UI=sdl` window ([HDR output](graphics.md#hdr-output)) |
| `RECOMP_HOST_WORKERS` | Host threads (0 to 16) that help the drawing thread detile large texture levels, convert depth copies and hash large ranges of guest memory. The default is a quarter of the logical CPUs, from 1 to 4. `0` does all of it on the drawing thread. The output is the same either way |
| `RECOMP_VK_VALIDATION` | Set to `1` to enable Vulkan validation and synchronization validation. |
| `RECOMP_VK_GPU_DETILE` | `1` forces compute GPU detiling wherever supported, `0` forces the CPU reference path and disables GPU-to-GPU texel conversions; unset selects GPU detiling for full slices on discrete GPUs and CPU detiling on shared-memory devices and partial row reloads ([graphics](graphics.md)) |
| `RECOMP_VK_PUSH_DESCRIPTORS` | `0` forces packed bindless texture slots in push constants, `1` requests Vulkan push descriptors when supported; unset defaults to packed slots on RADV and Turnip and push descriptors on other drivers ([graphics](graphics.md)) |
| `RECOMP_VK_PUSH_REGISTERS` | `0` reads direct shader register addresses from stage data, `1` (the default) uses push constants whenever packed texture slots leave those fields free ([graphics](graphics.md)) |
| `RECOMP_VK_HIDE` | Extensions, features and `Vulkan1.3` for device selection to treat as absent, to test the fallbacks ([requirements](graphics.md#testing-the-fallbacks)) |
| `RECOMP_TAP` | `x,y,frame`: hold the stylus at that GamePad pixel for a few frames from that frame. Separate several with `;` |
| `RECOMP_PRESS` | `buttons,frame`: hold the GamePad buttons (hexadecimal `VPAD` mask, `8000` is A) for a few frames from that frame. Separate several with `;` |
| `RECOMP_STICKS` | Set both sticks with `frame,leftX,leftY,rightX,rightY`. Each axis ranges from -1 to 1, positive right and up. The values hold until the next entry |
| `RECOMP_MOTION` | Set GamePad motion with `frame,pitch,yaw,roll` in degrees. The first entry sets the starting pose. Later entries interpolate rotation at 60 frames per second |
| `RECOMP_AUDIO_DUMP` | File to also write the mixed audio into (raw 16-bit stereo, 48 kHz) |
| `RECOMP_AUDIO_AUX_RMS` | Log the foreground title's aux return RMS and the RMS change made by its callbacks, both after return gain and in 16-bit PCM units |
| `RECOMP_AUDIO_DEVICE` | `tv` or `drc` to hear one device's mix, `both` (the default) to sum them. Overrides the Play setting ([audio](usage.md#audio)) |
| `RECOMP_AUDIO_LATENCY` | `low`, `normal` or `high`: how much mixed audio waits in the output queue. Overrides the Latency setting |
| `RECOMP_AUDIO_RESAMPLER` | `linear` or `cubic`: how voices are interpolated to the renderer's rate. Overrides the Resampling setting |
| `RECOMP_AUDIO_OUTPUT` | Part of the name of the playback device to use, in any case. The host logs the names it finds when it opens audio. With no match it uses the system default |
| `RECOMP_SYSCONFIG` | `name=b0,b1,...[;name=...]`: the bytes a system configuration item reads as, in stored order, for this run only. Nothing of it is saved, and a write by the program replaces it. It applies to `runtime/ucdb.cpp`, not to AUXIL's `/dev/usr_cfg` |
| `RECOMP_SYSCONFIG_LOG` | Log each system configuration item the program reads or writes |
| `RECOMP_KERNEL_LOG` | Log each system call of the recompiled coreinit with its arguments and results, kernel messages and rendezvous arrivals |
| `RECOMP_COLD_BOOT` | `1` tells root the console was powered on (cold boot) rather than restarted (warm boot, the default). Root draws its splash either way |
| `RECOMP_FRAME_CLOCK` | `1` (or a Unix timestamp `>= 946684800`) starts guest calendar time at a fixed RTC epoch (`2026-01-01 12:00:00 UTC` by default) and advances guest time from the rendered frame count at 60 Hz instead of wall time, so slower boots and shader compiles reach each capture frame at the same guest time. Also defaults `RECOMP_LOAD_DELAY` to `0` unless set explicitly |
| `RECOMP_PPC_LOG` | File for the PowerPC side's system log (`OSReport` and the kernel's messages); default stdout, `-` for stderr |
| `RECOMP_IOSU` | The `iosu.so` from `rpxrecomp iosu` whose processes to run, instead of `iosu/iosu.so` beside the host program's directory ([IOSU processes](#iosu-processes)) |
| `RECOMP_IOSU_LOG` | File for the IOSU processes' system log, each line tagged with the process; default `iosu-<host pid>.log` in `RECOMP_CRASH_DIR` (or `build/run-output` / `$XDG_STATE_HOME/rpxrecomp/logs`), `-` for stderr |
| `RECOMP_IOSU_TRACE` | Log every IOSU system call with its arguments and result |
| `RECOMP_ALLOW_UNSIGNED` | Accept ES tickets and title metadata whose signatures do not verify (default `1`). Set to `0` to verify them. |
| `RECOMP_NETWORK` | Set to `0` to keep titles offline: connecting, sending to an address, DNS lookups and listening fail with "network unreachable", so TLS connections fail too, and `nn_ac` does not connect. On by default |
| `RECOMP_NSSL_VERIFY` | Set to `0` to accept any TLS server certificate. By default a server must chain to a certificate the title added, as on the console |
| `RECOMP_NET_LOG` | Log socket commands, connections, DNS lookups and TLS handshakes |
| `VK_DRIVER_FILES` | Select the Vulkan ICD manifest for the host. |
| `SDL_VIDEODRIVER=offscreen` | Run without a window, for screenshots |
| `SDL_AUDIODRIVER=dummy` | Run without an audio device |

## Window and input

The TV and GamePad pictures share the same width and keep their aspect ratios. Drag the
window edges to change the layout. The pictures sit side by side in a wide window and stack
when that gives them more room.

Input: the mouse over the GamePad picture is the stylus (hold the left button to touch). Arrow
keys are the +Control Pad, Z/X/A/S are A/B/X/Y, Q/W are L/R, Enter is + and Backspace is -. With the
application window, Settings → Controls → Keyboard rebinds each button (and ZL and ZR, which start
unbound); the bare SDL window keeps these keys.

Controllers: SDL3 gamepads are opened as they connect and closed as they leave
(`runtime/display_gamepad.h`), and several act as one. Face buttons follow the letters on the
controller (A is A on an Xbox and a Switch controller; PlayStation Cross, Circle, Square and Triangle
are A, B, X and Y), the D-pad is the +Control Pad, the shoulder buttons are L and R, the triggers are
ZL and ZR, Start and Back are + and -, the stick clicks are the stick clicks, and the sticks report
their travel after a radial dead zone (10% by default) together with the console's stick direction
buttons. Settings → Controls changes the dead zone, the trigger press point, whether the face buttons
follow letters or positions (east is A, south is B, north is X, west is Y), and swaps or inverts the
sticks for the guest only, so the menu keeps its own stick. HOME is
the Misc1 button (Share, Capture) or Back and Start together. Controller and keyboard buttons
are tracked separately so either can hold a button. Only the GamePad exists, so `KPADReadEx`
still reports no controller.

Settings → Controls → Motion input defaults to Auto. The first SDL gamepad with a working gyro
supplies motion, including its accelerometer when available. Cafe uses the controller's initial
pitch as neutral, so hold it comfortably when starting a game. Without a gyro, hold the right mouse
button and drag over a guest view to aim. Mouse forces that behavior even with a gyro connected.
Stick uses the right stick for motion and keeps its guest axes centered. Off holds the virtual
GamePad still. The left mouse button remains available for the stylus.

Vibration: `VPADControlMotor` plays the program's pattern (one bit per 1/60 s, high bit first, played
once) on every connected controller with rumble, but only while the guest has the input. `VPADStopMotor`
ends it. The pattern's bit rate is assumed, and the console's vibration setting is not consulted.
The Steam Controller needs no setup: SDL opens it as a gamepad with its gyro, accelerometer and rumble.

For scripted runs, separate entries with `;` in increasing frame order. Each script takes over
its input from its first frame through the end of the run. Motion starts relative to the holding
pose (screen raised 35 degrees). Positive pitch aims up, positive yaw turns right, and positive
roll rotates clockwise. The angles accumulate about the pad's local axes. After the last entry
the pad stays in position with zero angular velocity. For example, walk forward for 90 frames,
tilt up 12 degrees over half a second and press ZR at frame 150 with

```sh
RECOMP_STICKS='100,0,1,0,0;190,0,0,0,0' \
RECOMP_MOTION='120,0,0,0;150,12,0,0' \
RECOMP_PRESS='0040,150' build/recomp/host/cafe build/recomp/bundles/example
```

Qt does not see SDL's events. In Qt mode, a thread of the host reads the controllers and asks
`cafe_ui_input_target` where they go: to the guest while a view of it has the keyboard focus (written
straight into `g_input`), to the menu while the window is active and the menu has the focus, and nowhere
while no window is active. For the menu the host calls `cafe_ui_key`, which delivers a `Qt::Key` event
to the window like a keyboard key: the D-pad and the left stick are the arrow keys (they repeat while
held), A is Return, B is Back, L and R are Page Up and Page Down (previous and next tab), and the
Guide button (or both stick clicks together, where the platform reserves Guide) is Escape, which
opens and closes the menu over a running title. Back steps from the
page's controls to the tab bar and from there closes the menu. A button held when the guest gets the
controller back, such as the B that closed the menu, stays unpressed until released. In SDL mode the
main loop handles the same events and drives the guest only while the SDL window has the
focus.

The host program's main thread owns the window (`runtime/gx2_vk_host.cpp`). It pumps the window's
events and presents the scan buffers that the program's drawing thread fills with
`GX2CopyColorBufferToScanBuffer` and flips with `GX2SwapScanBuffers`. The guest program runs on other
threads. Closing the window, SIGINT and SIGTERM end the run with exit status 0. On a user quit,
the host resumes a paused guest and gives the foreground title up to two seconds to exit.
As on power-off, the kernel sends EXIT. Coreinit normally holds it until the title releases the
foreground for shutdown, then delivers it to ProcUI so the title can finish saving. The host
does not start another title. A completed `RECOMP_GX2_SHOT` capture still stops immediately.

The Qt Quick interface in `ui/` is compiled into `cafe`. It uses the host's Vulkan device and
graphics queue. The host composes the scan buffers into a texture for Qt, which holds the queue
lock throughout its frame so submissions never overlap. Escape opens the menu over the guest and,
by default (**Settings → Appearance → Pause while the menu is open**), pauses the guest on the host
side: PowerPC threads park at their next runtime or interrupt check, guest time (`os_ticks`) and
IOSU timers freeze, and SDL audio streams pause in place so resuming continues without audio or
timing jumps. This is a host pause, not a HOME ProcUI foreground release, so it takes effect at once on every
title, loading screens and titles that disable the HOME button included.
`CAFE_UI=sdl` selects a bare SDL window. `SDL_VIDEO_DRIVER=offscreen` runs without a window.

Started without arguments in a window, the host first shows the library: the titles found in the bundles
with their `meta.xml` names and `meta/iconTex.tga` icons (`ui/titles.cpp`). Launching one runs the whole
system in a child process, so the window stays open and never changes. The child has no window: it composes the
picture the window asks for, sends it as pixels over a local socket (`ui/remote.cpp`), and takes the window's input
and settings from the same socket. Stop, or the window's close button while a title runs, ends the child and
returns to the library, and a crash does the same with an error dialog and the runtime log. For a direct boot, Stop
and the close button exit. The UI reaches the host through the
`CafeUiHost` table in `ui/cafe_ui.h` (`launch`, `stop`, `restart`, `setting`): the `setting` keys
(volume per device, GamePad placement, layout, order and size, scaling filter, internal resolution,
controller tuning, key bindings and the stylus, all listed in the header) take effect immediately and are stored in
`~/.config/cafe` by the UI, which sends them all at start. Settings → Advanced holds the engine
settings that are read once, at start: compatibility mode (`RECOMP_VK_DISABLE_OPTIONAL`), waiting for
shaders (`RECOMP_LATTE_SYNC_SHADERS`), GPU texture decoding (`RECOMP_VK_GPU_DETILE`), unsigned
titles (`RECOMP_ALLOW_UNSIGNED`) and internet access (`RECOMP_NETWORK`). At
startup, the host asks `cafe_ui_environment` for the variables a non-default choice stands for and
sets those not already in its environment, so a variable set by hand wins. `restart` re-executes the host
with its own arguments, and Clear shader cache deletes `~/.cache/rpxrecomp/latte/vulkan` (not a
directory moved with `RECOMP_LATTE_CACHE_DIR`). The NAND page runs `rpxrecomp nand verify|init` and checks the
NAND lock before resetting. Reset moves the existing tree to a sibling named `nand.backup <date> <time>`
before creating a fresh NAND. Pull and Build run `scripts/setup.sh` in their own process group,
which Cancel stops. The Logs page shows stderr.

Settings → Display → Placement puts the GamePad screen in the window beside the TV, hides it, or shows it
in a window of its own. The second window is another `QQuickView` of the library on the same engine,
VkDevice and queue, so Qt owns its swapchain, resizing and pixel density and the host needs no second
surface. Each `GuestView` tells the host which screens it shows (`CafeUiScreens`): the main window's
asks for both, and the host leaves the GamePad out of that picture unless the placement is "In window";
the GamePad's window asks for the GamePad alone, which the host always composes. The host keeps one
ring of images and one `ScreenLayout` per set of screens, and `pointer` maps a touch with the layout of
the view's own screens, so the stylus works in either window. Closing the GamePad's window sets the
placement to Hidden; quitting does not change it. The layout setting (Automatic, Side by side, Stacked)
applies only to the in-window placement. The SDL fallback window has no settings and keeps the GamePad
beside the TV.

The menu's typeface is Fira Sans (regular, medium and semibold, SIL Open Font License 1.1, text in
`ui/fonts/OFL.txt`). The files are compiled into the executable's resources and loaded with `QFontDatabase`
at startup, so a machine without Fira Sans draws the same text; the Logs page keeps the system monospace.

When another process takes the foreground, the window keeps the last frame until the new owner flips a
frame it copied to a scan buffer. A process that gives up the foreground saves the frame it shows, as
GX2's foreground release does, and the next process reads it with `GX2GetLastFrame`: the HOME Menu draws
over the title it covers, and a title that fades in starts from the previous screen.

## Storage and `/vol`

The program takes its storage from `RECOMP_NAND`, else `RECOMP_VOL`, else the user's NAND at
`${XDG_DATA_HOME:-$HOME/.local/share}/rpxrecomp/nand` if that directory exists, else `vol` beside the program's `.so`.

The `/vol` directory needs the title's files. A title build copies them; System Settings reads these:

| Guest path | Contents |
|---|---|
| `/vol/content` | The title's own `content` directory |
| `/vol/shared_fonts` | A copy of the four `Cafe*.ttf` system fonts that the runtime no longer reads: it takes them from `sys/title/0005001b/10042400/content` of the storage |
| `/vol/storage_mlc01` | System storage: `sys/title/0005001b/10050000`, `10051000` (error dialogs), `10052000` and `10056000` (Mii resources), and the Mii database in `usr/save/00050010/1004a100/user/common/db`. The program may write under `usr`, so give it a copy |

Paths ignore case, may not contain `..`, and must lie under `/vol`. A relative path starts in the
client's working directory, which is `/` until the program changes it. Writes fail with a permission error under `/vol/content`
and under `sys/title` and `usr/title` of the storage. With `RECOMP_NAND`, `/vol/content` is the
content directory of the running title's entry in `mlc/sys/title` or `mlc/usr/title`,
`/vol/storage_mlc01` is `mlc` and `/vol/storage_slc01` is `slc`. IOSU processes also see the system
volumes as MCP binds them: `/vol/system` and `/vol/system_slc` are `slc`, `/vol/system_ram` is `ram`,
`/vol/compat_slc` is `slccmpt`, and `/vol/sys/proc` (or `proc_slc`) and `/vol/sys/proc_ram` are the `proc`
directories of `slc` and `ram`.
No other paths exist.
`/vol/save/common` and `/vol/save/<persistent id>` are the running title's save directories.
The router is `runtime/nand.cpp`; `make -C tests check` runs its host tests and those of the IOS
layer, the kernel stand-in and the window's main thread (the last with SDL's offscreen driver and
injected events).

### Following a save request

![For example title 1122334455667788, /vol/save/common/settings.bin resolves under mlc/usr/save/11223344/55667788/user/common in the virtual NAND.](runtime-save.svg)

Two titles can open `/vol/save/common/settings.bin` and get different files.
The `common` directory belongs to one title and all its users. The recompiled coreinit filesystem
client sends the request to [the FSA server](../runtime/ios_fsa.cpp) over [IPC](iosu.md).
Titles using the host filesystem functions go through [fs.cpp](../runtime/fs.cpp).
Both paths use the caller's title ID.

By default, the runtime splits the title ID into two eight-digit hexadecimal directory
names. In the example, `1122334455667788` becomes `11223344/55667788`. Changing just the
last digit to `9` selects `11223344/55667789` for the same guest path.

The IOSU application service (ACP) can assign a different directory to `/vol/save`.
In [nand.cpp](../runtime/nand.cpp), `save_directory` uses that assignment when present.
`Nand::resolve` then maps the resulting path to the storage volume. The [NAND tests](../tests/nand_test.cpp)
cover both cases. See the [volume map](architecture.md#storage) for other mounts.

## System configuration

On the recompiled coreinit (`--coreinit all`), UC and the input manager are recompiled AUXIL's
`/dev/usr_cfg` and `/dev/im` ([IOSU processes](#iosu-processes)), which read and write the same files
themselves. Elsewhere the system configuration (UC and the settings services built on it: eco mode, input
manager, GamePad audio mode and message LED) is `runtime/ucdb.cpp`. With `RECOMP_NAND` it is the console's own XML files on
the SLC: `slc/config/{eco,rtc,sys_prod,system}.xml` and `slc/proc/prefs/<root key>.xml` for every other root
key (`cafe`, `parent`, `im_cfg`, `DRCCfg`, ...), read when first used and again once another writer (AUXIL, MCP's
format) has replaced or deleted the file, and written whole, by temporary file and rename, at each change, in the
file's own formatting. The value of an item is its text in the file; the
type names are those of the guest's item types (1 `unsignedByte`, 2 `unsignedShort`, 3 `unsignedInt`,
6 `string`, 7 `hexBinary`, 8 `complex` as read from the system titles; 4 `signedInt` and 5 `float` are
inferred). Items not in a file read as the built-in defaults of a set-up console, else as zero. Keys with
a volume other than `slc:` (`ram:rootflg...`) and everything without `RECOMP_NAND` stay in memory. A file
this dialect cannot read is reported and left alone until it changes. `ucdb_test` round-trips the console's own files when
`UCDB_REAL_FILES` names a directory with `config/` and `proc/prefs/` (the make target defaults to the dump
in `build/dumps/console/system`).

## IOSU processes

For the request and reply path, see [IOSU and IPC](iosu.md).

```sh
target/release/rpxrecomp iosu build/dumps/fw/fw-body.bin -o build/recomp/iosu --clean
```

reads the decrypted `fw.img` body and builds `iosu.so`, defaulting to `MCP`, `ACP`, `FPD`, and
`AUXIL` (override with `--process <name> ...`, recompiled from ARM and Thumb).
A bundle needs MCP. `--listing <file>` writes the instructions the analysis reached instead.

The host program runs those processes before root starts, from `iosu/iosu.so` beside its directory
(`build/recomp/iosu` for `build/recomp/host/cafe`) or from `RECOMP_IOSU` (`runtime/iosu.cpp`). Their
threads run one at a time by priority, as on the console's IOSU core, on a stand-in for the IOSU kernel's
system calls (threads, message queues, timers, heaps, semaphores, resource managers, client policies and
IPC, `runtime/iosu_ipc.cpp`). MCP starts every process's services as on the console. For the processes the
bundle leaves out, the host registers their services with MCP's `/dev/pm` and takes part in their start
and stop. The PowerPC side starts once MCP takes the PowerPC out of reset and answers the PowerPC kernel's
startup request. MCP keeps the lines processes write to its `/dev/syslog`, and the IOSU log gets a copy.
The processes reach the host's `/dev/fsa` and other host devices through IPC. The host's `/dev/bsp` and
`/dev/crypto` (`runtime/ios_bsp.cpp`, `runtime/ios_crypto.cpp`) answer the BSP attributes and CRYPTO
commands they send. CRYPTO checks certificates against the root key in its read-only data, which the
bundle carries. Its one key in use has a fixed stand-in. CRYPTO and BSP use the console ID from
the NAND's device-bound application tickets. If none identify a Cafe console or they disagree,
the runtime uses a stand-in ID and device-bound titles may fail MCP's ticket check.
The host's `/dev/ccr_cdc` (`runtime/ios_ccr.cpp`) reports one associated GamePad, which
ACP checks for before a launch that needs one. `/dev/nim`, `/dev/boss`, `/dev/ac_main` and `/dev/ndm`
answer as on a console that is offline (`runtime/ios_offline.cpp`), except that `/dev/ac_main` tells
IOSU's processes whether the network is up.
BOSS keeps the news storage the Wii U Menu registers, which the HOME Menu's Notifications opens, until the
host exits.

Every title but root launches through MCP: the runtime's PowerPC kernel asks MCP to prepare the title and
launch it into the process's RAM partition, as the console's kernel does (`launch_title` in
`runtime/iosu_ipc.cpp`). That sets the title the process's requests carry, its policies and its file
system access. MCP requires the title's ES ticket in `slc/rights`. Settings → Advanced → Allow
unsigned titles is on by default. The host accepts signature mismatches from MCP for tickets (XS)
and title metadata (CP or SP). Certificate chains, device IDs and content hashes are still checked.
Turn the setting off and restart Cafe, or set `RECOMP_ALLOW_UNSIGNED=0`, to require valid signatures.
A title whose TMD has no certificate chain
appended, such as Mii Maker, also needs `slc/rights/sys/cert.sys` (copied by `nand init` from
`system/rights` in the dump).

The PowerPC side reaches every node the processes register through the same IPC: a PowerPC process's
request comes from its client identity (14 plus its RAMPID; the Wii U Menu and games share the foreground
application's partition, 7) and carries its title ID, with its buffers copied into IOSU memory and back.
MCP serves `/dev/mcp` to the recompiled coreinit this way. AUXIL serves `/dev/usr_cfg` and `/dev/im`, and
`VPADRead` reports the GamePad's HOME button to `/dev/im` as vpadbase does. ACP serves `/dev/acp_main` and
`/dev/pdm` to the recompiled `nn_acp`, `nn_spm`, `nn_pdm` and `nn_nim`, and FPD serves `/dev/act` and
`/dev/fpd` to the recompiled `nn_act` and `nn_fp`. The recompiled `nn_boss` reaches the offline
`/dev/boss`. Titles on the recompiled coreinit need MCP and AUXIL, and a title that uses one of those
libraries needs the process that serves it: without the bundle the nodes do not exist.

### Preferences after a format

Before IOSU starts, `runtime/ios_startup.cpp` fills missing UC items for the processes the bundle
leaves out. Existing values survive, including saved network profiles. The Menu needs NIM's delivery
settings to start. AUXIL serves UC for the guest but the callers decide what to create.

| SLC preference | Owner and when it is written |
|---|---|
| `NETCfg0` through `NETCfg5`, `NETCmn` | Host NET creates six empty profiles and their common settings (NET 0x1230c9d0). With the network on and no startup profile saved, it saves a wired DHCP connection as the startup profile. |
| `btStd` | Host PAD supplies an empty remote list and a stand-in Bluetooth firmware version. |
| `ums.keep_alive` | Host FS defaults USB keep-alive to 0 (FS 0x1077f574). |
| `nn.nim.auto_title_delivery` | Host NIM sets `push_delivery_enabled` to 0 and `update_list_enabled` to 1 (NIM 0xe2022b64). |
| `im_cfg`, `nn.emd`, `nn.acp` | Recompiled AUXIL initializes input management. Recompiled ACP writes its power and storage settings. |
| `DRCCfg`, `rmtCfg` | The host's GamePad and Wii Remote libraries initialize these on `CCRSysInit` and `WPADInit` respectively. |
| `hdmiEDID` | TVE caches the connected TV's EDID. The host reports no EDID. |
| `s_acct01` through `s_acct12` | `nn_ec` stores eShop state with the corresponding account UUID. Boot creates no eShop records. |
| `wii_acct` | `nn_cmpt` setters write Wii-mode settings. The Menu's startup read of parental controls leaves a missing file absent. |

Recompiled FPD creates accounts on the MLC under `usr/save/system/act`. No startup preference
writes were found for the kernel, BSP, CRYPTO, USB, NSEC or TEST. In the firmware, NET uses an
in-memory default for `nn.ndm.bg_daemons_enabled`, and BOSS writes `nn.boss.bgdl_testmode_enabled`
only on request.

`nn.acp.spm.default_volume_id` holds a 16-byte, NUL-terminated USB volume name. The Menu clears
only the first byte when no drive is selected (0x0227b89c). ACP saves all 16 bytes, but
`nn_spm` stops comparing at the first NUL (0x02003f08). The trailing bytes can vary between boots.

### Network

`/dev/socket` (`runtime/ios_socket.cpp`) runs the console's IPv4 sockets on the host's: TCP and UDP,
bind, listen and accept, select, the socket options titles set, and DNS lookups through the host's
resolver. Each open of the device is a session whose sockets are numbered from 1 to 31, as nsysnet's
`select` masks allow, and that closes them with it. A blocking call that has to wait is kept and answered
from a host thread, so the PowerPC core that asked keeps running other threads; IOSU callers wait on
their own thread. `/dev/nsec/nssl` (`runtime/ios_nssl.cpp`) runs TLS on OpenSSL over those sockets. The
server certificates of the console's certificate store title (`0005001b/10054000` on the NAND) serve
`NSSLAddServerPKI` and `NSSLAddServerPKIGroups`, and a title's own come through
`NSSLAddServerPKIExternal`. Exportable store certificates are handed out by
`NSSLExportInternalServerCertificate` and `NSSLExportInternalClientCertificate`, which the Nintendo eShop
needs to start. The store's client certificates have encrypted keys, so a client certificate is exported
with an RSA key made for the run, and a server that asks for a client certificate refuses the connection.
A title's own client certificate and key through `NSSLSetClientPKIExternal` are sent.

`/dev/net/ifmgr/ncl` (`runtime/ios_ncl.cpp`) serves `nsysnet`'s netconf functions: the six connection
profiles, kept in `NETCfg0` to `NETCfg5` and `NETCmn` as on the console, and the interfaces. Ethernet is up
with the host's address while the network is on, and Wi-Fi is down. ACP reads `NETCmn` before it starts a
title that needs the network, and the Wii U Menu and System Settings read the profiles through `nn_ac`.
On first start with the network on, the startup profile is saved as a wired DHCP connection, so the
console counts as set up.

On a connected boot, the host's NIM stand-in records network time on the virtual NAND before
ACP starts. It keeps a valid `mlc/usr/save/system/acp/networkTime/offset.dat`. Offline boots leave
the files alone, so a previously synchronized NAND keeps its time and a fresh one has none.

ACP takes the live offset from ACT (0xe0016160) and saves it at 0xe00168bc as one big-endian
64-bit value, Unix time minus the RTC count in microseconds. The virtual RTC counts from 2000,
so the difference is 946684800000000 microseconds. Both clocks follow host time, or the same
simulated time with `RECOMP_FRAME_CLOCK`. Without live time,
`ACPGetNetworkTime` needs the saved offset and a zero or absent `rtcflag0.dat` (0xe0016224).
Saving a new offset clears that four-byte flag. The PowerPC library subtracts the epoch difference
before returning the time to the caller (`nn_acp` 0x0200c944).

The HLE `nn_ac` connects when the network is on and reports the host's address, netmask, gateway and DNS
servers, with a fixed stand-in MAC address, and reads and writes the same profiles. These devices serve
the recompiled `nsysnet` and `nlibcurl` (`--coreinit all`); the HLE sockets and curl stay offline.

When the network is off, an `nn_ac` connection fails with the result NET gives most failures, and
`GetLastErrorCode` answers its error code, 103-4100, which titles such as Friend List show.
