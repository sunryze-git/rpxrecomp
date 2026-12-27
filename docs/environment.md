# Environment variables

Settings for a single run, for scripts, measurements and debugging. The source also reads variables that only its tests and
Cafe itself use, which are not listed here.

A value of **set** means any value turns the variable on, `0` included.

## Storage and identity

| Variable | Value | Effect |
|---|---|---|
| `RECOMP_VOL` | directory | Host directory that stands in for `/vol` |
| `RECOMP_NAND` | directory | Host directory of a virtual NAND tree (`mlc`, `slc`, `ram`) that stands in for the console's volumes. The program takes the tree's lock and `ram` is emptied at start. `rpxrecomp nand init` creates one |
| `RECOMP_TITLE_ID` | hex | Title ID returned by `OSGetTitleID`, instead of the compiled-in one |

## Bundles and startup

| Variable | Value | Effect |
|---|---|---|
| `RECOMP_COLDBOOT_TITLE` | hex | Start this title ID at once, without the library ([system boot](system.md#booting-the-whole-system)) |
| `RECOMP_BUNDLES` | directory | Look for bundles only here ([where bundles go](usage.md#where-bundles-go)) |
| `RECOMP_ROOT` | directory | The bundle of the console's `root` program, instead of `root` beside the host program's directory |
| `RECOMP_MODS_DIR` | directory | Mods, instead of `mods` in the virtual NAND |
| `RECOMP_ISOLATION` | `0` | Run titles without [isolation](runtime.md#isolation), and offline |
| `CAFE_UI` | `sdl` | A bare SDL window instead of Cafe's interface |

## Tracing, logs and reports

| Variable | Value | Effect |
|---|---|---|
| `RECOMP_TRACE` | `1`, or a frame | Trace imported calls and returns to stderr. A value above 1 starts tracing at that display frame |
| `RECOMP_TRACE_DIR` | directory | Enable asynchronous import tracing to a new directory. An [isolated](runtime.md#isolation) title can write to the folder it is in, so that must not be your home folder or one above it. Combine with `RECOMP_TRACE` to delay capture |
| `RECOMP_TRACE_ASYNC` | `1` | Create a trace directory beside the crash reports. An explicit `RECOMP_TRACE_DIR` takes precedence |
| `RECOMP_SUMMARY` | set | Print call counts per imported function at exit |
| `RECOMP_FAIL_ON_UNIMPLEMENTED` | `1` | Abort immediately when a guest calls an unresolved static import, dynamic export stub, or logged no-op HLE stub |
| `RECOMP_CRASH_DIR` | directory | Directory for crash reports, the default IOSU log and screenshots. Default: `build/run-output` when `build/` exists in the working directory, else `${XDG_STATE_HOME:-$HOME/.local/state}/rpxrecomp/logs` |
| `RECOMP_PPC_LOG` | file, or `-` | File for the PowerPC side's system log (`OSReport` and the kernel's messages). Default stdout, `-` for stderr |
| `RECOMP_KERNEL_LOG` | set | Log each system call of the recompiled coreinit with its arguments and results, kernel messages and rendezvous arrivals |
| `RECOMP_SYSCONFIG_LOG` | set | Log each system configuration item the program reads or writes |

## Screenshots

| Variable | Value | Effect |
|---|---|---|
| `RECOMP_GX2_SHOT` | frames | Capture both displays at a flip and exit. For several captures, give increasing frame numbers separated by commas. Intermediate images are `shot_<frame>_tv.png` and `shot_<frame>_drc.png`; the final pair is `shot_tv.png` and `shot_drc.png` |
| `RECOMP_SHOT_DIR` | directory | Directory for `RECOMP_GX2_SHOT` screenshots. Default: `RECOMP_CRASH_DIR`, else `build/run-output` when `build/` exists in the working directory, else `${XDG_STATE_HOME:-$HOME/.local/state}/rpxrecomp/logs` |

## GX2 and the Latte renderer

| Variable | Value | Effect |
|---|---|---|
| `RECOMP_GX2_LOG` | set | Log every GX2 command and surface size query |
| `RECOMP_GX2_LISTS` | set | Log display lists as they are recorded and replayed |
| `RECOMP_LATTE_RENDER` | `0` | Enabled by default for `--gx2 real` bundles. `0` records Latte CP packets without rendering |
| `RECOMP_LATTE_RENDERER_MODE` | `accurate` / `0`, `performance` / `1` | Overrides the Renderer mode setting (default `performance`). Performance mode enables tighter feedback snapshots and bounded frame-ahead sync |
| `RECOMP_LATTE_FRAME_AHEAD` | `0`, `1` | `1` enables bounded frame-ahead GPU submission retirement, `0` disables it, overriding Renderer mode |
| `RECOMP_LATTE_FRAME_STATS` | set | Log flip interval, CPU, elapsed draw and completed GPU timestamp time (`gpu`), guest execution CPU (`guest`), swapchain acquire/present time (`present`), vsync sleep time (`vsync`), wakes (`wakes`), context handovers (`handovers`), whole-process CPU (`process`), draw counts and new shader stages, programs and pipelines. `deferred` counts draws queued behind compilation, `stopgaps` those drawn with a stopgap pipeline. While stopgaps are on for a title with a prepared set, an `unprepared` line says why a draw that needs a new pipeline has no stopgap |
| `RECOMP_LATTE_CAPTURE` | file | Record GPU command work for [replay](graphics.md#capture-and-replay). This file contains title data. Keep it out of the repository and do not share it |
| `RECOMP_LATTE_CAPTURE_START` | frame | First frame to record, counted in shown frames. Default 0 |
| `RECOMP_LATTE_CAPTURE_FRAMES` | count | Number of frames to record. Default 300 |
| `RECOMP_LATTE_GENERIC_FIRST` | `0` | `0` uses exact pipelines (still compiled asynchronously unless `RECOMP_LATTE_SYNC_SHADERS=1`). By default a draw uses a stopgap pipeline, which reads any vertex layout and always tests alpha, until the exact one is ready. Only stopgaps that `cafe --prepare-shaders <bundle directory or program .so> [workers]` compiled from the title's files are used, so without that this changes nothing. Cafe's window runs it after compiling a game. `RECOMP_LATTE_SYNC_SHADERS=1` turns them off too |
| `RECOMP_LATTE_SHADER_TIMES` | set | Log shaderc time and GLSL byte count once for each newly compiled vertex or fragment module |
| `RECOMP_LATTE_SYNC_SHADERS` | `1` | Wait for shader and pipeline creation at each draw. The default records pending draws in guest order |
| `RECOMP_LATTE_CACHE_DIR` | directory | Where compiled shaders and pipelines are kept. An empty value turns the disk cache off ([pipeline cache](graphics.md#pipeline-cache)) |
| `RECOMP_LATTE_FAST_MATH` | `1` | Multiply with IEEE rules in shaders, as the Fast shader math setting does ([fast shader math](graphics.md#fast-shader-math)) |
| `RECOMP_LATTE_EXACT_MULADD` | `1` | Round MULADD and DOT4 in shaders like the console, instead of with the driver's multiply-add and dot product, as the Exact multiply-add setting does. Takes much more GPU time ([multiply-add rounding](graphics.md#multiply-add-rounding)) |
| `RECOMP_LATTE_ANISOTROPY` | `1`, `2`, `4`, `8`, `16` | Anisotropic samples for mipmapped textures, overriding the Anisotropic filtering setting ([anisotropic filtering](graphics.md#anisotropic-filtering)) |
| `RECOMP_LATTE_WIREFRAME` | `0`, `1` | `1` draws guest triangles as lines, `0` keeps them filled, overriding the Wireframe debug setting ([debug views](graphics.md#debug-views)) |
| `RECOMP_LATTE_MASK_DRAWS` | `<first>[-<last>]` | Draw those draws of each frame, counted from 0, without color, overriding the Draw without color debug setting ([debug views](graphics.md#debug-views)) |
| `RECOMP_LATTE_RENDER_SCALE` | `0.5` to `4`, in steps of `0.5` | Draw guest render targets at that multiple of their size, overriding the Internal resolution setting ([internal resolution](graphics.md#internal-resolution)) |
| `RECOMP_HOST_WORKERS` | `0` to `16` | Host threads that help the drawing thread detile large texture levels, convert depth copies and hash large ranges of guest memory. Default: a quarter of the logical CPUs, from 1 to 4. `0` does all of it on the drawing thread. The output is the same either way |

## Output picture

| Variable | Value | Effect |
|---|---|---|
| `RECOMP_OUTPUT_FILTER` | `nearest`, `bilinear`, `sharp-bilinear`, `bicubic`, `fsr` | How the TV and GamePad pictures are scaled to the window, overriding the Scaling setting ([output scaling](graphics.md#output-scaling)) |
| `RECOMP_OUTPUT_AA` | `off`, `fxaa` | Anti-aliasing on each picture before scaling, overriding the Anti-aliasing setting ([picture effects](graphics.md#picture-effects)) |
| `RECOMP_OUTPUT_SHARPEN` | `0` (off) to `1` | AMD CAS sharpening after scaling, overriding the Sharpening setting |
| `RECOMP_OUTPUT_COLOR` | `brightness,contrast,saturation` | Such as `1.1,1,1.2`. Ranges 0.5 to 1.5, 0.5 to 1.5 and 0 to 2; 1 is neutral. Overrides the color settings |
| `RECOMP_OUTPUT_HDR` | `off`, `on`, or `<nits>[,<boost>]` | HDR output for the `CAFE_UI=sdl` window: paper white in nits (80 to 480) with an optional highlight boost (0 to 1), such as `203` or `250,0.5` ([HDR output](graphics.md#hdr-output)) |

## Vulkan

| Variable | Value | Effect |
|---|---|---|
| `RECOMP_VK_VALIDATION` | `1` | Enable Vulkan validation and synchronization validation |
| `RECOMP_VK_GPU_DETILE` | `0`, `1` | `1` forces compute GPU detiling wherever supported. `0` forces the CPU reference path and disables GPU-to-GPU texel conversions. Unset selects GPU detiling for full slices on discrete GPUs, and CPU detiling on shared-memory devices and for partial row reloads ([graphics](graphics.md)) |
| `RECOMP_VK_PUSH_DESCRIPTORS` | `0`, `1` | `0` forces packed bindless texture slots in push constants. `1` requests Vulkan push descriptors when supported. Unset defaults to packed slots on RADV and Turnip and push descriptors on other drivers ([graphics](graphics.md)) |
| `RECOMP_VK_PUSH_REGISTERS` | `0`, `1` | `0` reads direct shader register addresses from stage data. `1` (the default) uses push constants whenever packed texture slots leave those fields free ([graphics](graphics.md)) |
| `RECOMP_VK_HIDE` | list | Extensions, features and `Vulkan1.3` for device selection to treat as absent, to test the fallbacks ([requirements](graphics.md#testing-the-fallbacks)) |
| `RECOMP_VK_DISABLE_OPTIONAL` | `1` | Leave optional device features unused, as the Compatibility mode setting does |
| `RECOMP_VK_DISABLE_COMPATIBLE_VIEWS` | `1` | Disable `VK_KHR_image_format_list` / mutable format-compatible image views |
| `VK_DRIVER_FILES` | file | Select the Vulkan ICD manifest for the host |

## Scripted input

See [Scripted runs](runtime.md#scripted-runs) for the format and an example.

| Variable | Value | Effect |
|---|---|---|
| `RECOMP_TAP` | `x,y,frame` | Hold the stylus at that GamePad pixel for a few frames from that frame. Separate several with `;` |
| `RECOMP_PRESS` | `buttons,frame` | Hold the GamePad buttons (hexadecimal `VPAD` mask, `8000` is A) for a few frames from that frame. Separate several with `;` |
| `RECOMP_STICKS` | `frame,leftX,leftY,rightX,rightY` | Set both sticks. Each axis ranges from -1 to 1, positive right and up. The values hold until the next entry |
| `RECOMP_MOTION` | `frame,pitch,yaw,roll` | Set GamePad motion in degrees. The first entry sets the starting pose. Later entries interpolate rotation at 60 frames per second |
| `RECOMP_INPUT_RECORD` | file | Save every GamePad sample the program reads or calibrates with (buttons, sticks, touch and motion) to a new file. Its folder has the same limit as `RECOMP_TRACE_DIR`'s |
| `RECOMP_INPUT_REPLAY` | file | Feed a recording back, one sample per read, then return to live input. Start from the same saved data as the recording. A program that seeds its random numbers from the time can still play out differently |

## Audio

| Variable | Value | Effect |
|---|---|---|
| `RECOMP_AUDIO_DEVICE` | `tv`, `drc`, `both` | Hear one device's mix, or the average of the two (`both`, the default). Overrides the Play setting ([audio](usage.md#audio)) |
| `RECOMP_AUDIO_LATENCY` | `low`, `normal`, `high` | How much mixed audio waits in the output queue. Overrides the Latency setting |
| `RECOMP_AUDIO_RESAMPLER` | `console`, `linear`, `cubic` | How voices without an explicit AX SRC type are interpolated (`console`, the default, uses the first four-tap filter bank). Overrides the Resampling setting |
| `RECOMP_AUDIO_OUTPUT` | name | Part of the name of the playback device to use, in any case. The host logs the names it finds when it opens audio. With no match it uses the system default |
| `RECOMP_AUDIO_DUMP` | file | Also write the mixed audio to this file (raw 16-bit stereo, 48 kHz) |
| `RECOMP_AUDIO_AUX_RMS` | set | Log the foreground title's aux return RMS and the RMS change made by its callbacks, both after return gain and in 16-bit PCM units |

## System and time

| Variable | Value | Effect |
|---|---|---|
| `RECOMP_SYSCONFIG` | `name=b0,b1,...[;name=...]` | The bytes a system configuration item reads as, in stored order, for this run only. Nothing of it is saved, and a write by the program replaces it. Applies to `runtime/ucdb.cpp`, not to AUXIL's `/dev/usr_cfg` |
| `RECOMP_COLD_BOOT` | `1` | Tell root the console was powered on (cold boot) rather than restarted (warm boot, the default). Root draws its splash either way |
| `RECOMP_FRAME_CLOCK` | `1`, or a Unix time `>= 946684800` | Start guest calendar time at a fixed RTC epoch (`2026-01-01 12:00:00 UTC` by default) and advance guest time from the rendered frame count instead of wall time, at 60000/1001 frames per second unless overridden. Slower boots and shader compiles then reach each capture frame at the same guest time |
| `RECOMP_REFRESH_HZ` | `1` to `1000` | Display refresh rate the program sees, in Hz. Defaults to [60000/1001 Hz](console-behavior.md#display-rate), or 60 Hz for live play on a 60.00 Hz screen. Set `60` for the old capture timestamps. A mod can ask for another rate |
| `RECOMP_FIBERS` | `0`, `1` | Run recompiled-coreinit guest contexts as stackful SysV continuations on three permanent carrier threads on Linux x86-64 (default on; disabled automatically when a hardware shadow stack is active). Set `0` to fall back to one host pthread per context vehicle |

## IOSU

| Variable | Value | Effect |
|---|---|---|
| `RECOMP_DUMP_DIR` | directory | Title directory, or its `code`, searched first for the [original files](usage.md#original-files) of a bundle |
| `RECOMP_SYSTEM_LIBS` | directory | The OS title's `code` directory, searched next for them |
| `RECOMP_FW_IMG` | file | The decrypted `fw.img` body `iosu.so` was built from |
| `RECOMP_IOSU` | file or directory | The `iosu.so` from `rpxrecomp iosu`, or its directory, whose processes to run, instead of `iosu/iosu.so` beside the host program's directory ([IOSU processes](runtime.md#iosu-processes)) |
| `RECOMP_IOSU_LOG` | file, or `-` | File for the IOSU processes' system log, each line tagged with the process. Default `iosu-<host pid>.log` in `RECOMP_CRASH_DIR` (or `build/run-output` / `$XDG_STATE_HOME/rpxrecomp/logs`), `-` for stderr |
| `RECOMP_IOSU_TRACE` | set | Log every IOSU system call with its arguments and result |

## Network

| Variable | Value | Effect |
|---|---|---|
| `RECOMP_NETWORK` | `1` | Let titles connect through the host's network. Off by default, with any other value, and for titles without [isolation](runtime.md#isolation): connecting, sending, DNS lookups, listening and joining a multicast group fail with "network unreachable", so TLS connections fail too, and `nn_ac` does not connect. Binding succeeds on the host's loopback address, so nothing from the network arrives |
| `RECOMP_NETWORK_HOST` | `1` | With `RECOMP_NETWORK=1`, let titles also connect and send to the host itself and to link-local addresses. By default loopback, `0.0.0.0/8`, `169.254.0.0/16`, the host's own addresses, multicast and broadcast answer "network unreachable", except for a title's own listening TCP and bound UDP sockets and the DNS port of the host's nameserver. So a title can broadcast to a port that it has bound itself, without `SO_REUSEADDR`. On Windows other programs can share such a port, so titles cannot broadcast there without this setting. Other LAN addresses are always allowed |
| `RECOMP_NSSL_VERIFY` | `0` | Accept any TLS server certificate. By default a server must chain to a certificate the title added, as on the console |
| `RECOMP_NET_LOG` | set | Log socket commands, connections, DNS lookups and TLS handshakes |

## SDL

| Variable | Effect |
|---|---|
| `SDL_VIDEO_DRIVER=offscreen` | Run without a window, for screenshots |
| `SDL_AUDIODRIVER=dummy` | Run without an audio device |
