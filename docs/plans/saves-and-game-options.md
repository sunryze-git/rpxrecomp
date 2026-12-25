# Saves, options for each game and a review of Cafe

## Goal

A player can go back to an earlier save without risking the current one, and can change a few settings for one game.
Both follow the design in [cafe-interface.md](cafe-interface.md). The review of the whole app adds a short list of small fixes.

Three stacked PRs, in this order: **A** restoring saves, **B** options for each game, **C** small fixes from the review.

## A. Restoring saves

### Decisions

- **Where:** Game settings, Save data. Under the two rows of today, a **Backups** list, newest first: date, size, and where it
  came from when that is not a plain backup of this game (`Made before a restore`, `From a backup of every game`).
- **Which archives count:** those in the backups folder that hold this title's folder, whatever their name. The name comes from
  the game's title and can change or be shared, the title ID inside cannot. Archives that cannot be recognized are left
  out, and the log names them. The list reads only up to the first file of this title. A restore reads the whole archive first,
  and refuses one that is damaged further on.
- **What is restored:** the title's whole folder under `usr/save`: every user, the shared data and `meta`. Nothing is merged.
- **The question:** a dialog with both dates (last change of the current save, and the backup's), that all saves of this game for
  every user are replaced, and that the current ones are backed up first. That sentence has the strongest text, the dates are
  the quieter ones. Cancel has the focus.
- **Undo:** the backup made before the restore is a normal one in the same list. Folders without any file are no saves, and get none.
- **While a game runs or a job is busy:** the list shows, the buttons are off, and a line says what to stop.

### Steps of a restore, and what an interruption leaves

`rpxrecomp nand restore-save BACKUP TITLE NEW-BACKUP [NAND]` does all of it and holds the storage's lock from the first step to the
last. No game can start and save between the backup of the current save and its replacement, which would lose that progress.
It reuses `lock`, `Staging` and `exchange`, which adding a game relies on. `rpxrecomp nand backups FOLDER TITLE` makes the list.

| Step | Stopped here, the save is |
|---|---|
| 1. Take the lock, which a running game holds | Old, untouched |
| 2. Unpack only `usr/save/<title>` into a staging folder beside the save. The archive has to read to its end | Old |
| 3. Refuse links, anything else that is no file or folder, and a backup without files. Write everything to disk | Old |
| 4. Back up the current save to NEW-BACKUP. If that fails, it ends | Old |
| 5. Exchange the two folders in one step (`renameat2` with `RENAME_EXCHANGE`). With no current save, rename | Old or new, always whole |
| 6. Remove the replaced folder | New. A leftover staging folder goes with the next restore |

Where the file system cannot exchange folders, the restore ends with the old save in place and says so.

### Done criteria

1. The list holds the backups of this game only, also from an "All saves" archive and after the game's name changed, newest first.
   `nandstore_test`
2. Restoring gives back exactly the archived files, and a file that is only in the current save is gone. Rust test
3. The backup before the restore holds the replaced save, and restoring that one returns to it. Rust test
4. The old save is byte-identical after each of: a cut-off archive, an archive without this title, one with a link or a path that leads
   outside, a failed backup, a storage in use, a failed exchange, and `SIGKILL` at steps 1 to 4. Rust test and `nandstore_test`
5. `SIGKILL` at step 5 or 6 leaves the old or the new save complete, and the next restore works. Rust test, killed at the first sight of the
   exchanged folder and at 60 other times
6. Another game's saves and `usr/save/system` do not change. Rust test
7. With a controller alone: open the list, read the question, cancel, restore. Focus never leaves the page. `window_test`
8. Captures in Light and Dark, at 960 by 636 and 760 by 480: list, question, no backups, running game, failure.
9. The lock is held during both the backup of the current save and the unpacking, and until the end. Rust test, with a `tar` that
   tries to take it
10. **Manual (user):** restore a backup of one real game and load it.

## B. Options for each game

### Decisions

- **Where:** a new first tab in Game settings, **Options**. The others keep their order.
- **Which:** only what depends on the game.

| Option | Why for one game | Applies |
|---|---|---|
| Renderer mode | Accurate only where Performance draws something wrong | At once |
| Internal resolution | Light games can go higher than heavy ones | At once |
| Compatibility mode | For a game that crashes or looks broken | Next start |
| Exact multiply-add | Correct but 3 to 4 times the GPU time | Next start |
| Fast shader math | Can break effects in some games | Next start |
| GamePad screen | Some games need it, others only mirror the TV | At once |
| Motion input | Matters to a few games | At once |

- **What stays shared:** picture, volume, overlay, Vsync, anisotropy, appearance, console settings, and controller tuning and buttons.
- **How it shows:** each control has **Shared** as its first choice. The line under the name says where the value comes from:
  `1×, from Settings`, or `Only for this game. Settings has Performance.`
- **How to go back:** choose **Shared**. One row at the end restores all of them, and counts them.
- **An own value equal to the shared one is still an own value.** It stays when Settings changes.
- **Settings says so too:** while a game with its own value runs, that row in Settings names the game and its value. Otherwise
  changing it there would seem to do nothing.
- **Stored** in `~/.config/cafe` under the title ID. Nothing is written until something is chosen.
- **A title that starts another**, as the HOME Menu does: options that apply at once follow the shown game. Those read at the start keep
  the values of the game that Cafe started, and the row says "next start".
- Closing the GamePad's window hides it. With an own value for that game, this changes the own value.

### Done criteria

1. With no choices made, the host gets the same settings and environment as before. `preferences_test`
2. An own value reaches only that game, both sent (`setting`) and read at start (the environment). Another game gets the shared value.
   `preferences_test`
3. An own value that equals the default wins over a shared one that does not. `preferences_test`
4. Shared removes the stored value, and the last row removes all. `preferences_test`
5. When the running title changes, the options that apply at once follow. `preferences_test`, `window_test`
6. Settings names the running game's own value, and a bug report's text holds the values the game really had. `window_test`, `session_test`
7. Everything works with a controller alone at 760 by 480. `window_test`
8. Captures as in A8.
9. **Manual (user):** two real games with different renderer modes and GamePad screens, one after the other.

## C. Small fixes from the review

1. A backup says "Backed up today, 21:18" once, in its row, instead of a file name in the row and in a message that follows to other games.
2. Down and Up on a controller go from row to row, Left and Right within one. Today Down visits both binders of each
   button in Controls (45 presses to reach Motion input), and every button of each mod.
3. **Add game** says why it is off while a game runs or a job is busy.
4. Cafe opens at the size it was closed at, if that fits a screen.
5. On Storage, a working storage no longer says "Creating and resetting are unavailable". The Reset row says what Reset needs.
6. While another game starts, the strip under the Library shows that game, not the selected one with the other's status.

**Done:** `window_test` covers 1, 2, 3, 5 and 6. 4 is checked on a virtual display.

## Final checks for each PR

`make host`, `make -j4 test` and `git diff --check` through `scripts/bench.py run`, and an independent review of the final commit by a
model of another family.

## Chunks

- [x] A1 `src/nand/` restore and listing commands with Rust tests
- [x] A2 `ui/nandstore.*` list and restore job with `nandstore_test`
- [x] A3 `ui/GameSettings.qml` list and question with `window_test`, `docs/usage.md`
- [x] B1 `ui/preferences.*`, `ui/cafe_ui.cpp` own values with `preferences_test`
- [x] B2 Options tab, the note in Settings, `docs/usage.md`
- [x] C the six fixes

## Progress

The user approved A, B and C in that order on 2026-12-24, with commits on this branch only.
On 2026-12-25 they approved pushing and a PR for A, then for B. Later that day they approved merging A and B, the fixes from their reviews, and the same for C.
Their approval includes criterion A9 and the strongest text of the question.

**A** is written. `make host` and `make -j4 test` passed on it before the review.
An independent review (`gpt-6.3-astra`) read the code; its own test runs were ended while they waited in the queue. It found four
problems that held it back. All are fixed: folders without files got a backup that could not be restored, the tool accepted a
backup path inside the folder it then removes, a tool that died was reported as "Your saves are unchanged", and the test with
`SIGKILL` did not prove that it hit both sides of the exchange. Smaller ones are fixed too: wording while another job runs, old rows
after a list that failed, a test that could wait forever. In the capture harness, the real pages with the real `rpxrecomp` restored an
invented save and refused one while the storage was in use, in Light and Dark. Left: A10.
**B** is written. `preferences_test`, `window_test`, `session_test` and `label_test` (1x to 2x scaling) pass. Captures of the Options tab, of a
running game and of the notes in Settings are checked in Light and Dark, at 960 by 636 and 760 by 480. `make host` and
`make -j4 test` passed on it before the review.
An independent review (`gpt-6.3-astra`) found two problems with B6, both when one game starts another: a crash before the second one
reported its ID gave a bug report with the wrong renderer settings, and the notes in Settings gave the options read at the start to
the wrong game. The report now has what Cafe last sent, and the notes name the game that Cafe started. Fixed too: a value that is not
in the list showed as **Shared**, the layout of a game that is in the main window by its own choice could not be changed while
it ran, a test that could not fail, and no test for one game starting another. Left: B9.
**C** is written. On a virtual display of 1920 by 1080, Cafe opened at the size it was closed at, maximized, at the
default for a size that does not fit, and in fullscreen as before.
An independent review (`gpt-6.3-astra`) found two problems, both fixed with tests: the message about a backup stayed next to the row that
says the same, and Down could take a control that was scrolled under the tabs for one beside them. Two tests that missed part of a
fix are stronger. `make host` and `make -k -j4 test` passed after that.
Short checks after the reviews of A and B found more: paths through links where the new backup could go with the replaced saves, and a
note in Settings that named the wrong game when the launched one had left the library. Both are fixed with tests.

The review of the app drove the real QML over a stand-in host with invented games, in Light and Dark, at 1280 by 720, 960 by 636 and 760 by 480,
and with controller keys. Not covered: a real GPU, a physical controller, a screen reader, 1.25x to 2x scaling.

## Friction

- `guard-tool.py` takes a script that draws Cafe's pages without `cafe` for one that starts a title. `bench.py debug` works, but a run of
  10 seconds then waited 7 minutes for a timed job.
- The software renderer draws no covers, because `TitleCover` masks them with an effect. The captures use a copy without it.
- `cargo fmt` formats the whole crate, which is not kept formatted. It changed 16 files that others were waiting for. Run
  `rustfmt` only on new files that declare no modules.
- The first `window_test` of a fix ran on the old code: `make` had started to compile seconds before the edit. Do not edit a tree
  whose job may just have started.
- `make -k` skips the last recipe of `check` (25 test commands) when one of its prerequisites fails. The summary names only the failed
  one, so the run looked complete but for that.
- Bench jobs waited up to 40 minutes behind timed runs, and the reviewer's were ended before they started.
- `window_test` failed once in 13 runs of the same code, at the double click on **Reset…** in Storage, which this scope does not
  change. It ran beside other tests then. Twelve more runs, four at a time, passed. The reviewer of B had one failure like it, at
  **Clear…** in Logs: a click 30 ms after a double click.

## Later

- Say on the page when the list of backups cannot be read. Today only Logs has the reason
- Restore every game from an "All saves" backup on Storage
- Delete old backups in Cafe, or keep the last few made before a restore
- Back up by itself before an update or a mod changes a game
- Button bindings and stick tuning for one game. They are kept for each controller model today
- Remove a game from the library. Cafe cannot do it at all today, and it needs its own plan for saves, updates, mods and builds
- Sort by last played
- A bug report does not know renderer variables that were set by hand (`RECOMP_LATTE_RENDERER_MODE`, `RECOMP_LATTE_RENDER_SCALE`)
- With several screens, Cafe takes the last window size if any of them has room for it, not only the one it opens on
- Say what to try when a game ends with an error Cafe does not know. Today it is only `The runtime exited with code 1.`
