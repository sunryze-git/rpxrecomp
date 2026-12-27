# Title compatibility

How far each title got when someone tried it. **Unknown** means that no result is recorded, not that it fails.

| Milestone | Reached when |
|---|---|
| Boots | The title shows its first screen or menu |
| Gameplay | The player controls the game itself, past menus and movies |
| Save and reload | A save made in the game loads after a restart |
| Long play | An hour or more without a restart |

## Games

| Title | Boots | Gameplay | Save and reload | Long play | Last result |
|---|---|---|---|---|---|
| [Splatoon](#splatoon) | Yes | Yes, the tutorial | Unknown | Unknown | 2026-12-23, `d94746b5` |
| [Mario Kart 8](#mario-kart-8) | Yes | Unknown | Unknown | Unknown | 2026-12-23, `d94746b5` |
| [New Super Mario Bros. U](#new-super-mario-bros-u) | Yes | Yes, the first level | Unknown | Unknown | 2026-12-23 |
| [Pikmin 3](#pikmin-3) | Yes | Unknown | Unknown | Unknown | 2026-12-23 |
| [The Wind Waker HD](#the-legend-of-zelda-the-wind-waker-hd) | Yes | Unknown | Unknown | Unknown | 2026-12-23 |
| [Minecraft: Wii U Edition](#minecraft-wii-u-edition) | Yes | Yes, a new world | Unknown | Unknown | 2026-12-21 or before |
| [Runner2](#bittrip-presents-runner2) | Unknown | Unknown | Unknown | Unknown | 2026-12-23, `139371bf` |

A revision is given where it was recorded.

### Splatoon

`0005000010176900`

- The maintainer played the tutorial by hand, including swimming in ink ([#16](https://github.com/sunryze-git/rpxrecomp/issues/16), [#17](https://github.com/sunryze-git/rpxrecomp/issues/17)). The dated result is a later timing run that reached it.
- Can hang at launch under CPU load ([#250](https://github.com/sunryze-git/rpxrecomp/issues/250); hung in 22 of 45 constrained-CPU starts).
- Later scenes are not checked, and brightness has not been compared with a console.
- In the tutorial, brightness stays the same at 0.5x, 1x, 2x and 4x internal resolution ([#19](https://github.com/sunryze-git/rpxrecomp/issues/19)).

### Mario Kart 8

`000500001010EC00`

- Timing runs load a race and draw its start ([#10](https://github.com/sunryze-git/rpxrecomp/issues/10)). Driving and finishing a race are not recorded.
- Can crash during loading ([#291](https://github.com/sunryze-git/rpxrecomp/issues/291)).

### New Super Mario Bros. U

`0005000010101D00`

- Starts Story Mode and plays the beginning of the first level, including losing a life and trying again.
- Finishing a level and multiplayer are not recorded.

### Pikmin 3

`000500001012BD00`

- Tried with its update and DLC. Creates save data, plays the opening movie and reaches the first dialogue.
- The movie sometimes never starts and the TV stays black: the decoder gives up when it reads the movie before the game has opened the file. Delaying file replies by 1 to 5 ms avoided it in a small test. Console timing has not been measured ([#169](https://github.com/sunryze-git/rpxrecomp/issues/169)).

### The Legend of Zelda: The Wind Waker HD

`0005000010143500`

- Creates save data and goes from the title screen through file creation to the opening story, with buttons and touch.
- The renderer reads back about 8 MB in every frame ([#124](https://github.com/sunryze-git/rpxrecomp/issues/124)).

### Minecraft: Wii U Edition

`00050000101D9D00`

- Tried with its update and DLC. Reaches the main menu, creates a world and draws it at 60 FPS.
- Online play is not recorded.

### BIT.TRIP Presents... Runner2

`000500001011AF00`

- Not started yet. The signature on the only ticket at hand does not verify, so MCP refuses the title with -262152 ([#29](https://github.com/sunryze-git/rpxrecomp/issues/29)).
  The Wii U Menu shows the same refusal as a deleted Nintendo Network ID. It needs a valid ticket in `slc/rights`.

## System titles

| Status | Meaning |
|---|---|
| Works | Reaches its main screen and is usable |
| Partial | Runs, with a known fault or a missing feature |
| Needs the Menu | Only starts when the Wii U Menu launches it |
| Broken | Does not get past boot |

A date in the notes says when a title was last checked. Rows without one have no recorded date.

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
| Health and Safety Information | `000500101004E100` | Works | Contents, a chapter, the language page and closing to the Menu, checked 2026-12-23 at `139371bf` ([#29](https://github.com/sunryze-git/rpxrecomp/issues/29)). A dump in which homebrew replaced `safe.rpx` with a payload loader stays black |
| Wii U Electronic Manual | `000500301001710A` | Works | Overlay applet, opened with Manual in the HOME Menu. Checked 2026-12-23 with the manuals of Mii Maker and Splatoon ([#28](https://github.com/sunryze-git/rpxrecomp/issues/28)). At `139371bf` it showed a disc error |
| Account Settings | `000500101004B100` | Partial | Not built by `make system`. Its pages came from Nintendo's account server. Checked offline only, on 2026-12-23: it starts, shows error 120-6406, and draws nothing more after OK ([#28](https://github.com/sunryze-git/rpxrecomp/issues/28)) |
| System Transfer | `0005001010062100` | Broken | Not built by `make system`. Read an unmapped address at start on 2026-12-23. The recompiler now includes `nlibnss2` when available. Startup and its IOSU requests need a retest ([#192](https://github.com/sunryze-git/rpxrecomp/issues/192)) |
| System Updater | `0005001010045100` | Broken | Not built by `make system`. MCP refuses it with -6, since it runs on a second OS title, `00050010100040FF`, which `nand init` does not install. Checked 2026-12-23 at `139371bf` ([#28](https://github.com/sunryze-git/rpxrecomp/issues/28)) |

## Keeping this current

- Change a milestone only for a result you saw, and set the date and the revision (`git rev-parse --short HEAD`).
- When a title gets worse, say so in its notes and link the issue.
- Report results with the [compatibility form](https://github.com/sunryze-git/rpxrecomp/issues/new?template=compatibility.yml).
