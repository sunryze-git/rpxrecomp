# Keyboard and mouse input for mods

## Goal

Let a mod read the keyboard and mouse, and ask Cafe to capture the mouse only while it needs it. Cafe
stays in charge of when the pointer is held.

## Done criteria

1. The pointer is free until a mod asks for it, and again when the mod withdraws the request, the guest
   loses the focus or the title ends. `guestview_test`, `mods_test`.
2. A request that still stands takes effect again when the focus returns. `guestview_test`.
3. A captured mouse reports exact relative motion on Wayland, in the window's process and across the
   child process. Run on a private KWin with simulated input.
4. A free mouse reports its place in the TV picture and still works as the stylus. `display_test`.
5. A key that a mod takes does not press its bound button, and no key or button stays held after the
   focus is lost. `mods_test`, `guestview_test`.
6. Mods built for the older host table still load. `mods_test`.
7. `make test` passes.
8. Aiming feels right with a real mouse. **Manual (user).**

## Chunks

- [x] Mod interface: `runtime/recomp_mod_abi.h`, `runtime/mods.*`
- [x] Window side: `ui/guestview.*`, `ui/mousecapture.*`, `ui/remote.*`
- [x] Docs

## Progress

- Criterion 3 checked on KWin 6 with a title and a mod that logs its input: capture, motion, clicks,
  release and capture again, and Escape. Both processes.
- Criterion 8 confirmed by the user in Minecraft.
- An independent review of the first version found five faults, all fixed with tests except the third, which
  needs a compositor and was checked on KWin with the pointer outside the window: callbacks that use the host table could deadlock, the guest heard the mouse without
  the focus, Wayland counted a capture before the compositor granted it, one mod's request replaced
  another's, and a change of title left keys held and the capture unannounced.
- Not tested: X11, Windows, and other compositors.

## Friction

- `display_test` links the window host without `mods.cpp`, so a new call from the host broke only that link.

## Later

- Bind keys for a mod in Cafe's settings.
- Send the mouse to the title's process only while a mod there listens.
- Keep a mod's input requests back until its init succeeds. Now a mod that fails can hear input for a moment.
- Decide whether the stylus and right-drag aiming should need the focus. They never did, and a check could
  lose the first tap on the GamePad window.
- Text input for a guest's text fields.
