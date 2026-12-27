# Known limits

What the runtime and the renderer do not support, or do differently from the console. [Title compatibility](titles.md)
lists how far each title gets, and [Console behavior](console-behavior.md) has the measurements behind the timing entries.

| Area | Covers |
|---|---|
| [Control flow](#control-flow) | Indirect jumps |
| [Threads](#threads) | Scheduling and the audio interrupt thread |
| [Timing](#timing) | Files, display, sleeps and audio frames |
| [Textures and shaders](#textures-and-shaders) | Sampling, border colors, device features |
| [Audio](#audio) | AX mixing and resampling |
| [HOME Menu and overlay applets](#home-menu-and-overlay-applets) | HOME button, Friend List, Miiverse, eShop |
| [Internet Browser](#internet-browser) | Start page, code generation area |
| [Network](#network) | Sockets, TLS, Nintendo Network |
| [Wii U Menu saves](#wii-u-menu-saves) | The SpotPass prompt and when the Menu saves |
| [System Settings](#system-settings) | The version it shows |
| [Input and accounts](#input-and-accounts) | GamePad only, local accounts |

## Control flow

- Indirect jumps outside recognized tables require a known function entry at the target, or code in the
  [code generation area](internals.md#generated-code).

## Threads

A build with `--coreinit all` runs the recompiled coreinit, which schedules threads with the console's own code. That is
the default for a title directory when the system libraries include `coreinit.rpl`, `gx2.rpl` and `tcl.rpl`:

- A higher-priority thread preempts a running one, but only at a point where the running code checks for
  interrupts: the end of a loop pass, or when it enables interrupts again. Straight code runs on until then.
- File requests run on a per-process host worker thread so the calling core stays free, though host reads finish in tens
  of microseconds rather than the milliseconds seen on the console's SD card ([file requests](console-behavior.md#file-requests)).

Other builds use the host coreinit, for example a single RPX file by default. They are more limited:

- Guest threads run in parallel, and threads pinned to one core take turns.
- A thread gives up its core only when it blocks or yields, so a higher-priority thread does not preempt a running one.
- The only exception is an interrupt thread, which today means the audio thread:
  - Like snd_core's AX thread, it runs at priority 14 on the core that called `AXInit`.
  - A lower-priority thread of that core hands it the core at its next runtime call and gets it back first.
- `OSSetThreadRunQuantum` is not implemented, and a mutex does not raise the priority of the thread that holds it.

## Timing

- [File requests](console-behavior.md#file-requests) finish in microseconds. From the console's SD card they take
  milliseconds, and a title can depend on that ([#169](https://github.com/sunryze-git/rpxrecomp/issues/169)).
- The [display](console-behavior.md#display-rate) runs at 60 Hz on screens that report 60.00 Hz, 0.1% faster than the console.
- [Sleeps](console-behavior.md#sleeps-and-alarms) end about 70 us late instead of 3 us.
- [Audio frames](console-behavior.md#audio-frames) are aimed up to 10% early or late to keep the host's audio queue filled.

## Textures and shaders

- Vertex and pixel shaders can sample tiled textures and rendered mip levels.
- In the HLE GX2 path (`--gx2 hle`), `GX2SetTVScale`, `GX2SetDRCScale`, `GX2SetTVGamma` and `GX2SetDRCGamma` are
  no-ops that log once when called.
- Other unimplemented static imports and dynamic export stubs log once and return `0` (except FS calls, which return
  unsupported status). Set `RECOMP_FAIL_ON_UNIMPLEMENTED=1` to abort on the first unimplemented static import, dynamic
  export stub, or logged no-op HLE stub instead.
- Guest-memory texture uploads include the mip chain, volume textures included.
- After a draw or copy completes, `DCInvalidateRange` copies the requested color buffer bytes back to guest memory.
  CPU reads without this call can still see old pixels. Rebuild bundles that use recompiled coreinit to pick up
  the host override ([#244](https://github.com/sunryze-git/rpxrecomp/issues/244)).

Border colors:

| Case | Result |
|---|---|
| Native | Border colors in general |
| A custom color past the device's custom border sampler limit | Not native |
| A custom color without `VK_EXT_custom_border_color` | Not native |
| A texture view with a swizzle on a device without `borderColorSwizzleFromImage` | Not native |

For the cases that are not native, the real GX2 path emulates the border of 2D textures in the shader, and other cases clamp to the edge.

Device features:

| Feature | With it | Without it |
|---|---|---|
| `samplerMirrorClampToEdge` | Mirror-clamp is native | Mirror-clamp clamps to the edge |
| `dualSrcBlend` | Draws that need dual-source blending run | Those draws are rejected |
| `logicOp` | Draws that need logic ops run | Those draws are rejected |
| `sampleRateShading` | Draws that need sample shading run | Those draws are rejected |

## Audio

- Audio mixes AX voices into the TV and GamePad buses.
- Each 3 ms AX frame passes signed 32-bit samples to each registered aux callback, 96 per channel with the 32 kHz renderer or 144 with the 48 kHz one, and mixes its output back at the aux return volume.
- The runtime upsamples to 48 kHz and runs the final-mix callbacks, in the order the title selects, then folds both devices to stereo.
- The Wii Remote speakers, interaural delay and the GamePad's virtual surround do nothing.
- Explicit AX voice types select direct playback, linear interpolation or one of three four-tap filters. For voices without an explicit type, the Resampling setting or `RECOMP_AUDIO_RESAMPLER` selects console four-tap (the default), linear or cubic interpolation.
- Both device upsampler modes use linear interpolation from 32 to 48 kHz. The default FIR filter's tap order is unknown.

## HOME Menu and overlay applets

- The HOME button opens the HOME Menu only from titles on the recompiled coreinit with AUXIL running. Otherwise only sysapp requests reach it.
- Without a HOME Menu bundle, or in a program run without the whole system, the HOME button opens Cafe's menu instead. The bare SDL window only logs it.
- Friend List needs a Nintendo Network ID, which the local accounts lack, and the HOME Menu says so.
- Miiverse starts, but its online features need Nintendo Network ([title compatibility](titles.md#system-titles)).
- With `wave.rpx` in the dump, setup builds the Nintendo eShop overlay:
  - The Wii U Menu starts it only for an account linked to a Nintendo Network ID.
  - Started directly, it tries to reach Nintendo's servers and stops at error 111-1809, "Could not display page".
- Only one overlay applet runs at a time, as they share the overlay's address space. Opening a second overlay applet while another stays resident in the background automatically asks the parked applet to exit before loading the new one.

## Internet Browser

- The Internet Browser reaches its start page from HOME on HLE and real GX2.
- The GamePad opens Settings and returns to the Wii U Menu when Close is tapped.
- Its page engine compiles all JavaScript to PowerPC code, which the runtime [interprets](internals.md#generated-code). It has no other way to run a script, and stops at start without the area.
- Started from the Wii U Menu, it loads `https://example.com` after its own certificate prompt (112-1820).
- Google's start page loads.

## Network

- Titles without [isolation](runtime.md#isolation) are always offline, so they are on Windows and with `CAFE_UI=sdl`.
- Titles are offline unless **Settings → Advanced → Internet access for games** or `RECOMP_NETWORK=1` turns the network on.
- They reach the internet through the host's sockets and OpenSSL, on the recompiled `nsysnet` and `nlibcurl` only.
- Nintendo Network servers are gone and need a client certificate the runtime cannot present, so online features of system titles still fail.
- IPv6 and raw sockets are not supported.
- NSSL checks the server certificate chain for any nonzero connection options. Bit 1 checks the supplied host name and bit 2 checks certificate dates. Options 0 or `RECOMP_NSSL_VERIFY=0` disable verification.
- The titles that pass constant options (`mintU`, `wave`) ask for 3, and `NSSLGetCipherInfo` has no caller in the system titles.

## Wii U Menu saves

Online, the Wii U Menu opens on its SpotPass prompt (`PushNews`) until it saves the answer to its own save files (`BaristaCommonSaveFile.dat` and the account's `BaristaAccountSaveFile.dat`).

- Its save routine (`men.rpx` 0x02274a0c) runs when it starts a title from its icons and on orderly power-off.
- Closing the prompt or switching to the Browser leaves the answer in memory.

The power-off path in `men.rpx`:

1. Menu registers an exit callback at 0x02274824 to 0x02274898.
2. After the foreground release, ProcUI status 3 takes Menu to 0x0206a7ec, which runs the callbacks before `ProcUIShutdown`.
3. The callback at 0x02274d1c checks whether it can save and calls 0x02274a0c from 0x02274d40.

## System Settings

- System Settings shows the real system version (e.g. `5.5.6 U`) once the NAND has the version title (`00050010/10041100`) and full system title `code/app.xml` set (`rpxrecomp nand upgrade --from <dumps>`).
- Older partial dumps without `00050010/10041100/content/version.bin` show `0.0.0 U`.

## Input and accounts

- Only the GamePad is connected.
- Accounts are the NAND's local ones, which FPD keeps. None has a network account, and requests to the account server fail.
- Other system services are mostly stubs.
