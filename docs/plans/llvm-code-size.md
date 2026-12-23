# Smaller LLVM code

## Goal

Make the LLVM backend's output about 7% smaller by giving LLVM facts the generator knows and by
shrinking the calls on paths that rarely run. No change in behavior, and no speedup expected.

## Done criteria

1. Every commit passes `make -C tests check-ppc-diff-llvm`.
2. The edge test covers cold stores of 8, 16, 32 and 64 bits on ordinary memory, each core's page and the
   gather pipe, and fails when the remap, the overflow fact or a helper's address kind is wrong.
3. The Wii U Menu's `.text` is at least 8% smaller than with `main`'s generator.
4. The Menu, Splatoon and Mario Kart 8 reach their menu or title screen with bundles from this branch.
5. `make test-core` and `make test` pass.
6. **Manual (user):** play a title for a while with a rebuilt bundle.

## Chunks

- [x] Edge tests for cold stores and compare flags
- [x] A cold store helper per width
- [x] The core page remap as one add
- [x] Ranges for the condition, overflow and carry bytes
- [x] Whole titles, full checks and review

## Progress

- Every writer of the condition, overflow and carry bytes was read: the generated C and LLVM code, `ppc.h`
  and the context restore in `contexts.cpp` all keep them in range.
- Generated `.text`: Menu 101,471,284 to 94,292,404 (-7.1%), Splatoon 150,287,332 to 139,971,940 (-6.9%).
  **Criterion 3 is missed.** Its 8% came from a sample of 18 files that overstated the saving. The research
  prototype with the same three changes gives the same Menu size to 0.02%, so nothing was lost here.
- Headless with `main`'s host: Menu reached the plaza (frame 900), Mario Kart 8 its main menu and Splatoon
  its title screen (frame 1500). All three looked normal. No races or matches were played.
- Review by GPT 6.3 Astra found no fault in the generator. It found that the edge test missed a wrong
  address kind in three stack helpers and a gather write sent twice. Both are covered now, and 11 deliberate
  mistakes all fail the test. Third-party mods can write any value to the context, so the ranges rely on
  mods keeping it valid.
- `make test` and the `test-core` checks pass on the final code. Four optional checks were skipped.

## Friction

- `cargo fmt` rewrites files this change does not touch, because the repository does not follow `rustfmt`.

## Later

- Keep a precomputed remap value in the context in place of the core number. Another 4% of `.text`, but it
  changes the bundle ABI, so it belongs with the next change that does.
- Stop storing registers nobody reads after a call or return, about 3%. Needs a check of the whole program.
