# Presets of Cemu packs

Status: approved on 2026-12-25 (user: "yes to all"), with a mockup before the page is built. Fourth scope for #53, after
mod identity (#229), the catalog and "Find mods" (#252).

## Goal

A player can choose among the presets of a Cemu graphic pack, such as a frame rate limit, on the game's Mods page, and
the pack's code patches use what they chose. Today Cafe refuses such a pack.

## What the real packs need

Measured on 2026-12-25 with Cemu's public collection (257 packs with code patches, licensed CC0), in a throwaway copy.
Each patch was laid out and encoded with its default presets, without the games. "Read" means that every line was
understood. It does not mean that the pack works in its game.

| | All 257 | 53 frame rate packs |
|---|---|---|
| Read today | 103 | 33 |
| With presets | 150 | 34 |
| With the rest of the patch language, without presets | 146 | 47 |
| With both | 244 | 51 |

The rest of the patch language is `bla` and `ba`, about 55 more instructions, alignment, branch hints, names for
addresses (`name = 0x10000a08`) and `.` for the current address. The numbers for it assume that nothing else is wrong
behind the first error.

14 packs with patches also set `[Control] vsyncFrequency`. Cafe ignores it at import today, without saying so.

## Order

Two pull requests, because each is useful alone:

1. **The patch language**, with [a plan of its own](cemu-patch-language.md). No new interface. It brings 14 more frame
   rate packs.
2. **Presets**, this plan. It brings 1 more frame rate pack alone, and 47 packs of all kinds.

## How presets work in Cemu

- `rules.txt` has `[Default]` with every variable and its type, and `[Preset]` sections with a name, their values, and
  optionally a category, a condition and `default = 1`.
- One preset per category is active: the one marked as default, else the first.
- A condition such as `$mode == 1` hides a preset. If the chosen one is hidden, the category moves to its default, else
  its first visible one. A category without a visible preset keeps its choice.
- A variable takes its value from a visible active preset, then a hidden one, then `[Default]`.
- Packs of version 4 have no conditions and no `[Default]`. 122 of the collection's 415 packs are that old, so they
  need tests of their own.

## Choices

1. **Cafe works out the values, and `mod.toml` holds them.** A new section, read by both readers of `mod.toml`:

        [presets]
        $fps = 120

   The compiler hands them to every patch file of the mod. It needs no reader for `rules.txt`, and
   `rpxrecomp mod <folder>` shows the values.
2. **Cafe keeps a copy of `rules.txt` in the mod's folder and the player's choices in `presets.json` beside it.** Names
   of categories can hold quotes, which `mod.toml` cannot store.
3. **A change needs a rebuild**, like any code patch. The values become part of the hash that Cafe compares, so going
   back to the old choice ends the need. Several choices can be made before one rebuild.
4. **`vsyncFrequency` becomes `refresh_hz`**, which the runtime already has. It follows the presets too.
5. **What stays unsupported is said, not hidden.** 25 packs with patches also have shader or texture rules. Cafe imports
   their patches as today, and now says what it left out.
6. **The rules are written from Cemu's behavior. No code is copied.** Cemu is MPL-2.0.

## The page

Under an installed pack on the Mods page, one line for each category with the list that Settings already uses:

    Static FPS                                    Folder   Remove...   [on]
    Version for another program, 1 code patch, 120 Hz
      FPS limit                                   [ 120 FPS        v ]
      Mode                                        [ Advanced       v ]
      Reset to defaults

- A pack without categories shows one line named "Preset".
- With more than 4 categories the lines start folded behind an "Options" button. One pack has 33 categories.
- Up and Down go from line to line. Left and Right on a list change its value, as in Settings.
- While the game runs or a build is going, the lists are locked, as the switches are.

A mockup comes before the page is built.

## Done criteria

1. An invented pack with two categories, a condition and `vsyncFrequency` imports, and its patch is compiled with the
   default values. Test: `modstore_test` and a Rust test on a synthetic module.
2. Choosing another preset changes the compiled value after a rebuild. Going back needs none.
3. The rules under "How presets work in Cemu" each have a test. So do a cycle of values, a missing variable, a
   division by zero, a condition that cannot be read and a preset without a name. A broken pack is refused with a
   reason, and the mods folder stays as it was.
4. Both readers of `mod.toml` agree about `[presets]`, in the test that compares them.
5. The page works with keyboard and controller, at 760 by 480 and 960 by 636, in Light and Dark. Test: `window_test`.
6. The measurement above, run again on the finished code, gives the numbers that this plan expects, or the plan says why
   not. The packs are not copied into the repository.
7. The full suite passes.
8. A real pack with presets works in its game. **Manual (user)**, or by the bench if one of the user's games has
   such a pack.

## Chunks

- [ ] `[presets]` in both readers of `mod.toml` and in the compiler (src/mods.rs, runtime/mods.cpp, src/cemu_patch.rs)
- [ ] Reader of `rules.txt` with values, conditions and choices, as a part of its own (ui/cemurules.cpp), with tests
- [ ] Import, `presets.json`, the rebuild hash and `refresh_hz` (ui/modstore.cpp)
- [ ] Mockup, then the page (ui/Mods.qml)
- [ ] Usage docs, the measurement again, slop check, independent review, full suite

## Open and at risk

- `[Default]` says `int`, `float` or nothing. Cemu treats `float` like no type. How a value with a fraction rounds in
  `.int` has to match Cemu, and is not checked yet.
- A patch file can set a variable itself in Cafe. In Cemu only presets can. No pack in the collection does both, so
  the file's own value stays the one that wins.
- How long a rebuild takes for a large game after each change. It is the same as turning a patch on or off today.

## Later

- Calls to system functions from patches (`import.coreinit.OSGetSystemTime`), which 4 packs need. FPS++ for Breath of
  the Wild is one of them.
- Shader and texture rules, which the resolution packs need. Cafe has its own internal resolution setting.
- Options for mods that are not Cemu packs, and packs with presets in the catalog. Its check would have to allow
  `rules.txt`.
- A new version of an installed Cemu pack replacing the old one and keeping its choices. Packs have no ID, so a second
  copy appears today.

## Friction

- The bench guard stops a separate clone (#253), so the measurement ran without it. It took seconds.
