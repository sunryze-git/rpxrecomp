# Guest threads and core ownership

[Architecture](architecture.md) / [PowerPC process memory](memory.md)

Programs run the recompiled coreinit: the console's own scheduler picks the thread, and
[contexts.cpp](../runtime/contexts.cpp) supplies the interrupts that let a higher-priority thread take over.
[Console behavior](console-behavior.md#thread-order) compares the result with a Wii U. The core ownership described
below is that of the host coreinit in `threads.cpp`, which no program runs on.

When thread A waits for an event, it gives up its PowerPC core. Thread B can take
that core while A sleeps. If the event fires while B is running, A must wait for B to
release the core.

![Thread A releases its core while blocked. B takes it. A receives a notification and waits again until B releases the core.](threading-wait.svg)

## Two reasons to wait

In [threads.cpp](../runtime/threads.cpp), the runtime groups threads waiting for the same
event by a key. For example, `OSWaitEventWithTimeout` uses the address of the event
object as its key.

### Waiting for the event

1. While holding the lock that protects the wait lists, `wait_on` adds the thread to the list for that key.
2. It then calls `core_release` and sleeps on a condition variable.

By the time another thread can take the lock and signal the event, the waiting thread
is already on the list.

### Waking up

- A call to `sched_notify` with a non-null key signals all waiters on that key.
- A timed wait can also end at its deadline.
- On return, the thread leaves the wait list and checks for process exit, pause and suspension
  before calling `core_acquire`.

### Waiting for the core

- If the assigned core is busy, the thread waits on that core's availability condition.
- Releasing a core wakes the threads waiting for it. Threads waiting for unrelated events stay asleep.
- The runtime tracks ownership separately for each of the three PowerPC cores.
- For recompiled-coreinit processes on Linux, x86-64 and ARM64, the runtime runs guest contexts as
  stackful fibers on three permanent carrier threads (one per PowerPC core) by default,
  falling back to one host pthread per context vehicle when `RECOMP_FIBERS=0`, when a
  hardware shadow stack is active, or on other platforms.
- A fiber can continue on another carrier. Host code that calls guest code must therefore reach thread-local
  variables through functions marked `CARRIER_ACCESS`, which are never inlined: on ARM64 compilers keep the address
  of such a variable in a register across the call.

After waking, `OSWaitEventWithTimeout` checks the event again. It returns:

| Result | Meaning |
|---|---|
| 1 | The event signaled |
| 0 | The deadline passed without a signal |

### Leaving a rendezvous

On the console, cores leave `OSWaitRendezvous` together. Some programs rely on it: a thread ends right after a rendezvous
while another core already reuses its stack. The host can pause that thread, which then returns to an overwritten address.

With the recompiled coreinit, [contexts.cpp](../runtime/contexts.cpp) therefore holds the other cores back until the one
that goes first has had 0.5 ms of CPU time, has switched threads or has gone on to another rendezvous. A detached
thread goes first, because no other thread can wait for its end. Otherwise the last to arrive does. If an interrupt gives
the core of a detached thread to another thread, the wait goes on, and that thread's CPU time does not count. The wait
ends after 20 ms in any case, for example when the other core waits in the host, so a longer pause can still break such
a program.

## IOSU scheduling

[IOSU](../runtime/iosu.cpp) gives each ARM thread a host thread, but only one executes
ARM code at a time. If a PowerPC request makes a higher-priority thread ready, that
thread takes over at the next IOSU system call.

A [synchronous request to MCP](iosu.md#following-a-reply) uses the request itself as the wait key:

1. The PowerPC caller waits on the request.
2. When the reply arrives, `finish` copies the output.
3. `finish` records the result and calls `sched_notify` with that key.
4. The caller can then compete for its core again.
