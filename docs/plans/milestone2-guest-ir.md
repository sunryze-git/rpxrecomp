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

## Follow-up on general lowering

The original fallback probe found cmpwi in 37,941 functions, conditional jumps in
32,177 and calls in 30,203, with overlap. Both leading symbols also used lmw/stmw.
The FP-heavy body needed FMA, integer division, quantized loads and stores, paired
operations and FP comparisons. The dispatcher needed condition-register tests,
shifts, calls and back edges.

The new backend covers 31,133 of 32,435 functions in Settings itself and 66,740
of 71,113 across the bundle (93.9%). Both leading symbols have LLVM definitions.
It emits 5,042 specialized direct call sites. These pass context and memory plus
up to four integer live-ins and return up to two GPRs. Specialization accepts
straight-line integer and memory callees. Other calls keep the context ABI.
Jump tables, unsupported instructions and nonlocal control flow can still use C.

Both differential targets passed all 16,764 checks. LLVM covered 147 of 280
generated functions and 9,220 checks, including the four-mode FPSCR sequence
and loop with dynamic rounding and ignored host FP exceptions. C covered 7,544.
The synthetic edge test also checks a branch diamond feeding a two-result call,
a non-contiguous import tail and unaligned multi-register transfers across pages.

### Register pressure and helper costs

Unbounded promotion cost 4.093 ms of guest CPU per steady frame. The two hot
symbols had 1,070 and 11,365 static stack references. Keeping fewer values live
and moving save/restore costs to preserve_allcc cold paths brought these down to
0 and 565. The bounded run still took 4.054 ms. Its multi-register helper alone
accounted for 2.55% of sampled user cycles.

The final pass inlines multi-register transfers with four-word byte swaps on
ordinary memory, retains the helper for high addresses, inlines code-table
lookup and avoids long-lived promoted values in FP-heavy bodies. Entry allocas
are promoted by LLVM for selected registers. Larger sets use context slots to
bound live ranges. Gather stores can access arbitrary memory, so their bridge
only promises read-only access through the context argument.

### Measurements and decision

The unchanged C bundles use the clean build measurements from the first pass.
The final LLVM build used Clang for fallback and IR, 12 jobs and disabled ccache.
The generated .text size is in bytes. RSS is the largest child in KiB.
All runtime samples below are fresh 12-second cold-cache spikes with five seconds
excluded for loading. Separate perf runs sampled user cycles at 2,999 Hz after
five seconds. Some builds overlapped lightweight tests.

| Backend | Clean s | Peak RSS | .text | Guest ms/frame | Interval ms |
|---|---:|---:|---:|---:|---:|
| GCC C | 206.242 | 490520 | 109968705 | 3.708 | 16.747 |
| Clang C | 73.854 | 273476 | 102486748 | 3.738 | 16.746 |
| LLVM with C fallback | 57.802 | 271016 | 82013452 | 4.225 | 17.027 |

| Symbol | GCC stack refs | Clang stack refs | LLVM stack refs | GCC cycles | Clang cycles | LLVM cycles |
|---|---:|---:|---:|---:|---:|---:|
| 0229AAB4 | 266 | 296 | 0 | 11.34% | 11.47% | 12.39% |
| 022702E4 | 42 | 575 | 6 | 3.70% | 4.88% | 5.08% |

Counts use objdump on each main symbol and count instructions referencing (%rsp).
They include stack accesses other than spills and omit out-of-line helpers and
cold sections. LLVM reduced movabs counts from GCC's 66 and 380 to 1 and 0.
It also emitted 101 and 634 static calls, including rare paths, versus 39 and
173 in GCC. The high-address store wrapper accounted for 2.30% of the final
profile. Gather traffic can exercise this path frequently. Fewer static spills
alone did not predict faster execution.

A back-to-back repeat measured GCC at 3.592 and LLVM at 3.845 ms/frame, a
0.253 ms (7.0%) LLVM penalty. The first gap varied with the run, but the
direction held. This is a no-go for switching the default on runtime grounds.
The 3.57x faster build is useful for iteration. If revisiting performance,
measure gather-specific calling conventions and dynamic context traffic before
expanding opcode coverage further.

## Follow-up on aliasing, gather stores and inline helpers

Guest entries mark the context noalias, matching the reference C restrict
contract. Applying the same promise to the entire guest memory parameter
would be unsound when a callee, interrupt or gather callback can also access
that allocation through the host mapping. Load-only specialized leaves and
the inline reservation helpers can use both promises. The public ABI stays
unchanged. Functions that require musttail retain their single argument.

After whole-module fallback selection, 93,295 direct call sites pass the
memory base to 19,517 two-argument entries. Another 5,042 sites use specialized
leaves. Of 66,740 LLVM functions, 63,118 omit strictfp. The mixed suite passed
9,220 LLVM and 7,544 C entry checks at the default test target and x86-64-v3.
The C suite also passed all 16,764 checks. Fixtures cover both entry signatures
and the two individual PSQ writes at the upper end of the gather range.

Float PSQ transfers, comparison, division, integer conversion and reservations
use inline IR. Integer quantization and setting the divide-by-zero flag keep
runtime calls. Gather stores now call the host directly. The high-address
guard still distinguishes ordinary memory and per-core remapping.

The original 634 static calls in 022702E4 included 253 per-core mapping calls,
189 NaN paths, 98 high stores and 71 float cut paths. Only 14 were calls to
the six helper families. In 0229AAB4, 61 of the original 101 sites were for
per-core mapping. Inlining that calculation mattered for both static counts.
These counts include conditional paths and do not measure how often they run.

The final uncached Settings build took 65.906 s with 273,344 KiB maximum
child RSS and 95,885,756 bytes of .text. The no-op took 0.180 s. This is
3.13x faster to build than the original GCC measurement, with a larger text
section than the preceding 82 MB LLVM experiment. The same quick run settings
gave 3.625 ms/frame for GCC and 3.674 for LLVM, with both at 16.745 ms/frame
wall time. Separate perf runs sampled the following main symbols.

| Guest entry | GCC calls | LLVM calls | GCC stack refs | LLVM stack refs | GCC cycles | LLVM cycles |
|---|---:|---:|---:|---:|---:|---:|
| 0229AAB4 | 39 | 40 | 266 | 6 | 11.84% | 11.72% |
| 022702E4 | 173 | 379 | 42 | 24 | 3.71% | 4.81% |

The first LLVM row measures direct_0229AAB4, where the work now runs.
The second still contains 191 NaN, 73 cut and 100 gather call sites.
The host gather implementation took 1.91% of samples. There is no remaining
cold_store trampoline. The previous 2.30% sample share was for the wrapper,
not an isolated measurement of the time saved per frame.

Reversing launch order gave 3.614 ms/frame for LLVM and 3.692 for GCC.
The two-run means were 3.644 and 3.659 respectively. The result changed
direction with run order. Treat this as runtime parity at spike precision,
with no demonstrated repeatable win over GCC or the original 3.604 target.
