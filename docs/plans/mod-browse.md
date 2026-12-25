# Find and install mods in Cafe

Status: approved by the user on 2026-12-25 ("yes to all"). The public repository exists since the same day. Third scope for #53, after mod identity (#229) and the catalog.

## Goal

A person opens a game's Mods tab, sees the catalog's mods for that game, and installs or updates one without leaving
Cafe.

## What they see

- The Mods tab gets a "Find mods" button beside "Add mod". It opens a page with only the mods for this game. There is
  no catalog page in the sidebar, as with the installed mods.
- Each mod has its name, one line about it and one action: Install, Update, Cancel while it downloads, or the word
  Installed. Opening a row shows the author, what it changes, version, download size, license and source link.
- A mod that is not for this version of the game says so and cannot be installed. If the game was never compiled, its
  version is unknown: then the mod can be installed, and the Mods tab says later if it does not fit.
- A mod that needs a newer Cafe says so.
- Installing turns the mod on, like "Add mod", and shows the same rebuild notice if it needs one. An update keeps
  the switch as it was.
- While a game runs, or a storage task does, installing waits, as adding a mod does today.
- Without a connection the page says so and offers "Try again". Installed mods are not affected.

## Choices

1. **Cafe connects only when someone opens "Find mods".** Nothing is checked at the start or in the background, so an
   update shows only on that page. This is Cafe's first use of the internet. The host sees the address of the PC and
   which mods are downloaded. Cafe sends no names, IDs or game list.
2. **The index names the commit it was made from, and Cafe downloads that commit's files.** Otherwise a mod that
   changes during a download gives files that do not match. The catalog's `build` gets this one more field.
3. **The index and the files come from GitHub over HTTPS**, from one fixed place in the code. Other catalogs are for
   later.
4. **Cafe trusts the index for nothing it can check.** Before downloading: known format, a valid ID, safe paths, at
   most 100 MB and 2,000 files, and a limit on the index's own size. After: the size and SHA-256 of each file.
5. **The files go to a hidden folder first and then through `ModStore::importMod`**, the same way as "Add mod". That
   keeps one set of rules for replacing a mod, for the old settings and for rebuilds. Then the ID and version must be
   those of the index, and a mod with a plugin or code hooks is refused, because the catalog has none.
6. **Text from the index is shown as plain text**, and the source link opens in the browser only if it is `https`.

The hashes protect against broken or mixed-up downloads. They do not help if someone takes over the repository, since
the index comes from there too. A signed index is under Later in the catalog's plan.

## Done criteria

1. With a local test server, a sample catalog's mod installs, updates and is then listed as installed. Its files are
   the same as in the catalog.
2. Each of these leaves the installed mods as they were, with a message that says what happened: no connection, a
   server error, a broken or too large index, an unknown format, a wrong size or hash, a path that leaves the folder,
   too many files, a plugin in the mod, a full disk, Cancel, and quitting Cafe halfway.
3. Cafe makes no connection until "Find mods" is opened. A test counts the server's requests.
4. Only mods for the open game are listed. Another version of the game and a newer Cafe each block Install with a
   reason.
5. The page works with keyboard and controller, at 760 by 480 and 960 by 636, in Light and Dark, at 1x to 2x.
6. The packaged Cafe reaches the real catalog over HTTPS on a system without developer tools. **Needs the public
   repository.**
7. The look and the wording. **Manual (user).**

## Chunks

- [x] Catalog: the commit in the index, with a test, and a workflow that publishes the index on a branch named `index`
- [x] `ModCatalog` (ui/modcatalog.cpp): load and check the index, download, check and hand over to `ModStore`, with
      tests against a local server (`check-modcatalog`)
- [x] The page (ui/FindMods.qml), its states, focus and controller use, with `window_test`. "Details" is a button of
      its own instead of a press on the row, so that a controller reaches it.
- [x] The Mods page wording that was left for this scope. The Folder and Remove buttons are quiet already.
- [x] Usage docs
- [x] Two independent reviews (Astra, then Gemini Neon with its own tests under ASan and UBSan), their findings fixed.
      Not changed: deleting `ModCatalog` inside its own signals, which nothing in Cafe does.
- [x] The full suite on the final code
- [x] The packaged build against the real catalog, in a Fedora container without developer tools, with and without a
      network. The catalog has no mods yet, so the install was tried with a build that takes the catalog's own test
      mods from the public repository over HTTPS.

## Measured and open

- GitHub's raw file server gave 200 small files in 3.1 s, six at a time, and 100 one by one in 9.5 s (2026-12-25),
  none refused. 2,000 in a row were not tried. A refusal ends the download with a message.
- A Cafe build only knows its version once #232 lands. Until then no mod is held back by `min_cafe`.

## Decisions (user, 2026-12-25)

1. A "Find mods" page inside each game's Mods tab, as in the mockup.
2. Cafe connects to GitHub only when someone opens that page.
3. An installed mod is on at once.

## Later

- `runtime/mods.cpp` accepts a vertical tab between patch bytes and text that is not UTF-8, `src/mods.rs` does not. Such
  a mod is listed but skipped by the compiler. The catalog's own check uses the Rust reader, so it takes none.
- A mark on the Mods tab when an update exists. It would need a check in the background.
- Native plugins, once the catalog takes them, with the existing question before they run.
- Pictures, search and sorting, once the catalog is large enough to need them.
- Other catalogs.

## Friction

- `main` changed how the arrow keys move while this waited, so the page's own left and right wiring became needless.
- Cafe rebuilds the font cache at each start if its cache folder is new and slow. Use a warm one for pictures.
- Keys sent to a window under Xvfb without a window manager are lost, because it never gets the focus.
- A test that leaves its server in another state fails much later, at a wait that names nothing. gdb stopped on SIGPIPE
  first and pointed at the wrong line: use `handle SIGPIPE nostop pass`.
