# Plan: Frostline theme for the Cafe UI

## Goal

Add Frostline (sunryze-git/frostline, `frostline-design-language.md` and `build/tokens.py`) to the Cafe UI as a fifth theme and the new default: its palette, glass, state fills, edges, focus ring, typeface and wallpaper. The other four themes, the corners setting and the controller-sized metrics (44px controls, current type scale) stay.

## Decisions (agreed with the user, 2026-12-18)

- Frostline is added as a theme, not a replacement. Midnight, Graphite, Moss and Dusk stay. The Square/Soft/Round setting applies to every theme, so Frostline's closed 0/2/3/4px radius scale is not enforced.
- Sizes stay controller-sized. Frostline's 28px desktop controls and 30x18 switches are not used.
- With Frostline selected and nothing running, the manager is glass over the bundled 320x180 Frostline wallpaper (pixelated, cover). While a title runs the glass blurs the game frame as now.

## Mapping

| Cafe token | Frostline value | Source role |
| --- | --- | --- |
| `bg` | `#141824` | canvas |
| `raised` / `raised2` | `#161b26` / `#1c2230` | surface / surface raised |
| `hovered` / `pressed` | white .08 / .13 | state hover / pressed |
| `selected` | accent .20 | state selected |
| `glassTint`, `glassAlpha` | `#0c101a`, 0.80 | frame tier (80% is a floor) |
| `scrim` (toast, popups) | `#121622` at .736 | popup tier |
| `hairline` / `hairlineStrong` | white .10 / .16 | seam / glass edge |
| `ink` / `muted` | `#e8ecf2` / `#cdd4df` | text / text muted |
| `accent` / `accentInk` | `#7fb4d8` / `#0e1420` | accent / accent foreground |
| `danger` / `good` | `#ec9494` / `#8fd0a9` | error / success |
| `controlEdge` | `#7d889f` | border strong |
| glass saturation | boost matching CSS `saturate(1.35)` | all tiers |
| glass top highlight | full-width white .08 line | inset top highlight |
| focus ring | 2px `#7fb4d8` (accent) | keyboard focus |
| font | IBM Plex Sans 400/500/600 (OFL) | UI font |

Per-theme values that the other themes keep at today's numbers become palette fields (`glassAlpha`, `glassSaturation`, `hairline`, `hairlineStrong`, `wallpaper`, `font`), so Midnight and the others render exactly as before.

## Done criteria

1. Appearance > Theme lists Frostline; a fresh settings file starts on Frostline; a saved theme 0 to 3 still loads. Check: `preferences.cpp` default and range, plus a run with an empty `XDG_CONFIG_HOME`.
2. Midnight, Graphite, Moss and Dusk are pixel-identical to `origin/main` at 1280x720 in the Library and Settings pages. Check: `CAFE_UI_SHOT` captures from both builds, compared with `cmp` or an image diff.
3. Frostline shows the wallpaper behind manager glass with no title running, pixelated (no smoothing). Check: capture at 1280x720 and 1024x600; inspect pixel blocks.
4. Body and muted text on Frostline glass hold 4.5:1 over the brightest wallpaper spot and over a pure white game frame. Check: measure sampled pixels from captures (manager over wallpaper; floating menu over white).
5. Frostline uses IBM Plex Sans, loaded from bundled fonts; the other themes keep Fira Sans. Switching theme changes the face, either live or after the restart prompt (whichever Qt supports, verified). Check: capture plus `fc`-independent run (fonts loaded from resources).
6. Square, Soft and Round all lay out correctly with Frostline at 1280x720 and 1024x600. Check: captures. **manual (user)** final look.
7. Floating menu over a running title still blurs the frame with Frostline tint and saturation. **manual (user)**, needs a title.
8. `docs/runtime.md` describes the fonts and the Frostline theme and wallpaper accurately, with license notes; font license text ships next to the fonts.
9. Build passes: `make` for the UI library, and `tests/` that cover `ui/` (preferences) pass.

## Chunks

1. **Tokens and preferences** (inline). `ui/Theme.qml`, `ui/preferences.cpp`: add the Frostline palette and the new per-theme fields, default theme 4, range 0 to 4. Glass and controls read the new fields.
2. **Glass, wallpaper, font** (inline). `ui/Glass.qml` (saturation and highlight from the palette), `ui/Main.qml` (wallpaper item, backdrop switch when not running, manager tint floor), `ui/cafe_ui.cpp` and `ui/CMakeLists.txt` (bundle `ui/images/frostline.png`, IBM Plex Sans TTFs and OFL text, font per theme), `ui/FocusRing.qml` if the ring width differs.
3. **Docs** (inline). `docs/runtime.md` font and theme paragraph.
4. **Captures and contrast** (measurement worker, Sonnet medium). Builds `origin/main` and the branch, runs the virtual KWin recipe with synthetic titles, captures criteria 2 to 6, reports a table and the capture paths.
5. **Review**: fresh-context `gpt-6-luna` via `delegate_task` against these criteria.

## Progress

- 2026-12-18: worktree and plan created. Waiting for "go".

## Friction

- The first pass searched the rpxrecomp repo and the installed KDE theme before finding the Frostline repo at `~/frostline`; the user had to point at it.

## Later

- Record the controller-size deviation in the Frostline repo's `docs/design-guidelines.md` limits section (that checkout has uncommitted work, so not touched here).
