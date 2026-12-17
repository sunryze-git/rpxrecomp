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
| 0x94/0x98/0x9C mag (f32) | magnetometer, `x`, `-y`, `-z` as 24-bit values (raw 30..35 with 76..78) |
| 0xA0 slideVolume | `raw[14]` |
| 0xA1 battery | `(raw[0x49] >> 4) & 7` (point 9 X extra bits); byte 5 and the charging bit are unused |
| 0xA2 micStatus | `(raw[0x4F] >> 4) & 0xF` |
| 0xA3 slideVolumeEx | `raw[14]` scaled to 0..255 between EEPROM bytes 0x11A/0x11B (CRC16 LE at 0x11C, backup at 0x19A..0x19C, defaults 0x10/0xEF) |
| 0x50 error | 0; a disconnected pad gives 0xFF and `*err = -2`, return 0 |

vpadbase getters: headphone `(raw[4]>>5)&1`, IRC `raw[0x51]&3`, mic as above, message LED `(raw[0x4B]>>7)&1`,
LCD `((raw[0x31]>>6)&1 | ((raw[0x37]>>6)&1)<<1) << 1 | (raw[0x4B]>>6)&1`, sensor bar `(raw[0x53]>>7)&1`,
troll invalid `(raw[0x53]>>6)&1`, video streaming `(raw[0x53]>>2)&0xF`, volume override `raw[0x54]&1`,
power button press (tick and flag of a press of `raw[4] & 2`). `VPADGetLcdMode`: LCD status bit 0 gives
0xFF, `(s & 6) == 2` gives 0, `== 4` gives 1, otherwise -1.

## Done criteria

1. `VPADRead` fills every field in the table above from the latest report of a physical pad, and reports
   error 0xFF / -2 when the pad is configured but not connected. Proof: `make -C tests check-input` with
   synthetic reports covering each field.
2. Without a physical pad (Barista, virtual pad) `VPADRead` reports battery 6 (full) and leaves the other
   new fields 0. Proof: `check-input`.
3. The vpadbase getters listed above and `VPADGetLcdMode` return the console's values from the report.
   `VPADBASEGetHeadphoneStatus` is no longer a stub. Proof: `check-input`.
4. Forwarded to the pad, with payload sizes from the nsysccr wrappers: SysSetMicrophoneMode,
   PerSetLcdCabc, PerSetVolumeOverride, PerGetVirtualSurroundParam, SysDrcDisplayMessage,
   SysGetDrcCameraRegisterTable, SysGetDrcAppLaunchParameter, the TV remote and IR commands (5/0x11 to
   5/0x13, 5/0x16 to 5/0x18). Proof: `make -C tests check-drh-backend` checks each route and size.
5. Still refused: 0/x updates, reset and activation, service 1, 2/4..2/16, service 3 to the pad,
   manufacturing commands, shutdown 4/0x1a, 5/12, 5/13, 5/0x19 (brightness table), 5/0x1b (touch
   calibration), 5/0x1e (clear TVii settings), and any unlisted command. Proof: `check-drh-backend`.
6. VPADSetSensorBar, VPADSetAudioVolumeOverride, VPADSetTVMenuInvalid and VPADEnable/DisablePowerButton
   reach the pad through the same routes. Proof: `check-input` or `check-drh-backend`.
7. `make -C tests check-drh-transport check-barista` and `make host` pass; `git diff --check` is clean.
8. **Manual (user):** on a physical pad, the HOME Menu battery icon matches the pad, connecting the charger
   shows charging, headphones take the sound, and the volume slider changes `slideVolume`.

## Chunks

- [ ] 1. Status decoding: expose the latest raw report from `drh::Backend`, decode it in `VPADRead` and the
  vpadbase getters (`runtime/input.cpp`, `runtime/hle_drc.cpp`, `runtime/drh_backend.*`, `tests/input_test.cpp`).
  Verify with `check-input check-drh-backend check-drh-transport`.
- [ ] 2. Command routes: forward the reversible commands in `kTable` and wire the VPAD setters
  (`runtime/drh_backend.cpp`, `runtime/hle_drc.cpp`, `tests/drh_backend_test.cpp`). Verify with
  `check-drh-backend check-input`.
- [ ] 3. Review against these criteria, then the hardware check with the user.

## Progress

- Plan approved.

## Friction

- The web-fetch subagent was blocked once for missing `effort`.

## Later

- Microphone and camera streams from the pad (separate scope).
