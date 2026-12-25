# Find and install mods in Cafe

Status: draft, not approved. No code yet. Third scope for #53, after mod identity (#229) and the catalog.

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

- [ ] Catalog: the commit in the index, with a test
- [ ] A `ModCatalog` class: load and check the index, download, check and hand over to `ModStore`, with tests against
      a local server
- [ ] The page, its states, focus and controller use, with `window_test`
- [ ] The Mods page wording that was left for this scope (mod-identity.md, Later)
- [ ] Usage docs, the packaged build, independent review

## Open points to measure

- How GitHub's raw file server treats 2,000 requests in a row. If it slows or refuses them, large mods need an
  archive after all, or a lower limit.
- What a Cafe build calls its own version, for `min_cafe`. The first release is being prepared in #232.

## Questions for the user

1. Is a page inside each game's Mods tab right, as in the mockup? Recommended: yes.
2. May Cafe connect to GitHub when someone opens "Find mods", and at no other time? Recommended: yes.
3. Should an installed mod be on at once? Recommended: yes, since the person just chose it and it has no native code.

## Later

- A mark on the Mods tab when an update exists. It would need a check in the background.
- Native plugins, once the catalog takes them, with the existing question before they run.
- Pictures, search and sorting, once the catalog is large enough to need them.
- Other catalogs.
