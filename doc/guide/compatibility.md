# Compatibility

Xermu is a work in progress. This page lists only what has been shown to
work; anything else has not been tried or does not work yet.

## Host platforms

Titles run only on x86-64 computers, because Xermu's CPU emulation generates
x86-64 code.

| Host | What has been shown |
|---|---|
| Linux x86-64 | The development platform, where titles are run and tested. CI builds on Ubuntu 24.04. |
| SteamOS / Steam Deck | The AppImage's dependency check has been tested. Gaming Mode support is written but **not yet tried on a Deck**. |
| Windows x64 | CI builds with MSVC and runs the tests on Windows Server 2022, and runs the tests of a MinGW build under Wine. |
| FreeBSD 14 amd64 | CI builds it, frontend included, and runs the tests. The frontend is untested on real hardware. |
| macOS (Intel, or Apple silicon through Rosetta 2) | CI runs the tests on macOS 15 and starts the packaged app. **No title has been run on a Mac yet.** |
| Linux ARM64 | Builds and runs the tests that need no guest code. No titles: a native ARM64 CPU backend is planned, not started. |

## Titles

Titles are tested headless, with scripted controller input, mostly in HLE
mode (the default). In those runs the titles below reach gameplay with
graphics and sound:

| Title | Shown in HLE mode |
|---|---|
| AMF Xtreme Bowling 2006 | practice game, bowling |
| Blowout | first mission |
| Crazy Taxi 3: High Roller | driving |
| Gauntlet: Dark Legacy | the Tower hub |
| Gunvalkyrie | a mission |
| Halo: Combat Evolved | the training level, after the opening cutscene |
| Kabuki Warriors | first fight |
| Midtown Madness 3 | driving |
| Namco Museum 50th Anniversary | Pac-Man |
| Rayman Arena | a race |
| Smashing Drive | driving |
| The Elder Scrolls III: Morrowind | in-game on the prison ship |
| The Simpsons: Road Rage | driving |
| Turok: Evolution | first-person gameplay |
| Ultra Bust-A-Move | first round |
| Zapper: One Wicked Cricket | first level |

Further, but not yet in-game: Jet Set Radio Future plays its in-engine
opening in the GG's Garage, AMF Bowling 2004 plays its intro movie,
Pure Pinball reaches its title screen, and Half-Life 2 plays its intro
movies and loads up to its relaunch into the game.

Under Xermu's own guest kernel (oxkrnl), in captures of 2026-12-01, Halo
reaches its first level and Blowout its mission select
([oxkrnl.md](../design/oxkrnl.md#games-under-the-kernel)); Smashing Drive
reaches its title screen.

**Known issues**: many titles run below real-time speed (Gauntlet: Dark
Legacy in-game, for example); speed is a main focus of current work. "Reaches
gameplay" means the scripted run got there, not that the title can be
played through.

Many XDK samples render correctly; the graphics are checked against images
captured on a console (see [nv2a-renderer.md](../design/nv2a-renderer.md#checking-accuracy)).
