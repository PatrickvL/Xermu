# Settings

Press **Ctrl+Comma** (Cmd+Comma on macOS) or **F2**, or use the controller
menu, for the settings. They are saved in `xermu.ini` (see
[where files are kept](getting-started.md#where-xermu-keeps-its-files)).
Over a running title the panel takes the right 65 % of the window, full
height and slightly translucent (85 % opaque), so the picture stays in view; over the library it
fills the window. It pauses a running title while open (not during
[network play](controls.md#network-play)). Esc or B closes it, back to what
was behind.

The panel lists its sections on the left, in four groups, and shows one at
a time:

| Group | Section | What is in it |
|---|---|---|
| Games | **Library** | the folders the library scans |
| | **Patches** | title updates, community game patches |
| Play | **Display** | how the picture is shown on your screen |
| | **Audio** | output device, volume, background sound, speakers, console audio mode |
| | **Input** | controller ports and the devices in them, mouse and stick tuning, bindings, Steel Battalion keys |
| | **Hotkeys** | Xermu's keyboard shortcuts |
| Console | **Console** | what the emulated console tells games: AV pack, video standard and modes, language, game region |
| | **Drives** | DVD drive, fast disc loading, hard disk, hard disk folder |
| | **Dashboard & BIOS** | the dashboard a hard disk gets, your dashboard sources, the BIOS files |
| | **Network** | online play, your console's EEPROM, Insignia |
| Xermu | **Interface** | UI scale, text size, pausing in the background, FPS overlay, log window, logging |
| | **Emulation** | RAM, render scale, push buffer parser, device threads, input recording and replay |

Each setting is a row: its name on the left, its control on the right; a
list (library folders, dashboard sources) spans the width under its
heading. The line at the bottom of the panel explains the setting under the
mouse, or the one the keyboard or controller focus is on, and the section
whose name is pointed at; a long explanation is cut to two lines there
and shown whole when you point at it (with the keyboard or a controller it
is shown whole). A narrow panel (a large UI scale over a running title)
offers the sections in a dropdown above the settings instead of the list. The panel works without a mouse: the arrow keys or the
D-pad move the focus (shown by an amber frame) between the section list and
the settings, Enter or A picks, and Ctrl+PageUp / Ctrl+PageDown or the
shoulder buttons step through the sections. `--settings-tab <section>` opens
the panel at a section (`--settings-tab dashboard`).

## When a setting takes effect

Every setting belongs to one of these classes:

| Class | Settings | Takes effect |
|---|---|---|
| **At once** | library folders, AV pack, presentation, audio output, volume, mute, speakers, audio in the background, UI scale, FPS overlay, pause in the background, log window and level, controller ports, input bindings and tuning, hotkeys | immediately, also while a title runs |
| **After a title restart** | RAM, push buffer parser, device threads, record controller input, DVD drive, hard disk, hard disk folder, video standard, PAL 60 Hz, video modes, override EEPROM, fast disc loading, language, game region, console audio mode, online (NAT), title updates, EEPROM, EEPROM key, MAC address, certificate key from BIOS | when a title starts; while a title runs such a setting's name ends in \* ("\* applies after the title restarts" under the section), one changed since the title started reads "changed: applies after restart", and a banner lists the pending ones with **Restart now** |
| **When Xermu starts** | render scale | at the next start of Xermu |

Fast disc loading is also **held fair**: during network play it keeps the
console's behaviour and is read-only, whatever the setting says (see
[fair play](#fair-play-online)). Your own choice stays in the settings file
and is back once network play ends.

Changing the AV pack while a title runs is a cable swap: the title keeps its
video mode until it restarts.

## Settings for one game

A game can have settings of its own, kept apart from those of all games.
Right-click a title in the library and choose **Game settings...** (the
title's ID must be known: a title in an archive has it after its first
start), or open the settings while a title runs. The top of the panel then
reads **Settings for: All games / This game: <title>**:

- **This game**: a change applies to this game only. Xermu writes it to
  `profiles/<title ID>.ini` next to `xermu.ini` (the same format), which
  holds only what differs from the settings for all games; setting a value
  back to the all-games one removes it from the file. Lines Xermu does not
  use there (your own edits, keys of a newer Xermu) are kept when it
  writes the file. Settings that cannot
  differ per game read "all games", and a change to them applies to every
  game.
- **All games**: the panel shows and changes the settings for all games.

A setting with a value of its own for the game reads "this game" (or "set
for this game") under its name, with **Use all games** to drop that value.
The game's settings apply when it starts and are gone when it stops;
the "after a title restart" ones need a restart, as always. When a title
starts another XBE (a dashboard starting a game), the console stays as it
is, as a real one does: the new XBE's presentation, volume, bindings and
tuning apply at once, and its console settings (the AV pack too) read
"applies when this game is started directly". **Restart** starts the title
you started, as a power cycle does, so only changes to that title's
settings are listed as pending a restart. An XBE without a title ID has no
game settings.

The AV pack is the console's cable: it changes while a title runs only
when you change it yourself (or pick **Use all games** for it) and the
console has the value that was in effect. After a relaunch that is the AV
pack of the title you started (or of all games), the one **Restart**
starts with; a value set for the relaunched title waits for its own start,
as its other console settings do. Otherwise the new value waits for a
restart.

| Can differ per game | Cannot (and why) |
|---|---|
| Console: RAM, console board, video encoder, AV pack, video standard, PAL 60 Hz, video modes, override EEPROM, language, game region, console audio mode, fast disc loading | Drives, hard disk, dashboards, BIOS files, EEPROM: one console's files, for every game |
| Push buffer parser | Network and title updates: whether the network is on is one choice, not a game's |
| Display (presentation) | Render scale: read when Xermu starts |
| Volume, mute, speakers | Device threads, input recording: emulator internals and a test tool |
| Input bindings, mouse and stick tuning, Steel Battalion keys | Controller ports and the devices in them: they follow the devices plugged in; hotkeys, the interface, logging, the audio output device |

While the network is on, or during network play, only a game's
presentation and volume settings apply; the rest come from the settings for
all games, and [fast disc loading](#fair-play-online) stays off as always.
The console keeps its AV pack; the all-games one waits for a restart.
A game's other values are kept, marked "off while online", and cannot be
changed for the game until the network is off.

Xermu also reads a `profiles` folder in its `data` folder (same file names)
below your own game settings, for settings shipped with Xermu. Xermu ships
none yet.

The layering, the files and the online rule are covered by `test_frontend`.
A scripted UI run (2027-01-01, HLE, a homebrew XBE) tried the switch, a
per-game AV pack (written to the game's file, not to `xermu.ini`, and in
effect at the next start), and **Use all games** (the file removed).
Another (same date) had the homebrew XBE start the dashboard, whose own
settings held an AV pack and a volume: the volume applied; the AV pack
stayed the console's, read "applies when this game is started directly"
with no restart banner, and stayed so with network play turned on and off;
**Restart** started the homebrew XBE with the all-games AV pack. With no
AV pack of the dashboard's own, one set for it while it ran kept the
console's cable and read the same.

## Library

**Library folders**: the folders the library scans for titles. A folder
that is no longer there is marked "(not found)"; a long path is shortened in
the middle, and the whole path shows when you point at it.

**Title names**: names for the library from community databases, looked up
by each title's ID: [xdb](https://github.com/xemu-project/xdb) (names,
releases' regions and editions) and
[GameDB-XBOX](https://github.com/niemasd/GameDB-XBOX) (serials, regions,
release dates). Xermu includes none of their data: **Fetch** downloads a
source over HTTPS (curl) into the `titledb` folder beside the patch folder,
and nothing is downloaded until you press it. **Update** fetches only what
changed (xdb's files are checked against their git hashes; a failed file
keeps its old copy and is fetched again on the next Update). Pointing at a
title in the library shows its serial, region, release date and editions,
and the publisher named by its title ID's two-letter code (a table built
into Xermu, from XboxDevWiki; shown also for titles the databases do not
know; not yet checked on screen). A title the databases do not know keeps
its XBE's name.

## Display

- **Presentation**: how the console's picture is shown on your screen; the
  game never sees it, so it is allowed in online play.
  - *Faithful* (default): the right display aspect and pixel shape, no
    cropping, sharp scaling.
  - *Authentic*: Faithful plus the look of the AV pack's cable and a CRT
    television.
  - *Custom*: the settings on three pages below it: **Picture** (monitor,
    aspect, pixel aspect, overscan, scaling), **Signal** (cable, softness,
    luma, chroma, flicker, interlace, video levels) and **CRT** (colour
    space, gamma, scanlines, mask, bloom, curvature, vignette); **Reset to
    Faithful** beside the preset sets them back.

  The Authentic and Custom effects, and the game's own flicker filter, are
  **not applied yet**: for now every preset shows the picture without them.

## Audio

- **Output device**, **Volume**, **Mute**.
- **In the background**: the sound while Xermu's window has no focus or is
  minimised: keep, lower (to a quarter) or mute (the default).
- **Speakers**: Stereo or 5.1. 5.1 is offered only when the output device
  has six channels; whatever the console audio mode, the title is heard
  (5.1 mixes are downmixed for stereo speakers). 5.1 output has been checked
  headless, not yet on a real 5.1 device.
- **Console audio mode**: the console's Stereo / Surround / Dolby Digital
  setting, which titles read. The console's surround encoder needs data
  Xermu does not have, so with Surround or Dolby Digital Xermu plays the
  title's own 5.1 mix instead.

## Input and Hotkeys

Input has three pages: **Ports** (what feeds each controller port, the
device in each port, and the mouse and stick tuning), **Bindings** (with
what controller 1 sends right now) and **Steel Battalion** (the keys of
that controller's panel buttons). A port's device applies when the title
starts; `XERMU_PORT_DEVICES` overrides it. See
[Controls](controls.md#other-devices-in-a-controller-port).

## Interface

- **UI scale** (Auto follows the display, at least 150 % on a Steam Deck)
  and **Text size**.
- **Pause in the background** (on by default): the title pauses while
  Xermu's window has no focus or is minimised, never during network play.
- **FPS overlay** and **Log window** (also in the View menu).
- **Log level** and **Log file**: see [Logging](faq.md#logging).

## Console

What the emulated console reports to games.

- **AV pack**: the cable in the console's AV port (HDTV component,
  composite, S-Video, RF, SCART, VGA, none). The kernel offers video modes by
  it: 480p, 720p and 1080i only with HDTV (480p also with VGA).
- **Video standard**: NTSC-M (North America), NTSC-J (Japan), PAL-I
  (Europe), PAL-M (Brazil). Auto takes the imported EEPROM's, else NTSC-M.
  This is not the game region. **PAL 60 Hz** (shown with PAL-I) lets PAL
  games that offer it run at 60 Hz. (50 Hz PAL timing is unit-tested; a
  576-line title has not been tried yet.)
- **Video modes**: the dashboard's 480p / 720p / 1080i / widescreen choices.
  A choice saved in the EEPROM by a dashboard wins, unless **Override
  EEPROM** is on. `xermu_capture --video-modes` (and `--video-override`)
  does the same.
- **Language**: the console language; titles that offer it show their text
  in it.
- **Game region: follows the title** (off by default, HLE boots only): a
  console has one region and never switches; with this on, a title that
  does not allow the console's region is told one it allows.

## Drives

- **DVD drive**: a disc image kept in the emulated drive for the guest-kernel
  and BIOS boot modes. HLE boots use the title's own folder or image.
- **Fast disc loading (inaccurate)**: skips the disc and hard-disk transfer
  time, so games load faster than on a console; timing-sensitive behaviour
  may differ. Never used while the network is connected.
- **Hard disk** (BIOS boot mode): *Persistent disk (qcow2)* (the default)
  keeps `retail_disk.qcow2` in the hard disk folder, made and formatted on
  first boot; the file grows only as the guest writes. *Persistent disk
  (raw)* keeps `retail_disk.img` instead. *In memory* gives a fresh disk each
  run; *Image file* uses a raw or qcow2 image you choose, written in place
  (also in the guest-kernel boot mode). A `retail_disk.img` from an older
  Xermu stays in use while there is no `retail_disk.qcow2`; nothing is
  converted or removed.
- **Hard disk folder**: where the HLE's partition folders and the persistent
  disks are kept (empty: the per-user default shown in the field).

## Dashboard & BIOS

- **Dashboard**: the one a hard disk without a dashboard gets (default: the
  highest version found). Titles that restart the console into the dashboard
  need one. No dashboard comes with Xermu.
- **Dashboard sources**: folders or archives that hold console dashboards;
  the list shows the versions found in each.
- **BIOS files**: **Set up BIOS files...** opens the guided dialog for the
  BIOS image, MCPX boot ROM and 2BL key a BIOS start uses. **Use found
  files without asking**: a BIOS start uses copies it finds in your folders
  and other emulators' folders without asking first.

## Emulation

- **RAM**: 64 MB as a retail console, 128 MB as a development kit, 256 MB as
  an upgraded unit (titles flagged for 64 MB still see 64 MB).
- **Render scale**: internal resolution of the render targets. Not visible
  yet: the picture is shown at the console's resolution (upscaling is
  planned).
- **Push buffer parser**: where the GPU's command stream is parsed. Auto
  (the default) measures the CPU and the GPU on the running title and keeps
  the faster; both give the same picture.
- **Device threads**: run the GPU's renderer on its own thread (the
  default). Off is slower and fully deterministic, for debugging.
- **Record controller input**: write controller 1's input to a script the
  headless capture tool replays (device threads are then off); see
  [Recording controller input](controls.md#recording-controller-input).
- **Record to a file**, **Replay a recording**: the next title start records
  to a file you choose, or replays a recording into controller 1 (once; as
  the running bar's Input menu does); see
  [Replaying a recording](controls.md#replaying-a-recording).

Save states have no setting: the running bar's State menu and Shift+F4 /
F4 (Settings > Hotkeys) save and load them; see
[Save states](controls.md#save-states). A save or load that goes through
keeps **Device threads** as set here.

## Game patches

Community patches (widescreen, 720p, 480p and others, in the .JMP, IPS and
BPS formats) can be applied to a title's XBE as it loads; the file on disk
is never changed. Xermu ships no patch data, because no source states a
licence. **Settings → Patches → Sources** fetches a known source (with git, when it is
installed) or imports a folder or archive you downloaded, and lists each
source with its licence status. To turn patches on for one title,
right-click it in the library and choose **Game patches...** (gamepad: X):
the window checks each patch against the title's XBE and shows its notes,
author, source and licence. **Settings → Patches → How they apply** sets
each category (Widescreen, HD resolution, Frame rate, Bug fixes,
Translations) to **Use automatically** (every game that has such a patch
gets it) or **Only for games I pick**; Cheats & trainers and Other are
always picked per game. By default only Bug fixes apply automatically;
widescreen and HD resolution patches apply only to the games you pick
(16087b44).

ETM trainers (Cheats & trainers) can be fetched the same way; one turned on
for a game runs before the game starts, under HLE and the open kernel (see
[tools/patches/README.md](../../tools/patches/README.md#trainers-etm)).

Nothing is applied before you fetch or import a source, and a patch applies
only to the XBE it was made for (an IPS patch, which checks nothing, only
when picked for the game). While the network is on, only Widescreen and HD
resolution patches stay on; the others are off (see
[fair play](#fair-play-online)). Every kernel gets them. The on-screen effect
of the patches has not been tested yet. Details and the command-line tool:
[tools/patches/README.md](../../tools/patches/README.md).

## Network and online play

The emulated Ethernet port has no cable by default. **Settings → Network →
Online (NAT)** connects it through a network address translator inside
Xermu, like a console behind a home router: the console gets an address by
DHCP, looks names up through your computer's resolver, and reaches the
internet over UDP and TCP (connections it opens). Xbox Live, and so
[Insignia](https://insignia.live/), which revives it, runs over UDP.
Connections into the console and system link to other consoles are not
supported yet. While a title runs, the Network section's **Connection** page
shows the mode (NAT, or a bridge to a tap device), the link, the DHCP lease,
DNS answers (a bridge: the frames each way), the last network error and the
console's MAC address; the FPS overlay (F3) has a short form of it.

System link over a bridge (`XERMU_NET=tap:NAME`, a tap device you set up:
[xbox-machine.md](../design/xbox-machine.md)) has no setting yet; the
Connection page's **Bridge (tap)** row says whether the environment turned
it on, and on Windows and macOS that it is not available (Linux only so
far). Started there anyway, the status says the bridge is down and why.

The console's **MAC address** (Connection page) is made at random when
Xermu first starts and kept in its settings file (`mac` under `[network]`
in `xermu.ini`), so that Xermu on two computers on one network do not
collide once they share a network segment. It belongs to the settings
file, not to one running Xermu: the settings file is per user account
(`%APPDATA%\Xermu\Xermu\xermu.ini` on Windows, the same for a portable
copy), so two Xermus started on one computer by one user share the MAC.
Give the second one its own: start it with `--config other.ini` (its own
settings file, where it makes its own MAC), or set `XERMU_MAC` for it
(`XERMU_MAC` wins over the settings; the log says which was used). It is a locally
administered unicast address (the first byte is `x2`, `x6`, `xA` or `xE`)
rather than one under Microsoft's prefix `00:50:F2`: the kernel hands the
EEPROM's address to the title as it is, and the title's network code
programs the network chip with it; no check of the maker's part is known.
Should a title want Microsoft's prefix, type such an address. Type another
one (six hex pairs; the first byte even: not a multicast address) or press
**New random**; it applies when a title starts. An imported EEPROM keeps
its console's own MAC. `xermu_capture` and the tests keep the fixed
built-in address (`00:50:F2:00:00:01`), so their runs stay the same;
`XERMU_MAC` sets one for them. A controller recording's replay line
carries the MAC the title started with (and the certificate-key switch,
when on), so its `xermu_capture` replay starts the same console.

Online services identify a console by the serial number, MAC address and
online key in its EEPROM, set on the Network section's **EEPROM** page. To
use Insignia:

1. Import **your own console's** EEPROM dump (256 bytes) under **EEPROM**:
   browse, or drop the file on the window. Xermu recognises a dump by its
   size and checksum and shows its serial number, MAC and checksums.
2. Signing up also needs that console's hard disk, as with other emulators.
   Its HDD key is decrypted only if you also give your own BIOS's EEPROM key
   (**EEPROM key**, optional).
3. Follow Insignia's own instructions to sign up. No credentials are entered
   in Xermu, no EEPROMs, keys or accounts ship with it, and the online key
   is never written to the log.

**Certificate key from BIOS** (EEPROM page, off by default): titles derive
their system-link key and their save-signature keys from the console's
certificate key. Without a key file Xermu uses a zero key, which matches
no console: copies of Xermu can play system link with one another, not
with consoles. Turned on, Xermu takes the key from your own BIOS (the one
it found, with its MCPX 1.0 ROM), read on your computer only and never
stored or sent. It is a choice because it changes every title's keys:
saves made with the other key may not load (a title may call them
damaged), so turn it on before making saves you want to keep, or leave
it. Applies when a title starts.

### Fair play online

Everyone in an online game must run the same game logic at the same speed.
A game patched to run faster (a 60 or 120 FPS unlock, a tick-rate or physics
patch), or a machine running faster than real time, moves in steps the other
players' unmodified games cannot follow: its players seem to teleport. So,
while the network is connected:

- **Games run unmodified, at real-time speed.** The console's clocks (the
  733 MHz CPU clock, the 59.94 Hz vertical blank, kernel time) never run
  ahead of the wall clock. Xermu does this in the frontend at all times,
  online or not.
- **Fast disc loading is off.**
- **Anything that changes game code, game logic or speed** (patches, cheats,
  frame-rate unlocks, fast-forward, overclocking) is refused online: game
  patches other than widescreen and HD resolution, and trainers, are off
  while the network is on. Fast-forward and overclocking do not exist in
  Xermu yet; when they are added, each must pass the same online check.
- **Presentation-only options stay available**: the presentation presets
  now, and upscaling, anti-aliasing and filtering when they arrive.
- **Widescreen and HD resolution patches** count as presentation and stay
  on online. Field-of-view patches fall in the Other category and are off
  online; planned texture or mesh replacement packs will be off online too.
- A title whose XBE does not match its own digests (a modified game) gets a
  warning when it goes online.

### Title updates

When a title signs in and is told to update, it downloads the update to the
hard disk and from then on runs it instead of the disc. **By default Xermu
keeps updates out**: the title finds no update on the disk, an installer
finds no room for it, and a relaunch into an update starts the disc version
instead, with a notice. Nothing on the disk is deleted. **Settings →
Patches → Title updates:
Allow** lets titles update as on a console; online services may refuse
sign-in to titles that need an update.

## Command line and environment

Most settings can also be set for one run: see the options and environment
variables in [building.md](../design/building.md#environment-variables).
An environment variable wins over the setting, and the panel says so
("set by XERMU_..." beside the setting).
