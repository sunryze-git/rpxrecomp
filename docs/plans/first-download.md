# First download

## Goal

A new user downloads Cafe from GitHub, follows one page and plays a first game. What cannot work is said before
the long compile, not after it.

## Where people stop today

Walked on 2026-12-24 with the AppImage of 7865bb72 in a private home, with synthetic files. Ranked by how many
people each point would stop. The ranking is a judgment, not a measurement.

| # | Stop | Who | Evidence |
|---|---|---|---|
| 1 | No download. The build needs Git, Podman or Docker and a 4 GB build image | Everyone | No releases or tags |
| 2 | The decrypted firmware body. Cafe explains what is wrong with a file, but no page says how to get one | Nearly everyone who gets past 1 | Getting started, setup step 1 |
| 3 | The system dump: homebrew, FTP and seven folders, and nobody has followed the page from start to finish | Many | Getting started says so |
| 4 | A ticket that is not in the dump: maybe every disc game, and games installed after the dump. The second needs a new dump and a storage reset | Many. Disc games are unchecked | `src/nand/install.rs` |
| 5 | Firmware of another version is accepted and may fail later (#189) | Unknown | `src/iosu.rs` checks only the ELF |
| 6 | A console that is not from the USA. The first game can still be added, but HOME Menu and all apps except the Wii U Menu are left out without a word | Every European and Japanese user | A synthetic European dump with six apps shows "0 of 1 built". Fixed IDs in `system-titles.txt`, `kernel.h`, `core.cpp`, `session.cpp`, `hle_misc.cpp`, `consolestore.cpp`. No game from another region was tried |
| 7 | A ticket with a bad signature installs and compiles, then the start fails (#190) | Few | Reproduced with an unsigned synthetic ticket |
| 8 | No word on disk space or time. A game is copied, so it needs its size again. Mario Kart 8 and Splatoon took 5 to 6 minutes on 12 threads | Slow or full PCs | No space check in the code, `llvm-default.md` |
| 9 | A game that does not run yet. Seven are listed | Many, after all the work | `docs/titles.md` |

What already works: each wrong dump or firmware file gets a clear reason, steps tick only when the files pass,
and a missing Vulkan driver gives a message.

## Done criteria

Scope A, the release (this branch):

1. A tag `v*` makes GitHub Actions build the AppImage and leave a **draft** release with the AppImage, its
   SHA-256, a build attestation and the source archive. A person publishes it. Proof: a run on a test tag in a
   fork or a manual run without a tag.
2. Two builds of one commit from an empty cache give the same SHA-256, or the plan names what differs.
   Debian packages come from a fixed snapshot. Proof: both checksums.
3. The source archive holds the source of each bundled GPL and LGPL program and library, with the recipes and
   patches of the toolchain, each checked by hash. The package fails to build when one is missing. Proof: the
   script's list against both `SOURCES.txt` files.
4. The acceptance test passes in CI on Debian 13, Ubuntu 24.04, Fedora and Arch. Proof: the logs.
5. `Cafe --version` shows the tag. The release notes name what was tested, what was not, known limits and whether
   games compile again. Proof: the draft.
6. README Quick start is requirements, download, open Cafe and a link. Building moves to usage. Issue forms ask for the version
   Cafe shows. Proof: each statement read against the app.

Scope B, fail early (its own branch and PR, before the release):

7. An install refuses a ticket whose signature does not verify, before anything is copied (#190). Proof: Rust
   tests with a synthetic key chain, and `nandstore_test`.
8. Cafe says so when the firmware is not the tested version, and the guide names that version (#189). It is a
   warning, since other versions were not tried. Proof: `nandstore_test`.
9. European and Japanese dumps offer their HOME Menu and system apps, and HOME opens that HOME Menu. Proof: synthetic dumps of the
   three regions in the Rust, setup and Qt tests. A real one is **manual (user)**.
10. Before a copy, Cafe checks for enough free space, and step 3 says that compiling takes minutes. Proof:
    `nandstore_test`.

Before publishing, **manual (user)**:

11. Someone else's PC runs the draft and starts a game. Three newcomers finish setup from the page alone, and
    where they stop is written down.
12. An installed older AppImage is replaced by the draft, and games, saves and settings are still there.

## Chunks

- [ ] A1. Pin the Debian snapshot, compare two builds. `packaging/linux/builder`, `build.sh`
- [ ] A2. Collect the sources. `packaging/linux/sources.sh`, `toolchain/README.md`
- [ ] A3. Release workflow and acceptance on four distributions. `.github/workflows/release.yml`, `packaging/linux/tests`
- [ ] A4. README Quick start, getting started, usage, issue forms, release notes template
- [ ] B1. Ticket signatures
- [ ] B2. Firmware version
- [ ] B3. Regions
- [ ] B4. Space and time

## Progress

## Friction

- `podman build --output type=local` left image layers out for cached images. `podman export` of a container gave the whole system.
- The first UI walk and image builds ran beside another thread's timed run, before the bench was on main.
- Key presses of `CAFE_UI_KEYS` are lost when two windows open at once.

## Later

- Add the tickets of games installed after the dump without a reset.
- Find out whether a console keeps a ticket for a disc game.
- Flatpak or a package repository, an update check that is off by default, delta updates.
- Windows (#21, #191), after the Linux release.
- Console settings (languages and countries) for other regions.
