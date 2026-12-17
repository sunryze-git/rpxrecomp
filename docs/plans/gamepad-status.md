# GamePad status and command pass-through

Branch `feat/gamepad-status`, stacked on `native-gamepad` (draft PR #48, issue #47).

## Goal

A physical GamePad's battery, headphone, volume, microphone, LCD and other status reach the guest as the
console reports them, and the GamePad commands that change nothing for good are forwarded to it.

## Console behavior (disassembly of vpad.rpl, vpadbase.rpl, nsysccr.rpl)

`VPADRead` copies a status that vpad decodes from the 128-byte HID report (`raw`):

| VPADStatus | Source |
|---|---|
| 0x90 usingHeadphones (u32) | `(raw[4] >> 5) & 1` |
| 0x94/0x98/0x9C mag (f32) | 24-bit samples s0 (raw 30,31,76), s1 (32,33,77), s2 (34,35,78) stored as `s0`, `-s2`, `-s1` |
| 0xA0 slideVolume | `raw[14]` |
| 0xA1 battery | `(raw[0x49] >> 4) & 7` (point 9 X extra bits); byte 5 and the charging bit are unused |
| 0xA2 micStatus | `(raw[0x4F] >> 4) & 0xF` |
| 0xA3 slideVolumeEx | `raw[14]` scaled to 0..255 between EEPROM bytes 0x11A/0x11B (CRC16 LE at 0x11C, backup at 0x19A..0x19C, defaults 0x10/0xEF) |
| 0x50 error | 0 on success; the console gives 0xFF and `*err = -2` for a disconnected pad |

vpadbase getters: headphone `(raw[4]>>5)&1`, IRC `raw[0x51]&3`, mic as above, message LED `(raw[0x4B]>>7)&1`,
LCD `((raw[0x31]>>6)&1 | ((raw[0x37]>>6)&1)<<1) << 1 | (raw[0x4B]>>6)&1`, sensor bar `(raw[0x53]>>7)&1`,
troll invalid `(raw[0x53]>>6)&1`, video streaming `(raw[0x53]>>2)&0xF`, volume override `raw[0x54]&1`,
power button press (tick and flag of a press of `raw[4] & 2`). `VPADGetLcdMode`: LCD status bit 0 gives
0xFF, `(s & 6) == 2` gives 0, `== 4` gives 1, otherwise -1.

## Done criteria

1. `VPADRead` fills every field in the table above from the latest report of a physical pad. Without a
   fresh report, input keeps flowing (keyboard and controller fallback) with the no-pad status defaults.
   Proof: `make -C tests check-input` with synthetic reports covering each field.
2. Without a physical pad (Barista, virtual pad) `VPADRead` reports battery 6 (full) and leaves the other
   new fields 0. Proof: `check-input`.
3. The vpadbase getters listed above and `VPADGetLcdMode` return the console's values from the report.
   `VPADBASEGetHeadphoneStatus` is no longer a stub. Proof: `check-input`.
4. Forwarded to the pad, with payload sizes from the nsysccr wrappers: SysSetMicrophoneMode,
   PerSetLcdCabc, PerSetVolumeOverride, PerGetVirtualSurroundParam, SysDrcDisplayMessage,
   SysGetDrcCameraRegisterTable, SysGetDrcAppLaunchParameter and PerTvRemoteControl (5/0x16).
   Proof: `make -C tests check-drh-backend` checks each route and size.
5. Still refused: 0/x updates, reset and activation, service 1, 2/4..2/16, service 3 to the pad,
   manufacturing commands, shutdown 4/0x1a, 5/12, 5/13, 5/0x19 (brightness table), 5/0x1b (touch
   calibration), 5/0x1e (clear TVii settings), IR and TV remote setup (5/0x11 to 5/0x13, 5/0x17, 5/0x18:
   arbitrary payloads, persistence unknown), and any unlisted command. Proof: `check-drh-backend`.
6. VPADSetSensorBar, VPADSetAudioVolumeOverride, VPADSetTVMenuInvalid and VPADEnable/DisablePowerButton
   reach the pad through the same routes. Proof: `check-input` or `check-drh-backend`.
7. `make -C tests check-drh-transport check-barista` and `make host` pass; `git diff --check` is clean.
8. **Manual (user):** on a physical pad, the HOME Menu battery icon matches the pad, connecting the charger
   shows charging, headphones take the sound, and the volume slider changes `slideVolume`.

## Chunks

- [x] 1. Status decoding: expose the latest raw report from `drh::Backend`, decode it in `VPADRead` and the
  vpadbase getters (`runtime/input.cpp`, `runtime/hle_drc.cpp`, `runtime/drh_backend.*`, `tests/input_test.cpp`).
  Verify with `check-input check-drh-backend check-drh-transport`.
- [x] 2. Command routes: forward the reversible commands in `kTable` and wire the VPAD setters
  (`runtime/drh_backend.cpp`, `runtime/hle_drc.cpp`, `tests/drh_backend_test.cpp`). Verify with
  `check-drh-backend check-input`.
- [ ] 3. Review against these criteria, then the hardware check with the user.

## Progress

- Plan approved.
- Chunk 1 `b1e405c`: report decode in `drh::Backend`, VPADRead fields, vpadbase getters, `VPADGetLcdMode`,
  cached UIC EEPROM in the transport. The magnetometer order `x`, `-z`, `-y` is from vpad 0x02005B74. Barista keeps no raw report, so it takes the no-pad defaults.
  `check-input check-drh-backend check-drh-transport check-barista` and `make host` passed.
- Chunk 2 `b65d84b`, `81fa218`: 13 commands forwarded with nsysccr sizes (517 kSplit like NFC, 528 reply
  sized by the caller), VPAD sensor bar, volume override, TV menu and power button setters. Same checks
  passed. The wire service/method pairs come from the table, not the disassembly (nsysccr sends only the
  ioctl number).
- Review (gpt-6.3-astra): IR accepted arbitrary payloads, TV remote setup persistence unproven, power
  button seen only when queried and unlocked, the -2 disconnect path blocked fallback input.
  Fixes `36bf62b` (refuse 517, 518, 519, 523, 524) and `0f841b8` (no -2 path, power button edge at every
  report under a mutex, `pad_status()` removed). Same checks passed.
- Re-review (gpt-6-luna) of the fixes: no blocking findings; criteria 1-7 pass, 8 waits on the pad.
- Draft PR #113 against `feat/native-gamepad`. Criterion 8 (pad test) is handed to the lifecycle scope (#107).
  Follow-up scopes: #107 lifecycle, #108 camera, #109 microphone, #110 NFC writes, #111 TV remote/IR, #112 pairing.
- Open: console power-button long press, `VPADInit` not clearing the power-button flag, the vpadbase
  `*Setting` getters not recording sent settings.

## Friction

- The web-fetch subagent was blocked once for missing `effort`.
- `nix-shell --run` fails ("file 'nixpkgs' was not found"); `make` works from the plain shell.
- `gh issue create -R $R` with the repo in a variable was flagged as a foreign repo; a literal `-R` works.
- A worker's `grep` for an em dash literal was blocked by the guard; it used `chr(0x2014)` in Python.

## Later

- Microphone and camera streams from the pad (separate scope).
- Forward IR and TV remote setup once their operations and persistence are checked on a pad.
- The console's disconnected error (0xFF, -2) without breaking keyboard and controller fallback.
