# Guest CPU code generation and bundle compiler flags

Branch `perf/guest-codegen-flags`, based on `origin/main` at `704b212`.

## Decision

Keep Chunk 1. [The generated PPC bundle rules](../../runtime/recomp.mk) default
to `-O2` and accept `OPT=-O1` for faster builds. On the Ryzen 7 7800X3D, Menu
used 0.293 ms less guest CPU per frame in the median pair. This falls short of
the original 0.5-1.5 ms/frame target. Other titles and CPUs remain unverified.

Drop Chunk 2. The combined store and register-save changes used more guest CPU
in four of five pairs. Only the measurement record remains below. The emitter,
PPC helpers, tests, host, IOSU, renderer and bundle ABI v3 are unchanged.

## Done criteria

1. Compare Menu builds A-E under matched conditions. Record compiler options,
   disassembly, guest CPU, build time, peak memory and file sizes. Require a
   repeatable gain before changing the default.
2. Verify `OPT=-O1`, `MARCH`, hardening and host and IOSU flag isolation. Keep
   `-frounding-math`, `-ffp-contract=off`, wrapping and aliasing flags intact.
3. Run `make test-core` on the retained build. Require zero PPC differential
   mismatches and byte-identical floating-point reference output.
4. Check the diff and history against `origin/main`. Keep the rejected experiment's
   measurements and remove its code and tests. Record unavailable workloads.

## Menu experiment

Keep generated sources, host, compiler, `MARCH`, jobs and shader cache fixed. Prepare
Menu using `--nand --coreinit all --gx2 real --no-build` and `--system-libs`.
Build only the shared object in the generated build directory, using the generated
`APP` value plus `.so` for `menu_so`. The original procedure is in plan commit `10249b8`.

```sh
flock /tmp/rpxrecomp-bench.lock env RECOMP_NO_CACHE=1 CCACHE_DISABLE=1 \
  scripts/shell.sh make -C "$menu_build" -f Makefile -B -j"$jobs" "$menu_so" OPT="$opt"
```

A and B use `-O1`, C and D use `-O2`. Append `-fzero-call-used-regs=skip` for
B and D. E uses the faster whole-bundle return policy and target-specific `-O2`
only for the fewest chunks covering 80% of baseline samples. Never commit that list.
Inspect effective compiler flags, file and text sizes, wall time, peak aggregate
and per-compiler RSS. Exclude lock waits and shell startup. Keep the old default
for inconclusive gains, private profiles or a breach of the 1 GiB per job budget.

## Measurement protocol

A measurement worker takes `flock /tmp/rpxrecomp-bench.lock` for every build, test
and benchmark, as must the planner and reviewer. Verify raw logs in persistent
storage outside the repo. Keep console inputs, generated title code, captures and
private paths out of the repo and agent context. Use synthetic tests.

Alternate at least three warm pairs with identical input, cache and host settings.
Use Menu [frames 1200-1499](write-tracking.md). Sum in-window guest DSO CPU-clock
periods across threads and divide nanoseconds by 300 million. Check scene, draws,
pacing and process CPU via thread `schedstat`.

Report pairs, median difference and range. Extend to five when direction varies
or ranges overlap. Label unresolved changes inconclusive. Reproduce failures on
both revisions, record signatures and counts, exclude invalid windows and require
zero new failures in five runs. Retain baseline flags if Menu data is unavailable.

## Chunks and progress

- [x] **Chunk 1. Bundle flags.** Compare A-E, verify the chosen default and
  fallback, and check the host and IOSU commands. See `10249b8` for the original
  plan, `ba8faea` for the default and `19abc44` for the full flag study.
- [x] **Chunk 2. Guest code generation.** Test boundary behavior, combine scalar
  store checks and merge split saves and restores. Reject both changes after
  the Menu comparison. These experiments were steps 2-4 in the original plan.
- [x] **Final verification.** Restore the Chunk 1 code, rerun the compiler probes
  and core tests, then verify the two-file diff. No shared bundles were rebuilt.

### Retained build

A fresh test build passed 158 Rust tests including devkitPPC homebrew, all
16,764 PPC differential checks, three helper variants and exact FP comparisons.
The default and fallback synthetic objects matched C and A byte for byte.
`MARCH` still worked and the host and IOSU flags matched their original values.
The retained code is identical to the code used for the Menu flag measurements.

```sh
flock /tmp/rpxrecomp-bench.lock scripts/shell.sh cargo build --release --locked
flock /tmp/rpxrecomp-bench.lock env WIIU_FLAKE="$HOME/flake#wiiu" scripts/shell.sh make test-core
git diff --check origin/main...HEAD
```

MK8 and Splatoon each had one shared library and no matching private pair or
intermediate objects. A paired check would require fresh title builds, so final
verification used Menu and the core suite. No weaker CPU or visual check was run.

## Chunk 1 results

### Menu build results

- On the 7800X3D, Nix GCC 16.2.0 used `-O2 -O1` for A/B and
  `-fzero-call-used-regs=used-gpr` before any override. Synthetic return sites
  had two clearing XORs in A/C and none in B/D. Compiler diagnostics confirmed
  strong stack protection, rounding, signed zeros, wrapping and no FP contraction.
- A-D each passed 16,764 differential checks, helper tests and exact FP comparisons
  at x86-64, v2 and v3. The baseline passed `make test-core`.
- Twelve jobs built 242 x86-64-v3 code objects per variant without caches.
  Training mapped 99.16% of guest samples. E used `-O2` on the 23 objects covering
  80.56% and `-O1` on 219. Preliminary C/D medians overlapped at 4.217/4.220
  ms/frame, so E retained C's clearing policy. Timing excludes training.

| Variant | Build (s) | Link estimate (s) | Peak tree RSS (MiB) | Peak compiler RSS (MiB) | File (bytes) | ELF `.text` (bytes) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| A | 153.4 | 0.69 | 4,135 | 404 | 148,860,416 | 120,690,981 |
| B | 153.0 | 0.67 | 4,092 | 403 | 147,975,680 | 119,806,001 |
| C | 287.7 | 0.77 | 4,055 | 447 | 160,512,080 | 130,025,003 |
| D | 285.2 | 0.75 | 4,180 | 488 | 159,299,664 | 128,811,979 |
| E | 166.2 | 0.66 | 4,015 | 410 | 149,996,104 | 121,575,141 |
| C + stores | 268.1 | 0.71 | 4,213 | 458 | 151,045,144 | 119,601,467 |
| C + both | 265.0 | 0.77 | 4,176 | 461 | 151,039,264 | 119,595,675 |

Wall time includes linking. Link estimates use the final object and library mtimes.
Tree RSS sampled every 50 ms may count shared pages twice. D's compiler peak comes
from a byte-identical rebuild. Logs are under `rpxrecomp-bench/guest-codegen-flags`
in the user's state directory, with probes in `checks` and runs in `menu`.

### Menu runtime results and decision

`ba8faea` defaults to `-O2` with return clearing intact. C saved 0.29 ms/frame
in the median pair at a cost of 134 seconds and 11.7 MB. `OPT=-O1` allows faster
builds. E required a private profile. Five rounds alternated A-E and E-A on the
same v3 host with private NAND copies, offscreen performance mode and no input.
Times are ms/frame. Process includes host work. The harness sums `men.so` periods
from `perf record -k monotonic -e cpu-clock -F 1999` for frames 1200-1499.

| Variant | Guest CPU by round | Median | Median difference vs A | Paired range vs A | Process |
| --- | --- | ---: | ---: | --- | ---: |
| A | 4.622, 4.514, 4.554, 4.572, 4.569 | 4.569 | 0 | 0 | 11.405 |
| B | 4.549, 4.639, 4.576, 4.642, 4.584 | 4.584 | +0.022 | -0.073 to +0.125 | 11.410 |
| C | 4.329, 4.346, 4.265, 4.214, 4.232 | 4.265 | -0.293 | -0.359 to -0.168 | 11.136 |
| D | 4.135, 4.197, 4.132, 4.294, 4.140 | 4.140 | -0.422 | -0.487 to -0.278 | 11.010 |
| E | 4.339, 4.267, 4.366, 4.065, 4.372 | 4.339 | -0.247 | -0.507 to -0.188 | 11.122 |

D beat C in four final pairs but only two preliminary pairs. B beat A once.
Across 87,813 matched symbols, `skip` removed all pre-return self-XORs
(A 90,450/96,715, C 103,962/110,227) without a consistent runtime gain.

All 35 windows exited 0 with 300 frames. Final runs averaged 16.660-16.672 ms
and 1,177-1,213 draws/frame. All variants logged three host command failures
and a crash-related startup message. No visual comparison was performed.

## Chunk 2 measurement record (rejected)

**Do not reapply these changes on the strength of code size or synthetic timing.**
Against C, both changes reduced ELF text by 10,429,328 bytes but increased guest
CPU by a median 0.165 ms/frame. The direction varied in all three comparisons.
None established a repeatable improvement.

The store experiment combined gather and per-core checks in one branch below
`0xFC000000` with a cold path for high addresses. All six store probes showed
a single ordinary-path check at `-O1` and `-O2`. Synthetic tests covered both
gather modes, three cores, boundary overlaps and address wrap. Moving the pipe
limit by one byte triggered the expected assertion.

The second experiment merged r11-relative GPR and FPR saves and restores,
including LR and stack restoration. Menu kept 237 entry points across 60 shared
bodies. Declarations, tables and image assembly matched the store-only build.
A v3 test host compared 90 synthetic entries on full CPU context and 4 KiB of
memory, interior hooks and 18 ordered gather writes. All matched. In five warm
pairs, a full 18-register transfer took a median 6.076 ns before merging and
5.442 ns after. That saving did not carry over to Menu.

The experimental code passed `make host`, `make test-core` (160 Rust tests and
16,764 PPC checks) and `make test`. Five reported skips covered an unsupported
depth format, missing shader corpus and UCDB data, and two invalid mod fixtures.
The `verification` and `codegen` directories beside the flag results hold the logs.
All differences below are candidate minus control in ms/frame.

| Change vs control | Guest CPU differences by pair (ms/frame) | Median | Process median difference |
| --- | --- | ---: | ---: |
| Stores vs C | +0.133, -0.297, -0.097, +0.248, +0.142 | +0.133 | +0.126 |
| Chains vs stores | +0.048, +0.042, +0.005, +0.017, -0.030 | +0.017 | +0.058 |
| Both vs C | +0.213, -0.295, +0.173, +0.137, +0.165 | +0.165 | +0.178 |

All 32 windows exited 0 with 300 consecutive frames and the same startup messages.
The third chain pair had a 211.667 ms gap on the new build (4.467 to 4.721 guest
ms/frame). This failed the initial zero-stall gate. The table uses a matched retry.
The stall did not recur. The 30 selected windows averaged 16.655-16.671 ms/frame
and 1,179-1,215 draws/frame. Visual equivalence and results on other CPUs are unverified.

## Friction

- The original searches assumed nonexistent paths. Use `src/analysis.rs` and
  `scripts/`. Pass both revisions together to `git rev-parse`. No shared intermediates
  or standalone GNU time and hostname tools were available. Use fresh private builds,
  procfs and monotonic time. The benchmark lock often queues several scopes.
- A guessed region missed `gx2.rpl` (exit 1). Resolve the installed Menu and pass
  the OS code directory via `--system-libs`. Hard-linked metadata overwrote earlier
  logs. Rebuilding A and B with independent writable files fixed this.
- `perf script` needed `-F time,period,ip,sym,dso --no-inline` for DSO attribution.
  Resolve object paths from the bundle root. The first monitor mistook a feature
  probe for a link and missed D's compiler RSS. Use total wall time and repeat D
  with corrected sampling. The library was byte-identical. Verify draw counts
  against frame logs after summaries switched to aggregates.
- A temporary compiler wrapper recursed through the cache. Disable caching and
  restore the original search path before invoking the real compiler. The first
  spill scan lost suffixes at returns. Recount complete sequences through the return.
- The default development shell skipped homebrew. Passing the Wii U toolchain
  flake to the existing test runner exercised it successfully. The default runner
  counts the skip as a passing test.
- The harness marked the stalled window valid. Check maximum intervals and draws
  separately. Perf recorded paths without build IDs. Verified all library copies
  by SHA-256 and checked the host path and modification time.
- A saved command helper was unavailable after resuming the session. Restoring
  it let the clean verification run start. No build had run in the failed call.

## Later

- If profiling still points to small direct calls, compare targeted inlining using
  [the synthetic workloads in #77](https://github.com/sunryze-git/rpxrecomp/issues/77).
  Keep general call inlining and profile distribution outside this scope.
