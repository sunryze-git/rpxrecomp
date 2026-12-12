# System boot

Besides single titles, rpxrecomp runs the console's own OS: `root`, the HOME Menu and the system
applets, on top of a recompiled coreinit and the [IOSU processes](runtime.md#iosu-processes).

## Recompiled coreinit

`--coreinit <export,...>` recompiles the OS title's `coreinit.rpl` and binds the listed exports to it.
Every other export stays a host function. `--coreinit all` binds them all. This is how coreinit's own
process and title-switch code runs.

Functions it calls that need the host scheduler, heaps or logging (`src/overrides.rs`) become calls to
`host_*` functions in `runtime/coreinit_host.cpp`.

The system calls the recompiled code makes go to a host stand-in for the PowerPC kernel
(`runtime/kernel.cpp`). It covers:

- the foreground owner and the switches between processes
- kernel messages
- the 64 MiB foreground bucket
- coreinit's drivers, with the runtime's audio as one of them

What each call does is inferred from coreinit's callers.

To run root's boot this way:

```sh
C=build/dumps/console/system/title/00050010/1000400a/code
target/debug/rpxrecomp $C/root.rpx -o build/recomp/root --coreinit \
    OSGetSystemMessageQueue,OSReceiveMessage,OSSendAppSwitchRequest,OSReleaseForeground,\
OSSavesDone_ReadyToRelease,OSGetCallArgs,OSEnableHomeButtonMenu,OSLaunchTitlel,OSGetTitleID,\
__OSRecycle,__OSRootLoadShared,__OSZeroProcessMemory,__KernelGetInfo,__OSGetTransitionAudioBuffer,\
__OSSetTransitionAudioSize,OSDriver_Register,OSDriver_Deregister
```

Root draws its splash, starts the error display and the HOME Menu, then waits for the master title.
A run of root alone has no master title. The error display does not run yet: a stand-in takes
the foreground from root and hands it straight back.

## Booting the whole system

With no arguments, `build/recomp/host/cafe` shows a library of titles from
`build/recomp/bundles`. Standalone RPX bundles have no installed title ID and start directly.
Choosing an installed title boots `build/recomp/root` on the user's NAND and overrides
the initial title. SDL and offscreen runs boot immediately, as does setting
`RECOMP_COLDBOOT_TITLE`.

1. Root starts the HOME Menu (`hbm.rpx`, title `000500301001010A`, built with `--slot hbm`) as
   process 5.
2. Root starts the selected title or, by default, `system.default_title_id`.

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

- The Menu checks the installed version with `nn_vctl` before launching a tile. Rebuild older Menu
  bundles that lack this library if installed titles incorrectly ask for an update.
- `_SYSLaunchTitleByPathFromLauncher` calls `OSLaunchTitleByPathl` with the title directory.
  Launches by path, by title ID (`OSLaunchTitlel/v`) and restarts (`OSRestartGame`) all prepare
  the next master and tell the current one to exit. Root recycles and starts the prepared title
  through MCP. Its request for the default title preserves the pending launch and its arguments.
- The new coreinit reads the NUL-separated argument list with `__KernelGetInfo(3)`. Without an
  explicit list it gets the RPX name. Sysapp also passes structured data in the foreground bucket.
- To return to the Menu, System Settings switches to HOME, which launches the default title.
  If the master exits on its own, root also starts the default title.
- The Wii U Menu runs as process 2 and every other title as 15, as sysapp numbers them
  (`SYSGetUPIDFromTitleID`).
- Applets the HOME Menu opens, such as Download Management (`000500301001810A`), share the overlay's
  address space and RAM partition (4). Build them with `--slot overlay`. The kernel starts one the
  first time the HOME Menu switches to it.
- The launch sound a title plays with `AXStartTransitionAudio` has a host stream of its own. It fades
  out as its parameters ask once the next title calls `AXInit`.
- Some titles only start from the Wii U Menu, as on the console. The HOME Menu is never launched
  as a title: it runs only as root's process 5. Wii U Chat reads the frame the Menu saved with
  `GX2GetLastFrame` and traps without one. The Nintendo eShop panics when `ACPGetNetworkTime` is
  invalid, which it is until the console has fetched the time online
  (`usr/save/system/acp/networkTime/offset.dat`). The Menu asks for an NNID before it launches
  Wii U Chat or the eShop.
