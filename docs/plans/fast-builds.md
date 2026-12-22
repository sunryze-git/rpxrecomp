# Fast builds, wave 1 (#76, #77, #78)

Status: #78 is implemented, checked and timed. #76 is measured and needs no change. Base: `bb11c9a2`.

## Goal

Shorten the wait between adding a title and playing it, without slowing the game down or making the
code harder to follow. Judge each change with LLVM as the default backend on x86-64 Linux, and C as
the backend for Windows, PGO and other architectures.

## Recommendation

| Issue | Applies to | Recommendation |
|---|---|---|
| #78 shared code retracing | Both backends, every build | **Do now.** Small change in one file that must leave the output identical |
| #76 C file size | C backend; the LLVM backend has its own limit derived from the same constant | **Measure, then decide.** Little to gain on large titles |
| #77 small-function inlining | Neither, at today's defaults | **No code change.** Propose closing it |

None of the three is likely to change a large title's build time much. The best lead is outside
them: the C that LLVM builds still compile with GCC (see [Larger lead](#larger-lead-the-c-left-in-llvm-builds)).

## Evidence

"Read" means taken from the source at the base commit. "Logged" means taken from build logs that
already existed. "Issue" means measured in the issue on `7db588a`, before the LLVM backend existed.

### Which code each backend uses

- Read: `Program::analyze` (`src/analysis.rs`) runs once per module, before `emit::write` looks at
  `options.llvm`. #78 is shared.
- Read: with LLVM on, `emit::write` tries `emit_llvm::lower` for each function. Functions it
  rejects, hooked functions and host overrides go to C files. An LLVM build compiles both kinds.
- Read: `recomp.mk` compiles `.ll` with `clang $(OPT)` and `.c` with `$(CC) $(OPT)`. `OPT` defaults
  to `-O2` for both.

### #78

- Read: each round of `analyze` traces every entry again into new `BTreeSet`s, then
  `shared_labels` counts the owners of every address. A block of length L that N functions branch
  to costs N x L visits in the first round.
- Issue: 1,024 branches into 1,024 instructions took 127 ms, against 3 ms when the block was
  already known to be a function.
- Retracing only the functions affected by a new entry would **not** fix this case. The N x L
  visits happen in the first round, before any entry is promoted.
- Unknown: how many rounds real titles need, and what share of a build analysis takes. Compilation
  takes minutes, so expect a small share. This fix removes a bad worst case; it does not promise
  faster title builds.

### #76

- Read: the C limit is `CHUNK_BYTES`, 1 MiB. The LLVM limit is `4 * CHUNK_BYTES` of estimated IR.
  **Halving the constant would also halve the LLVM files**, which the issue never tested.
- Read: make starts all `.ll` objects before the C ones. Each module ends with a partial file.
- Logged object counts:

| Build | `.ll` files | `.c` files |
|---|---:|---:|
| Splatoon, LLVM (19 Dec) | 279 | 97 |
| Wii U Menu, LLVM (19 Dec) | 212 | 79 |
| Splatoon, C (21 Dec) | 0 | 311 |
| Mario Kart 8, C (21 Dec) | 0 | 315 |
| `root`, C (21 Dec) | 0 | 10 |

- With hundreds of files, uneven sizes can idle jobs only near the end of the build. The issue's
  gain came from a program with four files. Small programs such as homebrew and `root` are the
  likely winners.
- Issue: at 262,144 instructions and 16 jobs, 512 KiB and 1 MiB took about the same time.
- Smaller files put more callers and callees in separate files, where neither compiler can inline
  them. That could slow the game down.

### #77

- The issue compared against `-O1`. The default has been `-O2` since `ba8faea4`.
- Checked: `gcc -Q --help=optimizers` on GCC 16.2.1 reports `-finline-small-functions` enabled at
  `-O2` and disabled at `-O1`. Adding the flag to the default build does nothing.
- Read: the LLVM backend does not use the flag. Direct calls go to `fastcc` functions
  (`@direct_*`) that Clang may inline at `-O2` when both are in the same `.ll` file. How often it
  does has not been checked.
- It matters again only if someone builds with `OPT=-O1`, or if the unmerged `chore/default-o1`
  branch is revived.

### Larger lead: the C left in LLVM builds

- Logged: in the 19 December Splatoon build, LLVM took 77,065 of 85,275 functions (90%) in the main
  module. The remaining 10% still filled 56 C files, against 242 C files for the whole module in
  the C build. The rejected functions are larger than average.
- An earlier local experiment compiled three 1 MiB Splatoon C files: GCC `-O2` took 8.7 to 11.5 CPU
  seconds each, Clang `-O2` 2.8 to 3.9. At those rates the 56 files cost roughly 550 CPU seconds.
  This is an estimate; those files did not come from an LLVM build.
- Two possible fixes: lower more functions to IR, or compile the leftover C with Clang. The second
  is simpler, but in the same experiment Clang's code for two hot functions took 17% and 59% more
  cycles than GCC's. It needs an in-game check.

### Numbers not to use

- The `.build.json` files beside the current LLVM bundles record 278 s to 1,598 s. Several builds
  overlapped, so these times cannot be compared with each other or with C builds.
- The same files record a largest child process of up to 1,029 MiB. `build_jobs` allows 1 GiB per
  job, based on a 576 MiB peak for C. The files do not say whether the large process was a compiler
  or the linker. If it was a compiler, low-memory machines could run out of memory.

## Scope

In scope: #78, a measurement for #76, a written conclusion for #77, and measurements that size the
C left in LLVM builds.

Out of scope: `recomp.mk`, `src/main.rs`, `shell.nix` and the usage docs, which the uncommitted LLVM
default change edits. Changing backend coverage, the fallback compiler or `OPT` is also out.

## Design for #78

Replace the full traces in each round with one walk that records owners, and build the functions from
the last walk.

1. Walk from each entry, stopping at other entries. For each address keep the only entry that reaches
   it, or a mark that several do. Record each branch.
2. The first owner continues through new addresses. A second owner marks them shared and continues.
   Any walk stops at an address that is already shared.
3. Promote labels by the existing rule: prefer shared labels branched to from code with one owner,
   otherwise take all shared labels. Repeat until none are left.
4. In the last walk every address has one owner, so it already holds each function's body and labels.

Why stopping early is safe: code reachable from an address does not depend on which function got
there, except that a function may pass through its own entry, which it has already visited. So
everything reachable from a shared address is shared too, and the walk that marked it covers that
code. Each address is followed at most twice per round, instead of once per function.

The first plan kept `trace` for a final pass. That would have translated ordinary instructions more
often than before, so the last walk replaced it and `trace` is gone.

## Done criteria

1. **Same analysis.** A test compares entries, bodies and labels with a test-only copy of the
   current algorithm, on at least 1,000 generated programs from fixed seeds. They include shared
   tails, nested shared labels, loops to the function's own entry, switches, imported branches and
   untranslatable words. Proof: `cargo test --locked analysis`.
2. **The test can fail.** Promoting every shared label at once, and dropping the second-owner walk,
   each make it fail. Proof: output of both temporary mutations, which are then reverted.
3. **Linear work.** For 1,024 functions branching into 1,024 shared instructions, the walk follows
   each address at most twice per round. Proof: a test that counts visits, not time.
4. **Named cases.** Tests cover a shared epilogue that restores r1 and LR (#67), a label reached
   only inside shared code, and a function that falls through into shared code. Proof:
   `cargo test --locked`.
5. **Same output.** Baseline and changed binaries write identical files with `--no-build` for the
   synthetic inputs below, with `--backend c` and `--backend llvm`. Proof: `diff -r`, using the same
   output path for both runs.
6. **Same output on real titles: manual (user).** The same comparison on one game and one system
   title.
7. **Faster worst case.** The 1,024 x 1,024 input takes at most twice as long as the control with
   the extra symbol, and the control is at most 5% slower than baseline. Proof: measurement M1.
8. **#76 decided.** M2 results are recorded with a decision for each backend under the rule below.
9. **No regressions.** `make test-core` and `make -C tests check-ppc-diff-llvm` pass.

## Measurements

Start only when no build is running on the machine, and hold the shared benchmark lock. Use release
binaries, synthetic inputs on tmpfs, pinned CPUs, one warm-up and interleaved runs. Report medians
and ranges, with `perf stat` user instructions and cycles beside wall time. The repository has no
generator that writes the issues' RPX inputs, so the worker writes one and keeps it and the raw logs
outside the repository.

| ID | Question | Inputs and method |
|---|---|---|
| M1 | Does #78 fix the worst case without hurting normal code? | 1,024 functions branching into 64, 256 and 1,024 instructions, with and without the extra symbol, plus 4,096 ordinary functions. `--no-build`, 5 runs, one CPU, peak memory |
| M2a | Does a smaller C limit help? | #76's loop and straight-line programs at 65,536 and 262,144 instructions. `--backend c`, limits of 1 MiB and 512 KiB, 8 jobs, 5 forced rebuilds of `app.so` |
| M2b | Does a smaller LLVM limit help? | The same programs with `--backend llvm`, limits of 4, 2 and 1 MiB |
| M2c | Do smaller files slow the game's code? | Callers beside their leaves, a loop without calls, and callers whose leaves share their file only at the current limit. 9 interleaved samples per layout, compare checksums |
| M3 | What does the leftover C cost? | Per-file CPU time and peak memory for `.ll`, `.c` and the link in one LLVM build, using a synthetic program with 10% rejected functions. **Manual (user):** repeat on one real title for the actual share |

**Rule for #76, applied to each backend separately.** Change the limit only if all of these hold:

- median build time falls by at least 15% on the 65,536-instruction programs
- no 262,144-instruction case gets more than 3% slower
- total CPU time rises by at most 5%, and the largest compiler process uses no more memory
- the call-heavy and mixed programs run at most 1% slower, with matching checksums

If one backend passes, give the two limits separate constants. Do not size files from the job count:
the same input would then produce different files on different machines.

## Chunks

1. **#78 tests and fix (done).** `src/analysis.rs`, and the description in `docs/internals.md`. Write the comparison and visit-count tests first.
   Load `test-driven-development` and `rust-testing`. One Sonnet worker at medium effort, or inline.
   Verify with `cargo test --locked`, then the full checks in criterion 9.
2. **Measurements M1 to M3 (done).** One Sonnet worker at medium effort, once the machine is quiet. Build
   variants use a temporary patch kept outside the repository. No commits.
3. **#76 change: dropped, the rule failed.** It would have been `src/emit.rs`: separate constants and a test that a
   function is never split and each backend uses its own limit.
4. **Review.** One `gpt-6-luna` reviewer at medium effort, in its own worktree, grading the criteria.

Expected result: one commit for #78 and at most one for #76, in one PR.

## Tradeoffs

- **#78:** the walk replaces `trace`, so there is still one way to follow code. The test-only copy of
  the old algorithm is extra code to keep.
- **#76:** smaller files use cores better and may lower peak memory, but repeat the header work and
  lose inlining. Leaving 1 MiB alone is a valid result.
- **#77:** closing it leaves `OPT=-O1` builds without the flag. They are the documented choice for
  faster rebuilds with slower guest code.

## Decisions

- Chunk 1 and routine choices are approved. The coordinating thread handles #77 and the reviews.
- M1 to M3 ran in a quiet slot with 8 build jobs, as approved.
- #76: keep both limits, under the rule above.
- Open: whether the leftover C becomes the next scope.

## Progress

- 2026-12-22: `8ca14b2b` implements #78.

| Criterion | Result |
|---|---|
| 1 Same analysis | Pass: 4,000 generated programs match complete traces |
| 2 Test can fail | Pass: both mutations fail it, at seeds 0 and 48 |
| 3 Linear work | Pass: at most 8,192 steps allowed for 2,048 instructions in two rounds. The old code took 1,051,648 |
| 4 Named cases | Pass |
| 5 Same output | Pass: 45 inputs with both backends, 757 files and 2,486 jump tables, all identical except the manifest of timestamps, which is not compared. The comparison fails on a mutated binary |
| 6 Real titles | Not done: manual (user) |
| 7 Worst case time | Pass: 9.54 ms against 9.27 ms for the control, which is 0.8% slower than baseline |
| 8 #76 decision | Done: no change for either backend |
| 9 No regressions | Pass: the Rust tests, every other `make test-core` check and `check-ppc-diff-llvm`, run as separate halves |

### Results, 22 December

Medians on GCC 16.2.1 and the installed Clang, CPUs 2-7 and 10-15. Raw samples are outside the
repository.

**M1.** 5 runs on one CPU:

| Input | Before | After |
|---|---:|---:|
| 1,024 functions into 1,024 shared instructions | 131.93 ms | 9.54 ms |
| The same with the extra symbol (control) | 9.20 ms | 9.27 ms |
| 4,096 ordinary functions | 285.77 ms | 292.35 ms |

The ordinary case is 2.3% slower at the median, with overlapping ranges, 1.6% fewer instructions and
2.2% more cycles.

**M2a and M2b.** 5 rebuilds with 8 jobs, change against today's limit:

| Program | C 512 KiB: time, CPU | LLVM 2 MiB: time, CPU | LLVM 1 MiB: time, CPU |
|---|---:|---:|---:|
| Loop, 65,536 | -37.7%, +9.9% | -28.6%, +22.3% | -30.4%, +23.6% |
| Straight, 65,536 | -38.7%, +13.4% | -29.1%, +19.3% | -29.2%, +24.8% |
| Loop, 262,144 | -15.1%, +4.3% | -0.1%, +0.7% | -1.7%, +3.0% |
| Straight, 262,144 | -0.3%, +6.5% | -0.6%, +0.8% | -1.8%, +2.8% |

The largest compiler process shrank in every case: 307 to 178 MiB for C, 116 to 91 MiB for LLVM.

**M2c.** 9 samples per layout. All checksums match.

- C at 512 KiB: callers separated from their leaves went from 16.93 to 71.70 ns per call, 4.2 times
  slower. The other two programs stayed within 1%.
- LLVM: every program stayed within 1%. The backend copies small leaf functions into each file that
  calls them, so this input cannot lose their inlining. Larger direct calls were not tested.

**Decision for #76.**

- C fails on CPU time and badly on guest speed.
- LLVM fails only on CPU time. Its instruction count rose by at most 1.6%, so most of the rise
  probably comes from busier cores, not extra work. The gain is about 0.4 s on small programs and
  nothing at 262,144 instructions, so it does not justify an exception to the rule.

**M3.** One file at a time, one run:

| Kind | Files | CPU | Largest process |
|---|---:|---:|---:|
| `.ll` with Clang | 25 | 28.00 s | 116 MiB |
| Leftover `.c` with GCC | 5 | 25.29 s | 329 MiB |
| Tables, bridge and link | 3 | 0.18 s | 54 MiB |

Rejecting 10% of the functions put 47% of the compile CPU time into GCC. The share on a real title
is still unknown.

- Inputs, the runner and the measurement script are ready outside the repository. Each phase ran once
  with one job and no timings shown. Guest checksums match across both backends and all file limits.

## Friction

- The three issues link to code from before the LLVM backend and the `-O2` default, so #77's
  baseline no longer matches.
- The 21 December rebuild logs are C builds, while the bundles now in the same place are LLVM
  builds. Object counts and times from the two must not be mixed.
- `.build.json` does not record job count, machine load, or which process used the most memory.
- Other sessions were compiling during the research, so timing was not possible.
- Agent shells can use only CPUs 2-7 and 10-15: 6 cores, 12 threads. The issues used CPUs 0-7, so
  absolute times will not match theirs, and 16 jobs would oversubscribe.
- The first inputs for M2c put callers and leaves in one file at every limit, so they could not have
  shown an inlining loss.
- The shell guard blocks variables in `cp` paths, so the mutation runs moved to a Python script.

## Later

- Reduce the C left in LLVM builds: count rejection reasons by instruction, not by function.
- Check the 1 GiB per job allowance against M3's compiler and linker peaks.
- `recomp.mk` passes `CCACHE` to C compiles only. LLVM objects get no compiler cache.
- Skip a build whose inputs have not changed (already under Later in `aot-cache.md`).
- `emit::write` computes `ir::suspension` in every LLVM build only to print a diagnostic line.
