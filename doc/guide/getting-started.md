# Getting started

## What you need

- **A 64-bit x86 computer** (x86-64): Linux, Windows, FreeBSD or an Intel
  Mac, or an Apple silicon Mac through Rosetta 2. Xermu's CPU emulation
  generates x86-64 code, so ARM computers cannot run titles yet (see
  [Compatibility](compatibility.md#host-platforms)).
- **A GPU with a Vulkan 1.2 driver.** Every current desktop driver has what
  Xermu needs, and so do the software renderer lavapipe and, on macOS,
  MoltenVK (where no frame has been drawn yet). Some optional
  features make rendering faster or more exact; Xermu detects them and falls
  back when they are missing.
- **Your titles**: an extracted game folder, a disc image, or an archive of
  either (see [Running titles](running-titles.md)).

No BIOS, kernel or key files are needed: by default Xermu emulates the
console's kernel itself. Files from your own console are only needed for
the optional boot modes and for online play (see [Settings](settings.md#network-and-online-play)).
ROMs, kernels and games are not included with Xermu.

## Getting Xermu

There are no published releases. Build it from the source:

```bash
git clone https://github.com/PatrickvL/Xermu.git
cd Xermu
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
./build/xermu
```

You need CMake 3.21 or newer, a C++20 compiler (GCC, Clang, MSVC or Apple
Clang) and Ninja or Visual Studio; CMake downloads the libraries Xermu uses.
On Windows, use `cmake -B build -A x64` and `cmake --build build --config Release`.
Details for each OS (FreeBSD packages, macOS and MoltenVK), the build
options and the tests are in [building.md](../design/building.md).

The `Release` workflow, run by hand on GitHub, builds test packages (a
Linux `.tar.gz` and AppImage, a Windows `.zip`, a macOS `.dmg`) as workflow
artifacts. They contain the `xermu`
program, the README and the licence, and nothing from Microsoft: no kernels,
BIOS images or keys.

`xermu --version` prints the version, and `xermu --vulkan-info` lists the
Vulkan driver and devices Xermu finds and whether each can run its renderer.

## First start

`xermu` opens the **title library**. On the first start it suggests folders
to scan for titles; add your own under **Settings (F2) → Library
folders**. The library lists the XBEs, disc images and archived games it
finds, scans in the background, and has a search box: type to filter, Enter
starts the selected title. The last title you played is one key press away.

You can also:

- drop an `.xbe`, a game folder, a disc image or an archive on the window to
  start it (dropping any other folder adds it to the library; disc images
  and archives are tested from the command line, not yet from the window);
- start a title from the command line: `xermu path/to/default.xbe` (see
  [Running titles](running-titles.md)).

The first start, and the first start after a graphics driver update, shows
"Preparing the GPU shaders" while the driver compiles them.

## Where Xermu keeps its files

| What | Linux, SteamOS, FreeBSD | Windows | macOS |
|---|---|---|---|
| Settings (`xermu.ini`), log (`xermu.log`, when logging is on), `screenshots/`, save states (`states/`) | `~/.local/share/Xermu/Xermu/` | `%APPDATA%\Xermu\Xermu\` | `~/Library/Application Support/Xermu/Xermu/` |
| Emulated hard disk (game saves; the persistent `retail_disk.qcow2` of BIOS boots) | `~/.local/share/xermu/hdd/` | `%LOCALAPPDATA%\xermu\hdd` | `~/Library/Application Support/xermu/hdd/` |
| Title names fetched on request (Settings → Library → Title names) | `~/.local/share/xermu/titledb/` | `%LOCALAPPDATA%\xermu\titledb` | `~/Library/Application Support/xermu/titledb/` |
| Cache of games read from archives | `~/.cache/xermu/vfs` | `%LOCALAPPDATA%\Xermu\cache\vfs` | `~/Library/Caches/Xermu/vfs` |
| Converted discs (archives and CHD images converted before their first start) | `~/.local/share/xermu/cci/` | `%LOCALAPPDATA%\xermu\cci` | `~/Library/Application Support/xermu/cci/` |

The `XERMU_HDD_DIR` environment variable moves the hard disk, `XERMU_VFS_CACHE`
the archive cache (`XERMU_VFS_CACHE_LIMIT_GB` caps it, 64 GB by default; it also leaves 2 GB of its disk free).
The size of the converted-disc folder is set in Settings → Drives → Conversion cache;
`XERMU_CCI_CACHE` moves it and `XERMU_CCI_CACHE_LIMIT_GB` overrides its size (for tests and scripts).
A `data` folder next to the program, or in the settings folder, holds the
optional files for the other boot modes (kernels, BIOS images, a dashboard).
More dashboards can be added in **Settings > Dashboard & BIOS**.

## macOS

Xermu is an x86-64 program on every Mac; on Apple silicon it runs under
Rosetta 2. The app loads MoltenVK from inside `Xermu.app`. The test package
is signed ad hoc, not notarised: the first start needs **Open Anyway** in
System Settings → Privacy & Security.

Tested so far, in CI on macOS 15 until the macOS jobs were switched off on
2026-12-07: the CPU and device tests pass on Intel and
under Rosetta 2, and the packaged app starts and finds its GPU on Apple
silicon. **No title has been run on a Mac yet.** Apple has named macOS 27 as
the last release with Rosetta 2 for apps like this, so a native ARM64
version is needed after it; that work is planned, not started.

## Steam Deck and SteamOS

**Not yet tried on a Steam Deck**; the steps below are how Xermu is written
to work there. The AppImage's dependency check has been tested on SteamOS.

1. In Desktop Mode, put the AppImage somewhere (for example `~/Applications`)
   and make it executable (Properties → Permissions → *Is executable*).
2. In Steam: **Games → Add a Non-Steam Game to My Library… → Browse**, pick
   the AppImage (file type *All files*). Leave Compatibility (Proton) off:
   Xermu is a native Linux program.
3. Put your titles in a folder such as `~/Games/Xbox` or on the microSD card,
   and add the folder from the controller menu → **Add a library folder…**.

In Gaming Mode Xermu starts fullscreen, with a 150 % UI scale, driven by the
controller (see [Controls](controls.md#gamepad-and-the-controller-menu)).
Steam's default Gamepad layout is the right one. Use Steam + X for the
on-screen keyboard. In Desktop Mode, start Xermu through Steam too, so that
the Deck's controls act as a gamepad. `--windowed` and **UI scale** override
the Deck defaults.
