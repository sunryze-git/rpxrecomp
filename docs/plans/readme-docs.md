# README, docs and visuals

**Goal:** a newcomer understands what rpxrecomp is, gets started, and finds the right page, with one visual style.

## Done criteria

1. The README reads in this order: what it is, a picture of Cafe, Quick start, how it works, features, documentation,
   contributing, legal. Implementation detail is behind links.
2. Every page in the docs map has one reader and one job. No fact has two homes. All relative links and anchors resolve.
3. Every diagram uses the shared style, is readable in GitHub's light and dark themes and matches the code.
4. The title table separates what was tried from what was not, with a date and revision for each result.
5. **manual (user):** the rendered pages look right on GitHub.

## Visual style

- Diagrams are SVG, 860 wide, with text of 15 or more. Colors switch with `prefers-color-scheme` inside the file, over an
  opaque page color, so text stays readable where the theme is not detected.
- Blue is recompiled console software, orange is host code, gray is data and build steps.
- No title inside the picture. The heading above it says what it is. Alt text tells the same story.
- Screenshots show invented games only, as a light and dark pair in `<picture>`.

## Docs map

The user agreed to the style and the map on 2026-12-24, and to no pictures of real games for now.

| Page | Change | State |
|---|---|---|
| `limits.md`, `environment.md` | Split from `internals.md` and `runtime.md` | Done |
| `titles.md` | Milestones for each game instead of one status | Done |
| `bench.md` | Takes in `spikes.md` | Done |
| `plans/forced-msaa.md` | Was `msaa-investigation.md` | Done |
| All diagrams | Redrawn in the shared style, stale labels fixed | Done |
| `usage.md` | Split: Cafe's pages and settings for players, and building and the command line for developers | Waits for the first-download scope, which owns "Linux AppImage" |
| `mods.md` | New: writing a mod | Waits for the mod repository scope, which supplies the content |
| `console-behavior.md` | New: console timing and order, with evidence | Done |
| `getting-started.md` | None here | Owned by the first-download scope |

## Later

- Screenshots of games. `CONTRIBUTING.md` rules them out today.
- A script in the repository that redraws the Cafe screenshots.
- A social preview image for the repository.
