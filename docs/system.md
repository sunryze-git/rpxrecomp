# System boot

During [system boot](#booting-the-whole-system), the PowerPC supervisor `root` starts
the HOME Menu and a main application called the *master title*.

- The HOME Menu runs as an overlay that can take the foreground while the master stays loaded.
- The Wii U Menu, where you select a title, can itself be the master.

These programs use the console's coreinit library and [IOSU services](runtime.md#iosu-processes).

## Recompiled coreinit

`--coreinit <export,...>` recompiles the OS title's `coreinit.rpl` and binds the listed exports to it.

- Every other export stays a host function.
- `--coreinit all` binds them all.
- This is how coreinit's own process and title-switch code runs.

Functions it calls that need the host scheduler, heaps or logging (`src/overrides.rs`) become calls to
`host_*` functions in `runtime/coreinit_host.cpp`.

The [host PowerPC kernel](../runtime/kernel.cpp) handles coreinit's system calls. It:

- tracks the foreground owner
- switches between processes
- delivers kernel messages
- manages the 64 MiB foreground bucket
- manages coreinit's drivers, including the runtime's audio driver

The implementation follows the behavior inferred from how coreinit uses each call.

### Running root on its own

To build root without the rest of the system, select the coreinit exports it uses.

```sh
C=build/dumps/console/system/title/00050010/1000400a/code
target/debug/rpxrecomp $C/root.rpx -o build/recomp/root --coreinit \
    OSGetSystemMessageQueue,OSReceiveMessage,OSSendAppSwitchRequest,OSReleaseForeground,\
OSSavesDone_ReadyToRelease,OSGetCallArgs,OSEnableHomeButtonMenu,OSLaunchTitlel,OSGetTitleID,\
__OSRecycle,__OSRootLoadShared,__OSZeroProcessMemory,__KernelGetInfo,__OSGetTransitionAudioBuffer,\
__OSSetTransitionAudioSize,OSDriver_Register,OSDriver_Deregister
```

Root draws its splash, starts the error display and the HOME Menu, then waits for the master title.

> [!NOTE]
> A run of root alone has no master title. The error display does not run yet: a stand-in takes
> the foreground from root and hands it straight back.

## Booting the whole system

![For an installed title, cafe starts IOSU and root. Root starts the HOME Menu first and the master title second. A standalone RPX skips root.](system-boot.svg)

Before root runs, MCP starts the [IOSU services](iosu.md) and answers the PowerPC kernel's
startup request.

With no arguments, `build/recomp/host/cafe` shows a library of titles from `build/recomp/bundles`.

| Case | What happens |
|---|---|
| Standalone RPX bundle | Has no installed title ID and starts directly |
| Installed title chosen in the library | Boots `build/recomp/root` on the user's NAND and overrides the initial title |
| `cafe --boot` or a headless run without a bundle | Boots immediately |
| `RECOMP_COLDBOOT_TITLE` set | Boots immediately |

Root then starts two programs:

1. The HOME Menu (`hbm.rpx`, title `000500301001010A`, built with `--slot hbm`), as process 5.
2. The selected title or, by default, `system.default_title_id`.

Close Software returns to `system.default_title_id` even when the library or
`RECOMP_COLDBOOT_TITLE` selected a different title at startup.

The system bundles built by `scripts/setup.sh` run the recompiled coreinit. For titles built with
the host coreinit, its process functions (`runtime/coreinit_proc.cpp`) make the same kernel requests:

- the system message queue
- releasing and acquiring the foreground on all three cores, with the OSDriver callbacks
- switch requests and call arguments
- the copy data in region 7 of the foreground bucket, which moves with the foreground

Nintendo's `proc_ui` runs on top.

## Launching titles

![The running title requests a replacement and exits. Root recycles the master. The new coreinit reads the arguments saved by the kernel.](system-switch.svg)

When the master requests another title, `prepare` in [kernel.cpp](../runtime/kernel.cpp) copies the title ID
and arguments before asking the master to exit. The caller can free its argument buffer
as soon as the request returns.

Root can request the default title while the old master is still running. The sequence is:

1. The kernel keeps the pending choice and waits for the master to exit.
2. The kernel sends root the recycle message.
3. Once all three cores enter the recycle call, the kernel creates the new process and
   [asks MCP to launch it](architecture.md#how-the-two-sides-talk).

[The launch test](../tests/kernel_test.cpp) checks that the new process receives the
original arguments.

### Launch paths and special cases

#### Launch calls

- `_SYSLaunchTitleByPathFromLauncher` calls `OSLaunchTitleByPathl` with the title directory.
- Launches by path, by title ID (`OSLaunchTitlel/v`) and restarts (`OSRestartGame`) all prepare
  the next master and tell the current one to exit.
- The new coreinit reads the NUL-separated argument list with `__KernelGetInfo(3)`. Without an
  explicit list it gets the RPX name.
- Sysapp also passes structured data in the [foreground bucket](memory.md#switching-the-active-view).

#### Returning to the Menu

- System Settings switches to HOME, which launches the default title.
- If the master exits on its own, root also starts the default title.
- **No recompiled program.** The titles that launch one wait forever after an error, so the kernel does not
  answer with one:
  - For a game of the library, in Cafe's window, the launch call waits while the guest is paused and Cafe
    compiles the game. The launch then goes on with the new bundle.
  - When that is canceled or fails, the Wii U Menu starts in its place.
  - When the Wii U Menu launches a missing system app, Cafe names the app and restarts the Menu without the app's arguments.
  - Otherwise, and without a compiled Wii U Menu, the running title gets its normal EXIT. The run ends when
    root asks for the next title.

#### Processes and applets

- **Process numbers.** Each title runs as the process number sysapp gives it
  (`SYSGetUPIDFromTitleID`):

  | Title | Process |
  |---|---|
  | Wii U Menu | 2 |
  | Wii U Electronic Manual | 4 |
  | HOME Menu | 5 |
  | Internet Browser, Miiverse, Nintendo eShop, Friend List, Download Management | 8, 9, 10, 11, 12 |
  | Games and the other system titles, such as System Settings | 15 |

- **Overlay applets.** Applets the HOME Menu opens, such as Download Management (`000500301001810A`),
  share the overlay's address space and RAM partition (4). Build them with `--slot overlay`. The kernel
  starts one the first time the HOME Menu switches to it.
- **Missing programs.** A stand-in takes the foreground for the HOME Menu or an applet without a recompiled
  program and returns it to the title that asked. It keeps the foreground of a game or the Wii U Menu for 100 ms,
  since coreinit's memory driver does not survive an acquire that follows its release at once.

#### Menu and titles

- The Menu checks the installed version with `nn_vctl` before launching a tile.
- The launch sound a title plays with `AXStartTransitionAudio` has a host stream of its own. It fades
  out as its parameters ask once the next title calls `AXInit`.

> [!TIP]
> Rebuild older Menu bundles that lack `nn_vctl` if installed titles incorrectly ask for an update.

#### Titles with launch requirements

| Title | Behavior |
|---|---|
| HOME Menu | Never launched as a title. Runs only as root's process 5 |
| Wii U Chat | Only starts from the Wii U Menu, as on the console. Reads the frame the Menu saved with `GX2GetLastFrame` and traps without one |
| Nintendo eShop | Panics when `ACPGetNetworkTime` is invalid, which it is until the console has fetched the time online (`usr/save/system/acp/networkTime/offset.dat`) |

The Menu asks for an NNID before it launches Wii U Chat or the eShop.
