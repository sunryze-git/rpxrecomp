# Tested software

Roastery is experimental. Its primary focus so far has been whole-system bring-up—booting `root`,
the Wii U Menu, the HOME Menu, system applets, real GX2/TCL, and the ARM IOSU processes from a
console dump. Commercial games are early and still rough around the edges.

## Status legend

| Status | Meaning |
|---|---|
| **Works** | Boots, renders, and core navigation or functionality works |
| **Partial** | Boots and shows UI or gameplay, with missing features, graphical issues, or stability problems |
| **Doesn't boot** | Fails to start, hangs early, or relies on unsupported online/hardware services |
| **Untested / TBD** | Built or planned, awaiting verification notes |

## System OS and applets

| Title | Bundle | Status | Notes |
|---|---|---|---|
| System boot (`root.rpx`) | `root` | **Works** | Draws boot splash, starts HOME Menu and coldboot title, recycles cleanly on title switches |
| Wii U Menu | `menu` | **Works** | Boots into plaza and grid; launches titles through `OSLaunchTitlel` and MCP |
| HOME Menu | `hbm` | **Works** | Opens over titles running on recompiled `coreinit` + `AUXIL`, composites over the saved last frame, launches overlay applets |
| System Settings | `set` | **Works** | Runs and persists SLC config XMLs; displays real system version once the NAND has the version title (`roast nand upgrade`) |
| Download Management | `dlmgr` | **Works** | Launches as an overlay applet from the HOME Menu and exits cleanly back to it |
| Internet Browser | `browser` | **Partial** | Reaches the start page from HOME on HLE and real GX2; GamePad Settings and Close work; runtime PPC codegen execution and live web browsing are unsupported/untested |
| Mii Maker | `mii` | **Untested / TBD** | Needs `slc/rights/sys/cert.sys` from the console dump; camera features unavailable without a device |
| Daily Log | `activitylog` | **Untested / TBD** | Built by `make system`; fill in verification notes |
| Parental Controls | `pcl` | **Untested / TBD** | Built by `make system`; fill in verification notes |
| Notifications | `notif` | **Untested / TBD** | Built by `make system`; opens BOSS news storage registered by the Wii U Menu |
| Health & Safety | `safe` | **Untested / TBD** | Built by `make system`; fill in verification notes |
| User Settings | `usersettings` | **Untested / TBD** | Built by `make system`; local NAND accounts only (no NNID) |
| Wii U Chat | `chat` | **Doesn't boot** | Requires camera hardware and Nintendo online services |
| Friend List | `frd` | **Doesn't boot** | Requires a Nintendo Network ID (local NAND accounts have none) |
| Miiverse | `miiverse` | **Doesn't boot** | Does not start; depends on discontinued online service |
| Nintendo eShop | — | **Doesn't boot** | Does not start; console dumps contain no executable for eShop and online services are unsupported |

## Commercial games

Commercial game support is still early and buggy. Add verified entries below as titles are tested
(include whether tested with `--gx2 real` or `--gx2 hle` and any notable graphics/audio/crash issues):

| Title | Status | Notes |
|---|---|---|
| New Super Mario Bros. U | **Partial** | Launches and runs; graphical artifacts around edges of water |
| Mario Kart 8 | **Doesn't boot** | Currently fails to launch |
| Splatoon | **Untested / TBD** | Not tested yet |

> [!NOTE]
> Online services, Wii Remotes, amiibo/NFC, camera hardware, and devkitPPC homebrew RPXs are not
> supported yet. See [Internals and limits](internals.md#limits) for the full technical breakdown.
