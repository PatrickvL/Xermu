# Releases and updates (plan)

Status: **planned, not started.** Labelled preview builds may be published
before the release bar is reached, as pre-release tags (for example
`v0.1.0-preview.1`) with notes that list only tested results. A full release
for end users waits for the project's release bar: faster than real hardware
and fully accurate, so that every title works out of the box. The update
check below is not built or tested yet; this note records how it would
work.

## What exists

- The `Release` workflow (`.github/workflows/release.yml`) builds a Linux
  `.tar.gz` and AppImage, a Windows `.zip` and a macOS `.dmg` (see
  [building.md](building.md#packages)). Pushing a tag `v*` attaches them to a
  draft GitHub Release.
- Versions are Semantic Versioning tags, `vMAJOR.MINOR.PATCH[-pre]`; the
  workflow and the macOS bundle version read them.
- Settings and user data live outside the program folder, so replacing the
  program leaves them alone.

## Versioning and branches

No new scheme is needed.

- A release is a tag on a CI-green commit of `main`; `main` keeps
  fast-forwarding as it does now.
- Pre-release tags (for example `v0.9.0-beta.1`) let testers update without
  marking a final release.
- A short-lived `release/x.y` branch is made only if a fix has to reach an
  older release after `main` has moved on: cherry-pick the fix, tag
  `x.y.1`. That is worth it only once people use older releases.
- Per release: short release notes and a check of the packages on each OS.

## Update check

How a copy of Xermu finds a newer version: GitHub's "latest release" API.
Unauthenticated requests are limited to 60 per hour per address, which is
enough for a check at start-up or once a day.

| OS | Package | Update path |
|---|---|---|
| Linux | AppImage | AppImage's built-in delta updates (zsync): only changed blocks are fetched, then the file is replaced. The `.tar.gz` only shows "a new version is available". A Flathub Flatpak would update itself. |
| Windows | `.zip` | Download the new package; a small helper replaces the files after Xermu exits (a running `.exe` cannot overwrite itself) and starts it again. An installer (MSI/MSIX) could take this over. |
| macOS | `.dmg` | Usually Sparkle with an update feed. Without Apple code signing and notarisation, Gatekeeper warns about or blocks the updated app, so smooth updates need a developer certificate. |

Requirements on every OS:

- **Signed updates.** Each release carries a signature (for example
  minisign) that Xermu checks before installing anything, so that a
  compromised account or download path cannot push code to users.
- **Privacy.** The check contacts GitHub, so it is a setting ("check
  automatically", "ask first", off) with a manual "Check now".

## Tools to evaluate

| Need | Candidate | Notes |
|---|---|---|
| Installers and auto-update on all three OSes | Velopack | One tool (`vpk`) makes installers, delta updates and self-updating portable packages for Windows, macOS and Linux, and lists C++ among its languages. Its core is Rust/C#; the maturity of its C++ integration is unverified and needs a trial first. |
| Native updaters per OS | Sparkle (macOS), WinSparkle (Windows), AppImageUpdate (Linux) | Mature, but three integrations to maintain. |
| Changelog and version from commits | release-please, semantic-release | Both expect Conventional Commits; Xermu's commit subjects use another style, so they are not a good fit. |

The cheapest route when the bar is reached: try Velopack on all three OSes,
publish the draft Release the workflow already makes, and add the signature
step.
