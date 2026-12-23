# Setup help, messages and docs

## Goal

A new player can get from the README to a first game, and every message says what to do next.

## Done criteria

1. The README tells a player what Cafe needs and links one page that says which console folders are needed, where each goes, what the decrypted firmware is and that games need a ticket from the dump. It holds no keys and no Nintendo files. Setup step 1 links to it. Proof: read against setup.sh and nandstore.cpp.
2. Setup says that the dump and firmware must be kept, if compiling still needs them. The missing ticket message fits where it is shown. Proof: window_test or nandstore_test.
3. Games see local time, and a clock set by the player is still set at the next start. Proof: a test with a fixed time zone and offset.
4. Crash and graphics failure messages say in words what happened, with addresses and signals only under Details. Proof: crash report tests.
5. Restoring rendering defaults leaves Internet access alone. Discord stops showing a game when it ends. Proof: unit tests.
6. One name for the storage and for games across the app, no developer jargon in settings a player sees, small text at 4.5:1 or better, and names for screen readers on the library grid and repeated buttons. Proof: the diff, computed contrast and window_test.
7. README, usage and graphics pages match the app's options, page names and button names. Proof: each claim checked against the code.

`make test` passes on the final branch.

## Progress

All criteria have landed. The branch sits on `fix/adding-games`. The Rust tests and the native checks of `make test` passed there on the last code commit, run side by side. The homebrew toolchain, a D24 depth format, the collected shaders and the real UCDB files were absent, so those checks were skipped.

- **Together with adding-games:** its questions, errors and docs use the same words, including the recompiler's messages that Cafe shows. A build that does not fit is called outdated, since a changed game file can be the cause as well as another Cafe. README, usage and Getting started cover glibc 2.39, the file dialogs, replacing an installed version, and what asks before it ends a game or a task. Read against the code and covered by the tests. The combined app was not opened on a screen.

- **Getting started page (1):** `docs/getting-started.md` has the folder table, read against `scripts/setup.sh`, `ui/nandstore.cpp` and `src/nand.rs`. The FTPiiU paths and the Dumpling folders come from those tools' README and source. No one has made a dump with them and used it in Cafe. The page says that the player must bring the decrypted firmware body and that the docs do not cover how to make it.
- **Link in the app (1):** setup step 1 has **How to get these files**. `window_test` failed before it and passes now. In the built AppImage, on a private desktop with a stand-in `xdg-open`, the button passed the page's address on with the user's own environment. The address points at `main`, so it works once this branch is merged.
- **Docs against the app (7):** README, usage and graphics. The option, page and button names were compared with the QML and `ui/preferences.cpp`. The rest of those pages, such as measurements and the Windows part, was not checked again.

- **Clock (3):** the console's clock starts at the host's local time, and a time set by a program is kept as an offset in `clock` in the storage. Checked in the console's own apps at 20:40 in UTC-5: Daily Log showed the local date, and the next day's with `TZ=UTC`. A date set in System Settings was still set at the next start.
- **Crash and graphics messages (4):** a sentence for each known cause, with the address or signal under Details. Unit tests use synthetic reports. No real Vulkan failure was made.
- **Restore rendering defaults, Discord (5):** unit tests. No real Discord client was used.
- **Names and wording (6):** "console storage" and "game" in Cafe's own texts. The runtime reference and the command line parts of the docs still say NAND and title.
- **Contrast (6):** computed at 5.46:1 or better for log times, disabled explanations and the mods banner in the default colors, and 5.32:1 at worst for the banner with the other accents tried.
- **Screen readers (6):** names, roles and the selected game are checked through Qt's accessibility interface in `window_test`. No screen reader was used.
- **Keep the files, tickets (2):** setup step 1 says to keep the dump and firmware, and the ticket message says to make a dump with `system/rights`, choose it and reset. `window_test`, `nandstore_test` and the Rust install tests pass.
- **Also:** the system files part of a first compile shows a time estimate, the shader cache size is read each time its page opens, and Down scrolls to rows below the last button of a page.

`make test-ui` passed with these changes. Screenshots of the setup guide, Library, Storage, Graphics, Advanced and Console pages and of two launch errors were looked at. The missing firmware message was not seen in its dialog. Windows is not built.

One independent review found three blocking problems, fixed with tests that fail without the fix: a row of the overlay options kept the focus after F3 hid it, a damaged `clock` file overflowed, and some fatal errors showed addresses as the main message. The fixes were not reviewed again.

Times that games stored before this change were UTC, so they look off by the time zone once.

## Friction

- The guard hook blocks in-place `sed` and shell variables in `cp`, so edits and moves went through Python.
- Agents of one session share a scratch folder. A blocked command left a script unwritten, and another agent's script of the same name ran instead. It stopped before it changed anything. Give each agent its own folder.
- `git apply --unidiff-zero` with some hunks left out put the added lines in the wrong place. `window_test` on the intermediate commit caught it.
- `process_test` passes only when it is run from `tests/`.
- `window_test` sections share one library. A new section emptied it, and one from adding-games after it needed a game. That showed only in the combined run.
- `fix/adding-games` was rewritten during the rebase onto it. Rebase onto a commit ID, and check the branch again before the end.
- `CAFE_UI_KEYS` presses before the page has the focus are lost, so the first key of a screenshot run may not count.

- Right does not move between the buttons of a setup step. Down and Tab do, so screenshot runs need those.
- `window_test` clicks right after a layout change can miss, so the test waits before it clicks the new button.

## Later

- cafe-debug 0.4.1 has no `sd pull`, which **Pull from console** and `setup.sh --pull` call. Update the docs when a release has it.
- Whether a console keeps a ticket for a game that was only played from disc is not known, and the page says so.
- When an AppImage is published, replace the build steps in the README with its download link.
- `docs/runtime.md` still says "In window" for the GamePad placement that the app calls "Main window".
- Restore rendering defaults no longer covers Internet access and Record traces, which have no restore button of their own.
- The note that the storage came from another dump lasts until Cafe closes.
- A pause stops `OSGetTime` but not IOSU's calendar, so the two differ by the time paused. It was so before this branch.
- The time zone is read once, when a game starts. A change to it, or to daylight saving time, shows after the next start.
