# Milestone 2 guest execution experiment

Keep the C reference available while testing explicit guest effects, direct LLVM emission
and suspension strategies. The experiment targets x86-64 Linux and leaves ABI 3 and OPT unchanged.

## Running it

Use the normal title command with `--backend llvm` and Clang on PATH. The default is
`--backend c`. CC selects the compiler for C fallback, tables and the bridge. Clang
compiles the generated .ll chunks. Use separate output directories for comparisons.
Run `cargo test --locked` and `make -C tests check-ppc-diff check-ppc-diff-llvm`
(also run by `make test` on x86-64 Linux when Clang is available).

In the final branch state, the mixed run passes all 16,764 checks in 261 cases with
151 of 280 functions lowered to LLVM (9,476 LLVM entry checks, 7,288 C entry checks),
and lowers 91% to 94% of functions across Settings, Menu, MK8 and Splatoon using
selective context synchronization over transitive direct-call effects. The sections
below record the chronological progression from the initial 67-function prototype to
the final state.

## Initial prototype scope and assembly

The initial prototype decoded guest words before emitting any text while C retained its
existing local-register analysis. In that first step, 67 of 280 differential functions
(4,072 entry checks) and 13,322 of 71,113 Settings functions lowered to LLVM. The
LLVM path handled contiguous bodies ending in blr, counted backward branches, selected
integer and overflow operations, scalar and paired FP, FPSCR writes, memory,
reservations and bctrl. Unsupported bodies, hooks, tracing, nonlocal control transfers
and jump tables stayed in C. The indirect lookup and reservation operations reused the
runtime helpers.

In that initial prototype, a direct bl specialized only a pure one-operation integer
leaf with up to two register inputs and a single result (five sites across Settings);
later sections below expand lowering to full intra-function control flow, direct calls,
helper inlining and selective context synchronization.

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

## FP provenance, range guards and acyclic leaf calls

The FP path carries lane 0 and lane 1 separately. Local consumers use SSA values.
A backwards pass marks definitions that a later write replaces in the same
block. Those definitions need no context write. A join, call, interrupt edge or
context helper ends the proof. Rounding produces both a double and the original
float, so stfs can bitcast the float directly. An lfs retains its raw i32 for
stfs and exact widening. Only arithmetic and comparisons can consume a bare
fpext. Raw reads and escaping lanes still use the signaling-NaN-preserving path.

The fixture covers all four rounding modes with NI clear and set, positive and
negative zero, denormals, infinities and both kinds of NaN. Neither a general
double nor an arbitrary signaling NaN is assumed safe to narrow with fptrunc.
A first pass deferred all lane writes, causing 992 stack references in 022702E4.
Writing escaping results earlier and limiting promotion reduced that pressure.

For D-form stores the generated code shares a range predicate until the base is
written or control flow invalidates it. A stack update keeps its original store
check. The first following stack store tests the updated r1 against the gather
window extended by 128 KiB on each side. Near the band the cold path preserves
the original behavior, including gather writes. No host mapping restriction or
abort is needed. Other bases also exclude the bottom 32 KiB so a negative offset
cannot wrap to the per-core page. The proof is block-local and stops even at a
constant addi to the base. Sharing the predicate does not guarantee that LLVM
merges every branch. In the Settings IR, 140,029 stack stores moved to the
checked cold path. The corresponding count of unsigned high comparisons fell
from 306,250 to 113,466 before broadening call specialization.

The internal fastcc experiment accepts forward branches, conditional returns,
scalar and paired FP, and mixed result types in acyclic leaves of up to 24
instructions. It reserves two integer arguments for context and memory, permits
four more integer and four FP arguments and returns at most two scalars. A
conditional definition takes its old value as an input. Larger functions still
use the existing ABI. A three-output synthetic callee tests the fallback, since
the original two-output compare-and-load fixture now qualifies for fastcc.

### Isolated 022702E4 diagnostics

| Variant | IR widen | IR cut | Double stores in IR | Static calls | Stack refs |
|---|---:|---:|---:|---:|---:|
| Previous LLVM | 192 | 79 | 719 | 379 | 24 |
| Local FP facts, three promoted lanes | 113 | 4 | 478 | 228 | 590 |
| Shared guards, one promoted lane | 113 | 4 | 434 | 228 | 324 |

An offline non-shipping compile of the last variant replaced the body's
constrained add, subtract, multiply, FMA and FP conversions with ordinary LLVM
operations. The main symbol went from 8,924 to 8,813 static instructions and
324 to 308 stack references. This is a code-size diagnostic only. It does not
establish a runtime benefit or that callees preserve the rounding mode. The
executable measurements keep dynamic rounding and disabled contraction.

In the linked Settings symbol, cold_nan calls fell from 191 to 107 and
cold_cut from 73 to 6. LLVM retained 75 direct gather sites and 25 calls to
the checked stack helper. The extra stack references include spills on cold
paths. Static references include loads and stores and do not measure executed
spills. In direct_0229AAB4 the counts stayed at 40 calls and six stack
references, with five of the 12 gather sites now calling the stack helper.

Settings has 5,258 specialized sites, up from 5,042. Of these, 69 use FP and
133 contain a conditional branch to a guest label. The remaining 93,079
two-pointer direct sites still exchange registers through the context.
The expanded signatures cover too few calls to transform the overall result.

A separate instrumented rebuild of the C objects counted gather calls by
originating module. Only GX2 recorded any during the short launches, including
startup. Settings recorded 19,698,912, Menu 34,257,456, MK8 16,868,072 and
Splatoon 13,188,392. These totals are workload observations. Other modules
retain full gather semantics.

### Four-title build comparison

Clean bundle builds used 12 jobs, O2, x86-64-v3 and disabled ccache. The
Settings GCC baseline is the earlier build on the same machine. Times exclude
generation. RSS is the maximum child value in KiB, not total parallel memory.
The separate instrumented launches overlapped some builds, so these single
build times are approximate. Timed frame samples ran without concurrent builds.

| Title | LLVM functions / total | GCC s | LLVM s | GCC RSS | LLVM RSS | GCC .text bytes | LLVM .text bytes |
|---|---:|---:|---:|---:|---:|---:|---:|
| Settings | 66,740 / 71,113 | 206.242 | 85.731 | 490,520 | 273,104 | 109,968,705 | 92,961,180 |
| Menu | 79,765 / 84,916 | 271.147 | 120.921 | 505,880 | 287,992 | 128,980,721 | 109,010,332 |
| MK8 | 86,111 / 93,009 | 381.742 | 133.156 | 673,328 | 358,476 | 179,507,665 | 159,894,060 |
| Splatoon | 105,574 / 116,435 | 504.252 | 137.226 | 607,712 | 409,720 | 195,055,521 | 168,877,580 |

### Quick frame and profile results

Each pair ran GCC then LLVM, then in reverse order. Settings and Menu used
12 seconds with five excluded. Games used 18 seconds with nine excluded.
These are short startup scenes with a concurrent desktop VR workload.
Compare within pairs. GCC Settings itself moved well above the earlier
3.659 ms/frame, and some wall intervals exceeded the vsync target.

| Title | GCC guest ms/frame | LLVM guest ms/frame | Mean LLVM change | Entry | GCC cycles | LLVM cycles |
|---|---:|---:|---:|---|---:|---:|
| Settings | 4.762, 4.769 | 4.670, 4.610 | -2.6% | 0229AAB4 | 10.40% | 9.89% |
| Settings | | | | 022702E4 | 4.47% | 4.94% |
| Menu | 6.918, 7.134 | 6.799, 6.768 | -3.5% | 0244F5D0 | 4.98% | 4.80% |
| MK8 | 4.076, 3.628 | 3.958, 3.708 | -0.5% | 02680F98 | 5.39% | 5.64% |
| Splatoon | 11.738, 11.089 | 12.489, 12.067 | +7.6% | 02829C54 | 1.82% | 1.77% |
| Splatoon | | | | 02C52CCC | 1.19% | 1.84% |

Separate perf runs sampled user cycles at 2,999 Hz after the loading window.
Shares are for the main symbol, including direct entries where applicable.
MK8 changed direction on the retry. Splatoon was slower on both runs even
though both delivered 33.333 ms wall intervals. The 022702E4 gap persists.

A separate sequential Settings comparison measured previous LLVM at 4.412,
local FP facts at 4.150, shared guards with one promoted lane at 4.099 and
the final call specialization at 4.212 guest ms/frame. The corresponding
.text sizes were 95,885,756, 96,248,380, 92,925,804 and 92,961,180 bytes.
This is one sample per variant with 19.2 to 19.9 ms wall intervals.
The guard variant also changes promotion pressure, so this cannot isolate
the guard benefit. The extra specialized calls showed no clear speedup.

Both C and mixed differential runs passed 16,764 checks. The mixed suite
entered LLVM for 9,220 checks across 147 of 280 functions. The remaining
7,544 checks entered C. The x86-64-v3 mixed run and the edge fixture passed.

### ThinLTO spike

For the mixed bundle, compile with clang, OPT=-O2 -flto=thin and link with
lld, -march=x86-64-v3 -flto=thin -Wl,--thinlto-jobs=12. Both the C objects
and textual IR participate. The normal build defaults are unchanged.
The first attempt omitted the link architecture. That introduced 57 libm
FMA calls in 022702E4. Supplying the target at link time removed those calls
and gave 227 static calls and 324 stack references for that function.

The following is a fresh back-to-back comparison, with both launch orders
for Settings and one GCC, LLVM, ThinLTO sequence for each other title.
The last column shows ThinLTO user-cycle shares for the same entries above.

| Title | ThinLTO s | RSS KiB | .text bytes | GCC guest ms | LLVM guest ms | ThinLTO guest ms | ThinLTO cycles |
|---|---:|---:|---:|---:|---:|---:|---:|
| Settings | 103.679 | 1,919,392 | 93,893,482 | 4.396, 4.487 | 4.489, 4.322 | 4.216, 4.249 | 9.68%, 4.10% |
| Menu | 128.490 | 2,124,684 | 110,112,522 | 6.383 | 6.384 | 6.181 | 5.69% |
| MK8 | 171.271 | 2,894,728 | 161,774,794 | 3.712 | 3.730 | 3.885 | 5.05% |
| Splatoon | 186.953 | 3,085,576 | 172,394,730 | 10.904 | 10.993 | 11.575 | 1.80%, 1.77% |

The mixed ThinLTO x86-64-v3 executable passed all 16,764 differential checks.
ThinLTO improved Settings guest time by 4.7% versus GCC in this comparison
and won the Menu sample. It lost both game samples and used about seven times
the ordinary LLVM peak child memory on Settings. Keep it experimental.
Ordinary LLVM builds were 2.24 to 3.67 times faster than GCC, with smaller
text on all four titles. The current evidence supports faster iteration.
There is no consistent runtime lead across titles. A useful next measurement
is executed spills and context traffic in Splatoon 02C52CCC and Settings
022702E4 under stable desktop load.

### Friction

Editing the scratch benchmark driver during the MK8 build interrupted the next
launch. The completed MK8 measurement was intact. Splatoon was launched again
after checking the driver. The original two-output ABI assertion was superseded
by the broader specialization and was updated to exercise both paths.

The first Splatoon probe failed because a local high-FPS mod expected a hook
absent from the benchmark bundle. Removing mods from the disposable NAND copy
allowed the unmodified title to launch. All timed comparisons used that copy.

One reverse-order MK8 GCC launch exited 139 on an unmapped guest read at
address zero before the sample window. Its cause is unresolved. The table
uses the full replacement pair. The first ThinLTO build also needed an
explicit CPU target at link time as described above.

## Register pressure follow-up

The prior Splatoon 02C52CCC was a Clang C fallback. Adding scalar and paired
select plus both paired sums moves it into direct LLVM. Select preserves
the chosen operand's bits and treats an unordered test as false. Both sum
inputs and the copied lane are read before either destination is written.
The edge fixture checks overlapping operands, signed zero, signaling NaN
payloads and halfway rounding in all four modes with NI clear and set.

For functions touching more than eight FP slots, keep block-local forwarding
and leave the longer-lived slots in the context. In an isolated 022702E4
compile this reduced stack references from 324 to 201. Preserving registers
in the exceptional stack-store helper alone gave 288 and combining both gave
165. Normal gather writes still call the host directly.

The following compares the prior LLVM binaries with the new O2 builds.
Stack counts are static instructions referencing (%rsp). Cycle samples on
those instructions come from separate 3,999 Hz user-cycle profiles after the
loading window. Sampling can skid and cannot count executed spills exactly.

| Function | Instructions | Static stack refs | Stack samples / symbol samples | Cycle share |
|---|---:|---:|---:|---:|
| Settings 022702E4 before | 8,924 | 324 | 0 / 687 | 4.38% |
| Settings 022702E4 after | 8,685 | 165 | 0 / 664 | 4.67% |
| Splatoon 02C52CCC before | 1,620 | 509 | 22 / 469 | 1.80% |
| Splatoon 02C52CCC after | 973 | 2 | 0 / 447 | 1.65% |

Two unprofiled launches per build used the same windows as above and reversed
the order for the second pair. Settings guest CPU went from 4.480 and 4.330
to 4.235 and 4.286 ms/frame, down 3.3% on average. Wall intervals varied from
18.389 to 20.170 ms. There is no evidence attributing that gain specifically
to stack traffic in 022702E4. Splatoon went from 11.341 and 11.467 to 11.615
and 11.380 ms/frame, up 0.8% with the winner changing by order. Both ran at
33.333 ms wall intervals. The local reduction did not yield a clear title win.

Settings now lowers 66,871 of 71,113 functions and Splatoon 105,948 of 116,435.
Clean builds took 80.852 and 141.818 seconds, with 90,578,716 and 164,353,452
bytes of text respectively. Both differential suites passed all 16,764 checks.
Mixed coverage rose to 151 of 280 functions and 9,476 LLVM entry checks.
The other 7,288 entered C. Cargo tests and the separate edge fixture passed.

## Selective context synchronization

Resolve register effects after deciding which functions lower to LLVM. Walk
the reverse direct-call graph until live inputs and possible clobbers stop
changing. The analysis covers cached GPRs, FP lanes, LR, CTR, CR fields and
XER bytes. Other state, including FPSCR and GQR, stays in the context.
An entry-block definition can kill the incoming value. A conditional write
can leave the old value live. Nested calls conservatively propagate all
clobbers as possible inputs because the call may be skipped. C fallbacks,
tail transfers, imports, indirect calls and interrupt paths remain conservative.

Each call writes only dirty inputs to the context and reloads only possible
clobbers. A skipped store leaves the local dirty for later uses and exits.
PSQ helpers transfer the addressed FP pair and lmw/stmw transfer the GPR
suffix. Neither forces a round trip for unrelated cached registers. The new
fixtures exercise mutually recursive summaries, cross-chunk nested calls,
conditional passthrough, missing targets and helper loads after dirty writes.

| Title | IR context loads before / after | IR context stores before / after |
|---|---:|---:|
| Settings | 1,171,453 / 1,088,125 | 927,432 / 847,527 |
| Splatoon | 1,712,809 / 1,537,957 | 1,298,918 / 1,167,061 |

These are static transfers between promoted slots and the context before
optimization. They include entry and exit code. They do not count executed
memory operations. Both differential runs passed 16,764 checks, with 9,476
LLVM entries and 7,288 C entries in mixed mode. The separate edge fixture,
155 library tests, seven CLI tests and one integration test passed.

### Friction and first comparison

Deferring transfer emission initially made chunk sizing ignore the context
pointers and transfer instructions. That changed Settings from 177 to 144
IR chunks and Splatoon from 273 to 222. Settings guest CPU averaged 4.530
before and 4.551 ms/frame after. Splatoon was slower in three short pairs
(11.528, 11.858, 11.469 before and 12.348, 12.618, 11.704 after).
The emitter now budgets for those instructions before resolving targets.
The first build of the sizing adjustment missed the promoted-set initializer.
After fixing it the release build and tests passed.

### Final comparison against 9040cf2b

The adjusted estimate gave 180 Settings and 279 Splatoon chunks with the
same transfer counts as the first experiment. Clean O2 builds used 12 jobs
and disabled ccache. Settings took 84.701 s, 272,684 KiB peak child RSS and
90,231,292 bytes of text. Splatoon took 136.902 s, 409,564 KiB and 163,601,468
bytes. Static stack references in direct_0229AAB4 went from six to four.
The 165 in fn_022702E4 were unchanged.

| Guest CPU ms/frame | Previous LLVM | Selective sync |
|---|---:|---:|
| Settings | 4.224, 4.245 | 4.176, 4.299 |
| Splatoon | 11.064, 10.980 | 10.935, 10.997 |

One previous-build Splatoon launch stopped at an unknown Coreinit call
target 04520EFC before the timing window. Its cause remains unresolved.
The table replaces that whole pair, excluding the unpaired 10.818 result.
Both completed pairs used opposite launch orders and the prior spike windows.
Both titles changed winner with launch order. The smaller IR and linked text
are reproducible observations here. These runs show no clear runtime lead.

## Review hardening and follow-ups

- **Fixed `preserve_allcc` `vzeroupper` corruption on `x86-64-v3`**: Cross-model
  differential fuzzing caught LLVM's `X86VZeroUpper` pass emitting `vzeroupper`
  before `retq` in the three `preserve_allcc` cold helpers (`@cold_nan`,
  `@cold_cut`, `@stack_store` in `src/llvm_helpers.ll`), zeroing the upper 128
  bits of callers' live `ymm` registers. Adding `"target-features"="-vzeroupper"`
  on those three helper definitions removes `vzeroupper` across all x86-64 levels.
  The earlier Splatoon stop at `04520EFC` predated this fix.
- **Test coverage**: `check-ppc-diff-llvm` now passes the production `MARCH` from
  `recomp.mk` (`-march=x86-64-v3` on AVX2 hosts) to Clang and is wired into
  `tests/Makefile`'s `check` target on x86-64 Linux when Clang is available.
  `llvm_edges` now asserts both runtime 256-bit `ymm` preservation across all
  three `preserve_allcc` helpers and zero `vzeroupper` instructions in their
  `-march=x86-64-v3` assembly.
- **Later**: Upstream a compact differential fuzzer (mixed C vs LLVM) alongside
  `ppc_diff_gen`, and run `check-ppc-diff-llvm` in CI if a Clang lane is added.
