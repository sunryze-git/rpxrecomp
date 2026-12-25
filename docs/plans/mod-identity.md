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
- None of the keys depends on the kind of mod, so plugins can join the catalog without a format change.

## Done criteria

1. Both manifest readers accept and reject the same values of the three keys. `cargo test`, `mods_test`.
2. A mod for another program adds no patches or hooks to a build and nothing to a running title, and one
   without `programs` still applies. `cargo test`, `mods_test`.
3. Importing an installed ID replaces the files, keeps the switch, keeps the old manifest when it differs,
   and asks for a rebuild only when code changed. A failed replacement leaves the old copy. `modstore_test`.
4. Cafe says on the mod's row when it was made for another version of the game. `modstore_test`, `window_test`.
5. `make test` passes.
6. The row reads well in Cafe. **Manual (user).**

## Chunks

- [ ] Manifest keys and the program check: `src/mods.rs`, `src/main.rs`, `runtime/mods.*`, `runtime/core.cpp`
- [ ] Replacing and the notice in Cafe: `ui/modstore.*`, `ui/Mods.qml`, `ui/Shell.qml`
- [ ] Docs: `docs/usage.md`

## Progress

## Friction

## Later

- Native plugins in the catalog (keyboard and mouse, HUD and high-FPS mods are plugins today). A plugin runs
  with the user's full rights and a hash only proves that a download is intact. A safe route needs public
  source, a binary built by the catalog's CI from a reviewed commit, one archive per system and CPU, the
  plugin ABI version in the index, and a warning before the first start. A sandbox for the title's process
  would limit the damage.
- Graphics packs: Cemu shader packs and presets are not supported.
- A settings file beside `mod.toml`, so that an update can keep the user's settings.
- Confirm with the user before the catalog scope: single Cemu packs whose license permits it, no mirroring.
