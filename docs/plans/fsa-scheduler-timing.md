# Filesystem reads and scheduler latency

## Goal

Measure whether a synchronous host FSA read delays unrelated guest work through the
runtime scheduler lock. Separate the cost of the read from time a second thread
actually spends waiting for the lock.

## Done criteria

1. Trace the caller through host FSA ReadFile and observe scheduler lock ownership
   at the transfer. Record which dispatch path the synthetic fixture covers.
2. Exercise a temporary file through the real transfer code with a warm read,
   an otherwise identical no-I/O control and a deliberately delayed read.
   Check returned counts and bytes. Use a bounded timeout for every run.
3. Record transfer time, lock hold time and the second thread's acquisition delay
   with a monotonic clock. Show sample counts, median and p95 over five alternating
   runs per case under flock /tmp/rpxrecomp-bench.lock. Include uncontended cost.
   Require zero incorrect reads, hangs or crashes in five runs for each case.
4. Report whether wait time tracks the injected delay and whether a measurable
   effect remains for warm reads. A synthetic delay establishes mechanism only.
   Make no title performance claim and leave runtime defaults unchanged.

## Chunks

- [ ] Trace runtime/ios.cpp, runtime/iosu_ipc.cpp, runtime/ios_fsa.cpp and
  runtime/threads.cpp with concurrency-debugging. Verify ownership at runtime.
- [ ] Run a temporary probe outside tracked sources using the repository dev shell
  and optimized host flags. Record exact build and run commands, logs and any
  temporary patch in Progress. Verify counts, payloads and timing controls.
- [ ] Check the raw samples, record the decision here and verify git diff --check.
  If warm reads show material contention, propose a separate fix with ordering,
  guest buffer lifetime, close and shutdown tests.

## Progress

- Base 9774e232. Host device dispatch documents runtime lock ownership.
  The read path calls platform::fread_staged inline. Actual contention is unknown.
  No direct /dev/fsa fixture found in tests.

## Friction

- The earlier contexts_test executable was absent at the guessed tests/ path.
  The test Makefile places binaries under build/recomp/tests.

## Later

- Validate any observed cost on a representative workload before changing dispatch.
- Fiber default readiness still needs visual comparison and shutdown soak.
