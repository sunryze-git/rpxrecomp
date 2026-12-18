# Guest CPU code generation and bundle compiler flags

Branch `perf/guest-codegen-flags`, based on `origin/main` at `704b212`.

## Goal

Target 0.5-1.5 ms less CPU time per frame executing recompiled PowerPC code across
all three guest cores. Measure the saving per title on the 7800X3D and weaker CPUs.

## Scope and evidence

- At `704b212` [the bundle rules](../../runtime/recomp.mk) set `OPT ?= -O1`, select the CPU level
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

- [x] **1. Measure Menu flags first.** Use `linux-perf` and `assembly-x86`. Read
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
- Plan commit `10249b8`. On the Ryzen 7 7800X3D, Nix GCC 16.2.0 passed `-O2 -O1`
  to `cc1` for A and B. The later optimization level took effect. The wrapper
  supplied `-fzero-call-used-regs=used-gpr` before the optional `skip` override.
  In a synthetic leaf that updates one guest register, `objdump -d` showed two
  clearing XORs before return for A and C and none for B and D. The compiler's
  `-Q --help=optimizers --help=common` output confirmed strong stack protection,
  rounding math, signed zeros, wrapping and disabled FP contraction for all four.
- The focused verification command exited 0 for A-D with separate build directories
  and `OPT` exported. Each passed all 16,764 differential checks and the helper and
  flag tests at x86-64, v2 and v3. All four floating-point outputs matched the
  original reference byte for byte. E uses a mix of the tested optimization levels.
- Baseline `make test-core` exited 0. The separate training run mapped 99.16% of
  sampled Menu CPU time to generated objects via `nm -A --defined-only`. The first
  23 objects by CPU time covered 80.56%. E used this fixed set. Both pilots were
  excluded from timings. The harness used `perf record -k monotonic -e cpu-clock
  -F 1999` and summed periods for `men.so` between the end of frames 1199 and 1499.
- Chunk 1 landed in `ba8faea`. No shared bundles were rebuilt.

### Menu build results

All five builds used 12 jobs and GCC 16.2.0 targeting x86-64-v3 with caches off.
The build logs confirm 242 generated code objects per variant and no host or IOSU
build. E compiled exactly the 23 selected objects at `-O2` and the other 219 at
`-O1`. In five preliminary pairs C and D had medians of 4.217 and 4.220 guest
ms/frame. Their ranges overlapped. E used C's default return clearing.

| Variant | Build (s) | Link estimate (s) | Peak tree RSS (MiB) | Peak compiler RSS (MiB) | File (bytes) | ELF `.text` (bytes) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| A | 153.4 | 0.69 | 4,135 | 404 | 148,860,416 | 120,690,981 |
| B | 153.0 | 0.67 | 4,092 | 403 | 147,975,680 | 119,806,001 |
| C | 287.7 | 0.77 | 4,055 | 447 | 160,512,080 | 130,025,003 |
| D | 285.2 | 0.75 | 4,180 | 488 | 159,299,664 | 128,811,979 |
| E | 166.2 | 0.66 | 4,015 | 410 | 149,996,104 | 121,575,141 |

Build time covers one complete `make` including the link. The link estimate uses
the interval between the last object and shared library modification times. RSS
samples cover the build process tree at roughly 50 ms intervals and can count shared
pages more than once. D's compiler peak comes from a separate byte-identical build.
Local measurements are under `rpxrecomp-bench/guest-codegen-flags` in the user's
state directory. The `checks` directory holds the compiler probes and verification
logs, and `menu` holds the measurement scripts and run summaries.

### Menu runtime results and decision

Use `-O2` for generated PPC C and keep the compiler's return clearing policy.
C saved 0.17-0.36 ms of guest CPU per frame in all five pairs against A. Its
median paired saving was 0.29 ms/frame. The build took 134 seconds longer and
the library grew by 11.7 MB. Use `OPT=-O1` to trade that saving for faster builds.
E came close to C at much lower build cost, but required a profile specific to
one Menu build. The default must also work for an unseen title.

The five rounds alternated A through E and E through A. Each run used the same
v3 host, offscreen performance mode, a private NAND copy and no input. Guest
times and paired differences are in ms/frame. Negative differences mean less
CPU time. The last column is the median sum of thread `schedstat` deltas per
frame for the whole process, including host work.

| Variant | Guest CPU by round | Median | Median difference vs A | Paired range vs A | Process |
| --- | --- | ---: | ---: | --- | ---: |
| A | 4.622, 4.514, 4.554, 4.572, 4.569 | 4.569 | 0 | 0 | 11.405 |
| B | 4.549, 4.639, 4.576, 4.642, 4.584 | 4.584 | +0.022 | -0.073 to +0.125 | 11.410 |
| C | 4.329, 4.346, 4.265, 4.214, 4.232 | 4.265 | -0.293 | -0.359 to -0.168 | 11.136 |
| D | 4.135, 4.197, 4.132, 4.294, 4.140 | 4.140 | -0.422 | -0.487 to -0.278 | 11.010 |
| E | 4.339, 4.267, 4.366, 4.065, 4.372 | 4.339 | -0.247 | -0.507 to -0.188 | 11.122 |

D had the lowest final median. The extra gain from disabling register clearing
was inconsistent. D beat C in four of five final pairs but only two of five
preliminary pairs. B beat A once. Across 87,813 matched symbols, disassembly
showed self-XORs immediately before 90,450 of 96,715 return sites in A and
103,962 of 110,227 in C. Both counts fell to zero with `skip`. These static
counts confirm the override worked. They do not establish a repeatable runtime
benefit from removing a hardening measure.

Rechecking the raw profiles and frame logs confirmed all 35 preliminary and final
windows contained exactly the requested 300 frames and exited 0. The 25 final runs
averaged 16.660-16.672 ms between frames and 1,177-1,213 draws/frame. Three host
command failures and a crash-related startup message appeared in all variants,
including baseline. Every run finished. No visual comparison was performed. Menu alone
does not establish the full scope target or results for other CPUs and titles.

After the default changed, `make test-core` exited 0 with 158 Rust tests and
16,764 PPC differential checks passing. A synthetic default object matched C
byte for byte. The same check had failed against the prior default. All 245
compile and link commands from `make -n -B` matched C, and `OPT=-O1` reproduced A.
Explicit `MARCH` selection still worked. Host and IOSU flags matched the baseline.
The experiment introduced no compiler-specific option and no ABI change.

## Friction

- Initial searches included absent `tools/` and `src/analyze.rs` paths. The build
  scripts are under `scripts/` and function discovery is in `src/analysis.rs`.
  Checked branch and remote hashes together with `git rev-parse HEAD origin/main`
  after the short form rejected two revisions.
- This worktree has no build output and the shared Menu build has no intermediates.
  Generate fresh private outputs. The shared benchmark lock has other users.
  The host lacks the standalone `hostname` and GNU `time` tools. Use procfs for host
  and memory data and a monotonic clock for build times.
- The first Menu preparation used a guessed region and failed to locate `gx2.rpl`
  (exit 1). Matching a single installed Menu and passing the OS code directory
  through `--system-libs` succeeded.
- Hard-linked build logs and manifests let a later variant overwrite earlier log
  files. The objects and shared libraries had separate inodes. Rebuilding A and B
  with independent writable metadata restored separate logs and timings.
- Without `ip`, `perf script` returned no Menu library names. Reprocessing the same
  pilot with `-F time,period,ip,sym,dso --no-inline` resolved 2,727 Menu samples.
  The first symbol lookup used the build subdirectory as its working directory.
  Running it from the bundle root resolved the object paths.
- The monitor confused a compiler feature probe with the final link on A and B.
  Use end-to-end wall time for comparisons. A process-name lookup missed D's
  compiler RSS. Repeating D with corrected sampling produced the same library
  (`cmp` exited 0).
- The first independent check expected draw arrays in the summary after it had
  switched to aggregate counts. Rechecking the original frame logs supplied all
  300 draw counts in each window.

## Later

- If profiling still points to small direct calls, compare targeted inlining using
  [the synthetic workloads in #77](https://github.com/sunryze-git/rpxrecomp/issues/77).
  Keep general call inlining and profile distribution outside this scope.
