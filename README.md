# Xermu website

The static site for [Xermu](https://github.com/PatrickvL/Xermu), published at
<https://patrickvl.github.io/Xermu/> by GitHub Pages from this branch (folder `/`).
The branch holds only the site and shares no history with `main`.

Preview locally by opening `index.html`, or `python3 -m http.server`.

## assets/titles.json

The title list, for people and for compatibility databases that import it. Schema 1:

- `schema`, `updated` (YYYY-MM-DD), `source`; `states` and `fields` describe the values below.
- `titles[]`: `title`; `title_id` (from the game's default.xbe certificate, 8 hex digits, or null);
  `state` (the best state over all results); `hle`, `oxkrnl`, `note`, `image` (gallery text and screenshot);
  `results[]`, one per test run and host, newest first.
- `results[]`: `state`; `date` (of the run); `xermu` (the build tested: `git-` + short commit, a release tag
  such as `v0.1.0-preview.1` once releases exist); `kernel` (`hle` or `oxkrnl`); `host` (`os`, `cpu`, `gpu`,
  `driver`); `speed` (emulated time / wall time, only where measured) with `speed_basis`; `note`.
- Unknown values are null: a date or build that was not recorded is left out rather than guessed.
- States: `in-game` = reaches gameplay in a test run, not that the title can be played through;
  `further` = past the menus to a 3D or loading scene without confirmed gameplay; `intro`; `menu`; `boots`.

Results differ between hosts (Linux with Mesa, Windows with Intel's driver), so each host's run is listed.
