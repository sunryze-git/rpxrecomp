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

First set, installing and compiling. The full `make test` still has to run on the final branch.

- **1:** `nand install` compares all files, not the version number, since DLC dumps can differ without a new
  one. A different copy is staged, checked, written out and exchanged with the installed one in a single
  rename. Verified with Rust tests, and on a private NAND copy with a changed real update: 20 installs, killed
  at up to 4 seconds, always left one complete version, and the saves stayed the same.
- **2:** The bundle scan compares a game's program files, with its update's in place of its own, with the
  hashes in the bundle. Verified with rpx_source_test and process_test. In Cafe, a changed update made its
  game "Outdated build", Play compiled it, and adding the first update again made it ready.
- **4, in part:** Closing or quitting asks during every task except verifying. Running games are not done.
- **6:** The recompiler names a file, an encrypted game and any other folder, with what to choose. A folder
  dropped before the storage exists is chosen as the dump, or says what comes first.
- **8:** Backups have another name until they are complete. Stopping create, reset or a copy removes its
  files. Copies are writable.
- Cancel says that a game compiles from the beginning. The outdated row names what to compile, and leaves out
  games that are not in the storage.

Not run: a compile of a real game to its end, a full disk, a real drag and drop, and a file system that cannot
exchange folders, where replacing fails and keeps the installed title.

## Friction

- The Qt tests do not link outside the dev shell, so they need `scripts/shell.sh`.

## Later

- Saves that an older Cafe copied read-only stay read-only. `nand verify` could repair them.
- Cancel while code is generated waits until that ends, which takes several seconds for a large game.
- Adding the ticket of a game bought after the dump without a reset.
- Recompiling games after a release fixes the recompiler.
