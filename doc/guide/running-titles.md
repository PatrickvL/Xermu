# Running titles

## What to open

Xermu starts a title from any of these, opened from the library, dropped on
the window, or named on the command line:

| What | Notes |
|---|---|
| **A game folder** (its `default.xbe`) | The folder that holds the XBE is the title's DVD (D:). Use the complete, extracted folder, with all the game's files next to the XBE as on the disc. A lone `.xbe` copied elsewhere starts but cannot find its data. |
| **An Xbox disc image** (`.iso`, `.xiso`: an XISO or a full disc dump) | Starts the `default.xbe` inside it, with the image as the DVD. Tested headless; opening one from the window is not yet tried. |
| **A compressed disc image** (`.cci`, `.cso`, also split: `Game.1.cci`, `Game.2.cci`, …; `.chd`) | Read a block at a time. Titles boot from CCI images built by Xermu's test scripts to the format's layout (headless test runs since 2026-12-22). CSO and CHD are tested only with images built by the unit tests (CHD: uncompressed hunks only). **Not yet tried with images made by the usual tools** (Repackinator, `ciso.py`, `chdman`). |
| **An archive** (`.zip`, `.7z`, `.rar`, `.tar`, `.tar.gz`, `.tar.xz`, `.cab`, or a lone `.gz` / `.xz` / `.lzma`) holding a disc image or a game folder | Also nested (an archive inside an archive). Tested headless: zip, 7z, tar.xz and lone .xz, nesting, and title boots from a zip and a solid 7z. From the window, a title in a 7z is converted and boots when started from the library list, the recent list, Open, and Open XISO (the dashboard starts with the disc in the drive and runs it; with a disc it cannot read, the drive is empty, tested with a unit test only; known limit: after Open XISO, a launch of a hard-disk copy with the disc's title ID is taken for a title update, blocked by default, even when the dashboard asks for it, and the disc starts instead). Not yet tried: `.rar` and `.cab`, dropping an archive on the window, and archives in the DVD drive of the guest-kernel and BIOS boots. |

From the command line:

```bash
xermu                                # the title library
xermu path/to/default.xbe            # a game folder
xermu path/to/game.iso               # a disc image
xermu path/to/game.7z                # the first disc or game folder in an archive
xermu 'set.zip!/Disc 2.iso'          # a file inside an archive: "!/" after the archive's name
xermu 'games.7z!/Halo/default.xbe'
```

An archive named alone stands for its first disc: an Xbox disc image, then
a folder with a `default.xbe`, then any other disc image.

**Archives** are unpacked as the title reads them, in the background, into
a cache, so a title starts without waiting for the whole archive and starts
at once the next time. A solid archive (common with 7z) stores the XBE
last, so its first start decodes up to the XBE first, with a progress bar.

**Converting before the first start.** A disc or game folder in an archive,
or a `.chd` image, is slow to read at random. By default Xermu converts it
once, before its first start, into a CCI image (a compressed disc image that
reads a block at a time) in its conversion folder (see
[where files are kept](getting-started.md#where-xermu-keeps-its-files)), with
a progress window that can cancel it, and starts the title from that image;
later starts use it at once. The library, recent and played lists keep the
original file. Settings → Drives → **Disc conversion** picks CCI, CSO
(compressed), XISO (uncompressed) or Off (start from the original, as
before); **Conversion cache** caps the folder's size (64 GB by default; the
images used longest ago are removed first) and **Clear cache** empties it.
Game folders, `.xbe`, `.iso`/`.xiso`, `.cci` and `.cso` are fast to read and
start without conversion. A game folder in an archive becomes an XISO-layout
image of its files. Of a full disc dump (the video partition, then the game
partition) only the game partition is kept, and of that only the sectors its
files and folders use, each at its own place: the random filler between and
after the files becomes zeros and the image ends after the last file, so the
converted image is about as small as one built from the files; a volume
whose folders cannot be followed in one pass, that names sectors past its
end, or with a folder table larger than 4 MiB (damaged) is kept whole
(tested with synthetic dumps only). A converted image is one file: writing
split parts (`Game.1.cci`, `Game.2.cci`, …) is not done, and waits for a
caller and a design for cleaning up an earlier image's parts, because reads
join `name.1` to `name.N`. A plain disc image whose archive does not record
its size (a lone `.xz` or `.gz`) starts as it is, not converted; such a stream
is found as the disc image it holds even when the image starts with zero
sectors, as an XISO does (tested with synthetic images only). A game folder
that cannot be an Xbox disc does not start, converted or not, and the error
names the file: one of 4 GiB or more (more than a file on a disc holds), or
two files in a folder whose names differ only in case (a disc has one name
for both). A folder spelled two ways in an archive (`MAPS/`, `maps/`) is one
folder, as on a disc. The headless `xermu_capture` converts the same way,
into the same cache (`--convert`, see [building](../design/building.md#headless-tools)).

## Kernels and boot modes

By default Xermu runs titles in **HLE mode**: it emulates the console's
kernel itself, so no files from a console are needed. In HLE mode a title's
game folder or disc image is its DVD, and its saves go to the emulated hard
disk (see [where files are kept](getting-started.md#where-xermu-keeps-its-files)).

The other boot modes run a kernel as guest code, as on the console. They are
mainly for development and comparison:

```bash
xermu --xkernel build/oxkrnl/xboxkrnl.exe [game.xbe]  # Xermu's open kernel, oxkrnl (title optional)
xermu --nboxkrnl nboxkrnl.exe game.xbe                # the nboxkrnl replacement kernel
xermu --kernel xboxkrnl.exe game.xbe                  # a kernel image, from its entry point
xermu --bios bios.bin [--mcpx mcpx.bin]               # a full boot from a BIOS image
```

- **oxkrnl** is Xermu's own open-source kernel, built with the project
  (it needs `lld-link`). Some titles reach their menus, and Halo its first level,
  under it; see [Compatibility](compatibility.md).
- **nboxkrnl** is [ergo720's replacement kernel](https://github.com/ergo720/nboxkrnl);
  you build it yourself.
- **A BIOS image** must come from your own console, or be an open BIOS such
  as Cromwell, which boots to its menu without an MCPX ROM.

With these modes the DVD drive reads a disc image: `--dvd game.iso`, or
**Settings → Drives → DVD drive** to keep one there. A game folder or an
archive works there too (untested with a guest kernel).

## Console controls

The console's own buttons are in the controller menu, in the bar over a
running title, and on hotkeys (see [Controls](controls.md)):

- **Eject / close the tray** (F7), and **Insert a disc…**: games that ask for
  another disc see the tray open and close.
- **Next disc** (F8) of a multi-disc set, found from file names such as
  "(Disc 2 of 3)".
- **Power** (F9): the console powers off through its kernel; if the kernel
  does not answer, Xermu offers to force the stop.

These work in HLE mode and under oxkrnl.

## When a title doesn't start

- Use the **whole game folder** or the disc image, not a copied `.xbe`.
  When a title cannot find a file on its DVD, Xermu shows a notice naming
  the first missing file; when nothing has appeared after 15 seconds of
  emulated time, it says so.
- See [FAQ and troubleshooting](faq.md) for more, and for how to report a
  problem.

## Reporting compatibility

**Report...** in the bar over a running title, or **Report compatibility...**
when you right-click a title in the library, opens a dialog: pick a rating
(Perfect, Playable, In-game, Intro / menu, Loads, Nothing), add notes, and
choose where it goes. The dialog shows exactly what would be sent;
nothing leaves your computer until you press its button.

- **EmuReady (web form)**, **EmuRank (web form)**: copies the report and
  opens the site's report page; paste it there and attach a screenshot
  yourself.
- **Clipboard only**: copies the report.
- **EmuReady**: sends it through EmuReady's API with your sign-in token.
  Not usable yet: Xermu is not on EmuReady's emulator list, and this path
  has only been tested against a local mock server.
