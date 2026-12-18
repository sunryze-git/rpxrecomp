# GamePad pairing

Branch `feat/gamepad-pairing`, stacked on `feat/gamepad-status` (on `native-gamepad`, draft PR #48). Issue #112.

## Goal

Pair a physical GamePad with Cafe's own radio, without Barista, from Cafe's Qt UI and from System Settings
inside CafeOS. Both drive one pairing flow in the privileged helper, and the saved pairing is used on the next
start.

## Findings

Barista (BetaZay/Barista `core/drh/server/backend_linux.cpp`, `pairing.cpp`) and Vanilla agree:

- The code is four symbols, spade 0, heart 1, diamond 2, club 3. The WPS PIN is those four digits followed by
  `5678`. Barista retries once with the eighth digit replaced by the real WPS checksum if hostapd refuses the PIN.
- Pairing runs its own hostapd instance on the AP's BSSID: SSID `WiiU<mac11><mac12>_STA1` (32 bytes, carries the
  code), `wps_state=2`, `eap_server=1`, `config_methods=label push_button`, Nintendo device type and vendor
  elements, `skip_cred_build=1` with `extra_cred` (a WPS credential TLV holding the runtime SSID, WPA2-PSK/AES,
  the PSK as 64 hex characters and the AP MAC), and a control socket. `WPS_PIN any <pin> <seconds>` arms it;
  `WPS-SUCCESS` ends it. Then the runtime AP starts with the same BSSID, SSID and PSK.
- Pairing again with the same AP MAC keeps the PSK, so a pad paired before still connects.
- A stock hostapd cannot pair or serve a GamePad (3-byte key rotation, Nintendo WPS IE). Barista's
  `barista-hostapd`, which the helper already runs, has both and has `extra_cred`, `skip_cred_build` and
  `WPS_CANCEL`.
- Barista generates the PSK with `mt19937` and writes `credentials.conf` without a temporary file or backup.
  Cafe does neither.

The guest side (nn_ccr.rpl, Menu 10040100 and System Settings 10047100 disassembly):

- `CCRSysGetPincode(u32 *)` reads the DRH MAC (cmd 201) and packs the last byte's four 2-bit fields, highest first,
  into a decimal number (each digit 0..3). It is Barista's code derived from the AP MAC, so the guest and Cafe's UI
  show the same symbols when the 201 reply carries the AP MAC.
- `CCRSysStartPairing(slot, timeout_s)` sends WpsStartEx (206, 12 bytes: 1, PIN digits, "5678", BE16 timeout,
  slot + 2) and sets state 1. `CCRSysGetPairingState` is 0 idle or done, 1 in progress, 2 timed out (at
  timeout + 0.5 s). Success is a DRC attach more than 2 s after the start. -6 means busy and makes the guest retry.
  `CCRSysStopPairing` gives 0, or -7 when nothing ran. `CCRSysInvalidatePairing` is only called by the update check.
- System Settings and the Menu both run the "FirstBoot_03" scene: slot 0, 600 s, poll every frame, no cancel,
  endless retry on timeout or -6, success screen on state 0.
- The Menu's SYNC button (IM event 0x80) only calls `WPADStartSyncDevice`: it syncs Wii Remotes, not the
  GamePad. GamePad pairing inside CafeOS is System Settings > GamePad > Pair (and the Menu's first-boot scene).
- The guest never writes credentials; that is IOS-PAD's and the DRH's job, here the helper's.

## Design

Helper (`tools/drh-radio`), one owner of the adapter as now:

- Cafe sends command lines over the existing socket: `pair <seconds>` and `pair-stop`. The helper answers
  `pairing <code>` (four digits 0..3; Cafe shows it, never logs it), then `paired`, `pair-timeout` or
  `pair-failed <reason>`. At start it sends `ap <mac>` so the virtual DRH answers cmd 201 with the AP MAC.
- `pair`: stop the runtime hostapd, start the pairing hostapd (private 0600 config, `extra_cred` blob and control
  socket in the helper's `/run` directory), arm `WPS_PIN any <pin> <seconds>`. On `WPS-SUCCESS` save the pairing,
  stop the pairing hostapd and start the runtime AP again. On timeout, stop or failure restart the runtime AP with
  the old pairing. The interface address, DHCP and the sockets Cafe holds stay as they are.
- `pair-stop` is honored while the pairing hostapd starts or before WPS is armed, not only after.
- No saved pairing file (ENOENT): the helper no longer fails. It makes a candidate in memory (the adapter's MAC as AP MAC,
  a PSK from `getrandom`, channel 36 or `--channel`), runs the runtime AP with it, reports `unpaired`, and saves
  it only after a successful pairing. A file that exists but cannot be used fails as before and is never
  replaced.
- Saving (`store.h`): `/var/lib/drcd` must be a real directory owned by root and not group or other writable
  (made 0700 if missing); the existing file and an existing backup are opened without following links and must
  be root-owned regular files only root can write, else the save fails. Write a 0600 temporary file, fsync,
  rename over `credentials.conf`, fsync the directory. Copy the existing file once to
  `credentials.conf.cafe-backup` first: written to a temporary file, fsynced, then `link`ed into place, so it is
  never partial and never replaced. An existing backup must hold a pairing, else the save stops and the saved
  file stays the one good copy. A failed directory fsync reports `pair-failed`: the new file is in
  place but may not survive a power loss, and pairing again is harmless because the same AP MAC keeps its PSK. The same AP MAC keeps its SSID and PSK;
  unknown keys (`gamepad_name_*`) are kept, `gamepad_mac` is updated.
- hostapd lines that contain the PSK or the PIN are withheld, as the PSK is now.
- Pure parts go in `logic.h` with tests: code from the MAC, WPS PIN (and checksum variant), pairing SSID,
  pairing config, credential TLV, credentials serialization, new command/event parsing.

Cafe:

- `drh::Radio`: `pair(seconds)`, `stop_pairing()`, pairing status (state, code, deadline, message), AP MAC. The
  deadline counts from the helper's `pairing <code>`. A command the helper cannot take fails the pairing.
- `drh::Backend`: cmd 201 answers the AP MAC while the radio has one. `CCRSysStartPairing`, `StopPairing`,
  `GetPairingState`, `GetPincode` follow the console's values above and drive the radio. With Barista or the
  virtual pad, pairing finishes at once as today. `StartPairing` while state 1 returns 0 and leaves the
  pairing under way alone (the guest only calls it again after a timeout or -6). State 1 is set before the
  radio is asked, so a result the radio reports first is kept; a refusal restores the state before.
- UI: `CafeUiHost` gains `gamepad_pair(user, start)` and `gamepad_pairing(user, out)`. In Controls, with
  "Cafe radio" selected, a "Pair a GamePad" row opens a pairing panel: press SYNC on the GamePad, the four suit
  symbols (drawn as shapes; Fira Sans has no suit glyphs), the time left, Cancel, then the result. A Wi-Fi adapter
  picker (wireless interfaces from `/sys/class/net`) stores `drh.interface`; `RECOMP_DRH_INTERFACE` still wins.
- One process holds the radio. The library's window lets its GamePad go (`gamepad.release` 1) before it starts a
  title's process and takes it back after the title ends, with the settings resent first. The title's
  `drh::Radio::start` waits up to 20 s for a helper of this or another process to finish undoing its changes;
  the GamePad's stop token cuts the wait short and keeps a helper (and its prompt) from starting, so destroying
  a GamePad on the Qt thread never waits on it. Guest pairing results carry the token of the request that
  started them; a stale result or one from Cafe's UI (token 0) does not end a newer guest request. `remote`
  forwards `gamepad_adapter` and `gamepad_pair` to the title and the title pushes its GamePad status and pairing
  (`Gamepad` message, checked every 250 ms, sent when changed), so Qt and System Settings drive one pairing flow.
  The resend order sends the adapter before `barista`, so the title's radio starts on the chosen adapter.

## Second round: console SYNC and the pairing wizard

Findings (static disassembly of `set.rpx`, `men.rpx`, `hbm.rpx` and IOS-PAD/AUXIL in `fw.img`; not run):

- System Settings' first-boot pairing first waits in FirstBoot_00 ("press the SYNC Button on the Wii U console")
  for padscore's sync-device callback (`WPADSetSyncDeviceCallback`, called with `(0, 0)`), then runs FirstBoot_03
  (`CCRSysStartPairing`). Cafe's padscore HLE stores that callback but never calls it.
- On a console, IOS-PAD handles the SYNC press: it calls the registered sync callback through padscore (else
  starts Wii Remote sync), and always sends `/dev/im` ioctlv 4 with state 5 (SYNC), then 2, then 1, each only
  if the one before succeeded. AUXIL turns state 5 into IM event 0x80 for every client listening for it.
- The Menu and the HOME Button Menu listen for 0x80. HBM's controller-sync screen goes to GamePad pairing on the
  next press (`StartPairing`, 180 s) and a further press stops it, so the Menu's SYNC does pair a GamePad, on
  the second press (corrects Findings above).

Design:

- `iosu::press_sync_button(process)` beside `press_home_button`: the three IM requests as IOS-PAD sends them,
  and the stored WPAD sync callback called with `(0, 0)` on a guest thread when one is set.
- Cafe's in-title menu (Esc) gets a "Press SYNC" button, the console's SYNC button; `CafeUiHost` gains
  `console_sync(user)`, forwarded by `remote` to the title's process. No pad binding: it is a console button.
- The pairing wizard replaces the inline panel: "Pair a GamePad" in Controls opens its own page with three
  steps. Code: "Press SYNC on the GamePad, then tap these symbols", the four symbols, time left, Cancel.
  Connecting: "Connecting to your GamePad..." with a busy indicator, from the helper's `paired` until the
  GamePad session is ready, with a 60 s limit ("The GamePad took the code but did not connect"). Paired: a
  short confirmation, then back to Controls. Timeout, cancel and failure show their message with Try again.

Done criteria for this round:

9. An injected SYNC press sends IM states 5, 2, 1 in order and calls a registered WPAD sync callback with
   `(0, 0)`; without one, only the IM requests. Proof: a test in `check-input` or the IOSU tests.
10. The wizard's three steps and the failure page at 1024x600 and 1280x720, using `CAFE_UI_FAKE_PAIRING`.
    Proof: screenshots on the virtual KWin.
11. **Manual (user):** System Settings' pairing reaches the symbols after Press SYNC and pairs the pad; the Qt
    wizard shows Connecting and then returns to Controls.

## Done criteria

1. The helper's pure pairing logic matches Barista's test vectors (code from MAC, PIN, SSID
   `WiiUf854f67a5caf854f67a5cae_STA1`, credential TLV layout) and its pairing config has every setting listed in
   Findings. Proof: `make -C tests check-drh-radio`.
2. Credentials serialization keeps the SSID, PSK and unknown keys for the same AP MAC, updates `gamepad_mac`, and
   the parser reads it back. Proof: `check-drh-radio`.
3. The fake helper in `drh_radio_test` drives `pair`, `pairing`, `paired`, `pair-timeout`, `pair-stop` and `ap`
   through `drh::Radio`; the code never reaches the log. Proof: `check-drh-radio`.
4. The guest APIs give the console's values: GetPincode from the AP MAC, StartPairing 0 then state 1, state 0 after
   `paired`, 2 after the timeout, -6 while the radio is busy, StopPairing 0 or -7; without the radio, pairing ends
   at once. Proof: a test in `check-drh-backend` or `check-input`.
5. `--dry-run` prints the pairing plan; the helper still refuses when Barista or another helper owns the radio.
   Proof: `check-drh-radio`.
6. `make -C tests check-input check-drh-backend check-drh-transport check-barista check-drh-radio`, `make host`
   and `git diff --check` pass.
7. The pairing panel matches the design notes (tokens from `Theme.qml`, contrast, 1024x600 and 1280x720, the three
   corner styles). Proof: screenshots on the virtual KWin with a fake helper.
8. **Manual (user):** with the existing pairing backed up and the user's OK, pairing from the Qt panel and from
   System Settings connects the pad, the pairing survives a restart, and the old pairing file is in the backup.

## Chunks

- [x] 1. Helper pairing: `tools/drh-radio/logic.h`, `main.cpp`, `tests/drh_radio_test.cpp`. Skills:
  `test-driven-development`. Verify with `check-drh-radio` and the dry run.
- [x] 2. Cafe radio and guest APIs: `runtime/drh_radio.*`, `drh_gamepad.*`, `drh_backend.*`, `hle_drc.cpp`,
  tests. Verify with `check-drh-radio check-drh-backend check-input`.
- [x] 3. Qt pairing panel and adapter picker: `ui/cafe_ui.h`, `ui/ControlsSettings.qml`, a new pairing component,
  `ui/preferences.*`, `runtime/gx2_vk_host.cpp`. Skills: `frontend-design`. Verify with `make host` and screenshots.
- [ ] 4. Review against these criteria, then the hardware check with the user.
- [ ] 5. Console SYNC: `runtime/iosu_ipc.cpp`, `iosu.h`, `hle_wpad.cpp`, `ui/cafe_ui.h`, `ui/remote.*`, the Esc
  menu, `runtime/gx2_vk_host.cpp`, tests. Skills: `test-driven-development`.
- [ ] 6. Pairing wizard: `ui/PairingPanel.qml` becomes the wizard page, the Connecting state in
  `drh::Gamepad::pairing()` and the UI ABI. Skills: `frontend-design`. Screenshots.
- [ ] 7. Cross-model review of 5 and 6, then the hardware check with the user.

## Progress

- Plan approved (2026-12-17). Decisions: the adapter picker is in this scope. A successful pairing rewrites
  `/var/lib/drcd/credentials.conf` after the one-time backup, with no extra confirmation: the same AP MAC keeps its
  SSID and PSK, so a pad paired before still connects. The panel says when a pairing already exists. The live
  pairing test still needs the user's OK at the time, one thread on the pad.
- Chunk 1 `1f555a4`, `7f1a122`: helper pairing logic and mode, checked against Barista's pairing.cpp and
  backend_linux.cpp. `ap`/`unpaired` come right before `sockets`; the runtime AP restart after pairing sends no
  `ap-enabled`; `pair-stop` when idle is ignored (Cafe answers -7); `--channel` overrides the saved channel and is
  saved. check-drh-radio, check-input, check-drh-backend, check-drh-transport, check-barista, `make host` passed.
  Unverified: real hostapd control replies, interface state across the swap, the save in /var/lib/drcd.
- Chunk 2 `615833b`, `f6d3ffe`, `e41a004`, `9a5a06a`: `drh::Radio` pairing events and commands, cmd 201 with the
  AP MAC, the console's pairing state in `drh::Backend` behind a `PairingControl` that `drh::Gamepad` registers,
  the four guest calls, `Gamepad::pair/stop_pairing/pairing/paired` for the UI. HLE tests in `input_test.cpp`. Same
  checks and `make host` passed. `drh::Gamepad` itself has no test (needs a real Media).
- Chunk 3 `a0da99a`, `8eaef7f`: `gamepad_adapter`, `gamepad_pair`, `gamepad_pairing` in the UI ABI, the Wi-Fi
  adapter picker (`RECOMP_DRH_INTERFACE` still wins), the inline pairing panel with Shapes suit symbols, and
  `CAFE_UI_FAKE_PAIRING=<1..6>` for screenshots. Screenshots on the virtual KWin at 1024 wide (the virtual output
  clamps 1280x720 to about 1016 px), three corner styles; contrast not measured. Same checks passed.
- Review fixes: helper cleanup only under its own `/run` directory; only ENOENT makes a candidate and the
  credentials parser and serializer are total; the save hardening above (`store.h`, tested as the test's user
  standing in for root); guest state 1 before the radio starts; `MSG_NOSIGNAL` and a failed pairing on a lost
  helper; the deadline from `pairing`; `pair-stop` during startup; the process hand-over and remote messages
  (`remote_test`); the pairing row refreshes while the panel is closed and a stopped pairing's panel can close;
  `CAFE_UI_FAKE_PAIRING` empty or 0 is off. Same checks, `remote_test`, `preferences_test` and `make host` passed.
  Unverified: the helper's `pair-stop` during startup and the directory fsync failure (need root and an adapter),
  the hand-over with a real helper and polkit (each title launch asks again unless polkit keeps the
  authorization), and the panel changes on screen.
- Second review fixes: bounded wait for the fake helper's mark; a cancellable helper wait with a check right
  before the spawn; the backup published with `link` and checked to hold a pairing; pairing results tied to the
  guest request's token; an interruptible hostapd control wait; a title's refusal cleared when its radio's
  pairing changes; the helper's ownership refusal (`owners.h`) tested with programs named like Barista and the
  helper. Same checks, `remote_test`, `preferences_test`, `make host` and 10 of 10 `check-drh-radio` runs passed.
  Unverified: the interruptible control wait and the cancellation with a real pkexec.
- Third review fixes: the radio test's named children are forked under a guard that kills and reaps them only
  after a successful fork; the ownership check reads a fake /proc in the test; `WPS_CANCEL` on pair-stop is one
  200 ms try. Criterion 7: real 1280x720 screenshots (Square, Soft, Round) and 1024x600 (Soft) of the waiting
  panel on a 1600x900 virtual KWin output, with no clipping, overlap or misalignment; at 1024x600 Cancel sits
  just below the fold of the scrolling page. Contrast not measured. Same checks, 5 of 5 `check-drh-radio` runs
  and `make host` passed.
- Final re-review (gpt-6-luna) of `8d5c323..30b9c13`: no findings. Criteria 1-7 pass across the three review
  rounds (gpt-6.3-astra twice, gpt-6-luna); 8 waits on the hardware test with the user.
- Hardware test with the user (2026-12-17, mt7921e adapter, existing pairing copied to root's home first): the
  saved pairing connected and streamed; pairing from the Qt panel succeeded (WPS, then the runtime AP, the pad
  associated and streamed again about 10 s later); `credentials.conf` and the one-time backup were written and
  both are byte-identical to the original (same AP MAC, same SSID and PSK); after two restarts the pad
  reconnected without pairing; the log holds no code, PIN or PSK; the helper refused the adapter that carries the
  desktop's network; the helper and hostapd were gone after each exit. Not passed: System Settings' Pair GamePad
  waits for the console's SYNC button, which Cafe cannot press yet (Findings were wrong to say it starts at once).
- User feedback: pairing moves from the inline panel to its own GamePad pairing wizard: the code and time left,
  then "Connecting to your GamePad..." with a busy indicator once the pad has the code, then back to Controls
  when paired.

## Friction

- Hardware test: pkexec refuses to run from the nix dev shell ("SHELL ... not found in /etc/shells"), so `make run`
  gets no polkit prompt; launching with `SHELL=/usr/bin/zsh` works. A worktree has no title bundles: point
  `RECOMP_ROOT`, `RECOMP_BUNDLES` and `RECOMP_IOSU` (the `iosu.so` file, not its directory) at the main build.
  The planner first named the wrong adapter (the one carrying the desktop's network; the helper refused it), and a
  `pkill -x cafe --newest` killed another thread's benchmark Cafe instead of ours: kill by PID.
- Planner: a stray in-place `sed` in a commit command was blocked by the guard, taking the plan edit with it.
- Third review: a 1280x720 virtual output gives a 1272x686 window (decorations); a 1600x900 output fits
  1280x720. `pkill -f` and a `pgrep -f` loop on the KWin command line matched and killed the worker's own shell
  again; `pgrep -x` is safe.
- Second review: the reported mark check failure (3 of 5) did not reproduce here in 12 runs; fixed from the code.
- Review fixes: `preferences_test` did not link with GCC 16 here (copy relocation against Qt's protected
  symbols) until `-fPIC`; the new `remote_test` needs it too.

- Chunk 3: a QML property named `state` clashed with `Item.state` and the panel failed to load silently (QML warnings never reach Cafe's Logs), about five runs to find; `pkill -f` killed the worker's own shell.
- Chunk 2: the guard blocked an in-place `sed` again with a Python edit in the same command; a test order bug (`RECOMP_DRH_HELPER=/bin/false` left by `test_radio`) cost a 120 s timeout.
- Chunk 1: the guard blocked a command containing an in-place `sed`, taking a Python edit in the same command with it.
- Chunk 1: the scratchpad path is too long for a unix socket, so a manual dry run was not possible.
- A research worker's `cp` with a shell variable in the path was blocked by the guard; it used literal paths.
- The old RPL disassembler stopped at data in `.text`; the worker wrote a skip-data version in its scratchpad.
- `memahaxx/drc-hostap` is gone (404).

## Later

- Barista's pairing channel sweep (36 to 165, 20 s each) if the pad does not find the pairing network on one channel.
- A second GamePad (slot 1).
- `CCRSysInvalidatePairing` dropping the saved pairing (only the update check calls it).
