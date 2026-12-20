# Milestone 2 guest execution experiment

Keep the C reference available while testing explicit guest effects, direct LLVM emission
and suspension strategies. The experiment targets x86-64 Linux and leaves ABI 3 and OPT unchanged.

## Running it

Use the normal title command with `--backend llvm` and Clang on PATH. The default is
`--backend c`. CC selects the compiler for C fallback, tables and the bridge. Clang
compiles the generated .ll chunks. Use separate output directories for comparisons.
Run `cargo test --locked` and `make -C tests check-ppc-diff check-ppc-diff-llvm`.

The mixed run passes all 16,764 checks in 261 cases. Of 280 generated functions, 67
are LLVM and 213 are C. The 4,072 LLVM checks count standard case entries and the 56
interleavings where all three reservation fixture functions use LLVM. The other
12,692 enter C. These counts describe entry selection, not dynamic instruction share.
The separate edge fixture runs a taken interrupt with changed register state, address
wrap, unaligned page crossings, gather and per-core boundaries, and both call paths.

## Scope and assembly

The experimental path decodes guest words before emitting any text. C retains its
existing local-register analysis. The LLVM path handles contiguous bodies ending in
blr, counted backward branches, selected integer and overflow operations, scalar and
paired FP, FPSCR writes, memory, reservations and bctrl. Both rounding sequences,
including the four-mode loop, go through LLVM. Unsupported bodies, hooks, tracing,
nonlocal control transfers and jump tables retain C. The indirect lookup and
reservation operations reuse the runtime helpers.

The full Settings bundle lowers 13,322 of 71,113 functions. A direct bl can specialize
a pure one-operation integer leaf with up to two register inputs and a single result.
Only five such sites appeared across the bundle. This is too little coverage to
conclude anything about a general internal calling convention.

In the first build LLVM propagated the literal memory base through the wrapper and
reintroduced movabs. Loading the slot pointer from a separate translation unit
preserves the explicit memory parameter. In the final objects, Settings 0233827C
uses vaddsd, vcvtss2sd and vcvtsd2ss. Keyboard 027AE0A0 has a single unsigned high
guard before movbe stores and calls through a register. Sound 03E14144 loads the
attention byte at offset 0x2c8. These samples were selected by operation, without a
dynamic hotness ranking. Pure counted loops omit the memory clobber and still poll
when interrupts are enabled. Stack accesses alone do not establish privacy.

## Suspension decision

The graph follows direct calls, branches, fallthrough, exception pads and recognized
LR transfers within a module. Counts overlap. Host includes imports, host replacements
and syscalls. Unresolved indirect destinations are potential suspension sites.
The last column includes polls. These are static candidates, not measured blocking rates.

| Module | Functions | Save | Guest setjmp | Host | Indirect | Poll | Any without poll | Any |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Settings | 32435 | 0 | 26 | 18137 | 19475 | 19420 | 21505 | 22688 |
| Menu | 46238 | 0 | 29 | 26642 | 28924 | 28353 | 31509 | 32958 |
| coreinit | 2567 | 973 | 975 | 1582 | 985 | 1696 | 1683 | 1954 |
| gx2 | 1240 | 0 | 0 | 531 | 538 | 654 | 665 | 741 |

A zero in Save outside coreinit says nothing about calls through imports. Even
excluding polls, 54% to 68% of functions reach a candidate. Start with stackful
fibers on three core workers. Keep one owned stack per suspended continuation,
pin it to its worker while host jump buffers are live, and switch only at explicit
scheduler boundaries. Preserve callee-saved registers, SP, continuation PC, MXCSR
and x87 control state. Restore guest rounding before resuming. Exercise nested
interrupts, blocking IPC, longjmp and teardown before considering migration.

Keep canonical context wrappers for external entry. Bump the bundle ABI when a
shared FiberState pointer, resume callback or changed context layout crosses that
boundary. Keep host stack layout private. Before attempting compiler-generated
resume states, resolve imports across modules and measure actual yields by call
site. A much smaller observed blocking set could justify selective transformation.

## System Settings spike

One uncached forced build and one no-op with 12 jobs, -O2 and x86-64-v3.
GCC 16.2.1 and Clang 23.1.5 compiled C. Mixed uses Clang for both paths.
Build time excludes generation and the host. RSS is the largest child in KiB.
Each cold shader-cache run used a disposable NAND copy, 12 seconds total and a
5 second loading window. Guest CPU and wall interval are steady-state ms/frame.

| Build | Clean s | No-op s | RSS | Bundle bytes | Text bytes | First flip s | Guest CPU | Interval |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| GCC C | 206.242 | 0.172 | 490520 | 136184688 | 109968705 | 1.252 | 3.604 | 16.785 |
| Clang C | 73.854 | 0.274 | 273476 | 127588472 | 102486748 | 0.952 | 3.725 | 16.706 |
| Mixed | 68.617 | 0.188 | 273056 | 127067176 | 102088812 | 0.797 | 3.740 | 16.706 |

The mixed run saved 5.2 seconds of compilation versus Clang C and showed no
guest CPU win. These single observations include background work during builds
and warm OS caches across launches. Keep C as default.

## Friction

An edit to recomp.mk invalidated the first Clang incremental measurement.
The table uses a repeated no-op with unchanged inputs. An earlier mixed build
folded the base pointer into large immediates and overlapped another build.
Its numbers are excluded.

## Where to look next

Separate perf record runs sampled user cycles at 2,999 Hz after a five-second
delay. Both leading symbols stayed in C. The loop and dispatch function 0229AAB4
accounted for 11.54%, 12.00% and 12.13% of samples in GCC, Clang and mixed.
The FP-heavy 022702E4 accounted for 3.70%, 4.59% and 4.76%. Its generated C has
192 ldf32 sites, 79 stf32 sites and 57 FMAs. Mixed and Clang C produced the same
instruction counts in these two functions.

Clang's main 022702E4 symbol has 575 stack-relative references versus GCC's 42.
GCC branches to a separate cold section, so this static count overstates the
difference on the executed path. Clang's two largest sampled sites in that
function were context writes, not calls to the rare NaN helpers. This makes
context traffic and register pressure worth testing first. The profile does
not uniquely explain the 0.121 ms/frame gap. Extend lowering to these functions
and measure hot-path loads and spills before changing FP semantics or the ABI.
