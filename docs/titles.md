# Title compatibility

The titles this project has been run against, with where each one stands. Status comes from boot
surveys and fixes recorded in the project's task list and GitHub issues, last updated 2026-12-23.

| Status | Meaning |
|---|---|
| Works | Reaches its main screen and is usable |
| Partial | Runs, with a known fault or a missing feature |
| Needs the Menu | Only starts when the Wii U Menu launches it |
| Broken | Does not get past boot |
| Unchecked | No result since the last relevant fix |

## Games

| Title | Title ID | Status | Notes |
|---|---|---|---|
| Splatoon | `0005000010176900` | Partial | Boots and reaches the tutorial. Glossy skin/clothes fixed in #64; in the tutorial, scene brightness no longer changes with internal resolution (#19, fixed in #60, checked 2026-12-22 at 0.5x, 1x, 2x and 4x in the reported lesson, and at 1.5x only in the lesson before it). Later scenes and the console's brightness are not checked |
| Mario Kart 8 | `000500001010EC00` | Works | Title screen and menus render. A boot crash in `SaveDataManager` on one `main` build did not reproduce on later builds (SNRYZ-206) |
| New Super Mario Bros. U | `0005000010101D00` | Works | Starts Story Mode and plays the beginning of the first level, including losing a life and trying again (checked 2026-12-23). Compiling failed with `REL24 ... target 00000000 is unaligned or out of range` until unnamed weak references were accepted. Finishing a level, saving and multiplayer not yet tested |
| Pikmin 3 | `000500001012BD00` | Partial | Tested with Update and DLC installed: creates save data, plays the opening movie to its end and reaches the first dialogue. The movie sometimes never starts and the TV stays black, because file reads answer sooner than on the console (#169). Play past the first dialogue not yet tested |
| The Legend of Zelda: The Wind Waker HD | `0005000010143500` | Partial | Creates save data and plays from the title screen through file creation to the opening story with buttons and touch. Gameplay is untested. The renderer still reads back about 8 MB in every frame (#124) |
| Minecraft: Wii U Edition | `00050000101D9D00` | Works | Tested with Update and DLC installed: reaches the main menu, creates a new world and renders it at 60 FPS. Longer play, saving and online play not yet tested |
| BIT.TRIP Presents... Runner2 | `000500001011AF00` | Unchecked | Did not start on 2026-12-23 at `139371bf`: the signature on the only ticket at hand does not verify, so MCP refuses the title with -262152 (#29). The Wii U Menu shows the same refusal as a deleted Nintendo Network ID. Needs a valid ticket in `slc/rights` |

## System titles

| Title | Title ID | Status | Notes |
|---|---|---|---|
| Wii U Menu | `0005001010040100` | Works | The default title. Launches the others |
| HOME Menu | `000500301001010A` | Works | Opens with the HOME button over a running title. Like on the console, it is not launched as a title |
| System Settings | `0005001010047100` | Works | Shows the system version when the NAND has the version title |
| Mii Maker | `000500101004A100` | Works | |
| Parental Controls | `0005001010048100` | Works | |
| User Settings | `0005001010049100` | Works | |
| Notifications | `000500101004D100` | Works | |
| Daily Log | `000500101004C100` | Works | Play records written before the timestamp fix keep bad dates |
| Download Management | `000500301001810A` | Works | Overlay applet |
| Internet Browser | `000500301001210A` | Partial | Loads pages, with JavaScript interpreted ([generated code](internals.md#generated-code)) |
| Friend List | `000500301001510A` | Partial | Shows its error screen, since the local accounts have no Nintendo Network ID |
| Miiverse | `000500301001610A` | Partial | Starts, but its online features need Nintendo Network, which is gone |
| Nintendo eShop | `000500301001410A` | Partial | Starts with a valid network time, then stops at error 111-1809 when it connects |
| Wii U Chat | `000500101005A100` | Needs the Menu | Reads the frame the Menu saved, and the Menu asks for an NNID first |
| Health and Safety Information | `000500101004E100` | Works | Contents, a chapter, the language page and closing to the Menu, checked 2026-12-23 at `139371bf` (#29). A dump in which homebrew replaced `safe.rpx` with a payload loader stays black |
| Wii U Electronic Manual | `000500301001710A` | Works | Overlay applet, opened with Manual in the HOME Menu. Checked 2026-12-23 with the manuals of Mii Maker and Splatoon (#28). At `139371bf` it showed a disc error |
| Account Settings | `000500101004B100` | Partial | Not built by `make system`. Its pages came from Nintendo's account server. Checked offline only, on 2026-12-23: it starts, shows error 120-6406, and draws nothing more after OK (#28) |
| System Transfer | `0005001010062100` | Broken | Not built by `make system`. Reads an unmapped address at start, right after calls to `nlibnss2`, which is not implemented. Checked 2026-12-23 (#28) |
| System Updater | `0005001010045100` | Broken | Not built by `make system`. MCP refuses it with -6, since it runs on a second OS title, `00050010100040FF`, which `nand init` does not install. Checked 2026-12-23 at `139371bf` (#28) |

## Keeping this current

- Update a row when a fix or a regression changes what a title does.
- Put the task ID in the notes so the claim can be traced.
- Move the date at the top only after rechecking, not when editing a note.
