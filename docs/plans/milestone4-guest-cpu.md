# Milestone 4: guest CPU throughput

## Goal

Identify the largest measured cost in a busy gameplay window and test whether
the display clock masks it. Keep host CPU time distinct from elapsed frame
time and from time spent waiting.

## Done criteria

1. Reproduce a busy scene with matched inputs, frame indices, draw counts
   and shader activity. Record the host, ABI, backend where known and pacing.
2. Collect user cycle samples bounded by the same rendered frames. Report
   coverage, unknowns, generated code, host and driver costs separately.
   Distinguish identifiable dispatch, HLE and scheduler symbols from work
   inlined into guest functions. Never infer blocked time from CPU samples.
3. Compare normal pacing with a faster refresh request. Reject comparisons
   if the scene changes. A higher callback rate alone does not prove the
   guest is running uncapped.
4. Verify the leading hypothesis on a current ABI 4 build before implementing
   an optimization. Use synthetic correctness checks and reversed A/B pairs.
   Keep runtime defaults unchanged during measurement.

## Chunks

- [x] Establish a profile with Linux perf, using the existing offscreen
  benchmark and the 2200-2499 MK8 window. Check perf record and perf script.
- [x] Compare refresh settings and repeat the normal launch. Check the
  frame interval distribution and scene markers.
- [x] Select experiments from the profile. Establish a synthetic ABI 4
  baseline and test the local changes against it.

## Progress

Base d259255d. Existing ABI 3 workloads require the matching older host.
Use these only for scouting. In current main, frame_timeline::Guest counts
CPU across guest-hosting threads, including HLE. RECOMP_FRAME_CLOCK changes
guest time progression. RECOMP_REFRESH_HZ changes the AVM callback period.
Neither is a measurement of unrestricted instruction throughput.

## Combined result at 7222968f

The final comparison uses one copy per changed cubemap level and bounded
query batches. The control keeps the partial-clear correctness fix. Both
variants use the same older ABI 3 host, GPU and input script. Each cell
shows control / optimized means per frame. The CP column is CPU time on
the command processor thread. It overlaps GPU execution.

| Requested Hz | Mean draws | CP ms | GPU ms | Submits | Interval ms |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 60 | 1035 / 1032 | 5.658 / 5.063 | 1.516 / 1.305 | 13.71 / 5.00 | 16.666 / 16.666 |
| 240 | 1201 / 1196 | 5.829 / 5.106 | 1.842 / 1.490 | 13.04 / 5.03 | 9.910 / 8.354 |
| 264 | 1212 / 1210 | 5.874 / 5.110 | 1.897 / 1.530 | 12.31 / 4.97 | 10.491 / 7.675 |

At each rate, alternate 24-frame blocks ABBA then BAAB on a second launch.
Pair adjacent blocks in frames 2496-3407, omitting the first three frames
of each block. All 38 pairs per rate met the no-new-shader and 75-draw
mean difference limits (798 frames per version). CP cost fell in 111 of
114 pairs and GPU time in all 114. At 240 Hz, intervals longer than 2.5
refresh periods fell from 286 to 4. At 264 Hz they fell from 600 to 21.

As a sensitivity check, match individual frames within each block pair
without reuse. Require at most three draws and 64 KiB upload difference
and equal readback and baseline bytes. At 60, 240 and 264 Hz, the 222, 328
and 386 pairs gave 9.8%, 12.6% and 12.7% less CP CPU time and 14.0%, 19.5%
and 19.1% less GPU time. Frames 2208-2495 at the two high rates showed
only 1-3% less CP CPU time. Compare within each rate. Faster refresh changes
scene progression and the next refresh boundary can magnify a small gain.

All six runs reached frame 3650 with status zero. Local artifacts include
final6.patch, bundle6.patch, bundle6.sh, bundle6report.py, bundle6summary.py
and b6-sensitivity.py. The latter three use the b6 capture directories.
The temporary runtime sources again match the cached tree byte for byte.
One optimized frame at 264 Hz read back 3,840 bytes. It had no match
in the tighter comparison. No selected frame at 60 or 240 Hz read back.

Counter runs wait6-60-a and wait6-240-rev (wait6stats.py) counted ZPASS
returns to the CP wait loop including retries. Per frame, these fell from
11.32 to 1.06 and 11.07 to 1.11 respectively. Of the remaining returns,
1.00 and 0.83 came from the batch limit. A return can be a retry of the same wait.

The ABI 4 host build, core tests, both CPU tracker modes and full Vulkan
suite passed. The 13-query test used two submissions. The extended
query-matrix6.cpp passed 4,608 cases with deferred resolvers and NO_WAIT.
Independent review found no blockers. ABI 4 gameplay remains unverified.

## Friction

The earlier ABI 4 workload worktree is gone. The cached ABI 3 source snapshot
has no git metadata, so its exact revision is unknown. A command-count test
build was interrupted waiting for the benchmark lock. Retrying after the
measurement completed worked. The standalone query matrix needed ppc.h for
the test stub's C linkage. The extra polling guard was superseded when
normal-paced runs exposed lost culling.

## Later

Repeat with an ABI 4 gameplay workload and a second active scene.

## Profiling evidence

### Exploratory profile

Local artifacts live under `~/.local/state/rpxrecomp/m4/`. Use capture.py
with the run name and requested Hz under flock /tmp/rpxrecomp-bench.lock.
Runs use the existing ABI 3 offscreen setup, a fresh disposable filesystem
copy, and scripted A presses at frames 300 through 2235 in steps of 45.
The cached source's latte_cp.cpp, latte_tcl.cpp and kernel.cpp match the
current tree. Its raster code differs at the recipe load. The old host lacks
the new guest CPU counter. The bundle's compiler settings are unverified.

Order: perf60, fast120, normal60, perf120, fast240. Profiled runs use
`perf record -N -k mono -F 1999 -e cycles:u` attached to the host from
frame 2100. Decode with `perf script --ns -F time,tid,period,ip,sym,dso`.
Use the period as the weight and select samples between receipt of frame
2199 and 2499. Logging latency can move the endpoints slightly. The thread
running latte::Processor::run is counted in full, including driver calls.
No title bundle samples landed on this thread. These categories are exclusive.

| User cycle share | 60 Hz request | 120 Hz request |
| --- | ---: | ---: |
| Command processor thread | 50.83% | 51.05% |
| Title bundle | 40.27% | 39.74% |
| Gather stores in host | 1.61% | 1.75% |
| Named kernel, scheduler and HLE functions | 1.13% | 1.21% |
| HLE dispatch, PPC lookup and current thread | 1.00% | 0.95% |
| Other host | 1.42% | 1.48% |
| Remaining libraries and unknown | 3.75% | 3.81% |

The two windows contain 13,363 and 13,957 samples. Across all threads the
Radeon driver accounts for 8.84% and 9.12%, unknown modules for 0.77% and
0.72%. These overlap the table. The busiest ten title symbols together
account for 5.59% and 5.27% of total cycles. The top title symbol is
fn_02680F98 in both. Flat samples cannot separate register traffic, endian
conversion, inlined lookup and arithmetic inside generated code.

The capture wrapper treated perf's SIGINT stop as a failure. Both files
decoded successfully and contained samples before and after the window.
The first perf script field list omitted ip and produced no symbols. Adding
ip resolved symbols. No PERF_RECORD_LOST records appeared in either file.

### Pacing

In the initial four runs, frames 2200-2499 averaged 1206-1240 draws at 60 and 120 Hz. Both
60 Hz runs delivered 60.0 flips/s. A 120 Hz request produced 120.0 flips/s
in unprofiled frames 100-299, then 60.9 in the busy window (283 of 300
intervals near two periods). The profiled 120 Hz window gave 60.1 flips/s.
No new shader stages were recorded in these busy windows.

The 240 Hz request yielded 118.4 flips/s unprofiled and 120.0 profiled
at frames 2200-2499. This is a different scene mix. The rise above 1000
draws/frame occurred later, GPU time fell to about 1.3 ms from about 2.1,
and the script advances by frame rather than wall time. Do not report
this as a 2x speedup or an uncapped benchmark.

The extended runs used long.py through frame 3650 (perf240 then long120).
At 240 Hz, frames 2800-3099 averaged 87.0 flips/s, 1239 draws, 6.24 ms CP
thread CPU and 2.03 ms GPU. 224 of 300 intervals rounded to three refresh
periods. Of 10,115 user samples weighted by period, 50.09% were on the CP
thread and 41.14% in the title bundle.

Within that extended 240 Hz run, restrict frames 2500-3399 to 1200-1299
draws and group by rounded interval. These are descriptive groups selected
after seeing the run, not controlled changes to the same frame.

| Periods | Frames | Draws | Interval ms | CP CPU ms | GPU ms | Recorder wait ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 2 | 130 | 1267.2 | 8.333 | 5.565 | 1.827 | 0.026 |
| 3 | 394 | 1268.3 | 12.500 | 6.383 | 2.158 | 0.031 |

The CPU and GPU can overlap. Their differences cannot be added or taken as
the cause of the extra interval. Flip rate alone says nothing about guest
simulation speed. A refresh override changes guest-visible timing.

At 120 Hz, the extended run reached 105.6 flips/s in frames 2800-3099
with only 1028 draws/frame. Reject a direct comparison to the 240 Hz
window. All seven runs reached their target frames. No runtime changes.

## Guest submission to frame readiness

### Method and coverage

- [x] Build the temporary trace on the cached ABI 3 source and current ABI 4.
  Time ring insertion and drain, CP execution and sleep, first draw,
  vkQueueSubmit2, scan flip, frame readiness, vblank callbacks, vehicle
  assignment and resume, and event waits in TCLWaitTimestamp. Offscreen
  frame readiness excludes physical presentation. A returned queue submission
  does not imply GPU completion.
- [x] Run the ABI 4 latte_tcl_test and contexts_test with tracing on. Both
  passed. All 49 synthetic ring submissions matched drain counts and sizes,
  with no entries left. The context stress exercised core assignment. Its
  fiber switch path does not use the pthread park resume marker.
- [x] Rebuild the ABI 3 host, then run the same binary at 240 Hz with tracing
  off/on/on/off. All four launches reached frame 3650. No new shader stages
  in frames 2500-3399. Mean intervals in order were 8.694, 8.509, 9.282
  and 8.731 ms. The traced mean was 2.1% higher, with run-to-run variation
  larger than that difference. No precise overhead or speedup claim.
- [ ] Repeat with a current-ABI title before promoting a runtime change.

Artifacts are local under `~/.local/state/rpxrecomp/m4/timeline/`.
Use gen.py for the source-specific patches, timeline.h for the event layout,
series.sh for serialized launches, analyze.py on1 on2 then deadline.py on1 on2,
paired.py and split.py on1 on2 for the analysis. Events are ordered by
monotonic time. The two traces matched 65,042 and 65,049 guest submissions
to drained batches. Their median enqueue-to-drain times were 13.9 and
14.3 microseconds. The respective p95 values were 99 and 1017 microseconds.

### Results on the older host

Select frames 2500-3399 with 1200-1299 draws, two or three refresh periods,
the same number of vblank callbacks and two ordered wait/return pairs with
matching goals. 908 of 940 candidate intervals qualified. A wait here means
the event wait within TCLWaitTimestamp, not the entire API call. Vblank
means callback entry, not the end of callback processing.

| Measure | Two periods (722) | Three periods (186) |
| --- | ---: | ---: |
| Median first wait return after prior flip | 7.394 ms | 8.382 ms |
| Median second wait return after prior flip | 7.711 ms | 8.718 ms |
| Median time left at second wait return before second vblank | 0.611 ms | -0.410 ms |
| Second wait returned after second vblank began | 2 | 186 |
| Mean first wait duration | 4.940 ms | 5.817 ms |
| Within it, CP running Processor::run | 3.993 ms | 4.760 ms |
| Within it, empty queue with GPU progress pending | 0.596 ms | 0.566 ms |
| Within it, empty queue without GPU progress pending | 0.029 ms | 0.029 ms |

No new guest submission arrived during these first waits. Time inside
Processor::run is wall time including calls into graphics and any preemption.
The second wait itself had medians of 214 and 222 microseconds. In the 67
adjacent two-to-three transitions, first wait return moved later in all 67
(median shift 848 microseconds). Second wait duration changed by a median
of -7 microseconds. Scan flip to renderer readiness took about 11 microseconds
in both groups. The extra empty time after missing a refresh is a consequence
of waiting for the next callback and cannot all be counted as work to remove.

### Where the first wait grew

Two more 240 Hz launches (on3 and on4) recorded the submitted stamp,
the CP's retired counter after each run, Vulkan timeline values, the runtime
retirement decision and the guest signal. Both reached frame 3650.
Use retire.patch on top of abi3.patch and run retirement.py on3 on4.
The following medians use 1057 intervals with two ordered, matched event
waits and the expected vblank count, in the same frame and draw ranges.
All 2114 waits matched a Vulkan submission. None of those retirements
credited work ahead of the observed GPU timeline.

| First wait milestone, ms | Two periods (660) | Three periods (397) |
| --- | ---: | ---: |
| Goal submitted since previous frame ready | 2.512 | 2.687 |
| Submission to batch drain | 0.009 | 0.009 |
| Drain to first CP run return at or beyond goal | 4.201 | 5.024 |
| That return to runtime retirement | 0.641 | 0.622 |
| Retirement to guest signal | 0.002 | 0.002 |
| Signal to guest event wait return | 0.029 | 0.031 |

The drain-to-run-return difference repeated in both launches (4.197 vs
5.015 ms and 4.204 vs 5.028 ms). The CP marker is a batch boundary, not
the exact instruction that advanced the stamp. Other queued work may be
included. Medians of individual spans do not sum to a median overall time.
The first goal retired after the second vblank began in 242 of 397 slow
frames. The second goal was submitted after that boundary in 295 and
retired after it in all 397. These are overlapping counts.

The drain-to-return difference, about 0.82 ms, justified profiling the
command processor before changing scheduling or retirement.

### Verification and friction

Temporary patches were reversed in both source trees. The ABI 4 host built
with and without tracing. The focused ring and context tests and both
offscreen display shutdown paths passed on the restored tree. The first
analysis parser used an extra 64-bit field. Correcting the record size to
24 bytes and bounding the analysis at the last logged frame resolved that
and a trailing-event lookup failure. One control was queried before exit
and was rechecked after it finished. No source changes to the runtime remain.

The restored tree also passed `make test-core` (local log: final.log).

### Inside the command processor

Four more offscreen ABI 3 launches at 240 Hz used exclusive nested timers
around command processing, followed by four with a separate sampling thread.
Each series ran control, probe, probe, control with the same binary and
timeline events. Controls disabled the phase probe. Keep the previous frame,
draw, vblank and wait filters. Start at the first drain after enqueue of the
first wait goal and stop at the first CP return that reached it. Some drains
had almost no drawing left to do. Restrict comparisons to 750-849 draws
processed in this interval, with one 15-word submission and 140 words already
queued. The goal can be reached before the last draw in the interval.

The nested timers measured a mean 5.52 ms from drain to return across 660
intervals versus 4.88 ms across 746 controls. Only five timed intervals
finished in two periods. The three resource paths together accounted for
1.49 ms out of 5.08 ms inside Processor::run. Use that only as a cross-check.

The lighter probe read monotonic and thread CPU clocks around each CP run.
A separate thread slept for a randomized 15-46 us plus scheduling delay and
sampled the innermost active phase. Weight each interval's phase fractions
by its measured CP wall time. These estimates include preemption and work
inside callees. They cannot separate cache checks from uploads or driver
execution. Packet processing includes otherwise unclassified CP work.

Across 732 sampled intervals (42,268 samples), the mean drain-to-return
time was 5.008 ms. Of that, 4.672 ms was inside CP calls, including 4.504 ms
of thread CPU time. The remaining 0.336 ms includes work before and between
calls. The table gives estimated exclusive wall times inside CP calls.

| Phase | Mean ms | Three minus two periods, matched ms |
| --- | ---: | ---: |
| Draw translation, setup, binding preparation and batching | 1.625 | +0.142 |
| Resources::sample_fast, including fallback paths | 1.168 | +0.117 |
| Packet processing and display list replay | 0.980 | +0.047 |
| Flush, draw issue and recorder submission | 0.710 | +0.071 |
| Geometry data | 0.169 | +0.016 |
| Explicit recorder, device and future waits | 0.014 | +0.003 |
| Resource invalidation entry points | 0.006 | -0.003 |

Match within a launch, without reuse, within 50 frames, ten total draws
and five processed draws. The 144 pairs (55 and 89 per launch) averaged
782 processed draws on both sides. The mean drain-to-return difference
was 0.527 ms (0.556 and 0.509 ms separately). It divides into 0.242 ms
more CP thread CPU, 0.151 ms more elapsed time off CPU inside those calls
and 0.134 ms more outside them. This is a second breakdown of the same
time. Do not add it to the phase differences. Off-CPU time alone cannot
distinguish descheduling from a blocking call.

The lighter controls averaged 4.964 ms across 701 intervals, with a
0.571 ms difference across 82 matched pairs. One control contributed 77
of those pairs. The sampled mean was 0.044 ms higher than controls, within
the variation between launches. No new shader stages appeared in the four
light-series windows. One detailed-series control reported six new stages
on frame 3309, outside the selected intervals.

The largest named path was sample_fast at about 25% of CP time
(1.186 and 1.150 ms in the two launches).

### Probe verification and friction

Both builds and all eight launches reached their expected endpoints
(frame 3650, host exit zero). Synthetic nested scopes checked timer sums,
CPU versus sleeping time, phase order and restoration. The detailed probe
distorted pacing, so the matched results use the sampler. Reversing the
temporary patches left the scratch runtime identical to its cached source.
The current ABI 4 gameplay workload is still unavailable.

Local reproduction in the timeline directory uses detail.patch after
retire.patch, then light.patch for the second build. Run light.py with
the eight capture directories in series order, then checkphase.py,
stats.py and phasepairs.py onplain onlight. In stats.py the resource
column represents all three resource paths for detailed runs. During
analysis I reused the earlier paired.py filename by mistake. The new
analysis is now phasepairs.py. I reconstructed the adjacent-frame check
in paired.py and verified the earlier 67 transitions and both median shifts
against deadline.csv.

### Texture cache breakdown

The cached ABI 3 host and d259255d have byte-identical
`runtime/gx2_vk_resources.cpp`. The matching ABI 4 gameplay bundle is still
unavailable. Keep the same 240 Hz offscreen runner, frame range, queue
depth, draw filters and pairing rules. Use the light probe with texture.patch
and texprobe.h in the local timeline directory. The order in texture.sh is
ontbase1, ontex1, ontex2, ontbase2. Only the middle two enable the probe.

Count the outcome of each non-forwarding sample_fast lookup on the CP
thread. Time a pseudorandom one in eight from just before the cache hash
through return. Multiply each outcome's mean duration by its calls per
selected interval. Independently sample the active phase, including work
before hashing, using the previous wall-time method. Outcome and phase
estimates overlap. For example, a call returning an unchanged texture
may have checked for overlapping targets and scanned guest memory first.
Neither method measures GPU execution time.

Across 701 instrumented intervals, 281,599 of 2,255,062 lookups were timed.
The outcome estimates summed to 1.202 ms per interval. The independent
phase sampler estimated 1.182 ms. Clock reads matter most for short hits.

| Lookup outcome | Calls per interval | Estimated ms per interval |
| --- | ---: | ---: |
| Direct sample cache hit | 1766.0 | 0.073 |
| Same cache after global invalidation check | 321.6 | 0.060 |
| Secondary texture bucket hit | 101.0 | 0.031 |
| Target, alias or early retry | 587.7 | 0.114 |
| Full lookup with unchanged backing | 405.3 | 0.222 |
| Other refresh, including queued copies | 5.1 | 0.005 |
| Per-mip update path, including target copies | 30.3 | 0.697 |

The last row was 0.687 and 0.706 ms in the two launches. Only 24 new
images were counted in the changed-image branch across the 701 intervals.
The phase sampler attributed 0.039 ms to try_ack_global_inval, 0.117 ms
to collecting overlapping targets and producers, 0.140 ms to guest-watch
setup or rechecks, and 0.616 ms to the mip update loop and its setup.
The latter averaged only 2.02 successful gpu_upload calls and 0.12 host
read_level_into calls. Mip updates can also copy from targets, skip resident
levels, or clear zeros.

Mean drain-to-return time was 4.911 ms with probes and 4.813 ms in 737
controls, both averaging 790 processed draws. Two-period frames made up
164/701 versus 278/737, so do not use these runs to estimate FPS. The
three-minus-two-period gap was 0.500 ms across 141 probe pairs and 0.497 ms
across 215 control pairs. Of the probe gap, 0.125 ms was sampled inside
sample_fast, including 0.061 ms in the mip update section. A large steady
cost need not explain most of the variation.

### Which mip operations cost time?

Two focused launches added mip.patch. Across 709 qualifying intervals,
38,641 target-backed mip levels went through the copy branch after the
revision check, averaging 54.5 per interval. A level can cover several
layers, so this is not a Vulkan command count. This branch took an estimated
0.558 and 0.570 ms in the two launches, or 0.564 ms pooled out of 1.104 ms
in sample_fast. It includes image access tracking, barriers, any resolves
and command recording. GPU upload attempts took about 0.011 ms. There were
1,444 successful uploads, 51 host level reads and no zero clears. The
sampler missed the rare host reads, so their cost is unresolved.

Across 114 matched pairs, slower intervals had 55.7 versus 55.0 copied
levels. Time in the copy branch grew by 0.066 ms out of a 0.529 ms gap.
Pacing varied substantially across launches. Use the result to prioritize
steady work, without assuming copies are redundant or predicting an FPS gain.

### Texture probe verification and friction

The first build missed vk_mem_alloc.h. Explicitly entering the project
Nix shell with RECOMP_IN_SHELL and IN_NIX_SHELL unset restored the include
paths. Both probe builds then passed. All six launches exited zero at
frame 3650. No selected interval reported a new shader stage. A synthetic
70,000-call check verified outcome counts, timer sampling and counter reset.
The focused parser checked one record per mip-path call and reconciled GPU
and host counts against the original counters. Reversing all temporary
patches restored a byte-identical runtime against the cached source.

Local analysis commands in the timeline directory are `python3 texparse.py
ontbase1 ontex1 ontex2 ontbase2`, `python3 texpairs.py ontbase ontex`,
`python3 texreport.py`, `python3 mipparse.py ontexmip1 ontexmip2`,
`python3 mippairs.py ontexmip` and `python3 mipcheck.py`.

### Cubemap copy experiment

Test whether mip copies repeat the same source revision, then try recording
the six faces of a complete cubemap level in one copy. Preserve all producer
and guest-write checks. Check every face, a redraw and a mixed mip chain
on ABI 4. Compare the older offscreen workload with and without timers.
Keep this as a local experiment pending current-ABI gameplay measurements.

The original probe and its reverse found no repeats of the previous target
revision for a given guest base address and mip. The two runs with per-face
counters found all six write counters changed in all 30,104 cubemap level
copies where both source and destination image pointers matched the prior
observation. Write counters indicate recorded writes, not pixel differences.
There was no measured case for skipping individual faces here.

The two common cubemap levels were 32x32 and 16x16. Both used six separate
copy commands and six barrier calls per changed level. The cube path already
requires a complete six-layer source with one sample and compatible texels.
Use the existing copy_texels helper, which tracks each layer and records a
single six-layer transfer. All six faces are still copied. Guest-backed mips
and selection of the producing target are unchanged.

| ABI 3 launch | Cubemap levels | Mean us per level | Mean ms in all mip copies per selected interval |
| --- | ---: | ---: | ---: |
| Original A | 14,630 | 12.49 | 0.579 |
| Layered A | 18,660 | 8.03 | 0.394 |
| Layered B | 14,442 | 7.95 | 0.374 |
| Original B | 15,666 | 12.34 | 0.540 |

Each instrumented layered copy recorded one copy command and one barrier
call. The original path pays more clock reads. These times include driver
recording, not GPU execution, and the full drain interval did not improve
in these traces. Use separate runs for whole-frame effects.

The synthetic ABI 4 test ran the two-level cube-mips fixture in both render
orders. After 32 warmups, time 512 calls to Resources::sample per order,
with uploads and recorder completion outside the timer. Average the two
orders across two launches per variant in original/layered/layered/original
order. Updating all faces of both levels went from 23.01 to 15.95 us per
sample. Updating just face 5 of level zero went from 11.39 to 8.21 us.
Both variants passed pixel checks and the separate cube-mips,
by-level-mip-uploads and fast-cube-maps validation runs with no warnings
or errors. This is a synthetic workload on one RADV device.

### Offscreen comparison without copy timers

The same ABI 3 binary selected the original or layered helper at startup.
No timeline events or nested timers were enabled. Use frames 2500-3399
with 1200-1299 draws and no new shader stages at the 240 Hz request.
Each launch reached frame 3650 with status zero.

| Launch | Frames | Mean draws | CP CPU ms | GPU ms | Interval ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| Original A | 467 | 1271 | 5.997 | 2.011 | 9.484 |
| Layered A | 519 | 1247 | 5.530 | 1.644 | 8.518 |
| Layered B | 490 | 1259 | 5.572 | 1.630 | 8.444 |
| Original B | 470 | 1262 | 6.030 | 1.945 | 9.529 |

Pair without reuse within 50 frames and five draws, with equal flushes and
submissions. A had only eight pairs and little scene overlap. B had 318
pairs, averaging 1257 draws on each side. In B the mean CP CPU time fell
from 6.051 to 5.602 ms and GPU time from 1.983 to 1.625 ms. The mean frame
interval fell from 9.408 to 8.490 ms, but the median paired change was only
-0.010 ms. Refresh boundaries matter. Do not add CPU and GPU differences.

As a sensitivity check, allow different frame numbers but require identical
draw, flush, submit and GPU batch counts, equal readback and baseline bytes,
and uploads within 32 KiB. The 82 A pairs and 193 B pairs showed 0.279 and
0.361 ms less GPU time respectively. CP differences were 0.041 and 0.471 ms.
A paired frames about 159 frames apart on average. The GPU signal repeated,
while the size of the CPU effect depended on scene matching. These results
do not establish a title-wide frame rate gain.

Local artifacts in the timeline directory include copy.patch, layer.patch,
face.patch, copyparse.py, copycompare.py and faceparse.py for the traces.
cube4.patch, cube4.mk and cube4-run.sh cover the synthetic comparison.
bare4.sh and bare4.py use the runtime hunk of cube4.patch on the restored
cached host, followed by barecompare.py 1 2 for the sensitivity check.
The original toggle depended on tracing. The clean run used the same
condition against the restored source.

The ABI 4 raster binary passed ten strict readback and validation checks
in cube4-final.sh. The Linux cube-mips fixture also counts vkCmdCopyImage
calls. It failed on the original renderer and passed with two commands
for the initial texture and one after redrawing face 5 of level zero.

### Ordered occlusion clears

- [x] Use perfcp1 and cpwork1 to find how often command processing stalls
  on earlier writes. A busy interval averaged 9.28 submissions at a ZPASS
  event waiting to overwrite regular data. About 2,543 indirect buffer
  lookups and 443 register load checks found no overlap per frame.
- [x] Try queuing the new sample behind the pending initialization writes.
  The scratch probe (occtry.patch) averaged 4.10 instead of 12.95 submits
  per frame. Every recorded conflicting write was eight zero bytes.
  The scene mix differed, so this is a lead only.
- [x] Limit ordering to unsubmitted counter clears. Preserve waits for actual
  consumers, earlier unrelated hazards and synchronous backends. Test a
  reused result, both backends, an empty query, a real read, predication
  and deferred completion in latte_test and the Vulkan raster tests.
- [x] Measure the candidate against the cubemap change alone and check
  CPU, GPU, submissions and scene comparability before keeping it.

The original Vulkan fixture failed its submission bound when given real
clear packets (six submissions for 13 queries). The corrected implementation
initially used one and passed the exact per-query results. Both tracker modes of
latte_test, latte_tcl_test and five Vulkan cases with validation passed.
Friction: the first draft dropped an already available count on deferral
and reported 2080 instead of 32. GDB in the Nix shell confirmed the missing
2048 baseline. The host shell alone lacked the validation layer. A nonzero
baseline is now part of the CPU regression.

Use the same 240 Hz ABI 3 offscreen runner on top of the cubemap fix.
occswitch.patch alternates the change in 24-frame blocks in ABBA order,
reversed on the second launch. blocks.py pairs adjacent blocks from 2496
through 3407, omitting their first three frames, pairs with shader creation
or more than 75 mean draws difference. CP CPU fell in 15/15 and 16/16
pairs by means of 0.226 and 0.231 ms/frame. Mean submits fell from 12.33
to 4.17 and 12.67 to 4.08. GPU differences were below 0.004 ms. The median
frame interval barely changed. These are not independent trials or a
measurement of ABI 4 gameplay.

### Review follow-up

The independent review passed both changes, confirmed six-layer copies
under GDB and reproduced a pre-existing hazard. The fallback waited only
for the first backend's eight bytes. A lone clear of the second backend
could still overwrite the immediate result. The new test failed at the
missing wait. Check each backend's slot separately to preserve the gap
between begin and end counters. The partial-clear and HINT_WAIT cases
passed in both tracker modes. Friction: the first result check used the
big-endian load helper for an unswapped sample. It now reads the same
native 64-bit value as the full-clear test.

### Superseded progress experiment

The shape4a probe covered frames 2200-3499. At 1200-1299 draws in frames
2500-3399 the CP averaged 265 device progress reads (0.271 ms including
probes), 231 predicated draws and 26 page scans (0.180 ms) per frame.
There were no eligible automatic triangle lists. Skipping polls behind
an unsubmitted FIFO head saved 0.239 and 0.273 ms per frame in progress1
and progressrev1 (19 pairs each). Later tests found those pending queries
were leaving draws uncullable. The final version starts the GPU work
instead and removes the extra stream callback.

Two other scratch experiments were discarded. The writeback page filter
saved only 0.032 and 0.039 ms per frame (filter1, filterrev1). Combining
consecutive simple register writes cost 0.056 ms in both launch orders
(fusion1, fusionrev1). Neither change is in the runtime.

### Additional experiments

The external query-matrix.cpp checked 3,072 combinations against synchronous
samples, including all 16 clear masks, duplicates, reversed order, four byte
orders, zero and nonzero results, three work-assignment modes and a waiting
predicate. The extended matrix is described above.

For the ABI 3 host on c41a79da, profile six command and renderer modules
with GCC 16.2 through frame 2430. In two opposite-order comparisons using
frames 2500-3399, matching within 50 frames and five draws at equal
flushes and submits gave 374 and 272 pairs. Profile feedback saved 0.186
and 0.131 ms of CP CPU, while GPU time grew 0.055 and 0.173 ms. Frame
intervals barely changed. Leave the build unchanged. Local reproducer
files are hgo.sh, hgo-build.py, hgo-run.py and hgocmp.py.

### Keep results available for predication

The first combined test at 60 Hz (b5-60-a and b5-60-rev) exposed 130 and
134 extra draws per frame across all blocks. Only 9 of 38 block pairs
passed the draw-matching rule. Reject this candidate even though its
higher-refresh timings were favorable. The kick1 probe found every
predicated draw in the affected blocks still had a replacement query in
the unsubmitted queue. NO_WAIT correctly let it draw.

Starting the whole batch at SET_PREDICATION left many draws uncullable.
In chunk-0-a only 67 draws were culled versus 122 originally. The first
non-query draw came at the same point (early1). Sending groups of four
without waiting recovered only 78 versus 135 (chunk-4-rev).

Use the normal clear hazard path after eight pending GPU query ends.
When a NO_WAIT predicate is enabled, submit any remaining GPU query ends
without waiting. The CPU test first failed because neither of two draws
saw the result. It now sees the result on the second draw and checks that
the ninth initialization waits for the first eight. The test also checks
culling across that boundary. NO_WAIT itself never requests a GPU wait.

In pred8rev the mean number of draws culled at 60 Hz rose from 126 to 130
and submissions fell from 13.74 to 5.00. A limit of four (pred4a) also
restored culling but needed six submissions. Both used counters across
all 19 pairs. Use coverage.py for these diagnostic runs. The limit of
eight is a scheduling choice, independent of guest register semantics.
