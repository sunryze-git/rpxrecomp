# Isolate each title

## Goal

A title that an attacker controls, through a crafted file, a mod or its own network code, cannot reach the
user's files or other programs. Normal play works and stays as fast.

This follows [guest-containment.md](guest-containment.md), which closed the known ways from guest code to the
host. This plan assumes that another one exists and limits what it gains.

## What a title's process needs

From the code at `615cb069`. A title started from the Library already runs in a process of its own, without a
window: it sends pictures over a local socket and gets input and settings back (`ui/remote.h`).

| Need | Today | Isolated |
|---|---|---|
| Runtime, bundles, IOSU, root, `fw.img` body | Read | Read |
| Virtual NAND | Read and write, `mods/` included | Read. Write only where games and system apps write: not `title` folders, `mods/` or `nand.json` |
| Mods | `dlopen` with the user's permissions | The same mod interface, inside the isolation. Read only |
| Shader and pipeline caches | `~/.cache/rpxrecomp`, and the driver's own cache that all programs share | A cache folder of Cafe's own, for the driver too |
| GPU | `/dev/dri` or NVIDIA's devices, driver files | The same. No way around it without a second process |
| Window | Socket to Cafe | The same socket, opened before the lock |
| Wayland, X11, D-Bus | Reachable, not needed | No |
| Audio | SDL opens PipeWire or PulseAudio | Cafe's window plays it, from shared memory |
| Controllers | SDL opens `/dev/input` and `hidraw` | Cafe's window reads them and sends their state, as it does for keys |
| Network | On by default, checked in the process | PR 2: none when off. PR 4: through a helper |
| Crash reports, logs | `~/.local/state/rpxrecomp/logs` | Write there only |
| Other programs | `fork`, `exec`, signals, any socket | None. The runtime starts no program while a title runs |

Two of these cannot be solved with file permissions:

- **Audio:** a program with the PulseAudio socket can make the sound server load a library of its choice
  ([CVE-2026-5674](https://nvd.nist.gov/vuln/detail/CVE-2026-5674)).
- **Controllers:** on a desktop with Steam's device rules the user can open `/dev/uinput`, which types into any
  program, and most `hidraw` devices, which include keyboards.

A compile needs less: the package or the checkout, the compiler, the game's files, and its output folder. No
network, devices or home folder. It starts other programs, so it gets different rules.

## Options

| | Landlock and seccomp | `bwrap` | Both |
|---|---|---|---|
| Needs | Linux 6.2 with Landlock on | User namespaces | Both |
| Ubuntu 24.04 AppImage | Yes, its kernel configuration has Landlock on | Blocked by AppArmor unless the user installs a profile | No |
| Inside Flatpak | To be checked | Not as is | No |
| Steam Frame | Yes, Landlock 10 | Yes | Yes |
| Files that are not granted | Cannot be opened. Their names and sizes can be asked for | Not visible | Not visible |
| Other processes | No signals, tracing or sockets | Not visible | Not visible |
| Ships in the AppImage | Nothing new | One more program | One more |
| Bench, command line and Library | One place, the start of `cafe` | Every launcher | Every launcher |

**Choice: Landlock and seccomp**, set by `cafe` itself before it loads any title, mod or driver. `bwrap` hides
more, but not where most people will download Cafe. It can be added around this later.

**Where it is unavailable, titles do not start.** The message names what is missing. A setting,
**Run games without isolation**, allows it. It turns the network off for games, and Cafe shows it on each start.
Windows has neither mechanism: it needs the setting until it gets its own isolation.

## What the user approved

On 2026-12-24, for code and local commits. On 2026-12-25 also: push the first part (PR 1 and the network default) and open a draft PR
once it is built, tested, reviewed and within the delay limit. It is not merged before the user has tried it.

- PR 1, with at most 2 ms more delay for controllers and sound, measured before and after.
- PR 2, once bench runs show that the Menu, Splatoon and Mario Kart 8 draw correctly under the prototype. If one does
  not, the finding goes to the user first.
- Refusing to start titles on systems that cannot lock them, with the setting. Asked again on 2026-12-25, with what is known about
  the Steam Deck: refuse by default everywhere, Windows included.
- On 2026-12-25: push PR 2 and open a draft PR once its checks pass. It is not merged before the user has played with it and said yes.
- Games offline by default until PR 4, landing early. A saved choice stays.
- PRs 3 and 4 need a go of their own.

## Now

- [x] Games are offline by default, in Cafe and on the command line.

Each part is its own PR. The first two make the isolation, the third protects Cafe from what a title or a
compile leaves behind, and the fourth must land before online play is promoted.

### PR 1: The window owns sound and controllers

- [x] Controllers: the window reads them every 4 ms while a game has them, was 16 ms. The title reads their state from shared
      memory when the game asks, and writes back the rumble (`runtime/title_link.h`).
- [x] Sound: `runtime/audio.cpp` writes to rings in the same memory. The window plays them on SDL's audio thread.
- [x] `cafe BUNDLE` with a window also runs its title in a process of its own. Its pictures now go to the window through a
      socket, as they already do for games started from the Library.

### PR 2: Lock the title's process

- [x] `runtime/isolation.{h,cpp}`: the rules, for x86-64 and ARM64. Any step that fails ends the process.
- [x] `ram` in the storage is emptied in place. Today `Nand::open` deletes and recreates the folder, which needs rights on the
      whole storage.
- [x] Called in `main` before any thread, bundle, mod or Vulkan driver. Folders named by developer variables
      such as `RECOMP_SHOT_DIR` are granted.
- [x] The driver's shader cache moves to Cafe's cache folder.
- [x] The refusal, the setting, and a line in Settings that says whether titles are isolated.

### PR 3: Compiles, and what Cafe reads back

- [ ] Compiles run locked, with rules that let them start the compiler.
- [ ] The window no longer loads compiled programs to list them. A locked helper does, and returns the list.
- [ ] The window does not load the pipeline cache that titles write, since a driver reads it.
- [ ] The window opens a crash report only if it is a plain file in the logs folder, and follows no links in
      the storage.

### PR 4: Network helper

- [ ] The title gets no sockets of its own. A locked helper without file access opens them, checks every
      address with the rules from #208, and hands over connected ones. The system call filter refuses calls that
      name an address.
- [ ] Settle with the findings of the online play research: LAN play, listening ports, name lookups.

## Done criteria

Synthetic input only, except where a title is named. Titles run through `scripts/bench.py` on a copy of the NAND.

1. `isolation_test` tries each of these from a locked process against victims it creates, and all are refused:
   read, write, truncate, list, create, link and change the times or permissions of a user's file. Connect to a
   named and an abstract local socket. Signal, trace or read another process. Read its environment. Open
   `/dev/uinput`, `hidraw` and `/dev/input`. Start a program. Use `io_uring`. Type into the terminal.
   The same attempts succeed without the lock, so the test can fail. It also runs with only what Linux 6.2 to 6.11
   offer, where the system call filter alone stops signals and abstract sockets.
2. A synthetic native mod that tries the list in 1 is refused each time, and its hook still works.
3. A locked process can write saves and cannot write to `title` folders, `mods/` or bundles.
4. With Landlock hidden from the process, a title does not start and the message says why. With the setting
   on it starts, has no network, and Cafe shows it. A failed step in the lock ends the process.
5. A test holds a filter against the runtime's own calls: a full Menu, Splatoon and Mario Kart 8 bench run logs
   no refused call that is not on a short list with reasons.
6. Bench images of the Menu, Splatoon and Mario Kart 8 are within limits of the unlocked build.
7. Frame times, CPU and GPU use of the same three show "no clear change" against `main`, or the difference is
   recorded here and the user accepts it.
8. The delay from a controller's button to the title, and sound's queue length and dropouts, are measured before
   and after PR 1 with a virtual controller and a dummy device. Neither gets worse by more than 2 ms.
9. A crash in a locked title writes a report, and the Library shows it.
10. A compile of a synthetic program is byte for byte the same with the lock, and a hostile build step reaches no
    file outside its folder and no network. The window's process maps no bundle.
11. With PR 4, a locked title that skips the runtime's checks cannot connect to a service on this PC.
12. The AppImage passes its acceptance test on Debian 13 and Ubuntu 24.04, and a check there that titles are
    isolated on those systems' own kernels.
13. `make test-core` and `make test` pass.
14. **Manual (user):** play with a real controller, with rumble, motion and sound, with both high-FPS mods, and
    on the Steam Frame.
15. **Manual (someone with the hardware):** an NVIDIA GPU, and a Steam Deck.

## What stays reachable

- The kernel's GPU driver. A flaw there is a way out. Browsers have the same limit.
- Everything in the virtual NAND can be read, and the saves and settings of other titles changed. That includes
  the console's certificates and any account stored there.
- Whether a file exists, with its size and dates.
- CPU, GPU, memory and disk space without a limit.
- Until PR 4, with the network on: other devices and the services on this PC, if the title gets past the runtime's checks.

## Evidence

Prototype outside the repository, in `~/.local/state/rpxrecomp-sandbox`. It locks an unchanged `cafe`.

- Landlock versions: 12 on the desktop, 10 on the Frame. The NAS has it on. Fedora 43, Debian 13, openSUSE
  Tumbleweed and Ubuntu 24.04 (6.8.0-163) turn it on in their kernel configurations. None of these was run.
- SteamOS on the Steam Deck: the kernel configurations in Valve's packages for 3.7 (6.11.11-valve29), 3.8 (6.18.50-valve2) and
  main (6.18.53-valve1) have `CONFIG_SECURITY_LANDLOCK=y`, `landlock` first in `CONFIG_LSM` and seccomp filters on. Linux 6.11 has
  Landlock 5. Not run on a Deck, and its boot options, which can turn Landlock off, were not checked.
- `bwrap --dev-bind / / --bind COPY REAL`, which the bench is to use, works with the lock: rules opened through either path
  apply to both, and the hidden folder stays untouched. A rename between the two paths fails.
- The probe reached 20 of 22 targets without the lock. With it, it reached a file's times, which the real filter must
  add, and with the network on also a TCP service on this PC.
- A synthetic program compiled under the lock is byte for byte the same.
- A trace of the Menu: the process starts no program and changes no permissions or file times. Its only sockets are
  SDL's for new controllers. It opened four `hidraw` devices and an input device for writing. In the NAND it wrote
  to `ram`, `mlc/usr/save`, `slccmpt/{sys,tmp}` and `slc/{proc,rights,security}`. It uses `/dev/dri` and the
  driver's own shader cache.

## Progress

- `Keep games offline unless the user turns the network on`: the new checks in `net_test` and `preferences_test` failed before
  the change and pass after it.
- PR 1 is built from an empty folder, without warnings. `title_link_test` covers the shared memory, with random numbers in all that a
  title can write.
- Criterion 8, passed: direct launch of the Menu in a private KWin, with a virtual controller and SDL's `disk` sound device, `main` at
  `d84e2fde` against PR 1, before and after in turn. Each number is a run's mean in milliseconds. "Sound" is from mixing to the
  device, and includes a fixed part of the method. No input was lost and no sound sample changed.

  | Input | Before | After |
  |---|---|---|
  | Right stick, 4 runs each | 20.8, 14.1, 12.1, 14.9 | 10.6, 10.9, 10.5, 10.5 |
  | L, 2 runs each | 12.5, 24.6 | 11.8, 10.8 |
  | Minus, which waits 50 ms for the HOME pair | 68.6, 70.7 | 60.7, 62.1 |
  | Sound, 4 runs each | 61.6, 61.7, 61.7, 61.6 | 61.7, 61.7, 61.9, 61.7 |

- Criterion 8 for the Menu started from the Library, three runs each on an idle PC: stick 24.9, 16.7 and 14.5 ms before, 11.0, 10.4
  and 10.1 ms after. Sound 42.9, 42.8 and 58.0 ms before, 46.3, 52.3 and 52.5 ms after. Its delay changes from start to start on
  `main` too, so three runs cannot show 2 ms. Two more pairs on a busy PC make the means 55.4 and 55.6 ms.
- To settle that, the real sound code was started 80 times per case through each route, with a copy of the pacing loop and SDL's
  `dummy` device. The new route takes 0.06 ms more (95% range 0.03 to 0.08), and with random stalls 0.39 ms less (-0.88 to 0.09).
  This test does not reproduce the jumps between starts of a real title, whose cause is not known.
- Cost of the separate process for `cafe BUNDLE`, the Menu in a 1920x1080 window, two runs each: 61 and 59% of a CPU core before,
  96 and 90% after. The pictures now go to the window as pixels, all 60 a second. The time between frames is the same
  (16.7 ms), and so is the GPU's time per frame (1.0 ms). Games started from the Library paid this before.
- The review found that a title could go on without its window's devices or end with status 0, and a thread that could outlive its data at
  exit. All fixed. `title_link_test` also passes with the address, undefined behavior and thread sanitizers.
- Criterion 6, prototype on a host built from an empty folder: the Menu, Splatoon and Mario Kart 8 draw correctly while locked, and
  their logs show no refused call. The pictures differ from the unlocked ones only where the scene moves or the game picks at
  random. So PR 2 can start.
- The first locked runs had ended with "cannot empty ram". That is why PR 2 empties `ram` in place.
- PR 2: `isolation_test` and `title_rules_test` pass on x86-64 and on the Steam Frame (ARM64). Four broken versions of the lock fail
  `isolation_test`. `make -C tests check` and `cargo test` passed at `e169a608`.
- PR 2, forbidden access: a hostile native mod in the running Menu was refused all 15 attempts, twice. Without the lock 14 work, and the
  system's own setting stops the last one. All threads of a title from the window are locked, with one socket and no input device.
  The second round of attempts starts from the mod's frame callback, so its hook runs under the lock.
- Criterion 5, passed: a trace of all failed calls in full bench runs of the Menu, Splatoon and Mario Kart 8 on ABI 7. The lock refused
  only these, and each run finished:

  | Refused | Why it does no harm |
  |---|---|
  | `clone3` | On purpose. glibc then uses `clone`, whose flags the filter can check |
  | Listing the folder of a bundle named on the command line | It can be the user's downloads. The exact file name is tried first, so only a program whose name differs in letter case is not found there |
  | `/dev/udmabuf` | Not opened by Cafe's own code but by some library, which went on without it |

  The system itself refuses a high thread priority and a high priority for the GPU, with or without the lock.
- PR 2, normal play: the Menu, Splatoon and Mario Kart 8 draw correctly. Their pictures differ from PR 1's only where the game picks at
  random. With Landlock hidden, a title ends with a clear message, and runs with the setting. A crash still writes its report.
- PR 2, headless, three pairs against PR 1: no clear change in FPS, frame times or GPU use for the three titles. CPU use rose from 0.58
  to 0.60 cores in the Menu, 0.41 to 0.44 in Splatoon, and 0.68 to 0.72 in Mario Kart 8, where it is within the noise.
- The rise in the Menu is all in the main thread: SDL looks for controllers on every pass, which the lock refuses. Headless runs no longer
  look for them. With that, three pairs against PR 1 on ABI 7: 0.58 against 0.58 cores in the Menu, where the main thread went from
  0.0057 to 0.0020, 0.41 against 0.41 in Splatoon, and 0.68 against 0.67 in Mario Kart 8.
  No clear change in FPS, frame times or GPU use. `scripts/check.sh` passes, with three checks skipped: the Wii U toolchain, a depth
  format this GPU lacks, and real console files.
- PR 2 in the window, one run each on the Menu: 1.11 cores locked and 1.10 unlocked, the main thread 0.029 and 0.025. The setting and the
  notice at the start of a game that is not isolated are readable in dark mode.
- The first review, by another model, found two small faults in the settings page and its test, both fixed. It left out the lock itself,
  so that got a review of its own.
- The second review, of the lock itself by a third model, on `7a875ac3`. It found these, most by running them, and all are fixed:

  | What a locked title could do | Now |
  |---|---|
  | Read the extended attributes of any file, such as the address a download came from | Refused |
  | Lower the priority of the user's other programs, for the processor and the drives | Only its own calling thread's |
  | Read all of `../code` and `../vol` beside a program named on the command line, `~/code` for one in `~/Downloads` | Only Wii U programs directly in them |
  | Use the terminal or log file behind the window's stderr, which the window left open for it | Everything but the shared memory is closed when the title starts. Its standard output, which was the terminal itself, now goes through the window as its errors do |
  | With the network on, ask the kernel about devices and other programs' sockets | Only about the network's interfaces |
  | Write to the home folder, if `RECOMP_INPUT_RECORD` or `RECOMP_TRACE_DIR` named something in it | That folder is not granted |
  | Make Cafe wait forever, with a pipe in a downloaded bundle's list of files | Only plain files are opened |

  The new checks fail on the lock as it was reviewed, except the one for the open files, which no test covers.
  Its other points: three system calls that nothing needs are refused too, and what the window reads back stays for PR 3.
- Criterion 9, passed: the Menu, locked and crashed with a signal, wrote its report, and the Library said that it stopped and offered the details.
- `cafe --prepare-shaders`, new on `main`, loads a bundle without starting a title. It now locks itself first.
- `cafe` with the folder of a bundle, and not its `.so`, could not find the program once locked. It looks before the lock now. Earlier runs had
  all named the file.
- Not tested: NVIDIA, a Steam Deck, Windows, a real controller, a whole title on the Frame.

## Later

- Pictures through shared GPU memory instead of a socket, for the Library and direct launches.
- `bwrap` around the title where user namespaces work, to hide names and other processes.
- Windows isolation, with an AppContainer or a restricted token.
- A private copy of the account data, so that only titles that need it can read it.
- Limits on memory, disk space and processes.
- Vulkan robustness features, with a frame time measurement.
- Hardening flags and stack probes.
- Fuzzing of the packet, shader, H.264 and IOS parsers.
- GPU work in a process apart from the guest's.
