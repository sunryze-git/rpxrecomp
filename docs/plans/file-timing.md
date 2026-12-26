# File timing

**Status:** step 1 is built, its checks pass ([results](#results-of-step-1)) and its merge is approved. Step 2 and the
extra Wii U test are not approved.

**Goal:** fewer hangs and stalls in games that rely on how the console answers file requests, without making games load
slower than they do now.

## Short version

The console differs from us in three ways ([measurements](../console-behavior.md#file-requests), SD card only):

1. A read leaves the core free for other threads. Ours blocks it.
2. An async call returns before its callback. Ours finishes the read first.
3. A read takes milliseconds. Ours takes microseconds.

**The first two can be matched without the third, as far as reading the code can show.** A host thread does the file work,
and the game gets its answer when that is done. While the host works, the core is free. What this does not give is the
console's margin: a very fast read can still be answered before the async call has returned. Recommendation: build that
first (step 1), measure games, and add waiting time (step 2) only for games that still need it.

## What a player gains or loses

| | Today | Step 1: answer from a host thread | Step 2: also wait like the console |
|---|---|---|---|
| Loading | The baseline | Expected to be nearly the same. Many small reads could cost some time | Longer. At the SD card's speed, 1 GiB takes about 47 seconds more |
| Slow disk or network drive | The whole game stops during a read (#260) | Threads that need no file go on. Every file request behind the slow one waits | Same as step 1 |
| Games that need other threads to run during a read | Can hang or stall | Closer to the console. Whether it helps a game has to be tried | Closest |
| Pikmin 3's opening movie (#169) | Sometimes never starts | Not known. The movie decoder may still look before the loader has opened the file | Played in 4 of 4 runs with opens and reads delayed by 1 or 5 ms |
| Games that work today | The baseline | Threads run in a new order, so a hidden problem can appear | More so |

**A smaller option exists:** the change on hold in #260, which only frees the other cores during a read. It is written and
tested in part. It keeps the calling core blocked and lets answers to different clients pass each other, which the console
did not do in our test. It helps with slow disks, and does nothing for points 1 and 2 on the calling core.

## Step 1: answer from a host thread

Today `submit_ipc` (`runtime/contexts.cpp`) calls `/dev/fsa` (`runtime/ios_fsa.cpp`), which does the host file work inside
the system call. The answer is ready before the game's thread goes on.

The runtime can already answer later. `run_blocking` in `runtime/ios_socket.cpp` returns `ios::kKeep`, works on a host
thread, and calls `ios::answer`. The answer then reaches the core as an interrupt, and coreinit's own code wakes the waiting
thread or runs the callback. File requests would do the same:

- **One queue per process,** worked off by one thread in the order the requests came. This matches the order seen on the
  console with one client and with two. It is our choice: how the console does it inside is not known. It orders the
  answers. Callbacks on different cores can still run in another order, since each core takes its answers by itself.
- **All commands go through the queue,** also the ones that need no disk. Otherwise a close could pass a read.
- **The runtime lock is free during host file work** and held for the client tables, the NAND's state and the answer. Each
  job runs as the process that asked for it (`ProcessScope`).
- **Requests that stay as they are:** IOSU's own, and those with neither a message nor a callback, as in `run_blocking`.
  `GetAttach` stays unanswered on purpose. Opening the device later than its call needs `ios::answer_open`.

One part needs care, found in a review:

- **Exit.** A process that exits holds the runtime lock while it closes its clients, and the worker needs that lock to
  finish, so a simple wait would hang. Power-off does not close them at all (`exit_process` in `runtime/kernel.cpp`). The
  worker needs a way to cancel a process's requests, and a signal without the lock that it no longer touches the guest's
  memory. Nothing may be written or answered after that.

Another worry turned out to be none. Our delivery would lose answers if more than 48 waited for one core
(`runtime/contexts.cpp`), but coreinit never has more than 48 requests open per core. With 60 requests that are never
answered, the recompiled coreinit sent 48 and made the thread wait for the next one (2026-12-25). decaf's source describes
the same 48 slots.

Risks:

- **Time per request.** Each one needs two thread switches on the host. A 4 KiB read takes 5 us today, so the switches can
  cost more than the read. On a PC with no free CPU, waking a thread took milliseconds in the core wake test. A game that opens
  thousands of small files would show it first.
- **New thread orders,** in games that work today. Splatoon's launch hang (#250) depends on whether one core
  opens a file before another looks for its contents. Step 1 could make it rarer or more frequent.
- **The 200 ms frame** seen with the change in #260, with 1 ms added to each open, read and stat, is not explained. It must
  be before this is merged.

## Step 2: waiting time, only if needed

If a game still fails after step 1, its answers wait until a time computed from the size of the request, on the same queue.

- Off by default and set per game, like other per-game settings. Longer loading for every player is a high price for a
  problem that few games have.
- The numbers must come from the storage games are installed on, not from the SD card. We do not have them.
- Pikmin 3 worked with 1 ms. The smallest wait that is reliable is the right one, not the console's full time.

## Checks

Step 1 is done when all of these hold:

1. A new test holds a read back on purpose, through the real interrupt path. The async call returns and another thread of
   the core runs before the read is let go, and the callback comes only after it. The existing `callback_after_return` is not
   enough, because it would also pass if only the callback were late.
2. With reads held back, `read_order_*` reports `ABCD` with one and two clients and `overlapped=8`.
3. New tests cover: a close behind a read, exit and power-off during a read, a buffer used again after exit, a failed read,
   pause and resume, and a start with the frame clock. Each fails without the code it checks.
4. The Wind Waker HD, Mario Kart 8 and Splatoon take at most 2% longer to reach a fixed frame, on a normal PC and limited to
   3 CPUs. Runs alternate between the builds.
5. The Wind Waker HD as measured in #260 (1 and 5 ms added to each open, read and stat, frames 100 to 700) has no frame of 200 ms
   or more that the current build does not have.
6. Pikmin 3's movie on 3 CPUs, and Splatoon started by switching titles on 2 CPUs: at least 20 starts per build, with the
   counts reported. Splatoon must not hang more often. Twenty starts show only a large change, so a close result needs more.
7. The full `make test` passes, and another model reviews the locking.

If check 4 fails, small reads that the host already has in memory could be answered at once. That gives up part of the
match with the console, so it comes back as a question.

## Results of step 1

Measured on 2026-12-25 and 2026-12-26 on a Ryzen 7 7800X3D, main at `ed80bc24` against the same with the worker. After the
rebase on `f2828db2`, the tests ran again and The Wind Waker HD and Splatoon started. Times were not measured again.

| Check | Result |
|---|---|
| 1, 2: order and callbacks | Pass, one run with the recompiled coreinit. The callback comes after the return, and answers keep their order |
| 3: exits, pauses, errors | Pass. The tests catch 16 of 16 deliberate mistakes. Game switches and pauses with slowed reads also passed |
| 4: loading time | Pass. -0.2% to +0.2% in The Wind Waker HD, Mario Kart 8 and Splatoon, on all CPUs and on 3 |
| 5: slow files | Pass. No new long frame. The Wind Waker HD reaches frame 700 2.5% sooner with 1 ms added and 12.5% with 5 ms |
| 6: starts under load | Pass. Splatoon hung in 24 of 45 starts on main and 22 of 45 with the worker. Pikmin 3's movie stalled in 8 of 19 and 2 of 21 |
| 7: `make test`, review | Pass. Three tests are skipped for lack of tools or files |

- **It does not fix Splatoon's launch hang (#250) or Pikmin 3's movie (#169).** The movie seems to stall less often.
- **A small read costs more:** 4 KiB took 26 us instead of 5, and an open 27 us instead of 8, in one run on a busy PC.
- **The 200 ms frame:** main waits while 116 to 177 file operations run one after another, in the loading screen or in the
  new scene. The worker does them beside the frames. The change in #260 was not run again, so this is its likely cause.
- **Mario Kart 8 crashes when shaders compile slowly (#291),** on both builds. With pauses or game switches added it
  crashed in 18 of 24 starts on main and 24 of 24 with the worker, so the worker may make it more likely in such extremes.
- **Known limit:** a request on a closed handle can be answered before older ones if another device has taken the
  handle's slot. Its answer is an error in any case.

## Questions for the user

1. **May step 1 be built** as a trial on its own branch, and merged only if the checks pass? Answer: yes (2026-12-25).
2. **May one more test run on the Wii U?** It would time reads from the storage where games are installed.
   - It opens one file of an installed game for reading, reads parts of it and throws the data away. It prints only times
     and sizes. It copies nothing off the console and writes nothing to it.
   - The user picks the game and says whether it is on internal storage or USB. How a homebrew program gets
     read access to that folder has to be worked out first, from public documentation. If it would need more than
     reading, the question comes back.
   - Recommendation: not yet. Only step 2 needs these numbers, so ask again if step 1 leaves a game broken.
