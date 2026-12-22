# Runtime reference

How the host program stores titles, reports crashes, takes input and runs the IOSU processes.

| Section | Covers |
|---|---|
| [Virtual NAND](#virtual-nand) | One storage tree for every title, managed with `rpxrecomp nand` |
| [Crash reports](#crash-reports) | What a fault prints and writes |
| [Tracing intermittent bugs](#tracing-intermittent-bugs) | Recording a run's imports and frames |
| [Environment variables](#environment-variables) | Every variable the runtime reads |
| [Window and input](#window-and-input) | Layout, keyboard, controllers, motion and the Qt interface |
| [Storage and `/vol`](#storage-and-vol) | Where guest paths land on the host |
| [System configuration](#system-configuration) | UC settings and their files |
| [IOSU processes](#iosu-processes) | The recompiled ARM processes, host devices and network |

## Virtual NAND

One tree can hold the storage of every title, instead of a `vol` per bundle.

```sh
target/debug/rpxrecomp nand init --from build/dumps/console [<nand>]
target/debug/rpxrecomp nand install <title-dir> [<nand>]
target/debug/rpxrecomp nand migrate build/recomp/bundles [<nand>]
target/debug/rpxrecomp nand verify [<nand>]
target/debug/rpxrecomp nand upgrade [--from <dumps>] [<nand>]
```

`<nand>` defaults to `${XDG_DATA_HOME:-$HOME/.local/share}/rpxrecomp/nand`. The programs look
there when neither `RECOMP_NAND` nor `RECOMP_VOL` is set.

> [!IMPORTANT]
> Saves made in the virtual NAND are the only copy.

| Command | Does |
|---|---|
| [`init`](#nand-init) | Builds a new tree from a console dump |
| [`install`](#nand-install) | Adds a game, update or DLC dump |
| [`migrate`](#nand-migrate) | Copies saves out of existing bundles |
| [`verify`](#nand-verify) | Checks the layout and the installed files |
| [`upgrade`](#nand-upgrade) | Brings an older layout up to date and fills missing system files |

To run a title on the NAND, build it with `--nand`. The build leaves out the title's `vol`, and
the title's content comes from `mlc/sys/title/<high>/<low>/content`.

### `nand init`

`init` needs a directory that holds `storage_mlc01` with `system` beside it. It refuses a
directory that is not empty. Files are copied with shared data where the file system allows.

The tree it builds:

| Path | Holds |
|---|---|
| `mlc` | The MLC: the storage's `sys` and `usr`, and the volume's other directories as the console formats them |
| `slc` | The SLC: the OS title from `system/title`, and `config` and `proc/prefs` from `system/config` and `system/proc/prefs`, which hold the console's own settings. Because of them, the tree is created owner-only |
| `slc/rights` | `system/rights`: the ES tickets and certificates MCP requires before it launches a title |
| `slccmpt` | The vWii's SLC. Starts empty |
| `mlc/usr/save/system/act` | Starts empty. FPD creates the first account when it finds none |
| `nand.json` | The layout version, the dump, and a sha256 of every file seeded |

What `init` adds beyond the dump:

- **Common saves.** Each system title whose `meta.xml` declares a common save size gets its
  `user/common` save directory, as an installed title has it.
- **EULA title `app.xml`.** MCP lists a title by its `code/app.xml`, which the dumps leave out of
  data titles. The EULA title (`0005001b/10051000`), whose version the Wii U Menu reads, gets one
  with its ID and app type and the other values zero.
- **Missing settings.** Settings missing from the dump (`cafe.xml`, `caffeine.xml`) get the
  runtime's first-run values.

`init` sets `cafe.initial_launch` to 0, even on a configured dump:

| `cafe.initial_launch` | The Menu |
|---|---|
| `0` (set by `init`) | Runs initial setup |
| `1` | Starts after the format |
| `2` | Skips setup, with the dump's settings but without its accounts |

> [!WARNING]
> Initial setup can format the virtual NAND and clear preferences and user data. Finish setup
> before migrating saves.

### `nand install`

`install` adds a decrypted dump to `mlc/usr/title`. If another
version of the title is installed, the new one replaces it completely once it is copied and checked.
Saves stay, and a failure keeps the installed one. The same files again copy nothing, and only add
what `nand.json` lacks. The dump cannot overlap the installed title. The title's folder and those
above it, up to the NAND's own, cannot be links. The NAND itself can be one.

**Input.** A game, update or DLC dump with `code`, `content` and `meta`. It needs `code/app.xml`
and, except for DLC, an RPX. `code/title.tmd` is optional.

**Ticket.** `install` requires the title's ES ticket to already exist in `slc/rights/ticket/apps`
(from the console dump) and adds the title to `slc/rights/sys/title.list`. Titles without a valid
signed ticket in `slc/rights` are refused.

**Bundle.** `install` records the title's files in `nand.json`. The bundle is built from the
installed copy, as in [Building and running](usage.md#title-directories).

**Updates** (`0005000e`) apply to the game with the same low ID:

- The build takes the update's `code` files over the game's.
- `/vol/content` shows the update's files over the game's, with directories merged and names
  matched ignoring case.

**DLC** (`0005000c`) is installed as its own title. A title that imports `nn_aoc` gets the
recompiled library, which asks MCP:

1. MCP checks the ticket's content-index rights.
2. It links the owned packs under an ephemeral directory on the RAM volume.
3. It mounts that directory at `/vol/aoc<title ID>`, read-only.

MCP lists and opens DLC only for a game that meets both conditions:

- Its `meta.xml` names the add-on's unique ID (`add_on_unique_id0` and on).
- Its `cos.xml` permissions include the AOC capability (`0x80`).

### `nand migrate`

`migrate` copies saves out of the `vol` directories of the bundles in a directory. It reads
`storage_mlc01/usr` only and never writes into a bundle.

| The NAND's copy of a file | Result |
|---|---|
| Missing, or still as seeded | Taken from the bundle with the newest copy |
| Different | Kept, and the bundle's copy goes under `migrated-conflicts/<bundle>/` |

Running it again copies nothing.

### `nand verify`

`verify` checks the layout, and that no file under `sys/title`, `usr/title` or `slc/title`
changed or went. Seeded saves and settings may change, as programs write them. It needs the tree
free of running programs.

It also reports a NAND without the folder for the Mii database,
`mlc/usr/save/00050010/1004a100/user/common/db`. Games that use Miis stop as they start without it. `init`
makes it, and the runtime adds it to an older NAND each time a title starts. Nothing else changes, and it
needs neither a dump nor a reset. If something else has the name of one of its folders, the runtime logs that
and leaves it alone.

### `nand upgrade`

The other commands refuse an older layout. `upgrade` brings a layout 1 NAND to layout 2:

- It moves the OS title from `mlc/sys/title` to `slc/title`.
- It creates `slccmpt`.
- It writes the fallback `app.xml` if no version title is present.

On any layout, it also repairs system titles:

- It fills missing `mlc/sys/title` files from the dump the NAND came from, or from `--from`. This
  includes the version title `00050010/10041100` and overlay applets' `code/app.xml`.
- Once a real version title is present, it replaces the synthetic
  `0005001b/10051000/code/app.xml` fallback (app type 0x10000015) with the dump's real one
  (0x1800001c). MCP `GetSystemVersion` and ACP `ACPGetSystemInformation` then read `version.bin`
  cleanly.

## Crash reports

The runtime reports when the program faults, aborts, leaves an exception uncaught, or stops on a fatal
error such as `OSPanic`.

| Output | Contents |
|---|---|
| Console | The reason, with the guest and host call stacks. Host frames in the program's `.so` are named by the recompiled function they are in (`fn_<guest address>`) |
| `recomp-crash-<time>-<pid>.txt` | Everything on the console, plus the items below |

The report file adds:

- The guest registers.
- Hex dumps of the stack, and of the memory each register points at (such as an `OSPanic`'s
  message and arguments).
- The last 16 imports the thread called.
- For each guest thread: its state (running, sleeping, or the mutex, event or queue it waits on),
  call stack and last imports.

> [!NOTE]
> Guest registers are as of the thread's last call into the runtime, since translated code keeps
> some in host registers in between.

> [!TIP]
> For hangs, send SIGQUIT (`Ctrl+\`, or `Ctrl+Break` on Windows). It writes the same report as
> `recomp-dump-...` and lets the program continue.

## Tracing intermittent bugs

### Recording a trace

1. In **Settings → Advanced → Diagnostics**, enable **Record traces** and restart Cafe.
2. Launch a title and quit soon after the bug appears.
3. Find the new `trace-<time>-<pid>` folder beside the crash reports, usually in
   `build/run-output`. Each run keeps its own files.
4. Turn tracing off and restart when finished.

To choose the trace directory from the command line:

```sh
RECOMP_TRACE_DIR="build/run-output/splatoon-$(date +%s)" build/recomp/bundles/splatoon/Gambit
```

Keep the whole directory.

### `frames.csv`

Start here: it covers the run even when the import logs rotate. Each Vulkan flip records:

- time since trace startup (`us`)
- frame number and flip interval
- CPU and draw time, and waits
- upload and readback bytes
- shader and pipeline activity
- memory invalidations

Reading it:

- Durations ending in `_ns` are nanoseconds.
- The first interval is zero.
- Skip rows marked `after_pause` when looking for hitches.
- `gpu_ms` sums the completed GPU batches collected at that flip, which can include work submitted
  earlier. Zero batches means no timing sample.
- `empty_polls` and `yields` count the empty nonblocking receives and yields omitted from the log
  for that flip (see below).

### Import logs

The background writer alternates between `0.log.gz` and `1.log.gz`, at about 128 MiB of
compressed data per file. Check the first timestamps to put the files in order. To read one:

```sh
gzip -cd 0.log.gz | less
```

Each event gives:

- microseconds since trace startup
- the most recent display frame (`f`)
- a host thread number (`t`)

Match calls (r3 through r6 and the link register) and returns (r3) on the same thread. The root
process keeps only a sample of repeated nonblocking receives and yields each frame. Successful
receives stay in the log.

### Limits

- If the 524,288-event queue fills, the runtime skips events and writes `# dropped` in the log.
  The CSV tracks cumulative `dropped_events` and `missed_frames` separately.
- Delaying import capture with `RECOMP_TRACE` leaves frame recording enabled from startup.

> [!WARNING]
> Normal exit drains both queues. A crash or forced exit can lose the last batch and leave a
> partial gzip stream.

## Environment variables

A value of **set** means any value turns the variable on, `0` included.

### Storage and identity

| Variable | Value | Effect |
|---|---|---|
| `RECOMP_VOL` | directory | Host directory that stands in for `/vol` |
| `RECOMP_NAND` | directory | Host directory of a virtual NAND tree (`mlc`, `slc`, `ram`) that stands in for the console's volumes. The program takes the tree's lock and `ram` is emptied at start. `rpxrecomp nand init` creates one |
| `RECOMP_TITLE_ID` | hex | Title ID returned by `OSGetTitleID`, instead of the compiled-in one |

### Tracing, logs and reports

| Variable | Value | Effect |
|---|---|---|
| `RECOMP_TRACE` | `1`, or a frame | Trace imported calls and returns to stderr. A value above 1 starts tracing at that display frame |
| `RECOMP_TRACE_DIR` | directory | Enable asynchronous import tracing to a new directory. Combine with `RECOMP_TRACE` to delay capture |
| `RECOMP_TRACE_ASYNC` | `1` | Create a trace directory beside the crash reports. An explicit `RECOMP_TRACE_DIR` takes precedence |
| `RECOMP_SUMMARY` | set | Print call counts per imported function at exit |
| `RECOMP_CRASH_DIR` | directory | Directory for crash reports, the default IOSU log and screenshots. Default: `build/run-output` when `build/` exists in the working directory, else `${XDG_STATE_HOME:-$HOME/.local/state}/rpxrecomp/logs` |
| `RECOMP_PPC_LOG` | file, or `-` | File for the PowerPC side's system log (`OSReport` and the kernel's messages). Default stdout, `-` for stderr |
| `RECOMP_KERNEL_LOG` | set | Log each system call of the recompiled coreinit with its arguments and results, kernel messages and rendezvous arrivals |
| `RECOMP_SYSCONFIG_LOG` | set | Log each system configuration item the program reads or writes |

### Screenshots

| Variable | Value | Effect |
|---|---|---|
| `RECOMP_GX2_SHOT` | frames | Capture both displays at a flip and exit. For several captures, give increasing frame numbers separated by commas. Intermediate images are `shot_<frame>_tv.png` and `shot_<frame>_drc.png`; the final pair is `shot_tv.png` and `shot_drc.png` |
| `RECOMP_SHOT_DIR` | directory | Directory for `RECOMP_GX2_SHOT` screenshots. Default: `RECOMP_CRASH_DIR`, else `build/run-output` when `build/` exists in the working directory, else `${XDG_STATE_HOME:-$HOME/.local/state}/rpxrecomp/logs` |

### GX2 and the Latte renderer

| Variable | Value | Effect |
|---|---|---|
| `RECOMP_GX2_LOG` | set | Log every GX2 command and surface size query |
| `RECOMP_GX2_LISTS` | set | Log display lists as they are recorded and replayed |
| `RECOMP_LATTE_RENDER` | `0` | Enabled by default for `--gx2 real` bundles. `0` records Latte CP packets without rendering |
| `RECOMP_LATTE_RENDERER_MODE` | `accurate` / `0`, `performance` / `1` | Overrides the Renderer mode setting (default `performance`). Performance mode enables tighter feedback snapshots and bounded frame-ahead sync |
| `RECOMP_LATTE_FRAME_AHEAD` | `0`, `1` | `1` enables bounded frame-ahead GPU submission retirement, `0` disables it, overriding Renderer mode |
| `RECOMP_LATTE_FRAME_STATS` | set | Log flip interval, CPU, elapsed draw and completed GPU timestamp time (`gpu`), guest execution CPU (`guest`), swapchain acquire/present time (`present`), vsync sleep time (`vsync`), wakes (`wakes`), context handovers (`handovers`), whole-process CPU (`process`), draw counts and new shader stages, programs and pipelines. `deferred` counts draws queued behind compilation |
| `RECOMP_LATTE_CAPTURE` | file | Record GPU command work to this file, which contains title data. Keep it out of the repository and do not share it |
| `RECOMP_LATTE_CAPTURE_START` | frame | First frame to record, counted in shown frames. Default 0 |
| `RECOMP_LATTE_CAPTURE_FRAMES` | count | Number of frames to record. Default 300 |
| `RECOMP_LATTE_SHADER_TIMES` | set | Log shaderc time and GLSL byte count once for each newly compiled vertex or fragment module |
| `RECOMP_LATTE_SYNC_SHADERS` | `1` | Wait for shader and pipeline creation at each draw. The default records pending draws in guest order |
| `RECOMP_LATTE_FAST_MATH` | `1` | Multiply with IEEE rules in shaders, as the Fast shader math setting does ([fast shader math](graphics.md#fast-shader-math)) |
| `RECOMP_LATTE_EXACT_MULADD` | `1` | Round MULADD and DOT4 in shaders like the console, instead of with the driver's multiply-add and dot product, as the Exact multiply-add setting does. Costs 3 to 4 times the GPU time ([multiply-add rounding](graphics.md#multiply-add-rounding)) |
| `RECOMP_LATTE_ANISOTROPY` | `1`, `2`, `4`, `8`, `16` | Anisotropic samples for mipmapped textures, overriding the Anisotropic filtering setting ([anisotropic filtering](graphics.md#anisotropic-filtering)) |
| `RECOMP_LATTE_WIREFRAME` | `0`, `1` | `1` draws guest triangles as lines, `0` keeps them filled, overriding the Wireframe debug setting ([debug views](graphics.md#debug-views)) |
| `RECOMP_LATTE_MASK_DRAWS` | `<first>[-<last>]` | Draw those draws of each frame, counted from 0, without color, overriding the Draw without color debug setting ([debug views](graphics.md#debug-views)) |
| `RECOMP_LATTE_RENDER_SCALE` | `0.5` to `4`, in steps of `0.5` | Draw guest render targets at that multiple of their size, overriding the Internal resolution setting ([internal resolution](graphics.md#internal-resolution)) |
| `RECOMP_HOST_WORKERS` | `0` to `16` | Host threads that help the drawing thread detile large texture levels, convert depth copies and hash large ranges of guest memory. Default: a quarter of the logical CPUs, from 1 to 4. `0` does all of it on the drawing thread. The output is the same either way |

### Output picture

| Variable | Value | Effect |
|---|---|---|
| `RECOMP_OUTPUT_FILTER` | `nearest`, `bilinear`, `sharp-bilinear`, `bicubic`, `fsr` | How the TV and GamePad pictures are scaled to the window, overriding the Scaling setting ([output scaling](graphics.md#output-scaling)) |
| `RECOMP_OUTPUT_AA` | `off`, `fxaa` | Anti-aliasing on each picture before scaling, overriding the Anti-aliasing setting ([picture effects](graphics.md#picture-effects)) |
| `RECOMP_OUTPUT_SHARPEN` | `0` (off) to `1` | AMD CAS sharpening after scaling, overriding the Sharpening setting |
| `RECOMP_OUTPUT_COLOR` | `brightness,contrast,saturation` | Such as `1.1,1,1.2`. Ranges 0.5 to 1.5, 0.5 to 1.5 and 0 to 2; 1 is neutral. Overrides the color settings |
| `RECOMP_OUTPUT_HDR` | `off`, `on`, or `<nits>[,<boost>]` | HDR output for the `CAFE_UI=sdl` window: paper white in nits (80 to 480) with an optional highlight boost (0 to 1), such as `203` or `250,0.5` ([HDR output](graphics.md#hdr-output)) |

### Vulkan

| Variable | Value | Effect |
|---|---|---|
| `RECOMP_VK_VALIDATION` | `1` | Enable Vulkan validation and synchronization validation |
| `RECOMP_VK_GPU_DETILE` | `0`, `1` | `1` forces compute GPU detiling wherever supported. `0` forces the CPU reference path and disables GPU-to-GPU texel conversions. Unset selects GPU detiling for full slices on discrete GPUs, and CPU detiling on shared-memory devices and for partial row reloads ([graphics](graphics.md)) |
| `RECOMP_VK_PUSH_DESCRIPTORS` | `0`, `1` | `0` forces packed bindless texture slots in push constants. `1` requests Vulkan push descriptors when supported. Unset defaults to packed slots on RADV and Turnip and push descriptors on other drivers ([graphics](graphics.md)) |
| `RECOMP_VK_PUSH_REGISTERS` | `0`, `1` | `0` reads direct shader register addresses from stage data. `1` (the default) uses push constants whenever packed texture slots leave those fields free ([graphics](graphics.md)) |
| `RECOMP_VK_HIDE` | list | Extensions, features and `Vulkan1.3` for device selection to treat as absent, to test the fallbacks ([requirements](graphics.md#testing-the-fallbacks)) |
| `RECOMP_VK_DISABLE_COMPATIBLE_VIEWS` | `1` | Disable `VK_KHR_image_format_list` / mutable format-compatible image views |
| `VK_DRIVER_FILES` | file | Select the Vulkan ICD manifest for the host |

### Scripted input

See [Scripted runs](#scripted-runs) for the format and an example.

| Variable | Value | Effect |
|---|---|---|
| `RECOMP_TAP` | `x,y,frame` | Hold the stylus at that GamePad pixel for a few frames from that frame. Separate several with `;` |
| `RECOMP_PRESS` | `buttons,frame` | Hold the GamePad buttons (hexadecimal `VPAD` mask, `8000` is A) for a few frames from that frame. Separate several with `;` |
| `RECOMP_STICKS` | `frame,leftX,leftY,rightX,rightY` | Set both sticks. Each axis ranges from -1 to 1, positive right and up. The values hold until the next entry |
| `RECOMP_MOTION` | `frame,pitch,yaw,roll` | Set GamePad motion in degrees. The first entry sets the starting pose. Later entries interpolate rotation at 60 frames per second |
| `RECOMP_INPUT_RECORD` | file | Save every GamePad sample the program reads or calibrates with (buttons, sticks, touch and motion) to a new file |
| `RECOMP_INPUT_REPLAY` | file | Feed a recording back, one sample per read, then return to live input. Start from the same saved data as the recording. A program that seeds its random numbers from the time can still play out differently |

### Audio

| Variable | Value | Effect |
|---|---|---|
| `RECOMP_AUDIO_DEVICE` | `tv`, `drc`, `both` | Hear one device's mix, or sum them (`both`, the default). Overrides the Play setting ([audio](usage.md#audio)) |
| `RECOMP_AUDIO_LATENCY` | `low`, `normal`, `high` | How much mixed audio waits in the output queue. Overrides the Latency setting |
| `RECOMP_AUDIO_RESAMPLER` | `linear`, `cubic` | How voices are interpolated to the renderer's rate. Overrides the Resampling setting |
| `RECOMP_AUDIO_OUTPUT` | name | Part of the name of the playback device to use, in any case. The host logs the names it finds when it opens audio. With no match it uses the system default |
| `RECOMP_AUDIO_DUMP` | file | Also write the mixed audio to this file (raw 16-bit stereo, 48 kHz) |
| `RECOMP_AUDIO_AUX_RMS` | set | Log the foreground title's aux return RMS and the RMS change made by its callbacks, both after return gain and in 16-bit PCM units |

### System and time

| Variable | Value | Effect |
|---|---|---|
| `RECOMP_SYSCONFIG` | `name=b0,b1,...[;name=...]` | The bytes a system configuration item reads as, in stored order, for this run only. Nothing of it is saved, and a write by the program replaces it. Applies to `runtime/ucdb.cpp`, not to AUXIL's `/dev/usr_cfg` |
| `RECOMP_COLD_BOOT` | `1` | Tell root the console was powered on (cold boot) rather than restarted (warm boot, the default). Root draws its splash either way |
| `RECOMP_FRAME_CLOCK` | `1`, or a Unix time `>= 946684800` | Start guest calendar time at a fixed RTC epoch (`2026-01-01 12:00:00 UTC` by default) and advance guest time from the rendered frame count at 60 Hz instead of wall time. Slower boots and shader compiles then reach each capture frame at the same guest time. Also defaults `RECOMP_LOAD_DELAY` to `0` unless set explicitly |
| `RECOMP_FIBERS` | `0`, `1` | Run recompiled-coreinit guest contexts as stackful SysV continuations on three permanent carrier threads on Linux x86-64 (default on; disabled automatically when a hardware shadow stack is active). Set `0` to fall back to one host pthread per context vehicle |
| `RECOMP_WAIT_TIMES` | set | Log HLE thread wait/sleep durations in `runtime/threads.cpp` |

### IOSU

| Variable | Value | Effect |
|---|---|---|
| `RECOMP_DUMP_DIR` | directory | Title directory, or its `code`, searched first for the [original files](usage.md#original-files) of a bundle |
| `RECOMP_SYSTEM_LIBS` | directory | The OS title's `code` directory, searched next for them |
| `RECOMP_FW_IMG` | file | The decrypted `fw.img` body `iosu.so` was built from |
| `RECOMP_IOSU` | file | The `iosu.so` from `rpxrecomp iosu` whose processes to run, instead of `iosu/iosu.so` beside the host program's directory ([IOSU processes](#iosu-processes)) |
| `RECOMP_IOSU_LOG` | file, or `-` | File for the IOSU processes' system log, each line tagged with the process. Default `iosu-<host pid>.log` in `RECOMP_CRASH_DIR` (or `build/run-output` / `$XDG_STATE_HOME/rpxrecomp/logs`), `-` for stderr |
| `RECOMP_IOSU_TRACE` | set | Log every IOSU system call with its arguments and result |

### Network

| Variable | Value | Effect |
|---|---|---|
| `RECOMP_NETWORK` | `0` | Keep titles offline: connecting, sending, DNS lookups, listening and joining a multicast group fail with "network unreachable", so TLS connections fail too, and `nn_ac` does not connect. Binding succeeds on the host's loopback address, so nothing from the network arrives. On by default |
| `RECOMP_NETWORK_HOST` | `1` | Let titles connect and send to the host itself and to link-local addresses. By default loopback, `0.0.0.0/8`, `169.254.0.0/16`, the host's own addresses, multicast and broadcast answer "network unreachable", except for a title's own listening TCP and bound UDP sockets and the DNS port of the host's nameserver. So a title can broadcast to a port that it has bound itself, without `SO_REUSEADDR`. On Windows other programs can share such a port, so titles cannot broadcast there without this setting. Other LAN addresses are always allowed |
| `RECOMP_NSSL_VERIFY` | `0` | Accept any TLS server certificate. By default a server must chain to a certificate the title added, as on the console |
| `RECOMP_NET_LOG` | set | Log socket commands, connections, DNS lookups and TLS handshakes |

### SDL

| Variable | Effect |
|---|---|
| `SDL_VIDEO_DRIVER=offscreen` | Run without a window, for screenshots |
| `SDL_AUDIODRIVER=dummy` | Run without an audio device |

## Window and input

### Layout

The TV and GamePad pictures share the same width and keep their aspect ratios. Drag the window
edges to change the layout: the pictures sit side by side in a wide window, and stack when that
gives them more room.

### Keyboard and mouse

| Input | GamePad |
|---|---|
| Mouse over the GamePad picture, left button held | Stylus touch |
| Arrow keys | +Control Pad |
| Z / X / A / S | A / B / X / Y |
| Q / W | L / R |
| E / R | ZL / ZR |
| Enter / Backspace | + / - |

In the application window, **Settings → Controls** rebinds each button. The
sticks need a controller. With a layout for another alphabet, a letter key counts as the Latin
letter on it, unless it is bound as it is, as older versions did. The bare SDL window keeps these keys.

In the application window, the mouse pointer hides after two seconds without a move over the game. It
comes back with the next move or touch, and with the menu.

#### Mods

A mod can read the keyboard and mouse with `register_input_callback` (`runtime/recomp_mod_abi.h`).
It gets them only while its title is on the screen and has the keyboard focus:

- Keys come as Linux input event codes, which name a place on the keyboard and not a letter. A key the
  mod takes does not press the button bound to it.
- The pointer's place comes as a fraction of the TV picture. Over the GamePad picture the mouse stays the stylus.

The pointer is free unless a mod asks for it with `capture_mouse`, for example while the player looks
around. Cafe then hides it, holds it in the window and reports how far the mouse moves. The request
stays until the mod withdraws it, but Cafe lets go whenever the guest loses the focus: Escape or the
Guide button opens the menu, and switching windows works too. `RECOMP_MOD_MOUSE_CAPTURED` tells the mod.

`ui/mousecapture.cpp` holds the pointer with the pointer constraints and relative pointer protocols on
Wayland. Elsewhere it moves the pointer back to the middle. A Wayland compositor without these
protocols never captures it. The bare SDL window has none of this.

### Controllers

SDL3 gamepads are opened as they connect and closed as they leave
(`runtime/display_gamepad.h`). Several act as one.

| Controller | GamePad |
|---|---|
| Face buttons | By the letters on the controller: A is A on an Xbox and a Switch controller; PlayStation Cross, Circle, Square and Triangle are A, B, X and Y |
| D-pad | +Control Pad |
| Shoulder buttons | L, R |
| Triggers | ZL, ZR |
| Start / Back | + / - |
| Stick clicks | Stick clicks |
| Sticks | Sticks, after a radial dead zone (10% by default), together with the console's stick direction buttons |
| Misc1 (Share, Capture), or Back and Start together | HOME |

**Settings → Controls** shows the connected controllers and, for the chosen one, what its sticks, triggers
and buttons do now. It sets, for each model of controller (its USB vendor and product ID):

- the dead zone and the trigger press point
- one or two of the controller's buttons for each GamePad button, paddles and the touchpad's click included.
  Guide stays with the menu
- whether the face buttons follow letters or positions (east is A, south is B, north is X, west
  is Y)
- swapping or inverting the sticks
- the vibration strength

The menu keeps the standard buttons and sticks, so no binding can lock the user out of it. The dead zone, the
trigger press point and the face button layout apply to it too. A model without settings of its own uses the values that older versions
kept for all controllers.

A device that SDL has no layout for is listed as not set up and does nothing, since some keyboards and other
devices also report a joystick. **Set up** asks for each button and stick and gives SDL the layout
(`runtime/pad_setup.h`). Pressing a button again that already has its place skips a step, and the setup ends after
30 seconds without an answer.

Some controllers lack buttons that the GamePad has. They can be bound to others:

| Controller | Has no |
|---|---|
| GameCube, on its USB adapter | L, -, HOME, stick clicks. Z is R, and its triggers are ZL and ZR |
| One Joy-Con, held sideways | -, ZL, ZR, HOME, +Control Pad, right stick and its click. SL and SR are L and R; its own L and ZL, or R and ZR, can be bound |

Back and Start, or both stick clicks, are a pair while both are held, and do not reach the guest as
themselves. Both must go down within 50 ms for that: after a slower start, the guest has already seen the first
one. So each press and release of these four buttons alone arrives 50 ms late. One that was pressed while the
menu had the controller, or no window had the focus, does not reach the guest.

Controller and keyboard buttons are tracked separately, so either can hold a button. Only the
GamePad exists, so `KPADReadEx` still reports no controller.

The Steam Controller needs no setup: SDL opens it as a gamepad with its gyro, accelerometer and
rumble.

### Motion

**Settings → Controls → Motion input**:

| Mode | Motion comes from |
|---|---|
| Auto (default) | The gyro controller used last, including its accelerometer when available. Without a gyro, hold the right mouse button and drag over a guest view to aim |
| Mouse | The right-mouse drag, even with a gyro connected |
| Stick | The right stick. Its guest axes stay centered |
| Off | Nothing: the virtual GamePad holds still |

The left mouse button remains available for the stylus.

> [!TIP]
> Cafe uses the controller's initial pitch as neutral, so hold it comfortably when starting a game.

### Vibration

`VPADControlMotor` plays the program's pattern on every connected controller with rumble, at the strength set for it, but only
while the guest has the input. The pattern is one bit per 1/60 s, high bit first, played once.
`VPADStopMotor` ends it. Nothing vibrates while the console's rumble setting is off
(**Settings → Console → Rumble**, or the GamePad's settings in System Settings).

> [!NOTE]
> The pattern's bit rate is assumed.

### Scripted runs

The [scripted input variables](#scripted-input) follow these rules:

- Separate entries with `;`, in increasing frame order.
- Each script takes over its input from its first frame through the end of the run.
- Motion starts relative to the holding pose (screen raised 35 degrees).
- Positive pitch aims up, positive yaw turns right, and positive roll rotates clockwise. The
  angles accumulate about the pad's local axes.
- After the last entry, the pad stays in position with zero angular velocity.

Walk forward for 90 frames, tilt up 12 degrees over half a second and press ZR at frame 150:

```sh
RECOMP_STICKS='100,0,1,0,0;190,0,0,0,0' \
RECOMP_MOTION='120,0,0,0;150,12,0,0' \
RECOMP_PRESS='0040,150' build/recomp/host/cafe build/recomp/bundles/example
```

### Where controller input goes

Qt does not see SDL's events. In Qt mode, a host thread reads the controllers and asks
`cafe_ui_input_target` where they go:

| State | Controller input goes to |
|---|---|
| A view of the guest has the keyboard focus | The guest, written straight into `g_input` |
| A window of Cafe is active and the guest does not have the focus | The menu, or the file or color picker that is open |
| No window is active | Nowhere |

For the menu, the host calls `cafe_ui_key`, which delivers a `Qt::Key` event to the window with the
focus like a keyboard key:

| Controller | Menu key |
|---|---|
| D-pad, left stick | Arrow keys (repeat while held) |
| A | Return |
| B | Back |
| Y | Menu (the selected title's settings in the Library) |
| L / R | Page Up / Page Down (previous and next tab) |
| Guide, or both stick clicks where the platform reserves Guide | Escape: opens and closes the menu over a running title |

In a file or color picker, B closes it, L and R step through the list and the buttons, and A presses
them. A picker opened with a controller is Qt's own, as the desktop's would not get these keys.

Back steps from the page's controls to the tab bar, and from there closes the menu. A button held
when the guest gets the controller back, such as the B that closed the menu, stays unpressed until
released.

In SDL mode, the main loop handles the same events and drives the guest only while the SDL window
has the focus.

### Window thread and quitting

The host program's main thread owns the window (`runtime/gx2_vk_host.cpp`). It pumps the window's
events and presents the scan buffers. The program's drawing thread fills them with
`GX2CopyColorBufferToScanBuffer` and flips them with `GX2SwapScanBuffers`. The guest program runs
on other threads.

Closing the window, SIGINT and SIGTERM end the run with exit status 0. On a user quit:

1. The host resumes a paused guest and gives the foreground title up to two seconds to exit.
2. As on power-off, the kernel sends EXIT.
3. Coreinit normally holds EXIT until the title releases the foreground for shutdown, then
   delivers it to ProcUI so the title can finish saving.
4. The host does not start another title.

A completed `RECOMP_GX2_SHOT` capture still stops immediately.

### Qt interface

The Qt Quick interface in `ui/` is compiled into `cafe`. It uses the host's Vulkan device and
graphics queue. The host composes the scan buffers into a texture for Qt. Qt holds the queue lock
throughout its frame, so submissions never overlap.

| Variable | Window |
|---|---|
| (unset) | The Qt interface |
| `CAFE_UI=sdl` | A bare SDL window |
| `SDL_VIDEO_DRIVER=offscreen` | No window |

#### Pausing

Escape opens the menu over the guest. By default (**Settings → Appearance → Pause while the menu
is open**), it also pauses the guest on the host side:

- PowerPC threads park at their next runtime or interrupt check.
- Guest time (`os_ticks`) and IOSU timers freeze.
- SDL audio streams pause in place, so resuming continues without audio or timing jumps.

The guest is also paused while Cafe compiles a game that the running title starts, whether the menu is
open or not. It goes on when neither needs the pause any more.

This is a host pause, not a HOME ProcUI foreground release. It takes effect at once on every title,
loading screens and titles that disable the HOME button included.

#### Library and child process

Started without arguments in a window, the host first shows the library: the titles found in the
bundles, with their `meta.xml` names and `meta/iconTex.tga` icons (`ui/titles.cpp`).

Launching a title runs the whole system in a child process, so the window stays open and never
changes. The child has no window. Over a local socket (`ui/remote.cpp`), it:

- composes the picture the window asks for and sends it as pixels
- takes the window's input and settings
- asks for a program for a game that the running title starts, and waits for the answer. The window's
  process compiles it. The child then only adds the new bundle: it closes and replaces nothing it has loaded

| Event | From the library | Direct boot |
|---|---|---|
| Stop, or the window's close button while a title runs | Asks if the title has drawn, then ends the child and returns to the library | Asks if the title has drawn, then exits |
| The child crashes | Returns to the library with an error dialog and the runtime log | |

#### Settings

The UI reaches the host through the `CafeUiHost` table in `ui/cafe_ui.h` (`launch`, `stop`,
`restart`, `setting`, `text`, `controllers`, `controller_setup`, `compiled`).

**Live settings** take effect immediately. The `setting` keys, all listed in the header, cover
volume per device, GamePad placement, layout, order and size, scaling filter, internal resolution,
controller tuning, key bindings and the stylus. The UI stores them in `~/.config/cafe` and sends
them all at start.

**Engine settings** in **Settings → Advanced** are read once, at start:

| Setting | Variable |
|---|---|
| Compatibility mode | `RECOMP_VK_DISABLE_OPTIONAL` |
| Wait for shaders | `RECOMP_LATTE_SYNC_SHADERS` |
| GPU texture conversion | `RECOMP_VK_GPU_DETILE` |
| Internet access | `RECOMP_NETWORK` |

At startup, the host asks `cafe_ui_environment` for the variables a non-default choice stands for,
and sets those not already in its environment. A variable set by hand wins.

Other actions:

| Action | Does |
|---|---|
| `restart` | Re-executes the host with its own arguments |
| Shader cache → Clear | Deletes `~/.cache/rpxrecomp/latte/vulkan` (not a directory moved with `RECOMP_LATTE_CACHE_DIR`) |
| Storage page | Runs `rpxrecomp nand verify\|init`, and checks the NAND lock before resetting |
| Reset | Creates a fresh NAND in a sibling named `nand.new <date> <time>` and checks that it is complete. Only then moves the existing tree to `nand.backup <date> <time>` and the new one into its place |
| Pull, Build | Run `scripts/setup.sh` in their own process group, which Cancel stops |
| Logs page | Shows stderr |
| Playing a title | Asks the desktop to keep the screen on (`org.freedesktop.ScreenSaver`) until the menu opens or the title ends |

#### GamePad placement

**Settings → Display → Placement** puts the GamePad screen in the window beside the TV, hides it,
or shows it in a window of its own.

The second window is another `QQuickView` of the library on the same engine, VkDevice and queue.
Qt owns its swapchain, resizing and pixel density, so the host needs no second surface.

Each `GuestView` tells the host which screens it shows (`CafeUiScreens`):

| View | Asks for | The host composes |
|---|---|---|
| Main window | Both screens | The TV, plus the GamePad only when the placement is "In window" |
| GamePad window | The GamePad alone | Always the GamePad |

The host keeps one ring of images and one `ScreenLayout` per set of screens. `pointer` maps a touch
with the layout of the view's own screens, so the stylus works in either window.

- Opening the menu gives the main window the focus. Closing the menu gives it back. If the compositor
  refuses, as KWin does after a controller's button, the GamePad's window hides while the menu is open.
- Closing the GamePad's window sets the placement to Hidden. Quitting does not change it.
- The layout setting (Automatic, Side by side, Stacked) applies only to the in-window placement.
- The SDL fallback window has no settings and keeps the GamePad beside the TV.

#### Typeface

The menu's typeface is Inter 4.1 (regular, medium and semibold; SIL Open Font License 1.1, text in
`ui/fonts/OFL.txt`). The files are the unchanged static fonts of the upstream release, compiled into the
executable's resources and loaded with `QFontDatabase` at startup, so a machine without them draws the
same text. The Logs page keeps the system monospace.

`ui/typeface.h` also selects Qt's native text rendering. Qt Quick's default renderer draws text between two
pixels at 1.25x and 1.5x, which blurs the bottom of the letters.

#### Colors

Appearance has a mode, Light or Dark, and an accent color, saved apart from each other. `Theme.qml`
derives every accented color from the accent: it moves the color toward black or white until text has a
contrast of 4.5 to 1 and the edges of controls have 3 to 1 on the surfaces they stand on. White, black
and yellow therefore stay readable in both modes.

Older versions had five dark themes. The first start of this version turns the saved one into Dark with
that theme's accent.

### Foreground switches

When another process takes the foreground, the window keeps the last frame until the new owner
flips a frame it copied to a scan buffer.

A process that gives up the foreground saves the frame it shows, as GX2's foreground release does.
The next process reads it with `GX2GetLastFrame`. So the HOME Menu draws over the title it covers,
and a title that fades in starts from the previous screen.

## Storage and `/vol`

The program takes its storage from the first of these that applies:

1. `RECOMP_NAND`
2. `RECOMP_VOL`
3. The user's NAND at `${XDG_DATA_HOME:-$HOME/.local/share}/rpxrecomp/nand`, if that directory
   exists
4. `vol` beside the program's `.so`

### A bundle's `/vol`

The `/vol` directory needs the title's files. A title build copies them. System Settings reads
these:

| Guest path | Contents |
|---|---|
| `/vol/content` | The title's own `content` directory |
| `/vol/shared_fonts` | A copy of the four `Cafe*.ttf` system fonts. The runtime no longer reads it: it takes them from `sys/title/0005001b/10042400/content` of the storage |
| `/vol/storage_mlc01` | System storage: `sys/title/0005001b/10050000`, `10051000` (error dialogs), `10052000` and `10056000` (Mii resources), and the Mii database in `usr/save/00050010/1004a100/user/common/db`. The program may write under `usr`, so give it a copy |

### On a virtual NAND

With `RECOMP_NAND`:

| Guest path | NAND path |
|---|---|
| `/vol/content` | The content directory of the running title's entry in `mlc/sys/title` or `mlc/usr/title` |
| `/vol/storage_mlc01` | `mlc` |
| `/vol/storage_slc01` | `slc` |

IOSU processes also see the system volumes as MCP binds them:

| Guest path | NAND path |
|---|---|
| `/vol/system`, `/vol/system_slc` | `slc` |
| `/vol/system_ram` | `ram` |
| `/vol/compat_slc` | `slccmpt` |
| `/vol/sys/proc`, `/vol/sys/proc_slc` | `slc/proc` |
| `/vol/sys/proc_ram` | `ram/proc` |

### Path rules

- No paths exist other than those above.
- `/vol/save/common` and `/vol/save/<persistent id>` are the running title's save directories.
- Paths ignore case, may not contain `..`, and must lie under `/vol`.
- A relative path starts in the client's working directory, which is `/` until the program
  changes it.
- Writes fail with a permission error under `/vol/content`, and under `sys/title` and `usr/title`
  of the storage.

The router is `runtime/nand.cpp`. `make -C tests check` runs its host tests, and those of the IOS
layer, the kernel stand-in and the window's main thread (the last with SDL's offscreen driver and
injected events).

### Following a save request

![For example title 1122334455667788, /vol/save/common/settings.bin resolves under mlc/usr/save/11223344/55667788/user/common in the virtual NAND.](runtime-save.svg)

Two titles can open `/vol/save/common/settings.bin` and get different files. The `common`
directory belongs to one title and all its users.

| Caller | Path |
|---|---|
| Recompiled coreinit filesystem client | Sends the request to [the FSA server](../runtime/ios_fsa.cpp) over [IPC](iosu.md) |
| Host filesystem functions | [fs.cpp](../runtime/fs.cpp) |

Both paths use the caller's title ID:

- **By default**, the runtime splits the title ID into two eight-digit hexadecimal directory
  names. In the example, `1122334455667788` becomes `11223344/55667788`. Changing just the last
  digit to `9` selects `11223344/55667789` for the same guest path.
- **With an ACP assignment**, the IOSU application service (ACP) assigns a different directory to
  `/vol/save`. In [nand.cpp](../runtime/nand.cpp), `save_directory` uses that assignment when
  present.

`Nand::resolve` then maps the resulting path to the storage volume. The
[NAND tests](../tests/nand_test.cpp) cover both cases. See the
[volume map](architecture.md#storage) for other mounts.

## System configuration

The system configuration is UC and the settings services built on it: eco mode, input manager,
GamePad audio mode and message LED.

| Build | Served by |
|---|---|
| Recompiled coreinit (`--coreinit all`) | Recompiled AUXIL's `/dev/usr_cfg` and `/dev/im` ([IOSU processes](#iosu-processes)), which read and write the same files themselves |
| Otherwise | `runtime/ucdb.cpp` |

### `ucdb.cpp` files

With `RECOMP_NAND`, `runtime/ucdb.cpp` uses the console's own XML files on the SLC:

| Root key | File |
|---|---|
| `eco`, `rtc`, `sys_prod`, `system` | `slc/config/<key>.xml` |
| Every other root key (`cafe`, `parent`, `im_cfg`, `DRCCfg`, ...) | `slc/proc/prefs/<root key>.xml` |

- **Reads** happen when an item is first used, and again once another writer (AUXIL, MCP's
  format) has replaced or deleted the file.
- **Writes** rewrite the whole file at each change, by temporary file and rename, in the file's own
  formatting.
- **In memory only:** keys with a volume other than `slc:` (`ram:rootflg...`), and everything
  without `RECOMP_NAND`.
- **Missing items** read as the built-in defaults of a set-up console, else as zero.
- **Unreadable files** are reported and left alone until they change.

An item's value is its text in the file. The type names are those of the guest's item types:

| Type | Name | Source |
|---|---|---|
| 1 | `unsignedByte` | Read from the system titles |
| 2 | `unsignedShort` | Read from the system titles |
| 3 | `unsignedInt` | Read from the system titles |
| 4 | `signedInt` | Inferred |
| 5 | `float` | Inferred |
| 6 | `string` | Read from the system titles |
| 7 | `hexBinary` | Read from the system titles |
| 8 | `complex` | Read from the system titles |

`ucdb_test` round-trips the console's own files when `UCDB_REAL_FILES` names a directory with
`config/` and `proc/prefs/`. The make target defaults to the dump in `build/dumps/console/system`.

## IOSU processes

For the request and reply path, see [IOSU and IPC](iosu.md).

### Building `iosu.so`

```sh
target/release/rpxrecomp iosu build/dumps/fw/fw-body.bin -o build/recomp/iosu
```

This reads the decrypted `fw.img` body and builds `iosu.so`, recompiled from ARM and Thumb.

| Option | Effect |
|---|---|
| `--process <name> ...` | Processes to include. Default: `MCP`, `ACP`, `FPD` and `AUXIL`. A bundle needs MCP |
| `--listing <file>` | Write the instructions the analysis reached instead |

### Running the processes

The host program runs those processes before root starts (`runtime/iosu.cpp`), from:

- `RECOMP_IOSU`, if set
- else `iosu/iosu.so` beside its directory (`build/recomp/iosu` for `build/recomp/host/cafe`)

Their threads run one at a time by priority, as on the console's IOSU core. They run on a stand-in
for the IOSU kernel's system calls (`runtime/iosu_ipc.cpp`): threads, message queues, timers,
heaps, semaphores, resource managers, client policies and IPC.

Startup:

1. MCP starts every process's services, as on the console.
2. For the processes the bundle leaves out, the host registers their services with MCP's `/dev/pm`
   and takes part in their start and stop.
3. The PowerPC side starts once MCP takes the PowerPC out of reset and answers the PowerPC kernel's
   startup request.

MCP keeps the lines processes write to its `/dev/syslog`, and the IOSU log gets a copy.

### Host devices

The processes reach the host's `/dev/fsa` and other host devices through IPC.

| Device | Source | Behavior |
|---|---|---|
| `/dev/bsp`, `/dev/crypto` | `runtime/ios_bsp.cpp`, `runtime/ios_crypto.cpp` | Answer the BSP attributes and CRYPTO commands the processes send |
| `/dev/ccr_cdc` | `runtime/ios_ccr.cpp` | Reports one associated GamePad, which ACP checks for before a launch that needs one |
| `/dev/nim`, `/dev/boss`, `/dev/ndm` | `runtime/ios_offline.cpp` | Answer as on a console that is offline |
| `/dev/ac_main` | `runtime/ios_offline.cpp` | Answers as offline, except that it tells IOSU's processes whether the network is up |

CRYPTO and BSP details:

- CRYPTO checks certificates against the root key in its read-only data, which the bundle carries.
- Its one key in use has a fixed stand-in.
- CRYPTO and BSP use the console ID from the NAND's device-bound application tickets.

> [!WARNING]
> If no device-bound ticket identifies a Cafe console, or the tickets disagree, the runtime uses a
> stand-in ID, and device-bound titles may fail MCP's ticket check.

BOSS keeps the news storage the Wii U Menu registers, which the HOME Menu's Notifications opens,
until the host exits.

### Launching titles

Every title but root launches through MCP (`launch_title` in `runtime/iosu_ipc.cpp`). As the
console's kernel does, the runtime's PowerPC kernel asks MCP to prepare the title and launch it
into the process's RAM partition. That sets the title ID the process's requests carry, its policies
and its file system access.

MCP requires a valid signed ES ticket for the title in `slc/rights`; all ticket, metadata and
certificate signatures are verified against the console's root key.

A title whose TMD has no certificate chain appended, such as Mii Maker, also needs
`slc/rights/sys/cert.sys`. `nand init` copies it from `system/rights` in the dump.

### PowerPC requests

The PowerPC side reaches every node the processes register through the same IPC. A PowerPC
process's request:

- comes from its client identity: 14 plus its RAMPID (the Wii U Menu and games share the
  foreground application's partition, 7)
- carries its title ID
- has its buffers copied into IOSU memory and back

| Process | Nodes | Clients |
|---|---|---|
| MCP | `/dev/mcp` | The recompiled coreinit |
| AUXIL | `/dev/usr_cfg`, `/dev/im` | `VPADRead` reports the GamePad's HOME button to `/dev/im`, as vpadbase does |
| ACP | `/dev/acp_main`, `/dev/pdm` | The recompiled `nn_acp`, `nn_spm`, `nn_pdm` and `nn_nim` |
| FPD | `/dev/act`, `/dev/fpd` | The recompiled `nn_act` and `nn_fp` |
| Host (offline) | `/dev/boss` | The recompiled `nn_boss` |

> [!IMPORTANT]
> Titles on the recompiled coreinit need MCP and AUXIL. A title that uses one of the libraries
> above needs the process that serves it: without it in the bundle, the nodes do not exist.

### Preferences after a format

Before IOSU starts, `runtime/ios_startup.cpp` fills missing UC items for the processes the bundle
leaves out. Existing values survive, including saved network profiles. The Menu needs NIM's
delivery settings to start. AUXIL serves UC for the guest, but the callers decide what to create.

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

Not in the table:

- Recompiled FPD creates accounts on the MLC under `usr/save/system/act`.
- No startup preference writes were found for the kernel, BSP, CRYPTO, USB, NSEC or TEST.
- In the firmware, NET uses an in-memory default for `nn.ndm.bg_daemons_enabled`, and BOSS writes
  `nn.boss.bgdl_testmode_enabled` only on request.

> [!NOTE]
> `nn.acp.spm.default_volume_id` holds a 16-byte, NUL-terminated USB volume name. When no drive is
> selected, the Menu clears only the first byte (0x0227b89c). ACP saves all 16 bytes, but `nn_spm`
> stops comparing at the first NUL (0x02003f08), so the trailing bytes can vary between boots.

### Network

#### Sockets

`/dev/socket` (`runtime/ios_socket.cpp`) runs the console's IPv4 sockets on the host's:

- TCP and UDP
- bind, listen and accept
- select
- the socket options titles set
- DNS lookups, through the host's resolver

Each open of the device is a session. Its sockets are numbered from 1 to 31, as nsysnet's `select`
masks allow, and closing the session closes them.

A blocking call that has to wait is kept and answered from a host thread, so the PowerPC core that
asked keeps running other threads. IOSU callers wait on their own thread.

#### TLS

`/dev/nsec/nssl` (`runtime/ios_nssl.cpp`) runs TLS on OpenSSL over those sockets.

| Certificates | Source |
|---|---|
| Server certificates for `NSSLAddServerPKI`, `NSSLAddServerPKIGroups` | The console's certificate store title (`0005001b/10054000` on the NAND) |
| A title's own server certificates | `NSSLAddServerPKIExternal` |
| Exported store certificates | `NSSLExportInternalServerCertificate`, `NSSLExportInternalClientCertificate`. The Nintendo eShop needs these to start |
| A title's own client certificate and key | `NSSLSetClientPKIExternal`. These are sent |

> [!NOTE]
> The store's client certificates have encrypted keys. A client certificate is therefore exported
> with an RSA key made for the run, and a server that asks for a client certificate refuses the
> connection.

#### Connection profiles

`/dev/net/ifmgr/ncl` (`runtime/ios_ncl.cpp`) serves `nsysnet`'s netconf functions:

- **Profiles:** the six connection profiles, kept in `NETCfg0` to `NETCfg5` and `NETCmn` as on the
  console. On first start with the network on, the startup profile is saved as a wired DHCP
  connection, so the console counts as set up.
- **Interfaces:** Ethernet is up with the host's address while the network is on. Wi-Fi is down.

ACP reads `NETCmn` before it starts a title that needs the network. The Wii U Menu and System
Settings read the profiles through `nn_ac`.

#### Network time

On a connected boot, the host's NIM stand-in records network time on the virtual NAND before ACP
starts. It keeps a valid `mlc/usr/save/system/acp/networkTime/offset.dat`. Offline boots leave the
files alone, so a previously synchronized NAND keeps its time and a fresh one has none.

How ACP stores and returns the time:

1. ACP takes the live offset from ACT (0xe0016160).
2. It saves it at 0xe00168bc as one big-endian 64-bit value: Unix time minus the RTC count, in
   microseconds.
3. Without live time, `ACPGetNetworkTime` needs the saved offset and a zero or absent
   `rtcflag0.dat` (0xe0016224). Saving a new offset clears that four-byte flag.
4. The PowerPC library subtracts the epoch difference before returning the time to the caller
   (`nn_acp` 0x0200c944).

The virtual RTC counts from 2000, so the epoch difference is 946684800000000 microseconds. Both
clocks follow host time in UTC, or the same simulated time with `RECOMP_FRAME_CLOCK`.

#### Console clock

The console has no time zone. Its clock holds the time its owner set, and MCP keeps that as an offset
from the RTC count in `rtc.xml`. The virtual console starts from the host's local time instead,
because an offset from a dump belongs to that console's own RTC. `OSGetTime` and the IOSU calendar
show local time, and the RTC count stays in UTC.

A clock set by a program is saved in the NAND's `clock` file, as seconds from the host's local time,
and applies in later runs. Delete the file to follow the host again. `RECOMP_FRAME_CLOCK` ignores both
the time zone and the file.

#### `nn_ac`

The HLE `nn_ac` connects when the network is on. It reports the host's address, netmask, gateway
and DNS servers, with a fixed stand-in MAC address, and reads and writes the same profiles.

These devices serve the recompiled `nsysnet` and `nlibcurl` (`--coreinit all`). The HLE sockets and
curl stay offline.

When the network is off, an `nn_ac` connection fails with the result NET gives most failures.
`GetLastErrorCode` answers its error code, 103-4100, which titles such as Friend List show.
