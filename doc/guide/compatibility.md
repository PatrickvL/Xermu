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
| Windows x64 | CI builds with MSVC and runs the tests on Windows Server 2022, and runs the tests of a MinGW build under Wine. Titles are also run on a Windows 11 laptop (see [Titles](#titles)). |
| FreeBSD 14 amd64 | CI builds it, frontend included, and runs the tests. The frontend is untested on real hardware. |
| macOS (Intel, or Apple silicon through Rosetta 2) | CI ran the tests on macOS 15 and started the packaged app until 2026-12-07, when the macOS CI jobs were switched off (the hosted runners kept failing); the release workflow still builds the package. **No title has been run on a Mac yet.** |
| Linux ARM64 | Builds and runs the tests that need no guest code. No titles: a native ARM64 CPU backend is planned, not started. |

## Titles

Titles are tested headless, with scripted controller input, mostly in HLE
mode (the default). In those runs the titles below reach gameplay:

| Title | Shown in HLE mode |
|---|---|
| 187 Ride or Die | a race § |
| Airforce Delta Storm | in flight, with the HUD † |
| AMF Bowling 2004 | a bowler on the lane |
| AMF Xtreme Bowling 2006 | practice game, bowling |
| Bass Pro Shops: Trophy Fishing 2007 | a boat on the lake |
| Bass Pro Shops: Trophy Hunter 2007 | a hunt § |
| Beyond Good & Evil | Jade against the DomZ § |
| Black | a city street mission |
| Blowout | first mission |
| Burnout Revenge | a Traffic Attack race |
| Codename: Kids Next Door | virtual training, with the HUD † |
| Cold War | in-game, third person † |
| Crazy Taxi 3: High Roller | driving |
| Doom 3 | the Mars City departure lounge |
| Fable | the young hero in Oakvale ◊ |
| Far Cry Instincts | swimming with the HUD, after the boat sequence ¶ |
| Ford Mustang Racing | a race § |
| Ford Racing 2 | a driving-skills race |
| Full Spectrum Warrior: Ten Hammers | a squad in the field † |
| Furious Karting | a race ¶ |
| Future Tactics: The Uprising | a battle, in the frontend \* |
| Fuzion Frenzy | a minigame |
| Galleon | the Rhama tutorial ◊ |
| Gauntlet: Dark Legacy | the Tower hub |
| Grand Theft Auto III | in-game at Callahan Bridge, after the intro \*\* |
| Grand Theft Auto: San Andreas | on foot in Jefferson † |
| Grand Theft Auto: Vice City | on foot, with the HUD † |
| Grooverider: Slot Car Thunder | a race |
| Gunvalkyrie | a mission |
| Half-Life 2 | the train at Point Insertion ◊ |
| Halo: Combat Evolved | the training level, after the opening cutscene |
| IHRA Drag Racing 2004 | a car at the tree |
| Intellivision Lives! | a game of backgammon, in the frontend \* |
| Jet Set Radio Future | the GG's Garage ‡ |
| Jurassic Park: Operation Genesis | the park view § |
| Kabuki Warriors | first fight |
| MechAssault | the first mission † |
| Midtown Madness 3 | driving |
| Mojo! | gameplay |
| MotoGP 3 | a Quick Race ¶ |
| Namco Museum 50th Anniversary | Pac-Man |
| Need for Speed: Underground 2 | a race † |
| Otogi: Myth of Demons | the first stage |
| Panzer Dragoon Orta | in-game, after the menu \*\* |
| Phantasy Star Online Episode I & II | on Pioneer 2 ◊ †† |
| Prince of Persia: The Sands of Time | the Prince under control, after the prologue ¶ |
| Pure Pinball | the Excessive Speed table |
| Rayman Arena | a race |
| Smashing Drive | driving |
| Spyro: A Hero's Tail | Spyro in the first hub ¶ |
| Strike Force Bowling | the first ball rolled ¶ |
| Super Bubble Pop | gameplay § |
| Taz: Wanted | the first tutorial † |
| The Elder Scrolls III: Morrowind Game of the Year Edition | in-game on the prison ship |
| The Italian Job | driving † |
| The Simpsons: Road Rage | driving |
| Total Immersion Racing | a race † |
| Turok: Evolution | first-person gameplay |
| Ultra Bust-A-Move | first round |
| Unreal Championship | a match § |
| Xbox Live Arcade | Ms. Pac-Man † |
| Zapper: One Wicked Cricket | first level |

\* Seen in the frontend, in play recorded with **Record controller input**
(2026-12-13); not yet in a headless run, and sound not checked.
\*\* As tested for the fix that got it there (GTA III: a9dc6da1; Panzer
Dragoon Orta: 8948f07d).
† In a run of 2026-12-30 on main 826fae1b (Cold War on 6562b405, the fix
that got it there).
‡ Gameplay from 76 guest seconds, in a run of 2026-12-28 on main ce4c76b9.
§ With an input route written for the title, in runs of 2026-12-30 on main
f828f7b8 (Beyond Good & Evil: 62d950f9).
¶ In runs of 2027-01-01 on main 6578e574, with an input route written for
the title (MotoGP 3: scripted Start/A presses).
◊ In runs of 2027-01-01 on main 99c6b5e3, with an input route written for
the title.
†† This image's XBE is patched to offer a default gamertag; an unpatched
image may need an account on the HDD (untested).

Further, but not yet in-game: Conker: Live & Reloaded reaches its
loading screen. In a run of 2027-01-01 on main 6578e574, Steel Battalion:
Line of Contact shows its title screen, then asks for the Steel Battalion
controller, which Xermu does not emulate yet.

Results differ between hosts. On a Windows 11 laptop (Core i7-1370P, Iris
Xe), in HLE runs of 2026-12-30 on main ef406dea, 18 of the titles above
reach gameplay as on Linux; Half-Life 2 and Galleon stop at a 3D scene
with a loading bar, Fuzion Frenzy and Zapper at their menus (no input
route yet), and IHRA Drag Racing 2004 at its setup dialog. In runs of
2026-12-31 on d86a86d5, Doom 3 reaches the departure lounge, Otogi a save
prompt and Conker its main menu. Further titles, in runs of 2026-12-30
whose build was not recorded: Matt Hoffman's Pro BMX 2 and Dead or Alive 3
reach gameplay, Splinter Cell: Double Agent the first mission's loading
screen, Halo 2 its intro (with rendering problems) and the Halo 2
Multiplayer Map Pack its disc menu. The per-run results, with host, date
and build, are in the site's
[titles.json](https://patrickvl.github.io/Xermu/assets/titles.json).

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
