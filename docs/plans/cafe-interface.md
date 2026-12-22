# Cafe interface

## Goal

Make Cafe feel like one application from first setup through the in-game menu. Keep navigation stable, give the current game one obvious action, and let the game art carry the color. The approved Light and Dark Library concepts define the visual target.

## Done criteria

1. Replace the tab header with a permanent labeled sidebar while the shell is open. Cafe at top, Library and Storage, divider, Settings and Logs, Quit Cafe anchored at the bottom. No collapse affordance or icon-only mode. Gameplay still uses the full window. Compare captures at 960 by 636 and 760 by 480. Check keyboard traversal and controller actions, including back and restored focus.
2. Match the Library reference. Use a quiet toolbar, square covers with subtle corners, aligned captions, a distinct selection outline and a bottom strip with the title, status, Game settings and one primary Play or Resume action. Keep Stop game distinct from Quit Cafe. Confirm an active game remains controllable when another tile is selected. Verify long names, empty storage, setup, build progress, refusal and retry without obscuring controls.
3. Open Mods from the selected title's Game settings. Remove global Mods navigation. Test two titles with different mods, changing selection and returning to the library. Keep existing capabilities. Sample content and placeholder actions in the concept do not authorize new features.
4. Offer Light and Dark in Appearance, with live accent presets, custom color and hex input. Save the chosen accent independently of mode. Derive readable text, selection, focus and button colors even for white, black and yellow. Target 4.5 to 1 for normal text and 3 to 1 for essential control boundaries. Check switching, persistence and invalid input. Migrate old theme preferences safely. Remove Frostline, glass, wallpaper and obsolete controls. Appearance changes should leave Cafe open.
5. Use neutral solid surfaces. Start Light with #fefefe content, #f4f5f7 sidebar and #1b1d23 ink. Dark uses #1b1c20 content and #151619 sidebar. Default accent #316ee8. Retain subtle Soft corners and existing corner choices. Use the existing shared label metrics. Inspect rendered cap height, icon artwork, spacing and stroke weight together. Keep the Library grid centered. Adjust individual artwork only when needed. Compare both modes at actual size and check 1x, 1.25x, 1.5x and 2x for clipping and jumps.
6. Exercise setup, launch, stop, refusal, restart restoration, settings and Mods. Run make host, make -j4 test and git diff --check. Record failures, skips, captures and remaining manual checks. Physical controller comfort and final visual acceptance are manual (user).

## Chunks

- [ ] Theme.qml, AppearanceSettings.qml, preferences and shared controls. Use frontend-design. Test migration, contrast and persistence with preferences_test and label_test.
- [ ] Shell.qml, Main.qml, Library.qml and Mods.qml. Preserve focus, launch recovery and setup. Extend window_test and run modstore_test.
- [ ] Check all remaining surfaces and dialogs, update usage docs, run the checks above and compare real captures against the concepts. Request independent review on the final commit.

## Progress

Approved by the user. Based on feat/easy-setup at 403ec9ae. Reconcile subsequent setup fixes before final review. Keep local concept images and game art out of Git.

## Friction

The first PNG export exceeded the shell argument limit. Smaller chunks worked.

## Later

No additional features planned.

