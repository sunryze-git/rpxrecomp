# Adding, updating and stopping games

## Goal

Adding an update does what it says, and no single press throws away progress or a compile without a warning.

## Done criteria

1. Adding a different version of an installed title, update or DLC replaces it completely, and a failure keeps the old one. Adding the same one again says so and can still retry a failed build. Proof: Rust tests and nandstore_test.
2. A game whose update was added but not compiled counts as outdated, so Play compiles it first. This holds after a cancel, a failure and a restart of Cafe. Proof: a test of the bundle status.
3. A rebuild needed for mods is remembered after a restart of Cafe, and Play offers it. Proof: modstore_test.
4. The window's close button asks during a compile. Stop game, Switch game, Quit and the close button ask before they end a running game, with staying as the default. Proof: window_test.
5. A game that is starting can be canceled. Stopping and switching show that they are working. Proof: window_test or session test.
6. Choosing a folder that is no game, a packed game or a folder inside a game either works or says what to choose instead. Proof: tests with synthetic folders.
7. A native mod without title IDs and a Cemu pack that needs presets are refused with a reason at import, or work. Proof: modstore_test.
8. An interrupted save backup leaves no file that looks finished. An interrupted create or reset leaves no hidden copy. Files copied from a read-only dump are writable. Proof: tests.

`make test` passes on the final branch.

## Progress

All criteria are met, with the limits below. `make test` passed with the last code change.

- **1:** `nand install` compares all files, not the version number, since DLC dumps can differ without a new
  one. A different copy is staged, checked, written out and exchanged with the installed one in a single
  rename. Verified with Rust tests, and on a private NAND copy with a changed real update: 20 installs, killed
  at up to 4 seconds, always left one complete version, and the saves stayed the same. The new record is
  written before the exchange, and a failure to publish it exchanges the titles back. The same files again
  record what a stopped install did not. A dump that overlaps the installed title, and a folder on the way to it
  that is a link to elsewhere in the storage, are refused. One link to another drive is followed. Verified with Rust tests, one with a file size limit.
- **2:** The bundle scan compares a game's program files, with its update's in place of its own, with the
  hashes in the bundle. It takes the program that the compiler would, by cos.xml when there are several. A
  record that a stopped build left beside the older bundle does not count. Verified with rpx_source_test and process_test. In Cafe, a changed update made its
  game "Outdated build", Play compiled it, and adding the first update again made it ready.
- **3:** Cafe saves which code mods a game was built with when they first change. It compares them with the
  enabled ones, so undoing the change ends the need. Play compiles such a game first. Verified with
  modstore_test, nandstore_test and window_test. Play and changes to mods first read what another open Cafe
  changed. In Cafe, turning off a Splatoon patch survived a restart and
  Play started the compile.
- **4:** Stop, Switch, Quit and the close button share one question while a game runs, with staying as the
  default. The close button stops the game and keeps the window, as before. During a task it now asks instead
  of quitting. Verified with window_test, and in a virtual KWin that closed the window during a game and
  during a compile. SIGTERM still ends Cafe without a question in both.
- **5:** A starting game has Cancel in the Library and on its page. Until a game is gone, the menu says
  "Stopping" or "Switching to" it, with Stop and Resume disabled. Verified with session_test and window_test,
  and in Cafe with a game process that was frozen while it started and while it ran.
- **6:** The recompiler names a file, an encrypted game and any other folder, with what to choose. A folder
  dropped before the storage exists is chosen as the dump, or says what comes first.
- **7:** Import refuses a mod without title IDs, and a Cemu pack whose code patches use preset values that
  only its rules.txt gives. Verified with modstore_test.
- **8:** Backups have another name until they are complete. Stopping create, reset or a copy removes its
  files. Copies are writable. Two open Cafes use different names for unfinished files.
- Cancel says that a game compiles from the beginning. The outdated row names what to compile, and leaves out
  games that are not in the storage.
- The message about an added or removed mod goes when its page closes. A linked mod folder says that it is a
  link. A mod says "Changing it needs a rebuild", and names only games that are in the library.

Not run: a compile of a real game to its end, a full disk, a real drag and drop, and a file system that cannot
exchange folders, where replacing fails and keeps the installed title. Switching between two real games, the question
with a real controller, and a real Cemu pack with presets were not run either.

An independent review and a recheck reproduced eight blocking problems with replacing titles and spotting old
builds: links and overlapping folders, a record that could not be published, updates that select another program.
All are fixed. `make test` passed on the final code. The last three fixes, for a second link on the way, a disk
error while publishing and games on another drive, were not reviewed again.

## Friction

- The Qt tests do not link outside the dev shell, so they need `scripts/shell.sh`.
- A test that waits for files without a limit hangs when its fault is there, so new waits have one.
- window_test cannot see `cafe_ui.cpp`, where the close button's fault was. Main.qml now decides about closing.

## Later

- Code mods that are changed by hand in the mods folder are noticed only after a change in Cafe. The recompiler
  could record them in the bundle.
- A Cemu pack's presets.
- Saves that an older Cafe copied read-only stay read-only. `nand verify` could repair them.
- Cancel while code is generated waits until that ends, which takes several seconds for a large game.
- Adding the ticket of a game bought after the dump without a reset.
- Recompiling games after a release fixes the recompiler.
