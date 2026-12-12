# Tested software

What has been tried on Roastery so far. Most work has been on system boot (`root`, the Wii U Menu,
the HOME Menu, system applets, real GX2 and IOSU); games are still buggy.

Status labels:

- **Works**: boots, renders and core navigation works.
- **Partial**: launches, with missing features, graphical artifacts or crashes.
- **Doesn't boot**: fails to launch or depends on unsupported services or hardware.
- **Untested**: built or listed, not checked yet.

## System titles and applets

| Title | Bundle | Status | Notes |
|---|---|---|---|
| System boot (`root.rpx`) | `root` | Works | Draws boot splash, starts HOME Menu and coldboot title, recycles on title switch |
| Wii U Menu | `menu` | Works | Boots into plaza and grid; launches titles via `OSLaunchTitlel` and MCP |
| HOME Menu | `hbm` | Works | Opens over titles on recompiled `coreinit` + `AUXIL`, launches overlay applets |
| System Settings | `set` | Works | Reads and writes SLC config XMLs; shows real version once NAND has the version title |
| Download Management | `dlmgr` | Works | Runs as an overlay applet from the HOME Menu and exits back to it |
| Internet Browser | `browser` | Partial | Reaches start page from HOME on HLE and real GX2; runtime PPC codegen and browsing untested |
| Mii Maker | `mii` | Untested | Needs `slc/rights/sys/cert.sys` from dump; camera unavailable |
| Daily Log | `activitylog` | Untested | Built by `make system` |
| Parental Controls | `pcl` | Untested | Built by `make system` |
| Notifications | `notif` | Untested | Opens BOSS news storage registered by the Wii U Menu |
| Health & Safety | `safe` | Untested | Built by `make system` |
| User Settings | `usersettings` | Untested | Local NAND accounts only |
| Wii U Chat | `chat` | Doesn't boot | Needs camera and online services |
| Friend List | `frd` | Doesn't boot | Needs a Nintendo Network ID |
| Miiverse | `miiverse` | Doesn't boot | Online service; does not start |
| Nintendo eShop | - | Doesn't boot | No executable in dump; online service |

## Games

| Title | Status | Notes |
|---|---|---|
| New Super Mario Bros. U | Partial | Launches; graphical artifacts around edges of water |
| Mario Kart 8 | Doesn't boot | Does not launch |
| Splatoon | Untested | Not tested yet |

Online services, Wii Remotes, amiibo/NFC, camera hardware and devkitPPC homebrew RPXs are not
supported. See [Limits](internals.md#limits) for the rest.
