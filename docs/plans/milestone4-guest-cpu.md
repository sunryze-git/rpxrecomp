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
- [ ] Select a specific experiment from the profile. Establish an ABI 4
  baseline and agree on a code change and its tests before implementation.

## Progress

Base d259255d. Existing ABI 3 workloads require the matching older host.
Use these only for scouting. In current main, frame_timeline::Guest counts
CPU across guest-hosting threads, including HLE. RECOMP_FRAME_CLOCK changes
guest time progression. RECOMP_REFRESH_HZ changes the AVM callback period.
Neither is a measurement of unrestricted instruction throughput.

## Friction

The earlier ABI 4 workload worktree is gone. The cached ABI 3 source snapshot
has no git metadata, so its exact revision is unknown.

## Later

Validate the result with a second active scene. Profile blocked waits with
separate timestamps if the on-CPU samples do not explain slow frames.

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

### Proposed next experiment

Use a current ABI 4 workload with input and scene markers. Record timestamps
for guest command submission, CP dequeue, draw processing, GPU submission,
flip readiness and vblank delivery. Correlate these with the guest thread's
next runnable time. Compare adjacent two- and three-period frames at similar
draw counts. Test whether the CP is starved for guest submissions or already
has queued work at a missed refresh. Do not add another rendering worker or
change guest timing until this distinction is measured.

Check the tracing overhead with tracing off/on in reversed pairs. Verify
a synthetic handoff with known ordering, then run the host build, core tests
and focused graphics tests. The ABI 3 runs cannot establish the result for
ABI 4 or isolate memory access from register synchronization.
