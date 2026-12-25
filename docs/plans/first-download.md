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

## Decisions

The user approved both scopes on 2026-12-24, and decided:

- The release is built as a draft. Only the user publishes it, and pushes, PRs and tags need their own yes.
- Cafe may name the version and SHA-256 of the one firmware body it was tested with.
- Decrypting the firmware stays out of Cafe and its docs.
- Pull requests that change the packaging build and test the package on GitHub, without a draft.
- The first version is `v0.1.0`. Merging, the tag and publishing are still to be decided.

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

7. An install refuses a game whose ticket has a wrong signature, before anything is copied (#190). The
   certificates come from the console's own `cert.sys`. Updates and DLC are not refused, as nobody has seen MCP
   refuse those. Proof: Rust tests with a synthetic key, and a count over real tickets.
8. Cafe says so when the firmware is not the tested version, and the guide names that version (#189). It is a
   warning, since other versions were not tried. Proof: `nandstore_test`.
9. European and Japanese dumps offer their HOME Menu and system apps, and HOME opens that HOME Menu. Proof: synthetic dumps of the
   three regions in the Rust, setup and Qt tests. A real one is **manual (user)**.
10. Before a copy, Cafe checks for enough free space on ext4. Btrfs and others can share or compress blocks, so
    a check there could refuse a copy that fits. Step 3 says that compiling takes minutes. Proof: a Rust test and
    an install into a small file system.

Before publishing, **manual (user)**:

11. Someone else's PC runs the draft and starts a game. Three newcomers finish setup from the page alone, and
    where they stop is written down.
12. An installed older AppImage is replaced by the draft, and games, saves and settings are still there.
13. The draft opens with a double click through FUSE, makes its desktop shortcut and finishes setup in the window.
    The acceptance test covers none of these.
14. The package is rebuilt on a main that has #263. A game compiled by an older package then shows that it needs
    compiling again, and Play compiles Cafe's system files and the game to the end.
15. Find mods in the package loads the catalog from GitHub over HTTPS on the four distributions, with the
    system's certificates, and says so when there is no connection.

## Chunks

- [x] A1. Pin the Debian snapshot, compare two builds. `packaging/linux/builder`, `build.sh`
- [x] A2. Collect the sources. `packaging/linux/sources.py`, `toolchain/README.md`
- [x] A3. Release workflow and acceptance on four distributions. `.github/workflows/release.yml`, `packaging/linux/tests`
- [x] A5. Bundle libXrandr. SDL crashes on X11 without it, instead of naming the missing Vulkan driver
- [x] A4. README Quick start, getting started, usage, issue forms, release notes template
- [x] B1. Ticket signatures
- [x] B2. Firmware version
- [x] B3. Regions
- [x] B4. Space and time

## Progress

- The AppImage of 7865bb72 passed the acceptance test on Debian 13, Ubuntu 24.04 and Arch. On a minimal Fedora 43
  it crashed while showing that Vulkan is missing. Hiding libXrandr on Arch gave the same crash.
- Of 119 records in the tickets of one console, 111 verify and 8 do not. A second implementation agrees. One of
  the 8 is the game that MCP is known to refuse (#29). Two are DLC. With one bit changed, none verifies.
- The AppImage runtime has libfuse (LGPL) built in, which `SOURCES.txt` did not name.

- Two clean builds of 93c9ee1b in different folders are the same file, SHA-256
  `bed0389d55b9c7a78ad96bf5635c93f75c3a6006a89e346a81e77e7ab7e1138e` for both. Before the fix, file times made
  them differ. Not fixed to a version: the Arch image of the acceptance test and GitHub's runner. Neither gets
  into the package.
- The new package passes the acceptance test on Debian 13, Ubuntu 24.04, Arch and the minimal Fedora 43 that crashed.
  It uses a software Vulkan driver and synthetic files. No game was played with it.
- Checksums from the recipes or the publishers confirm all but two: GitHub's archives of ICU and the AppImage runtime.
- An independent review of 36ae82b3 held the release on three points, all fixed: files kept from an earlier
  download went into the source archive unchecked, a manual run on a tag could make a draft, and nothing compared
  the version in the package with the tag. A changed, cut off, longer or missing Debian file is now downloaded
  again. The draft job has not run yet, because it needs a tag on GitHub.
- The package of b2cc5aae, built as `v0.1.0`, carries that version and passes the acceptance test on the four
  distributions. Its source archive has 41 upstream files and 40 Debian packages, 1.4 GB.
- The first run on GitHub passed: the build with its sources in 12 minutes, then the acceptance test on the four
  distributions. The draft job was skipped, as it should be without a tag.
- Scope B is merged (#231). An independent review found six faults, which were fixed first.
- Criterion 14: the first real run failed in two ways. Cafe asked for a console dump that was gone, and after a
  reboot the recompiler refused its own files. Both are fixed (#287). The package of d985a758, which GitHub built with
  that fix, then compiled Cafe's root program and Splatoon in 448 seconds without a dump, over builds of an older package on
  private copies, and started the game to its title screen. It has to be repeated with the final package.
- An older AppImage still starts its own build of Splatoon after the new one opened the same storage.
- Criterion 15: Find mods reaches GitHub over HTTPS in the package on the four distributions, and says so when there
  is no connection. The catalog is still empty, so no download was tested. The images of Debian and Ubuntu
  needed `ca-certificates`.

## Friction
- ftp.gnu.org drops large downloads, so the sources come from a mirror.

- `podman build --output type=local` left image layers out for cached images. `podman export` of a container gave the whole system.
- The first UI walk and image builds ran beside another thread's timed run, before the bench was on main.
- A test run went outside the bench while a timed run was active.
- A squash onto an `origin/main` that had moved took back other changes, noticed before the push.
- Shared bench jobs waited up to an hour, and each step of `test-core` queued again. One slot around all of it helps.
- Mistakes in the test script cost several bench slots: a wrong temporary folder, a game that MCP refuses.
- Key presses of `CAFE_UI_KEYS` are lost when two windows open at once.

## Later

- Add the tickets of games installed after the dump without a reset.
- System apps that games open through sysapp's title IDs, the Mii database path and MCP's settings are still
  those of an American console.
- On the Storage page, drop "Dump:" and "Firmware:" from the texts below rows of that name. The guide needs them.
- Find out whether MCP refuses DLC with a wrong ticket.
- Find out whether a console keeps a ticket for a disc game.
- Flatpak or a package repository, an update check that is off by default, delta updates.
- Windows (#21, #191), after the Linux release.
- Console settings (languages and countries) for other regions.
