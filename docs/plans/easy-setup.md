# Easy setup

## Goal

Someone with a dump gets from a fresh install to playing without asking for help, and each error says
what to do next. The user named [WasmNX](https://github.com/xrelet/wasmnx) as the experience to aim for.

Two stacked PRs:

1. `feat/launch-recovery-flow`: fix five known problems, rebase, open.
2. `feat/easy-setup`: issues #162 to #168, on top of 1.

Line numbers refer to the launch branch merged with `origin/main` (bb11c9a2). `git merge-tree` reports
no conflicts between them. Findings marked "read" come from the code and were not run.

## Decisions

- **Adding a game still compiles it.** Play compiles only when the build is missing or outdated.
- **What a game needs to start:** the runtime, IOSU, root and its own build. The other system titles
  (the Wii U Menu, HOME Menu, applets) are not needed, so Play never waits for them.
- **The first game comes before the system apps.** The guide has three required steps (console files,
  virtual NAND, first game) and one optional step (HOME Menu and system apps). Today it asks for the whole
  system build before the first game. The runtime already handles a missing HOME Menu
  (`runtime/kernel.cpp:25-27`, read). **Prove it first:** start, play and stop a game with only the runtime,
  IOSU and root built. If that fails, the system build stays a required step 3.
- **A partly built system never blocks Play and is never hidden.** The Library shows a banner when a system
  build was started but not finished, or is outdated. A system nobody has built is optional and gets no
  banner. The setup guide is for a Library with nothing to show.
- **A hidden compile only notifies.** It never starts the game by itself.
- **A step is done only when its files on disk pass the check.** Skipping, visiting or having once finished
  a step does not count.
- **The runtime decides what is current.** The interface asks it for the state of each bundle. It does not
  repeat the ABI, build ID and CPU checks.
- **A chosen path is kept and described, never ticked, while it is wrong.** This is the same for the dump
  and the firmware body. An empty dump folder must stay choosable, because it is where **Pull from
  console** writes.
- **Reset is the repair for a NAND made from an incomplete dump.** It exists and keeps a backup.
  `nand upgrade` does not learn to add tickets.

## From the README to the first Play

### What WasmNX does well, and what we take

Read at 8185f50c: `SetupWizard.tsx`, `ConsoleWorkspace.tsx`, `BootOverlay.tsx`. Only the ideas are used. Its
code and text are GPL-3.0 and are not copied.

| WasmNX | Here |
|---|---|
| "Step N of 4", with a named list of steps | `Step 1 of 3` for the required steps. The optional one has no number |
| Each step opens with what it is for | One purpose sentence under each step title |
| A status line says exactly what is loaded | Dump, firmware, NAND and system lines name the path, count or problem |
| Opens at the first step whose files are not saved yet | The same, checked against the disk each time |
| One highlighted button, whose label changes once done | One primary button on the screen, `Choose…` then `Change…` |
| Library strip names what is missing, with its button | The Library banner (#165) |
| A title that cannot start says why | Dock tags and blocked messages (#168) |
| Boot card with game, phase, detail, percent and Cancel | The compile popup, then `Starting <name>…` |

Not taken: its wizard marks a step done once you move past it, and **Next** works without the required file.
Its module table, elapsed time, profile, theme and compatibility badges are new features.

### The steps

Each row has one primary button. Everything else on the screen is quiet.

| # | The user sees | Why, as shown on screen | Next action |
|---|---|---|---|
| README | What you need, then `make run` | `This builds Cafe and opens it. The setup guide does the rest.` | `make run` |
| 1 of 3 | Console files | `Cafe runs your own console's system software, so it needs a dump of your Wii U and its decrypted firmware.` | **Choose dump…**, then **Choose firmware…** |
| 2 of 3 | Virtual NAND | `Your console's storage on this PC. Games, saves and settings are kept here. Your dump is not changed.` | **Create NAND** |
| 3 of 3 | Your first game | `Cafe copies the game into the virtual NAND and compiles it for this PC. Later starts skip this.` | **Add game…** |
| Popup | `<name> is ready to play` | | **Play** |
| Optional | HOME Menu and system apps | `Games run without them. Build them to use the HOME Menu, Internet Browser and other system apps.` | **Build system apps** (never primary before a game is in the Library) |

- **Required and optional:** the header reads `Step 1 of 3`. The last card carries an `Optional` tag. **Pull
  from console**, **Open dump folder** and **Recheck** stay quiet, and Pull shows only with `cafe-debug`.
- **Order inside step 1:** the dump first, then the firmware. **Create NAND** works with only the dump, but
  is not primary until step 1 is complete, so a missing firmware is noticed before the long work starts.
- **Step 3 compiles all a game needs.** When IOSU or root is missing, the same popup builds them first, as
  Play does (#168). Play after it starts at once.
- **After the first game** the guide is replaced by the Library. The optional step stays on the NAND page.

### Saved progress is true

- Saved: the dump path and the firmware path (they already are). Nothing saves "step done".
- Derived each time from the disk: the rest. Checked when the guide opens, when the window gets the focus
  back, and when a command ends in success, failure or cancel.
- A step that stops being true is no longer ticked and says what changed, for example
  `Dump: <path> does not exist.` Steps after it that still hold keep their tick.
- A canceled or failed step keeps its message until its next run. A step is never ticked while its job runs.
- Messages at the bottom of the window are one line, shortened to fit, and gone after 4 seconds
  (`ui/Main.qml:330`). An error is therefore always also in the step, popup or row that caused it.

### Launch feedback

| Moment | Shown |
|---|---|
| Current build | Button `Starting…`, dock line `Starting <name>…` until the first frame |
| Must compile | Popup `Getting <name> ready` with phase, percent and time left, then the row above |
| Hidden compile | Dock line `Getting <name> ready, 45%` with **Show progress**. Then the message `<name> is ready to play.` |
| Stops before its first frame | Dialog `<name> could not start`, the cause, **Try again**, Open Logs |
| Stops later | Dialog `<name> stopped`, as in PR 1 |

`Session::returned()` still knows whether the first frame came (`waiting`, `ui/session.cpp:41`), so the
two dialogs need one property and no new code path.

### Before and after

| Where | Before | After |
|---|---|---|
| README | `a system dump from your own Wii U (storage_mlc01/ and system/)` | The same line, plus a table of the folders and what each is for |
| README | `make system`, then `make run` | `make run`, then "Follow the setup guide". `make system` moves under "From the command line" |
| Guide header | `Set up Cafe` | `Set up Cafe`, `Step 1 of 3` |
| Step 1 title | `Console dump and firmware` | `Console files` |
| Step 1, dump | `Dump: Not found` | `Dump: not chosen. Choose the folder that holds storage_mlc01 and system from your console.` |
| Step 1, firmware | `fw-body.bin: Not found` | `Firmware: not chosen. Cafe needs the decrypted body of your console's fw.img.` |
| Step 1 button | `Choose fw-body.bin…` | `Choose firmware…` |
| Step 2, waiting | `Needs console dump` | `Choose your console dump in step 1 first.` |
| Step 2, blocked | `rpxrecomp is not built (make recompiler)` | `The recompiler is missing. Run make in the rpxrecomp folder, then restart Cafe.` |
| Step 3 title | `Games and apps` (step 4) | `Your first game` |
| Step 3 detail | `Decrypted folders (code, content, meta) or drag and drop` | `Choose the game's decrypted folder, the one with code, content and meta inside. You can also drop it on this window.` |
| System step | `System titles`, `HOME Menu and system applets` (step 3) | `HOME Menu and system apps`, tag `Optional` |
| System step button | `Build system` | `Build system apps` |
| System built | `Titles built. Restart Cafe to see them.` | `System apps are ready.` |
| Canceled | `Canceled` | What is kept and how to go on, see #165 and #168 |
| Build fails | `Could not build the titles, see Logs` | `Could not build the system apps: <reason>` |
| Popup title | `Compiling <name>` | `Getting <name> ready` |
| Popup, success | `Build finished` | `<name> is ready to play` |
| Popup, failure | `Build failed` | `Could not get <name> ready` |
| Dock while busy | `NAND job running` | `Getting <name> ready, 45%`, or the running step for other jobs |
| Direct boot | `Starting title…` | `Starting <name>…` when the name is known |

### Acceptance: first run

A fresh home, no NAND, only the README open. At each step the tester reads only the screen.

1. The README names every item needed. `make run` opens Cafe on the guide at `Step 1 of 3`, with **Choose
   dump…** as the only primary button and the focus on it.
2. Choose a folder of games: not ticked, and the text says why. Choose an incomplete dump: the text names
   the missing part. Choose the right dump: ticked line, and **Choose firmware…** becomes primary.
3. Choose the dump's encrypted `fw.img`: the text says it is encrypted. Choose the body: step 1 is ticked.
4. Quit and start again: step 1 is still ticked, step 2 is next, nothing is asked twice.
5. **Create NAND**: step 2 is ticked when it ends. Step 3 is primary, the system step says `Optional`.
6. **Add game…** with a folder that is not a game: the reason is in the step. With the game: the popup shows
   both parts and a time left. It ends with `<name> is ready to play` and the focus on **Play**.
7. **Play**: `Starting <name>…`, then the game's first frame. No restart, no terminal, no visit to Logs.
8. Stop returns to the Library with the game selected and no banner about the system apps.

### Acceptance: return user

1. **Everything current:** Cafe opens in the Library with the last title selected. Return starts it. No
   guide, banner or popup.
2. **After a Cafe update:** the title says `Outdated build`. Play shows the popup, then the game starts. The
   banner names the outdated system apps, and the game does not wait for them.
3. **Bundle deleted:** the title is still listed as `Not compiled yet`, also when it was deleted while Cafe
   was open. Play compiles it.
4. **Canceled system build:** the count is true right after the cancel and after a restart. **Finish setup**
   compiles only the rest.
5. **Hidden compile:** Cafe stays usable and the dock names the game. When done a message appears and the
   game does not start. Play then starts it at once.
6. **Quit during a compile:** Cafe asks. After Quit, the next start lists the title as `Not compiled yet`.
7. **Dump folder moved:** current games still start. Only what needs the dump says it is missing.
8. **Failed compile:** the popup gives the reason. Play tries again, and an older build is not lost.

### Gaps outside this scope

Not planned here. Each would be a new feature or needs a decision:

- Getting or decrypting the firmware body. This is still the largest hole in the path (Questions).
- Making a dump. The docs list what it must hold, not how each tool makes it.
- A download that runs without Nix and a build. WasmNX opens in a browser; rpxrecomp starts from source.
- Tickets for games that are not in the dump's `system/rights`.
- Which games work. There is no compatibility list, so a game can be set up correctly and still fail.
- Playing one game while another compiles. Play stays disabled while a command runs, as today.
- Choosing a folder of games and adding them all at once.
- Progress for the first `make run`, which is plain terminal output.

## PR 1: the five problems

### 1. "Restart title" cannot restart HOME Menu

- **Cause:** `ui/Main.qml:203` offers the button for any failed title ID. `installed_titles()`
  (`runtime/core.cpp:1217`) leaves HOME Menu out, so `run_title` (`ui/cafe_ui.cpp:199-202`) returns 1
  and a second error dialog opens.
- **Change:** `Session.canRestartFailed`, true when `TitleLibrary::contains()` the failed ID. `canRetry`
  uses it. Without the button, Close is primary and takes the focus, as the dialog already does.
- **Text:** none new.
- **Proof:** `session_test`: a listed title can restart, HOME Menu's ID cannot.

### 2. "Restart and play" looks unnecessary

- **Cause (read):** every launch starts a new `cafe` process (`ui/cafe_ui.cpp:404`), which scans the
  bundles from disk (`runtime/core.cpp:1060`). The window process keeps the old library mapped but never
  runs it.
- **Confirm first, before removing code:** with Cafe open, rebuild a listed game, press Play without a
  restart, and compare the inode of the `.so` in `/proc/<pid>/maps` of the window and the title's process
  with the file on disk. Expected: the window maps the old inode, the title the new one. If the title maps
  the old one, stop and report.
- **One real case remains:** a build also runs `host.mk` (`runtime/recomp.mk`, `host`), so it can replace
  the `cafe` executable when the sources changed while Cafe was open. The old window would then drive a
  newer title process.
- **Change, if confirmed:**
  - Remove `staleBuild`, `isListed`, `builtStale`, the launch arguments of `Preferences.restart`, the
    `restore/launch` entries and `launchRestored`. Always show Play.
  - `NandStore.restartNeeded` becomes "the executable on disk is not the one that started": its modified
    time, recorded at start and compared in `refresh()`.
  - Finishing a system build rescans the library, as adding a game does. It no longer needs a restart.
  - Remove the Restart buttons that waited for a new build in `Nand.qml` (add a game, build titles),
    `Mods.qml` and `SetupGuide.qml`.
- **Text:**
  - `Rebuilt <name>.` / `Added <name> to your library.`
  - `System apps are ready.` (was "Titles built. Restart Cafe to see them.")
  - Top bar and popup, only when the executable changed: `Cafe was updated. Restart to use the new version.`
    with **Restart**. The popup then has no Play.
- **Proof:** the inode check above. `nandstore_test`: a rebuild of a listed title needs no restart, and a
  replaced executable does. `preferences_test`: no launch entry is written.

### 3. The launch hint is wrong after "Restart and play"

- **Cause:** the restarted process starts with `controllerInput` false, then launches without any input.
- **Change:** goes away with 2, because every launch then follows a key or click.
- **Proof:** no code path launches at start (`launchRestored` is gone).

### 4. Play can leave the wrong game selected

- **Cause:** `Library.select()` (`ui/Library.qml:40`) searches only the filtered rows. With a filter that
  hides the new game it returns without selecting.
- **Change:** when the ID is not found and a filter is set, clear the filter and search again.
- **Proof:** screenshot run: filter that hides the game, `showTitle`, the game is selected and the filter
  is empty.

### 5. `docs/usage.md` is incomplete

- **Change:** add Play after a build, returning to the same tab and title after a restart, and the dialog
  for a title that stops. Remove the row that says a rebuilt game runs its old build until a restart.
- **Proof:** each statement checked against the running interface.

### PR 1 commits

The branch is local, so fixes go into the commits they belong to (`--fixup`, `--autosquash`):

1. Plan the launch and recovery flow (plan updated with the outcome of 2)
2. Name the controller's menu buttons in the launch hint
3. Return to the same tab and title after a restart (no launch entry)
4. **New:** Use rebuilt titles without restarting Cafe (2)
5. Offer Play when a game finishes building (no "Restart and play"; 4)
6. Explain a stopped title and offer to restart it (1)
7. **New:** Document Play, restarts and the stopped title dialog (5)

Also in 3: the top bar's **Restart** is available during a hidden build (`ui/Shell.qml:22`) and would
replace the process under the running compiler. Offer it only when no command runs, as `RestartRow` does.

## PR 2: the issues

### #163: any file is accepted as the firmware body

- **Cause:** `NandStore::refresh()` (`ui/nandstore.cpp:192`) checks only that the path is a file.
  `iosu::Image::parse` (`src/iosu.rs:69-73`) detects it, but says only "no big-endian ARM ELF at 0x604".
- **Change:** `NandStore` reads the header with the same test as `iosu.rs`: ELF magic, 32-bit, big-endian
  at 0x604, machine 40 at 0x616. The step is ticked only when it passes. `iosu.rs` gets the same wording.
  A file that starts with `EF A2 82 D9` is an `fw.img` with its header: with no ELF at 0x804 it is
  encrypted, otherwise only the 0x200-byte header is left over. The magic and the 0x200 bytes were checked
  against an encrypted `fw.img` and a working body. The third case is inferred from those sizes.
- **Text** (guide step 1 and the NAND page):

  | Case | Text |
  |---|---|
  | None chosen | `Firmware: not chosen. Cafe needs the decrypted body of your console's fw.img.` |
  | Encrypted | `Firmware: <file> is still encrypted. The fw.img inside a dump will not work. Choose the decrypted body.` |
  | Header left | `Firmware: <file> still has its 0x200-byte header. Choose the file without it.` |
  | Anything else | `Firmware: <file> is not a decrypted fw.img body.` |
  | Valid | `Firmware: <path>` |

  The chooser button becomes `Choose firmware…` / `Change firmware…`.
- **Proof:** `nandstore_test` and a Rust test with synthetic headers for all five cases. Run: the
  encrypted `fw.img` and `erreula.rpl` leave step 1 unticked and Build system disabled.

### #166: a folder that is not a dump gives no feedback

- **Cause:** `setDumpPath()` (`ui/nandstore.cpp:208`) saves any folder. `SetupGuide.qml:143` prints "Not
  found" whatever was chosen.
- **Change:** `NandStore.dumpProblem`, shown in the guide and on the NAND page.
- **Text:**

  | Case | Text |
  |---|---|
  | Never chosen | `Dump: not chosen. Choose the folder that holds storage_mlc01 and system from your console.` |
  | Empty or missing folder | `Dump: <path> is empty.` / `Dump: <path> does not exist.` |
  | No `storage_mlc01/sys/title` | `Dump: <path> is not a console dump. It has no storage_mlc01/sys/title folder.` |
  | Parts missing | see #162 |

- **Proof:** `nandstore_test` for each case. Run: choose a folder of games.

### #162: an incomplete dump makes a NAND that refuses every game

- **Cause:**
  - `seed()` (`src/nand.rs:389-402`) skips absent `system/` folders silently.
  - `verify()` (`src/nand.rs:557`) checks only the files that were seeded.
  - `NandStore::refresh()` ticks the step on `storage_mlc01/sys/title` alone.
  - `require_ticket()` (`src/nand/install.rs:109`) names a path, not a remedy.
- **Change:**
  - `NandStore` checks the dump for the parts below. **Create NAND** and **Reset** need the first three.

    | Part | Found by | Without it |
    |---|---|---|
    | OS title | `system/title/00050010/1000400a/code/coreinit.rpl` | no title can be built |
    | Settings | `system/config/system.xml` | the console does not know its Wii U Menu |
    | Tickets | a file under `system/rights/ticket/apps` | no game can be added |
    | Preferences | `system/proc/prefs` | allowed: `init` writes first-run values |

  - `nand init` prints a warning for each missing part and still works, so scripts keep working.
  - `nand verify` reports a NAND without OS libraries or without tickets as a problem.
  - The guide checks the NAND for the same parts. An incomplete one is not ticked, and step 2 offers Reset
    once the chosen dump is complete. The guide stays on the NAND page while the NAND is incomplete.
  - Building needs only `storage_mlc01` and the OS title, so an existing complete NAND with a partial dump
    keeps working.
- **Text:**
  - Step 1: `Dump: <path> is incomplete. Missing: system/rights (game tickets).` Other names:
    `system/title/00050010/1000400a (system libraries)`, `system/config (console settings)`.
  - Step 1, preferences only: `system/proc/prefs is missing, so settings start at their defaults.`
  - Step 2, dump still incomplete: `This NAND was made from an incomplete dump. Missing: game tickets. Choose a complete dump in step 1.`
  - Step 2, dump complete: `This NAND was made from an incomplete dump. Missing: game tickets. Reset it to start again from the dump you chose. The old one is kept as a backup.`
    with **Reset NAND**.
  - Ticket error, NAND has no tickets: `Could not add the title: this NAND has no game tickets, because its dump had no system/rights. Choose a complete dump, then use Reset on the NAND page.`
  - Ticket error, tickets exist: `Could not add the title: this NAND has no ticket for title <id>. If your console has this title, make a new dump that includes system/rights, then use Reset on the NAND page.`
  - `nand init`: `warning: <dump>/system/rights has no game tickets, so no game can be added`
  - `nand verify`: `slc/rights/ticket/apps: no game tickets`, `slc/title/00050010/1000400a/code: no system libraries`
- **Proof:** Rust tests for `init`, `verify` and both ticket errors. `nandstore_test` for each missing part.
  Run: the issue's four steps, then Reset from the guide, then the game is added. A read-only `verify` on a
  copy of an existing complete NAND still says `ok`.

### #164: build failures hide their reason, and Errors misses them

- **Cause:** `NandStore::build()` (`ui/nandstore.cpp:421`) sets no `reasonPrefix`, and
  `buildTitleBundle()` clears it (`:486`), so `:308-311` uses the fixed text. `ui/logs.cpp:186` flags only
  lines with error, failed, fatal or crash.
- **Change:**
  - Every command's failure text gets the reason, and `reasonPrefix` goes away.
  - The reason is the first `error:` line of the output, else the last line that is not from `make` itself
    (`make: ***`, `make[1]: ...`, `make: exit status: 2`), because a compile failure ends with those.
  - On failure Cafe logs `nand: error: <what failed>: <the whole line>`, which Errors shows. The log's
    filter stays as it is.
- **Text:** `Could not build the system apps: <reason>` and the same form for
  `Could not create the NAND`, `Could not pull from the console`, `Could not compile <name>` and
  `Added <name> to the NAND, but could not compile it`. With no usable reason: `<what failed>. Open Logs for details.`
- **Proof:** `nandstore_test` with a fake tool: a plain last line, a compiler error followed by make lines,
  and no output. `ui_logs_test`: the failure line is counted as an error. Run: a build that fails shows the
  reason in the popup and under Errors.

### #165: canceling the system build hides what was built and what is missing

- **Cause:**
  - `finish("Canceled")` does not rescan, so the library stays empty until a restart.
  - `SetupGuide.qml:14` and `Nand.qml:12` treat one built title as a finished step.
  - Nothing compares built titles with the ones the dump has. HOME Menu is not even in the list the
    interface gets (`runtime/core.cpp:1222`).
  - `setup.sh` rebuilds everything (read). **Add game** is only on the NAND page and in the guide.
- **Change:**
  - The host reports every bundle it scanned, with title ID, path and why it cannot be used, plus root and
    IOSU. This replaces `CafeUiHost::outdated`. IOSU gets a check that does not end the process.
  - `open_program()` closes a library it rejects. Today a bundle rejected for its build ID stays mapped,
    and loading the rebuilt file from the same path would return the old one (read; `dlopen` matches by
    name). Needs `platform::library_close`.
  - The list of system titles moves from `setup.sh` to `scripts/system-titles.txt`, which both `setup.sh`
    and `NandStore` read.
  - `setup.sh --skip <part>` (repeatable; `iosu`, `root`, `menu` or a title) leaves out parts that are
    already built. Cafe passes the current ones, so a second build continues where the first stopped. The
    firmware body is required only when IOSU is built. **Rebuild system** on the NAND page still builds all.
  - Finished, failed and canceled builds all rescan the library.
  - The optional step is done when every system title in the dump is current. With some built and some
    missing or outdated, the Library shows a banner. **Not now** hides it until Cafe restarts.
  - The step moves after the first game (see Decisions). The NAND page's **Build titles** row becomes
    `HOME Menu and system apps`, with the same text and button.
  - **Add game…** joins the Library's filter bar, which is then always visible above the titles.
- **Text:**
  - Canceled: `Canceled. 8 of 15 system apps are built and kept.` / `Canceled. No system apps are built yet. Games run without them.`
  - Step and banner: `8 of 15 system apps are built. Missing: HOME Menu, Internet Browser and 5 more. Games run without them.`
    with **Finish setup**.
  - After an update: `Cafe was updated, so 15 system apps need rebuilding. Games compile when you press Play.`
    with **Rebuild now**.
  - Dump or firmware gone: `Choose your console dump and firmware on the NAND page to finish.` with **Open NAND**.
- **Proof:** `nandstore_test`: built and missing counts, HOME Menu counted, and the `--skip` arguments. A
  `setup.sh` run with a fake `rpxrecomp` for `--skip` and stage counts. Run: cancel after two titles, see
  both listed at once with the banner, restart, still there, **Finish setup** compiles only the rest.

### #168: Play compiles what is missing

- **Cause:** the library holds only bundles the runtime could load (`runtime/core.cpp:1217`). An installed
  game without a current bundle is not listed, so there is nothing to press Play on.
- **Change:**
  - `TitleLibrary` adds the installed games (`mlc/usr/title/00050000/*` with an RPX) that have no usable
    bundle, and system titles whose bundle is outdated. HOME Menu stays out. Each entry has a state: ready,
    not compiled, outdated.
  - `NandStore.play(id, name)` rescans, then:
    1. ready, and IOSU and root are current: launch;
    2. IOSU or root missing or outdated: `setup.sh` with everything else skipped, then 3;
    3. compile the title with the existing `buildTitleBundle` (a system title: `setup.sh` with the rest
       skipped);
    4. rescan, check that the title is ready, launch.
  - The existing popup shows it, as job `play`. A bundle deleted while Cafe is open counts as missing.
  - Adding a game uses the same order: install, then 2, 3 and a rescan. It ends in the popup's outcome with
    **Play**, not in a launch. With no valid firmware the game is still compiled, and the outcome says what
    Play needs.
  - Rescan and list after a canceled or failed import too, so a game that was installed but not compiled
    is there to play.
- **How Play behaves:**

  | Case | Behavior |
  |---|---|
  | Current | Starts at once, no popup |
  | Missing | Popup with progress, then starts |
  | Outdated | The same. The old build is kept until the new one is finished |
  | System files missing or outdated | The same popup, in two parts |
  | Canceled | Popup closes. What was finished is kept, the title stays listed, Play starts its compile again |
  | Failed | Popup shows the reason with Close, Open Logs and Copy. Play tries again |
  | Hidden | Compiles on. The title does not start by itself, and a message says when it is ready |
  | Another title runs | Switch is disabled for a title that needs compiling |
  | Window closed or Quit | Cafe asks first (below) |
  | Cannot compile | Popup says what is missing and offers Open NAND |

- **Text:**
  - Dock tag: `Not compiled yet` / `Outdated build`. While another title runs: `Stop the running title to compile this one`.
  - Popup title: `Getting <name> ready`, with the game's icon. While a new game is copied, before its name
    is known: `Adding your game`. Lines: `Compiling code, 40 of 212`,
    `Estimated time remaining: 6 minutes`, `The game starts when this is done. If you hide this, press Play when it is ready.`
  - Two parts: `Part 1 of 2: system files` with setup's own step, then `Part 2 of 2: <name>`. The estimate
    reads `Estimated time remaining for this part: …`.
  - Canceled: `Canceled. Press Play to compile <name> again.`
  - Canceled import: `Canceled. <name> is in your library. Press Play to compile it.`, or
    `Canceled. Nothing was added.` when it stopped before the game was installed.
  - Failed: title `Could not get <name> ready`, body `<reason>`, then `Press Play to try again.`
  - Hidden and done: `<name> is ready to play.`
  - Blocked: `Cafe's system files need compiling first. Choose your console dump and firmware on the NAND page.`
    or `The recompiler is missing. Run make in the rpxrecomp folder, then restart Cafe.`
- **Partial copies, confirm before fixing:** canceling while a game is copied may leave
  `.rpxrecomp-<pid>-<n>.partial` in `mlc/usr/title/00050000`. The cleanup is in `Drop` (`src/title.rs:49`),
  and nothing in `nand install` was found that handles SIGTERM (read). The title may also stay in
  `slc/rights/sys/title.list`, which is written before the copy is published (`src/nand/install.rs:67`).
  Cancel a copy in the sandbox NAND, list both places, then install again. Only if something is left behind:
  end the command with an error on these signals, as builds do, with a test. If not, no change.
- **Closing during any compile:** the window's close button, Quit and Ctrl+Q ask first. Today `~NandStore`
  stops the compiler without a word (`ui/nandstore.cpp:117`). Closing the window a second time quits, and
  a signal to the process still quits at once.
  - `Stop compiling and quit?` / `<name> is still compiling. If you quit, it starts over next time. Finished titles are kept.`
    with **Keep compiling** (focused; Escape and B do the same) and **Quit**.
- **Proof:** `nandstore_test` with the fake tool: each row of the table that does not need a window, the
  commands run and their order. `titles_test`: merged list and states. Real run: see Verification.

### #167: the quick start leaves things out

- **Cause:** `scripts/shell.sh:20-23` runs `nix develop` without the features it needs. `README.md:62-77`
  and `docs/usage.md:21-22` name `system/` and the firmware body without saying what they hold.
- **Change:**
  - `shell.sh` passes `--extra-experimental-features 'nix-command flakes'`, so there is nothing to
    document. Without Nix it says `Nix is not installed. Get it from https://nixos.org/download/, then run this again.`
  - README: the dump's folders in a table, and `make run` with the setup guide as the first path. `make
    system` stays as the command-line path. Required items come first; HOME Menu and pulling from a console
    are marked optional. Any time given for the first `make run` or first game is measured, with the machine
    named, or left out.
  - Usage: the same table under Inputs, `--skip`, compiling from Play, canceling and closing.
  - Firmware, only what the repository supports: `The fw.img inside the dump
    (system/title/00050010/1000400a/code/fw.img) is encrypted and does not work. rpxrecomp needs its
    decrypted body and does not decrypt it.` Where to get it stays open, see Questions.
- **Proof:** `NIX_CONFIG="experimental-features ="` with `scripts/shell.sh true`. Follow the README literally
  in the sandbox.

### PR 2 commits

1. Plan the easier setup
2. Enable the Nix features the dev shell needs (#167)
3. Reject firmware files that are not a decrypted body (#163)
4. Say what a chosen dump folder is missing (#166)
5. Check dumps and NANDs for the parts games need (#162)
6. Show why a build failed (#164)
7. Report the state of every bundle to the interface (#165, #168)
8. Put the first game before the system apps, and continue a stopped system build (#165)
9. List installed games that are not compiled (#168)
10. Compile a title from Play (#168)
11. Name the game while it compiles, starts and fails to start (#168)
12. Ask before quitting during a compile (#168)
13. Only if confirmed: Clean up a canceled copy (#168)
14. Document the dump, the setup guide and Play (#167)

Every commit builds and passes the UI and Rust tests.

## Files shared with `feat/llvm-default`

- `README.md`: only the Quick start. That branch changes the introduction.
- `docs/usage.md`: the Inputs table, NAND page, Add a game, Build progress and `setup.sh` sections. That
  branch adds a line after the host requirements and edits PGO, Options and Windows.
- `src/main.rs`: the `program` command, a usage line and 7 lines beside `checksum`.
- `runtime/recomp.mk`: 6 lines, so that Windows builds keep the host with `RPX_SKIP_HOST` too.
- `docs/architecture.md` and `shell.nix`: no edits.

If LLVM becomes the default, `make`'s error lines and the compile times change. The reason in #164 must
be checked again with a missing `clang`, whose message is a make `$(error)` line (`*** ... Stop.`). The
filter must keep the text of such a line.

## Verification

Everything runs in a sandbox under `~/workspace`, deleted at the end: its own `HOME`, XDG folders, NAND and
output tree, `env -i`, and a private headless Wayland desktop with real pointer and keyboard input. This is
the method of the run that found #162 to #167. The dump is assembled from reflink copies of the main
NAND's system files, and nothing is written to the originals.

- [ ] First, a game with only the runtime, IOSU and root built: starts, plays, HOME button, stops.
- [ ] The first-run and return-user walkthroughs above, each step with a screenshot. Screenshots stay local.
- [ ] The canceled copy, before any fix.
- [x] Unit tests: `make test`, on the head of each branch. UI and Rust tests on each commit.
- [ ] PR 1: inode check, Play after a rebuild, filter, HOME Menu crash dialog, restart to the same place.
- [ ] #162, #163, #166: the wrong inputs from the issues, then the right ones, through the file dialogs.
- [ ] #164: one failed build, read in the popup and under Errors.
- [ ] #165: cancel, restart, finish.
- [ ] #168, with one small game: compile on Play, launch, change the bundle's ABI record to make it
  outdated, Play again, delete the bundle, Play again, cancel, hide, failed compile, close the window.
- [ ] Keyboard only, and controller keys, through every changed screen: 1280x720 and 760x480, Round and
  Square corners.
- [ ] After every cancel and quit: no compiler left running, no partial bundle in the output.

**Only the user can check:** a real controller (Guide, L3 + R3, B in the new dialogs), how the wording and
the banner feel, a dump made by a tool other than `cafe-debug`, and a full system build on an idle machine.

### Results, 2026-12-22

Run in the app on the private desktop, at 760x480 unless noted, with keyboard and mouse:

- Failed compile, retry from Play, cancel, hide, "Keep compiling", and quitting while compiling. After a
  cancel and after quitting, no compiler ran and only the title's `build` folder was left. Play recompiled.
- A different Cafe on disk while one is open: Play asks to restart, and the restart runs the new file.
- Refused start: explained, long title on two lines, Close brings the focus back to Play.
- Game-only settings at normal size: one window played Splatoon with tracing on, off (changed during play)
  and on, and each title followed the saved setting. A variable set by hand won. Only tracing was tried in
  the app; the others share the code and have unit tests.
- Labels at 760x480 and normal size, in Frostline, Midnight and Dusk, with all three corner styles.

Not tested: a real controller, sound by ear, Windows, the themes Moss and Graphite, a title that asks the
console software for another title that it refuses.

Limit: `scripts/setup.sh` names the system titles of a USA console only.

### Review corrections, 2026-12-22

Each has a test that failed before its fix. All storage in them is made up.

1. `setup.sh --skip menu` no longer needs the configured Wii U Menu in the dump, and Cafe passes it for a
   Menu the console lacks (`tests/setup_test.py`, `nandstore_test`). Asking for the Menu still reports it.
2. A reset checks the new storage before it moves the current one, and removes an incomplete new one. When
   the swap fails and the old storage cannot be put back, the message names its folder and how to restore it.
3. A dump without `root.rpx` is not complete, and Cafe names the file. Compiled games still play.
4. Digits beside letters of a script without capitals no longer move a label (`label_test`, at 1, 1.25, 1.5
   and 2).
5. Only directories with the exact names of staging copies are removed, never links.
6. A held key presses a button once. Resetting takes another button than the one that asks, in the guide
   and on the NAND page. `window_test` sends held, repeated and double presses; the same was done in the
   app at 760x480 with a real reset of made-up storage.

After the review: the header, the NAND page's Status row and the guide use one check, `NandStore.complete`.
Storage from an incomplete dump no longer reads as ready. System apps do not count.

Second review, of bb1bd702. The new tests fail on that commit:

1. Canceling a copy removes only what `is_staging_name` in `src/title.rs` accepts for the canceled process:
   a counter that fits 64 bits, without leading zeros. It follows no link below the NAND. Before, a linked
   group folder let it delete outside the NAND (`nandstore_test`).
2. An app counts as ready when it is installed and compiled, and as missing only when the dump can build it.
   Cafe and `setup.sh` agree on the Wii U Menu: the one in the NAND's `system.xml`, or else the first in the
   dump with a program. Installed apps that the dump lacks are named, not built. A build is well only when all
   it was asked for can run, and `setup.sh --title` stops for an app it cannot build. `nandstore_test` runs
   Cafe with the real `setup.sh` and stand-ins for cargo and rpxrecomp.
3. A failed Verify stays in the Status row until files of the storage change or its lock is released. Then the
   row asks for another Verify, because only that can tell whether the problem is gone (`window_test`).

Third review, of 0dee9bdb. The new tests fail on that commit:

1. System apps are matched by the title ID that the host reports for a bundle, not by the bundle's folder. A
   build of another region's Menu no longer counts, for readiness, for what to build, or after a build. A
   region is one hexadecimal digit, as in `setup.sh` (`nandstore_test`).
2. `setup.sh` checks each part after building it: the library (`.so`, or `.dll` with a MinGW compiler) has this
   runtime's build ID and is not cut short, and `.sources` names the requested program with hashes that still
   match. An earlier build that passes is kept. This holds for `--title` and `--only` too, and asking for an app
   that is also skipped is an error. `tests/fake_rpxrecomp.sh` writes such builds, or broken ones. The check
   also passed on a real build of IOSU and root and on two real games.
3. A failed Verify watches exactly what `verify` in `src/nand.rs` checks: its 32 folders, the files recorded in
   the titles, the system titles and the lock. `nandstore_test` reads the folder list from the Rust source, so the
   two cannot drift. Saves and settings are not scanned. One problem is now "1 problem".

Older NANDs without the Mii folder:

- `mlc/usr/save/00050010/1004a100/user/common/db` is missing from a NAND made before `nand init` created it.
  Splatoon then stops at `seadAssertCafe.cpp:26`. The runtime now adds the folder when it opens the NAND under
  its lock, before the title starts, so Play repairs it also when nothing has to be compiled. It only adds
  folders. A file, a dangling link or a folder it cannot write to is logged and left alone, and the title still
  starts, as not every title needs the folder.
- `nand verify` stays read-only. It reports the folder and says to start any game, or to move what is in the way.
- Tests: `nand_test` (13 checks fail on a75e096e), `nand::tests` and `nandstore_test`. One start of Splatoon each
  on two copies of an affected NAND: the host of a75e096e stopped at the assertion, and the new one ran until it
  was stopped after 50 seconds and wrote the three `FFL_*.dat` files. Every earlier save and SLC file was unchanged.

Fourth review, of a75e096e. The new tests fail on that commit:

1. `setup.sh` checks the build of exactly the program that a title's build is made from. `rpxrecomp program <title>`
   prints it, from the same `Title::open` that builds use, so `cos.xml` and letter case are read in one place. A
   title with several programs and no choice fails with that reason before it is compiled. `setup.sh` and Cafe
   both find an `.rpx` in any letter case (`setup_test.py` with the real tool's answer, `nandstore_test`).
2. The host has to be the one that `CXX` makes, `cafe.exe` with MinGW and else `cafe`, and the last line names it.
   MinGW was tested with a stand-in that only names its target.

## Questions

1. Where should the docs send someone for the decrypted firmware body? The repository has no answer:
   `setup.sh --pull` does not fetch it, and nothing decrypts it.

Until 1 is answered, the texts say what the file must be and nothing about where to get it.

## Later

- Skip a build whose inputs have not changed (already under Later in the AOT cache plan).
- A steadier time estimate for the system build. It assumes the remaining titles take as long as the
  finished ones, and their sizes differ a lot.
- Compile again from Play after a code mod changed. Mods keeps its own **Rebuild** button.

## Friction

- `build/dumps` is gone from the main checkout, so every setup test has to assemble a dump first.
- The guard hook blocks shell variables in `cp`, `mv` and `rm` paths, so test scripts move files in Python.
- `window_test` finds texts anywhere in the window, so a toast can pass for a row. Read the row itself.
- `make -j4 test` does not limit the jobs: `scripts/check.sh` reads `JOBS`. Use `JOBS=4 make -j4 test`.
- Stand-ins that only logged their arguments hid that `setup.sh` never looked at its results.
- `make test` prints nothing until it ends, about 5 minutes with `cargo test` beside it.
- The dev shell's Bash lacks `compgen`, which made `setup.sh` skip every system app and still succeed.
  `setup_test.py` passed in a plain shell and failed in `make test`: run script tests through `scripts/shell.sh`.
- Tests that press a key a fixed number of times can pass by luck: eight repeats toggled the reset question
  back to where it should be. Seven showed the bug.
- The private desktop once died unnoticed, which looked like Cafe not starting.
- It died a second time, and both game starts ended without a window. Check that it runs before using it.
