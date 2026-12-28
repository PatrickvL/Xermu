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
| macOS (Intel, or Apple silicon through Rosetta 2) | CI ran the tests on macOS 15 and started the packaged app until 2026-12-07, when the macOS CI jobs were switched off (the hosted runners kept failing); the release workflow still builds the package. **No title has been run on a Mac yet.** |
| Linux ARM64 | Builds and runs the tests that need no guest code. No titles: a native ARM64 CPU backend is planned, not started. |

## Titles

Titles are tested headless, with scripted controller input, mostly in HLE
mode (the default). In those runs the titles below reach gameplay:

| Title | Shown in HLE mode |
|---|---|
| AMF Bowling 2004 | a bowler on the lane |
| AMF Xtreme Bowling 2006 | practice game, bowling |
| Bass Trophy Fishing 2007 | a boat on the lake |
| Black | a city street mission |
| Blowout | first mission |
| Burnout Revenge | a Traffic Attack race |
| Crazy Taxi 3: High Roller | driving |
| Doom 3 | the Mars City departure lounge |
| Ford Racing 2 | a driving-skills race |
| Future Tactics: The Uprising | a battle, in the frontend \* |
| Fuzion Frenzy | a minigame |
| Gauntlet: Dark Legacy | the Tower hub |
| Grand Theft Auto III | in-game at Callahan Bridge, after the intro \*\* |
| Grooverider: Slot Car Thunder | a race |
| Gunvalkyrie | a mission |
| Half-Life 2 | Point Insertion |
| Halo: Combat Evolved | the training level, after the opening cutscene |
| IHRA Drag Racing 2004 | a car at the tree |
| Intellivision Lives! | a game of backgammon, in the frontend \* |
| Kabuki Warriors | first fight |
| Midtown Madness 3 | driving |
| Mojo! | gameplay |
| Namco Museum 50th Anniversary | Pac-Man |
| Otogi: Myth of Demons | the first stage |
| Panzer Dragoon Orta | in-game, after the menu \*\* |
| Pure Pinball | the Excessive Speed table |
| Rayman Arena | a race |
| Smashing Drive | driving |
| The Elder Scrolls III: Morrowind | in-game on the prison ship |
| The Simpsons: Road Rage | driving |
| Turok: Evolution | first-person gameplay |
| Ultra Bust-A-Move | first round |
| Zapper: One Wicked Cricket | first level |

\* Seen in the frontend, in play recorded with **Record controller input**
(2026-12-13); not yet in a headless run, and sound not checked.
\*\* As tested for the fix that got it there (GTA III: a9dc6da1; Panzer
Dragoon Orta: 8948f07d).

Further, but not yet in-game: Jet Set Radio Future plays its in-engine
opening in the GG's Garage, Galleon plays its in-engine opening and shows
its loading screen, and Conker: Live & Reloaded reaches its loading screen.

Under Xermu's own guest kernel (oxkrnl), in captures of 2026-12-14, Halo
reaches its first level (the training diagnostic on the Pillar of Autumn)
and Fuzion Frenzy plays a minigame; in captures of 2026-12-01 Blowout
reaches its mission select ([oxkrnl.md](../design/oxkrnl.md#games-under-the-kernel))
and Smashing Drive its title screen. Sound was not checked in these runs.

**Known issues**: many titles run below real-time speed (in measurements of
2026-12-28 on main ce4c76b9, Ford Racing 2 ran at 0.91x and Jet Set Radio
Future with its 720p patch at 0.64x; see
[status.md](../design/status.md#speed)); speed is a main focus of current
work. "Reaches
gameplay" means the scripted run got there, not that the title can be
played through.

Many XDK samples render correctly; the graphics are checked against images
captured on a console (see [nv2a-renderer.md](../design/nv2a-renderer.md#checking-accuracy)).
