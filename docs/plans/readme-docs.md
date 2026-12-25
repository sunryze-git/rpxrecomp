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

## Docs map (needs the user's agreement)

| Page | Change |
|---|---|
| `getting-started.md` | None here. Another scope owns it |
| `usage.md` | Split: Cafe's pages and settings for players, and building and the command line for developers. The first-download scope owns "Linux AppImage", so split after it lands |
| `titles.md` | Milestones for each title instead of one status |
| `mods.md` | New: writing a mod. The mod repository scope supplies the content |
| `architecture.md` | Stays the entry point to the internals and links the pages below |
| `system.md`, `iosu.md`, `memory.md`, `threading.md`, `audio.md`, `graphics.md` | Stay, with redrawn diagrams |
| `internals.md` | Known limits move to a page of their own |
| `runtime.md` | Split: environment variables become a reference page |
| `spikes.md`, `bench.md` (#220) | One page on measuring titles |
| `msaa-investigation.md` | Moves to an issue or `docs/plans`, since nothing in it is implemented |
| `plans/` | Stays, as working notes, with a line that says so |

## Stale diagram text to fix

- `internals-discovery.svg` says that `emit.rs` writes C, and `memory-process.svg` says "Compiled from C". LLVM IR is the
  default on x86-64 Linux.

## Later

- Screenshots of games, if the user decides to publish any. `CONTRIBUTING.md` rules them out today.
- A script in the repository that redraws the Cafe screenshots.
- A social preview image for the repository.
