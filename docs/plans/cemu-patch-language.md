# The rest of Cemu's patch language

Status: approved on 2026-12-25 (user: "yes to all"). The first of two pull requests, before
[presets](cemu-presets.md), which has the measurement behind both.

## Goal

Cafe compiles the code patches of most Cemu packs that need no presets. 103 of the 257 packs in Cemu's collection are
read today. The aim is 146, and 47 of its 53 frame rate packs instead of 33. That is an upper estimate: it assumes that
nothing else is wrong behind the first error of each line.

## What is missing

Read from the packs' own files, the instruction set manual and how Cemu's source behaves. No code is copied.

- **Absolute branches, `bla` and `ba`** (77 packs use them). See the next section.
- **Names shared between groups.** 56 packs, 54 of them with absolute branches, branch from one group to a name in
  another, such as shared code with one group of hooks for each version of the game. In Cemu all groups of a pack that
  match the module share their names. In Cafe each group has its own. Without this, `bla` alone helps few packs.
- **The older way to add code**: `codeCaveSize = 0x20`, and then addresses from 0 up that count from the start of the
  added code (10 packs).
- **Alignment.** Cemu moves an instruction that follows bytes or a string to the next multiple of 4. Cafe refuses it.
- **Names for addresses** (`_float = 0x10000a08`), `.` for the current address, `.align`, `.long`, `.ptr`, `@h`, and
  lists after a directive (`.uint a, b`).
- **About 55 instructions**: loads and stores of bytes and halves, their indexed and updating forms, integer and
  logical ones, `rlwinm`, compares, conditional returns, `lmw` and `stmw`, and the double precision ones.
- **Spelling**: capital letters, a condition register on every conditional branch, and hints (`blt+`).

## Absolute branches

Cemu puts added code at 0x01800000, where `bla` reaches it. Cafe puts it after the game's code, where `bla` cannot. The
compiler turns every direct branch into a C or LLVM call when it builds the game, so the form of the branch in memory
matters only to a pack that looks at it. **Cafe encodes `bla` and `ba` as `bl` and `b`, and moves nothing.** The link
register gets the same value either way.

What could differ from Cemu, counted by a script over the files of all 257 packs, 77 of them with absolute branches:

| Difference | Packs |
|---|---|
| Has an address between 0x01800000 and 0x01BFFFFF written into it | 0 |
| Does arithmetic on the address of added code that needs Cemu's place | 0 |
| Reads or replaces a word that holds an absolute branch | 0 found |
| Stores addresses of added code as data. They are names, so they follow the code to any place | 2 |
| Uses the address of added code with `@ha` and `@l`, also by name | 35 |
| Branches absolutely to the game's own code | 0 |
| Out of reach of a relative branch | 0 expected |

- Reach: a relative branch covers 32 MB each way, and a game's code starts at 0x02000000. So it reaches as long as all
  modules and the added code end below 0x04000000. The highest patched code address in the collection is 0x03C56CD0. The
  real end of each game's code was not checked, because that needs the games.
- A branch that does not reach is refused with a reason. It is never cut to fit.
- The check for packs that read a branch looks for its address written out in the same group. An address put together
  at run time would be missed.
- One pack has a `ba` to a misspelled name (`InfinitMiranium`). It is refused, as any unknown name.

Moving the added code would touch src/main.rs and the runtime's table of functions, near #263 and #265, and no pack in
the collection needs it.

## Done criteria

1. Every instruction and directive that is added has a test of its encoding. The expected words come from devkitPPC's
   assembler, never from Cafe's output. The test keeps each source line with its word, and a check compares the list
   with the assembler again where devkitPPC is installed. It uses the lowest and highest register, and the edges of each
   immediate, displacement and branch distance.
2. Every instruction that Cafe had before is in that same list.
3. A line that is not understood refuses the whole patch file, and names the file, the group, the line and the text. No
   other line of it is applied. The same holds for a value that does not fit, an unknown name, a name defined twice, a
   register that does not exist, and text after a complete instruction. Each has a test.
4. An instruction whose encoding is known but which the compiler cannot translate is refused too, not turned into a
   trap in the game. Test: each added instruction in a synthetic module compiles, runs and gives the right result.
5. `bla` from the game's code into added code of another group, and the return from it, run on a synthetic
   module, in the C and in the LLVM backend.
6. Two packs that both add code, and a pack for a game that has an RPL, do not overlap. A branch that does not reach is
   refused, with a test at the last address that works and the first that does not.
7. A game without code patches compiles to the same output as before.
8. The measurement runs again on the finished code. The plan records the numbers and why each remaining pack is refused.
9. The full suite passes.
10. A frame rate pack that is newly read works in its game. **Manual (user)**, or by the bench if the user has the game.

## Chunks

- [x] Encoding list with devkitPPC's words, first for today's instructions (src/cemu_patch.rs, tests/)
- [x] Refusals, names shared between groups, `.`, alignment and spelling
- [x] `bla`, `ba` and `codeCaveSize`, in src/cemu_patch.rs only
- [x] The instructions
- [x] Measurement, docs, slop check, four independent reviews (gpt-6.3-astra)
- [ ] Full suite

## Results

Every pack of the collection, run through the finished code on 2026-12-25. Each pack was applied to an empty stand-in
for each version of its game. That shows that every line is understood, not that the pack works in its game.

| | All 257 | 53 frame rate packs |
|---|---|---|
| Before | 103 | 33 |
| Now | 137 | 46 |
| Now, if presets had values | 246 | 50 |

The estimate was 146 and 47. The first error of a pack had hidden others, mostly presets. The 11 that stay refused even
with presets:

- 7 call a system function (`import.coreinit.OSReport`), which is under Later in the presets plan. FPS++ for Breath of
  the Wild and 60FPS for Xenoblade Chronicles X are among them.
- 2 name code that does not exist, and 2 put an instruction at an odd address.

Found on the way:

- Cemu shares names between all files of a pack, not only between groups. 6 packs need that, so the files of a mod are
  now one patch.
- Cemu calculates with decimals everywhere and cuts the result where it is used. Cafe used whole numbers for integers,
  so `1080/2160*100` gave 0 instead of 50.
- In Cemu `name@ha+4` is the high half of `name+4`. Cafe added 4 to the high half of `name`.
- A value that does not fit is refused. Cemu cuts it.
- Criterion 4: a test requires the compiler to translate each instruction in the list, and `ppc_diff` to compare each
  with an independent interpreter in both backends, with and without the record bit. The exceptions are `blrl`, `bctr`
  and `bctrl`, which are not new and need the runtime's table of functions.
- In the older format a name for a small number is an address in the added code, as in Cemu, so `k = 5` cannot be used
  as a plain 5 there. A number written directly stays a number.
- A signed 16-bit field takes `0xFFFF` as it is and through a preset, but not in parentheses or through a name. That is
  refused, not encoded wrongly, and no pack in the collection needs it. The presets PR lifts it.
- A name keeps its value once it has one. Reviews found two ways to read a name and get another value later: a label
  that moves when the next line goes to an aligned address, and a constant in a group that names its `codeCaveSize`
  below it. So a label has no value before the line after it, `codeCaveSize` counts from the start of its group, and a
  preset cannot use the current address. About 23 million random patches then gave no crash, no partly changed module
  and no name with two values. A test repeats 100,000 of them.
- `lmw` may restore its own base register. The manual calls that invalid, but 2 packs do it. Other invalid update forms,
  such as `lwzu r3,4(r3)`, are refused.

## At risk

- The compiler finds functions by following branches. Added code that is only reached through a pointer may be missed.
- A `bla` in added code to a system function needs imports, which stay under Later in the presets plan.
