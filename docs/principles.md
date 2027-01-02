# Principles and goals

What this project values and where it is going. Use this page to choose between designs. The steps for a change
are in [CONTRIBUTING.md](../CONTRIBUTING.md), and the rules for Rust code in [rust.md](rust.md).

## Priorities

1. **Correct by evidence.** The console decides what is right. Check behavior with tests on a real Wii U, and
   drawing with [recordings](bench.md#test-the-renderer), and write down how each fact is known
   ([Console behavior](console-behavior.md)).
2. **Efficient on handhelds.** Count CPU and GPU time for each frame, not only the frame rate. Work saved is
   battery life and heat on a small device, even where a desktop PC already runs at full speed.
3. **More platforms.** Linux x86-64 comes first, then Linux ARM64 and Windows. Keep what depends on the CPU, the
   system or the GPU driver in its own place, so that a new target is an addition and not a rewrite.
4. **Easy to maintain.** Someone new can read one module, test it alone and change it safely.

## Design defaults

Depart from one of these when you have a reason, and give it in the pull request.

- **Recompile the console's own software before writing a stand-in.** For a missing Cafe OS library, try the
  real one first. Replace only what reaches the hardware or the kernel, as with
  [coreinit](system.md#recompiled-coreinit).
- **Keep the whole system working.** The Wii U Menu, the HOME Menu and system apps are supported, not only
  games. A faster or simpler path that breaks them is not finished.
- **Fix the cause.** A cache, timeout, limit or cap that hides a problem is not a fix. Use one when the design
  needs it, and say what sets its size.
- **Keep code modular and idiomatic.** Each module has one job. A change removes what it replaces, and adds
  nothing for a user who does not exist yet.
- **Write new code in safe Rust where it belongs on the Rust side.** Keep one narrow border between Rust and
  C or C++, with the little unsafe code it needs in one place
  ([rules 9 to 11](rust.md#unsafe-code-and-other-languages)).

## Proof for performance work

For code that runs every frame or every guest instruction:

1. **Work out the limit first.** From bandwidth, cycles, cores or frame time, estimate the best possible result.
   It shows how much there is to gain and when to stop.
2. **Test the idea cheaply.** Before a large rewrite, run the smallest experiment that could prove it wrong.
3. **Measure both sides** on the same workload, settings and cache state, with the [test bench](bench.md).
4. **Keep only measured gains.** Remove what made no difference, also if it took long to write.

Code that rarely runs needs none of this. Keep fixes there simple.
