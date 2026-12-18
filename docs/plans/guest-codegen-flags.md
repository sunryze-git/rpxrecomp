# Guest CPU code generation and bundle compiler flags

Branch `perf/guest-codegen-flags`, based on `origin/main` at `704b212`.

## Goal

Target 0.5-1.5 ms less CPU time per frame executing recompiled PowerPC code across
all three guest cores. Measure the saving per title on the 7800X3D and weaker CPUs.

## Scope and evidence

- [The bundle rules](../../runtime/recomp.mk) set `OPT ?= -O1`, select the CPU level
  and already undo Nix fortification for generated C. The host uses the same
  [development shell](../../shell.nix). Check whether its compiler wrapper adds
  `-O2` before `-O1`, `-fzero-call-used-regs=used-gpr` and `-fstack-protector-strong`.
  Limit flag changes to generated PPC C. Keep stack protection intact.
- [Address generation](../../src/ppc.rs) maps constant per-core addresses directly.
  D-form accesses through r1 skip that mapping check. Indexed forms still check.
  [The helpers](../../runtime/ppc.h) also check stores for the gather pipe when
  [the emitter](../../src/emit.rs) enables `PPC_GATHER_PIPE` for real GX2.
- [Function discovery](../../src/analysis.rs) stops at the next known entry.
  `Emitter::body` emits a tail transfer when execution falls through to that entry.
  Removing entries would break callers that start partway through a save or restore.
- Keep [bundle ABI v3](../../runtime/recomp_abi.h), the `PPCContext` layout, host
  imports, code table and hook slots unchanged. Use bundle-local helpers. Leave
  `runtime/gx2_*`, `runtime/latte_*`, IOSU and scheduling alone. Never overwrite a
  shared build. If an interface change proves necessary, pause it for coordination
  with `perf/pagemap-scan`. Wait for its Chunk 1 decision and batch any v4 work into
  one rebuild. No multi-game rebuild during the Menu experiments.

## Done criteria

1. Record effective flags, CPU time and build costs for every Menu variant.
   Use compiler diagnostics and `objdump -d` on the same functions to confirm which
   options took effect. Record the decision even if defaults stay put.
   Verify the host and IOSU compile commands are unchanged.
2. Synthetic generated C and helper tests pass the boundary cases below with the
   gather pipe enabled and disabled. Check exact guest bytes, raw update registers,
   per-core isolation and the ordered log of gather addresses, values and widths.
   Disassembly of a variable-address scalar store with real GX2 shows one conditional
   branch to handle high addresses and no second range check on the ordinary path.
3. For each supported save and restore pattern, execution from every original entry
   agrees with the unmerged sequence on context, memory and return behavior. Inspect
   generated C and disassembly for a single fall-through body without transfers per
   register. Negative fixtures must retain their original dispatch and hook behavior.
4. The focused checks and `make test-core` pass at each implementation commit.
   Run the full verification block at final HEAD.
   Preserve `-frounding-math`, `-ffp-contract=off`, wrapping and aliasing flags,
   FPSCR mode boundaries, signed zeros and NaN behavior. Require zero PPC differential
   mismatches and identical reference output in `check-recomp-flags`. Load a synthetic
   v3 bundle from each revision with the same v3 host and exercise an interior hook.
5. Compare the final build to the original baseline using the protocol below. Report
   per-title savings, noise, build costs and any shortfall against the goal. Require a
   repeatable guest CPU reduction without a repeatable regression in any measured
   title's CPU time, frame pacing or behavior. Mark missing workloads unverified.
   **Manual (user)** covers private title runs and visual checks when required, and
   a weaker CPU if unavailable on the measurement host.
6. A fresh Sonnet reviewer at medium effort grades these criteria against the exact
   head in an isolated worktree. Resolve blocking findings and rerun affected checks
   and final measurements after code changes.

## Menu experiment

Use an isolated Menu build with the same generated sources, v3 host, compiler,
`MARCH`, job count and shader cache state. The title path in [main.rs](../../src/main.rs)
emits `build/Makefile` with `APP := ../<title name>`. [setup.sh](../../scripts/setup.sh)
also builds the host, IOSU and root with `--title menu`. Build only the Menu shared
object in a fresh private directory per variant. Use the local benchmark harness to
prepare Menu with `--nand --coreinit all --gx2 real --no-build` if needed. Set
`menu_build` to its generated build directory and `menu_so` to the generated `APP`
value plus `.so`, relative to that directory. Set `opt` to the optimization level
and append the return-clearing override only for the variants that use it.

```sh
flock /tmp/rpxrecomp-bench.lock env RECOMP_NO_CACHE=1 CCACHE_DISABLE=1 \
  scripts/shell.sh make -C "$menu_build" -f Makefile -B -j"$jobs" "$menu_so" OPT="$opt"
```

| Variant | Optimization | Return clearing | Comparison |
| --- | --- | --- | --- |
| A | Existing `-O1` | Wrapper default | Rebuild baseline |
| B | `-O1` | `-fzero-call-used-regs=skip` | B vs A isolates clearing |
| C | Whole bundle `-O2` | Wrapper default | C vs A isolates optimization |
| D | Whole bundle `-O2` | `skip` | Compare D with B and C for interaction |
| E | Hot chunks `-O2`, rest `-O1` | Same as the faster whole-bundle `-O2` run | Compare with matching whole-bundle and `-O1` runs |

For E, rank `code_*.o` by baseline Menu guest CPU samples mapped through symbols.
Freeze the smallest set covering 80% of those samples before timing. Pass a second
`-f` pointing to an external makefile with target-specific `CFLAGS += -O2` for those
objects. Check the actual compiler invocations. Never commit a title-specific list.
Verify the Nix wrapper with `cc -###` and effective option output. If it overrides a
flag, correct the bundle command and rerun the variant before drawing conclusions.

Measure compile and link wall time, peak aggregate build memory with a fresh cgroup
or process-tree sampling, maximum compiler RSS, and file and text bytes with `stat`
and `size`. Exclude lock wait and shell startup. Compare peak compiler RSS to the
[1 GiB per job budget](../../src/lib.rs). Prefer the cheaper build for indistinguishable
timings. Keep current defaults if gains are inconclusive, the job budget fails or the
only win depends on a private profile. Document any return-clearing tradeoff and retain
an override for hardened builds. Do not apply shell-wide `hardeningDisable`.

## Measurement protocol

Use `flock /tmp/rpxrecomp-bench.lock` around every build, test, profile and benchmark,
including worker and reviewer runs. After approval give one measurement worker the
exact local harness commands and inputs. Keep raw logs and any temporary probe patch
outside the repo in persistent storage. Check the logs before recording results.
Keep console inputs, generated title code, captures and private paths out of the repo
and agent context. Use synthetic fixtures for automated tests.

Run at least three warm pairs, alternating build order with identical host settings,
scripted input and cache state. Use the [existing scene windows](write-tracking.md).
Sample Menu frames 1200-1499. For final validation add MK8 race
2200-2499 and Splatoon title/plaza 1200-1499 at its own 30 FPS cadence. Count all
300 frames. Record frame intervals, scene and draw counts, and whole-process CPU.
For guest CPU ms/frame, sum the periods in nanoseconds of in-window `perf` CPU-clock
samples in the recompiled guest code across all threads and divide by 300 million.
Report per-thread `schedstat` deltas separately since they include host work.

Report each pair, the median delta and range. If the direction varies or the ranges
overlap, extend to five pairs and label unresolved changes inconclusive. Repeat a
crash, stall, incomplete window or scene mismatch on both revisions under identical
conditions. Record signatures and counts, require zero new failures in five runs,
and exclude invalid windows from timing. Report unavailable Menu data as a blocked
measurement and retain the baseline flags. Synthetic timings cannot establish title gains.

## Verification

Run from the scope worktree. For every candidate flag set, repeat the focused checks
with `OPT` exported and a fresh `BUILD` directory so earlier objects cannot mask a change.
Record exit status, failures and skips. Run the full suite on the final build where
Vulkan is available.

```sh
flock /tmp/rpxrecomp-bench.lock scripts/shell.sh make -C tests check-ppc-helpers check-ppc-diff check-recomp-flags
flock /tmp/rpxrecomp-bench.lock scripts/shell.sh make test-core
flock /tmp/rpxrecomp-bench.lock scripts/shell.sh make host
flock /tmp/rpxrecomp-bench.lock scripts/shell.sh make test
git diff --check origin/main...HEAD
```

## Chunks

- [ ] **1. Measure Menu flags first.** Use `linux-perf` and `assembly-x86`. Read
  `runtime/recomp.mk`, `shell.nix`, `src/output.rs` and the generated build rules.
  Run A-E and the focused checks above. Record the winning configuration or no change
  here. Only then change `runtime/recomp.mk` and `tests/Makefile` if warranted. Keep
  `OPT` and `MARCH` overrides working, check unsupported compilers and ensure the
  setting stays local to PPC objects. Verify the chosen default with `make test-core`.
- [ ] **2. Pin address behavior before optimization.** Use `test-driven-development`
  and `rust-testing` in `src/ppc.rs`, `tests/ppc_helpers_test.c` and `tests/Makefile`.
  Extend the existing mapped-memory fixture and gather recorder. Exercise both sides
  of `0xFC000000`, the pipe interval `[0xFC2A0000, 0xFC300000)`, its internal
  boundaries at `0xFC2C0000` and `0xFC2E0000`, the backing area at `0xFFFFFC00`
  and the remap at `0xFFFFFF00`. Compare against the original two checks.
  Include `0xFFFFFFFF` byte access, 32-bit address wrap, unaligned accesses and a
  store starting below the pipe that overlaps it. Test widths 1/2/4/8, cores 0-2,
  absolute, stack, indexed and update forms, byte reversal, floating-point and paired
  stores that straddle a boundary. Run the focused checks and `make test-core` on
  the original semantics. Prove the fixtures detect an off-by-one range error.
- [ ] **3. Combine scalar store checks.** Use `rust-testing` and `assembly-x86` in
  `src/ppc.rs` and `runtime/ppc.h`. Pass the raw 32-bit address and context once
  for checked scalar stores with gather enabled. Below `0xFC000000u`, store directly
  in big-endian order. In a cold helper, remap only `0xFFFFFFxx`, call
  `ppc_gather_store` only when the store starts inside the pipe interval, and store
  other high addresses normally. Preserve the original value and size at dispatch.
  Write back the raw address after access.
  Keep the single per-core test for loads and gather-disabled builds. Retain stack
  and constant shortcuts and existing mapping order for multiple, string and paired
  operations. Leave reservations and `dcbz` on their specialized paths. Run the
  focused checks, `make test-core` and `make host`. Inspect disassembly and compare
  Menu against Chunk 1 using the measurement protocol.
- [ ] **4. Merge split save and restore chains.** Use `test-driven-development`,
  `rust-testing` and `assembly-x86` in `src/emit.rs`, `src/ppc.rs` and PPC tests.
  Recognize only adjacent, straight-line, non-updating GPR or FPR spills or reloads
  with a stable base, consecutive registers, matching displacement stride and final
  unconditional `blr`. Require a split at a known entry. Emit one local body with
  entry-specific labels and thin callable wrappers in the same C chunk. Preserve
  the PC trace and per-instruction memory semantics. Fall back for hooks, overrides,
  internal control flow, imports, save points, jump recovery or landing pads and any
  ambiguous pattern. Test every entry via direct calls and table lookup. Cover
  mismatched chains and an interior hook. Run `make test-core`, inspect machine
  code and measure Menu against Chunk 3, including text growth.
- [ ] **5. Validate and review.** Use `verification-before-completion` and `linux-perf`.
  Update this plan with commits, evidence and remaining gaps. Run the verification
  block, compare baseline and final bundles under the ABI constraint above, and
  request fresh review of `git diff origin/main...HEAD` and
  `git log --oneline origin/main..HEAD`. Drop changes that fail the correctness
  checks or show a repeatable regression.

## Progress

- Inspected `origin/main` at `704b212`, the bundle build path and existing PPC and
  hook tests. The maintainer approved Chunk 1 on 2026-12-18. Chunks 2-5 remain pending.

## Friction

- Initial searches included absent `tools/` and `src/analyze.rs` paths. The build
  scripts are under `scripts/` and function discovery is in `src/analysis.rs`.
  Checked branch and remote hashes together with `git rev-parse HEAD origin/main`
  after the short form rejected two revisions.
- This worktree has no build output and the shared Menu build has no intermediates.
  Generate fresh private outputs. The shared benchmark lock has other users.
  The host lacks the standalone `hostname` and GNU `time` tools. Use procfs for host
  and memory data and a monotonic clock for build times.

## Later

- If profiling still points to small direct calls, compare targeted inlining using
  [the synthetic workloads in #77](https://github.com/sunryze-git/rpxrecomp/issues/77).
  Keep general call inlining and profile distribution outside this scope.
