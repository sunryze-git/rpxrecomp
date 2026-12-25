# Mod identity

## Goal

Give each mod a stable ID and version, apply it only to the game versions it was made for, and let a newer
copy replace the installed one. This is the first of three scopes toward a mod catalog (#53): identity, the
catalog repository, then browsing and installing in Cafe.

## Decisions

- `mod.toml` gains three optional keys in `[mod]`. Mods without them keep working as before.
  - `id`: 1 to 64 lowercase letters, digits and hyphens, starting with a letter or digit.
  - `version`: three numbers, `1.2.0`, so that versions can be ordered.
  - `programs`: SHA-256 hashes of the original `.rpx` files the mod was made for.
- The game version is the hash of the program, not `title_version`. The bundle already records the hash, so
  there is no ABI change, and it is what decides whether addresses are right.
- A mod for another program is skipped whole, by the recompiler and by the runtime, each with a message.
- A mod with an ID is installed in the folder of that name. Importing the same ID replaces it, whichever
  version is newer, and keeps whether it was on. Mods without an ID still get a `-2` folder.
- Mods keep their settings in `mod.toml`, so a replaced manifest that differs stays as `mod.toml.previous`.
- Native code that was not installed before is imported turned off, and turning it on asks first (user,
  2026-12-24). Mods that are already on stay on. An update with another plugin file is turned off
  and asks again (user, 2026-12-24).
- None of the keys depends on the kind of mod, so plugins can join the catalog without a format change.

## Done criteria

1. Both manifest readers pass the same cases, `tests/manifests.txt`. `cargo test`, `mods_test`.
2. A mod for another program adds no patches or hooks to a build and nothing to a running title, and one
   without `programs` still applies. `cargo test`, `mods_test`.
3. Importing an installed ID replaces the files, keeps the switch, keeps the old manifest when it differs,
   and asks for a rebuild only when code changed. A failed replacement leaves the old copy. `modstore_test`.
4. Cafe says on the mod's row when it was made for another version of the game. `modstore_test`, `window_test`.
5. An imported plugin is off, and turning it on names its permissions and asks. `modstore_test`, `window_test`.
6. `make test` passes.
7. The row reads well in Cafe. **Manual (user).**

## Chunks

- [x] Manifest keys and the program check: `src/mods.rs`, `src/main.rs`, `runtime/mods.*`, `runtime/core.cpp`
- [x] Replacing and the notice in Cafe: `ui/modstore.*`, `ui/Mods.qml`, `ui/Shell.qml`
- [x] Ask before native code runs: `ui/modstore.*`, `ui/Mods.qml`
- [x] Docs: `docs/usage.md`

## Progress

- `make test` passed before the review: 247 s, 4 checks skipped (devkitPPC homebrew, D24S8 texel parity, the
  collected shader corpus, real UCDB files).
- An independent review found three blocking faults, all fixed with tests: a second Cafe window could turn on
  native code without the question, a mod for another program asked for a rebuild, and a crash between the two
  moves of a replacement left no copy in place. The folders are now swapped in one step on Linux. Elsewhere, or
  on a file system that cannot, the two moves remain.
- It also found, fixed: a leftover `.sources` file could be read, the manifest readers disagreed on Unicode
  whitespace, and the docs promised a backup that an identical copy does not make.
- `make test` passed on the fixed code: 362 s, the same 4 checks skipped.
- A second review of those fixes found nothing blocking, but did not look for ways around the question. Two
  were then found and fixed: an update could keep the plugin and change a library it loads, and a crafted
  manifest stayed on after an import that turned it off.
- A third review, of the question alone, reproduced two more, both fixed with tests: an update could hide code in
  a `mod.toml.previous` of its own, or in `mod.toml` itself named as the plugin. The other paths it checked hold.
- Criterion 7: accepted by the user from pictures of the page and the question, 2026-12-25.

## Friction

- Arch's own Qt does not link the UI tests. They need `scripts/shell.sh`.
- Reading a missing key of a `QVariantMap` with `[]` adds it, which made every import look like a replacement.
  `modstore_test` caught it.
- Test runs waited up to an hour in the bench queue behind timed jobs, and a 30 minute limit on background
  commands ended two of them there.
- `check-bench` failed once in `test_turns_and_reasons` on a busy PC. Its timing is being fixed elsewhere.
- `window_test` left a failing `NandStore::move` in place, which broke later imports.

## Later

- Native plugins in the catalog (keyboard and mouse, HUD and high-FPS mods are plugins today). A plugin runs
  with the user's full rights and a hash only proves that a download is intact. A safe route needs public
  source, a binary built by the catalog's CI from a reviewed commit, one archive per system and CPU, the
  plugin ABI version in the index, and a warning before the first start. A sandbox for the title's process
  would limit the damage.
- Cemu presets, as the scope after the catalog (user, 2026-12-24): many frame rate packs keep their settings in them, and
  `importPack` refuses code patches that need one. Shader packs are a separate, larger job.
- Mods for controls, a HUD or graphics settings without native code: declared input mappings, HUD elements and
  settings that Cafe carries out. Sandboxed Wasm or Lua is the other way. No scripting layer now.
- Show when two mods patch the same address, and offer to start a game without its mods.
- A guide for mod authors with `id`, `version` and `programs`, once the format is settled. The docs thread
  reserves the page.
- A settings file beside `mod.toml`, so that an update can keep the user's settings.
- The catalog takes single Cemu packs whose license permits it and does not mirror the collection (user,
  2026-12-24).
- Ask about a plugin copied into the mods folder by hand. It starts on, as before.
- Mods page wording, from the Cafe UI review, to settle before the Browse view is added to that page:
  - Invalid mods in the folder are reported on every game's page. Name the folder, say what to do, and show it
    once or only where it applies.
  - "No runtime or code changes" says what a mod is not.
  - The empty state should not name `mod.toml` and `rules.txt`. The error for a wrong folder can.
  - A mod for another version shows its switch on and counts as enabled while its text says it is not used.
  - The buttons weigh as much as the switch, which is the main action.
- The focus after the native code question goes to a row by its place, so a list that was reordered meanwhile
  gives it to another mod.
- Editing `programs` by hand after a build asks for no rebuild, as with any other edit of a manifest by hand.
