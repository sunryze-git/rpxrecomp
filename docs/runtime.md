# Runtime reference

## Virtual NAND

One tree can hold the storage of every title instead of a `vol` per bundle:

```sh
target/debug/rpxrecomp nand init --from build/dumps/console [<nand>]
target/debug/rpxrecomp nand migrate build/recomp/bundles [<nand>]
target/debug/rpxrecomp nand verify [<nand>]
target/debug/rpxrecomp nand upgrade [--from <dumps>] [<nand>]
```

`<nand>` defaults to `${XDG_DATA_HOME:-$HOME/.local/share}/rpxrecomp/nand`, where the programs
look when neither `RECOMP_NAND` nor `RECOMP_VOL` is set. Saves made there are the only copy.

- `init` needs a directory holding `storage_mlc01` and, beside it, `system`. `mlc` is the MLC: the
  storage's `sys` and `usr`, and the volume's other directories as the console formats them. `slc`
  is the SLC: the OS title from `system/title`, and `config` and `proc/prefs` from `system/config`
  and `system/proc/prefs`, which hold the console's own settings (private: the tree is created
  owner-only). `system/rights`, if present, becomes `slc/rights`, the ES tickets MCP checks before it
  launches a title. `slccmpt`, the vWii's SLC, starts empty. Files are copied with shared data where the
  file system allows. Settings missing from the dump (`cafe.xml`, `caffeine.xml`) get the runtime's
  first-run values. `usr/save/system/act` stays empty: FPD creates the first account when it finds
  none. Each system title whose `meta.xml` declares a common save size gets its `user/common` save
  directory, as an installed title has it. MCP lists a title by its `code/app.xml`, which the dumps
  leave out of data titles; the EULA title (`0005001b/10051000`), whose version the Wii U Menu
  reads, gets one with its ID and app type and the other values zero. `nand.json` records the
  layout version, the dump and a sha256 of every file seeded. `init` refuses a directory that is
  not empty.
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
`recomp-crash-<time>-<pid>.txt`, which adds the guest registers, the last 16 imports the thread
called, and each guest thread's state (running, sleeping, or the mutex, event or queue it waits
on), call stack and last imports. Guest registers are as of the thread's last call into the
runtime, since translated code keeps some in host registers in between. SIGQUIT (`Ctrl+\`)
writes the same report as `recomp-dump-...` and lets the program continue, which helps with hangs.

## Environment variables

| Variable | Effect |
|---|---|
| `RECOMP_VOL` | Host directory that stands in for `/vol` |
| `RECOMP_NAND` | Host directory of a virtual NAND tree (`mlc`, `slc`, `ram`) that stands in for the console's volumes. The program takes the tree's lock and `ram` is emptied at start. `rpxrecomp nand init` creates one |
| `RECOMP_TRACE` | Log every imported function call with its arguments and result |
| `RECOMP_SUMMARY` | Print call counts per imported function at exit |
| `RECOMP_CRASH_DIR` | Directory for crash reports and the default IOSU log (default: `build/run-output` when `build/` exists in the working directory, else `${XDG_STATE_HOME:-$HOME/.local/state}/rpxrecomp/logs`) |
| `RECOMP_TITLE_ID` | Hexadecimal title ID returned by `OSGetTitleID`, instead of the compiled-in one |
| `RECOMP_GX2_LOG` | Log every GX2 command and surface size query |
| `RECOMP_GX2_LISTS` | Log display lists as they are recorded and replayed |
| `RECOMP_GX2_SHOT` | Capture both displays at a flip and exit. For several captures, give increasing frame numbers separated by commas. Intermediate images use `shot_<frame>_tv.png` and `shot_<frame>_drc.png`. The final pair is `shot_tv.png` and `shot_drc.png`. |
| `RECOMP_LATTE_RENDER` | Enabled by default for `--gx2 real` bundles; set to `0` to record Latte CP packets without rendering |
| `RECOMP_LATTE_FRAME_STATS` | Log flip interval, CPU and elapsed draw time, draw counts and new shader stages, programs and pipelines. `deferred` counts draws queued behind compilation. |
| `RECOMP_LATTE_SHADER_TIMES` | Log shaderc time and GLSL byte count once for each newly compiled vertex or fragment module. |
| `RECOMP_LATTE_SYNC_SHADERS` | Set to `1` to wait for shader and pipeline creation at each draw. The default records pending draws in guest order. |
| `RECOMP_VK_VALIDATION` | Set to `1` to enable Vulkan validation and synchronization validation. |
| `RECOMP_TAP` | `x,y,frame`: hold the stylus at that GamePad pixel for a few frames from that frame. Separate several with `;` |
| `RECOMP_PRESS` | `buttons,frame`: hold the GamePad buttons (hexadecimal `VPAD` mask, `8000` is A) for a few frames from that frame. Separate several with `;` |
| `RECOMP_AUDIO_DUMP` | File to also write the mixed audio into (raw 16-bit stereo, 48 kHz) |
| `RECOMP_AUDIO_AUX_RMS` | Log the foreground title's aux return RMS and the RMS change made by its callbacks, both after return gain and in 16-bit PCM units |
| `RECOMP_AUDIO_DEVICE` | `tv` or `drc` to hear one device's mix; both are summed by default |
| `RECOMP_SYSCONFIG` | `name=b0,b1,...[;name=...]`: the bytes a system configuration item reads as, in stored order, for this run only. Nothing of it is saved, and a write by the program replaces it. It applies to `runtime/ucdb.cpp`, not to AUXIL's `/dev/usr_cfg` |
| `RECOMP_SYSCONFIG_LOG` | Log each system configuration item the program reads or writes |
| `RECOMP_KERNEL_LOG` | Log each system call of the recompiled coreinit with its arguments and results, kernel messages and rendezvous arrivals |
| `RECOMP_COLD_BOOT` | `1` tells root the console was powered on (cold boot) rather than restarted (warm boot, the default). Root draws its splash either way |
| `RECOMP_PPC_LOG` | File for the PowerPC side's system log (`OSReport` and the kernel's messages); default stdout, `-` for stderr |
| `RECOMP_IOSU` | The `iosu.so` from `rpxrecomp iosu` whose processes to run, instead of `iosu/iosu.so` beside the host program's directory ([IOSU processes](#iosu-processes)) |
| `RECOMP_IOSU_LOG` | File for the IOSU processes' system log, each line tagged with the process; default `iosu-<host pid>.log` in `RECOMP_CRASH_DIR` (or `build/run-output` / `$XDG_STATE_HOME/rpxrecomp/logs`), `-` for stderr |
| `RECOMP_IOSU_TRACE` | Log every IOSU system call with its arguments and result |
| `RECOMP_STRICT_TICKETS` | Set to `1` to make MCP refuse launches when a title has no ES ticket in `slc/rights` (default: real tickets are verified when present, and missing tickets fall back with a log message) |
| `VK_DRIVER_FILES` | Select the Vulkan ICD manifest for the host. |
| `SDL_VIDEODRIVER=offscreen` | Run without a window, for screenshots |
| `SDL_AUDIODRIVER=dummy` | Run without an audio device |

The TV and GamePad pictures share the same width and keep their aspect ratios. Drag the
window edges to change the layout. The pictures sit side by side in a wide window and stack
when that gives them more room.

Input: the mouse over the GamePad picture is the stylus (hold the left button to touch). Arrow
keys are the +Control Pad, Z/X/A/S are A/B/X/Y, Q/W are L/R, Enter is + and Backspace is -.

Controllers: SDL3 gamepads are opened as they connect and closed as they leave
(`runtime/display_gamepad.h`), and several act as one. Face buttons follow the letters on the
controller (A is A on an Xbox and a Switch controller; PlayStation Cross, Circle, Square and Triangle
are A, B, X and Y), the D-pad is the +Control Pad, the shoulder buttons are L and R, the triggers are
ZL and ZR, Start and Back are + and -, the stick clicks are the stick clicks, and the sticks report
their travel after a 10% radial dead zone together with the console's stick direction buttons. HOME is
the Misc1 button (Share, Capture) or Back and Start together. The pad adds to the keyboard:
`InputState::pad_buttons` is kept apart from `buttons`. Only the GamePad exists, so `KPADReadEx`
still reports no controller.

Qt does not see SDL's events. With the library, a thread of the host reads the controllers and asks
`cafe_ui_input_target` where they go: to the guest while a view of it has the keyboard focus (written
straight into `g_input`), to the menu while the window is active and the menu has the focus, and nowhere
while no window is active. For the menu the host calls `cafe_ui_key`, which delivers a `Qt::Key` event
to the window like a keyboard key: the D-pad and the left stick are the arrow keys (they repeat while
held), A is Return, B is Back, L and R are Page Up and Page Down (previous and next tab), and the
Guide button is Escape, which opens and closes the menu over a running title. Back steps from the
page's controls to the tab bar and from there closes the menu. A button held when the guest gets the
controller back, such as the B that closed the menu, stays unpressed until released. Without the
library the main loop handles the same events and drives the guest only while the SDL window has the
focus.

The host program's main thread owns the window (`runtime/gx2_vk_host.cpp`). It pumps the window's
events and presents the scan buffers that the program's drawing thread fills with
`GX2CopyColorBufferToScanBuffer` and flips with `GX2SwapScanBuffers`. The guest program runs on other
threads. Closing the window, SIGINT and SIGTERM end the run with exit status 0.

With `libcafe_ui.so` next to the program (built from `ui/` with Qt 6 by `make host`), that library owns
the window instead. The host creates the Vulkan device with the instance extensions the library asks
for, and the library draws its Qt Quick interface on the same device and graphics queue. Each frame the
host composes the shown scan buffers into an image for the library, which shows it as a texture; Escape
opens the interface over it. The library holds the host's queue lock from the start of its frame to the
end, so its submit and present never overlap the host's. Without the library, with `CAFE_UI=sdl` or with
the offscreen video driver, the host opens a bare SDL window as before.

Started without arguments in a window, the host first shows the library: the titles found in the bundles
with their `meta.xml` names and `meta/iconTex.tga` icons (`ui/titles.cpp`). Launching one runs the whole
system with that title as the coldboot title in the same window. Stop re-executes the host, because a
guest cannot be unloaded, and returns to the library. The library reaches the host through the
`CafeUiHost` table in `ui/cafe_ui.h` (`launch`, `stop`, `setting`): the `setting` keys `volume`
(`audio_set_volume`), `gamepad` and `arrangement` take effect immediately and are stored in
`~/.config/cafe` by the library. The NAND page runs `rpxrecomp nand verify|init` and erases a NAND only
when it holds `nand.json` and `mlc/`; the Logs page shows stderr, which the library tees through a pipe.

Settings > GamePad > Placement puts the GamePad screen in the window beside the TV, hides it, or shows it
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
`ui/fonts/OFL.txt`). The files are compiled into the library's resources and loaded with `QFontDatabase`
at startup, so a machine without Fira Sans draws the same text; the Logs page keeps the system monospace.

When another process takes the foreground, the window keeps the last frame until the new owner flips a
frame it copied to a scan buffer. A process that gives up the foreground saves the frame it shows, as
GX2's foreground release does, and the next process reads it with `GX2GetLastFrame`: the HOME Menu draws
over the title it covers, and a title that fades in starts from the previous screen.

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
Nothing else exists.
`/vol/save/common` and `/vol/save/<persistent id>` are the running title's save directories.
The router is `runtime/nand.cpp`; `make -C tests check` runs its host tests and those of the IOS
layer, the kernel stand-in and the window's main thread (the last with SDL's offscreen driver and
injected events).

On the recompiled coreinit (`--coreinit all`), UC and the input manager are recompiled AUXIL's
`/dev/usr_cfg` and `/dev/im` ([IOSU processes](#iosu-processes)), which read and write the same files
themselves. Elsewhere the system configuration (UC and the settings services built on it: eco mode, input
manager, GamePad audio mode and message LED) is `runtime/ucdb.cpp`. With `RECOMP_NAND` it is the console's own XML files on
the SLC: `slc/config/{eco,rtc,sys_prod,system}.xml` and `slc/proc/prefs/<root key>.xml` for every other root
key (`cafe`, `parent`, `im_cfg`, `DRCCfg`, ...), read when first used and written whole, by temporary file and
rename, at each change, in the file's own formatting. The value of an item is its text in the file; the
type names are those of the guest's item types (1 `unsignedByte`, 2 `unsignedShort`, 3 `unsignedInt`,
6 `string`, 7 `hexBinary`, 8 `complex` as read from the system titles; 4 `signedInt` and 5 `float` are
inferred). Items not in a file read as the built-in defaults of a set-up console, else as zero. Keys with
a volume other than `slc:` (`ram:rootflg...`) and everything without `RECOMP_NAND` stay in memory. A file
this dialect cannot read is reported and left alone. `ucdb_test` round-trips the console's own files when
`UCDB_REAL_FILES` names a directory with `config/` and `proc/prefs/` (the make target defaults to the dump
in `build/dumps/console/system`).

## IOSU processes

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
bundle carries. Its one key in use and the device ID, which the console takes from its own data, have
fixed stand-ins. The host's `/dev/ccr_cdc` (`runtime/ios_ccr.cpp`) reports one associated GamePad, which
ACP checks for before a launch that needs one. `/dev/nim`, `/dev/boss`, `/dev/ac_main`, `/dev/ndm`,
`/dev/socket` and `/dev/nsec/nssl` answer as on a console that is offline (`runtime/ios_offline.cpp`).
BOSS keeps the news storage the Wii U Menu registers, which the HOME Menu's Notifications opens, until the
host exits.

Every title but root launches through MCP: the runtime's PowerPC kernel asks MCP to prepare the title and
launch it into the process's RAM partition, as the console's kernel does (`launch_title` in
`runtime/iosu_ipc.cpp`). That sets the title the process's requests carry, its policies and its file
system access. MCP checks the title's ES tickets in `slc/rights` first; when a NAND has no ticket for
a title (`-262152`), `iosu_mcp_ticket_fallback` logs once and allows the launch unless
`RECOMP_STRICT_TICKETS=1` is set. A title whose TMD has no certificate chain appended, such as Mii Maker,
still needs `slc/rights/sys/cert.sys` (copied by `nand init` when `system/rights` is in the dump).

The PowerPC side reaches every node the processes register through the same IPC: a PowerPC process's
request comes from its client identity (14 plus its RAMPID; the Wii U Menu and games share the foreground
application's partition, 7) and carries its title ID, with its buffers copied into IOSU memory and back.
MCP serves `/dev/mcp` to the recompiled coreinit this way. AUXIL serves `/dev/usr_cfg` and `/dev/im`, and
`VPADRead` reports the GamePad's HOME button to `/dev/im` as vpadbase does. ACP serves `/dev/acp_main` and
`/dev/pdm` to the recompiled `nn_acp`, `nn_spm`, `nn_pdm` and `nn_nim`, and FPD serves `/dev/act` and
`/dev/fpd` to the recompiled `nn_act` and `nn_fp`. The recompiled `nn_boss` reaches the offline
`/dev/boss`. Titles on the recompiled coreinit need MCP and AUXIL, and a title that uses one of those
libraries needs the process that serves it: without the bundle the nodes do not exist.
