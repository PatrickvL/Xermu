# Xermu

An original Xbox emulator built around a JIT for x86-32 guest code on x86-64
hosts. Guest instructions run almost natively: guest registers live in host
registers, and only memory accesses, privileged instructions and control flow
are rewritten. Around that CPU core sits a model of the Xbox hardware (NV2A
GPU, MCPX APU, USB, AC'97 and the rest) with a GPU-driven Vulkan renderer.

The aim is output identical to real hardware, at faster-than-original speed.
Enhancements such as upscaling come later and must not compromise that.

Xermu's CPU core is also usable on its own, as a library: through its own
`xermu::Cpu` interface, or as a drop-in for lib86cpu users such as
[nxbx](https://github.com/ergo720/nxbx).

**Website:** <https://patrickvl.github.io/Xermu/>, an overview of how Xermu works, and
[about the author](https://patrickvl.github.io/Xermu/about.html).

## Supported platforms

Xermu runs titles on x86-64 hosts only: its JIT generates x86-64 code. What
has been shown on each:

| Host | Status |
|---|---|
| Linux x86-64 | The development platform, where titles are run and tested. CI builds on Ubuntu 24.04 (glibc 2.39). |
| SteamOS / Steam Deck | The AppImage's dependency check has been tested. Gaming Mode support (fullscreen, a controller UI) is written but not yet tried on a Deck; see [Steam Deck / SteamOS](#steam-deck--steamos). |
| Windows x64 | CI builds with MSVC and runs the tests on Windows Server 2022, and runs the tests of a MinGW build under Wine. |
| FreeBSD 14 amd64 | CI builds it, frontend included, and runs the tests. The frontend is untested on real hardware. |
| macOS (Intel, or Apple silicon through Rosetta 2) | CI on macOS 15 runs the tests and starts the packaged app with MoltenVK. Built for macOS 12 and newer; no title has been run on a Mac yet. See [macOS](#macos). |
| Linux ARM64 (aarch64) | No CPU backend, so no titles. CI builds the tree natively with GCC (frontend off) on Ubuntu 24.04 ARM and runs the tests that need no guest code. |

A native ARM64 CPU backend is planned, not started: [doc/design/arm64-host.md](doc/design/arm64-host.md).
Apple has named macOS 27 as the last release to support Rosetta 2, so on
Apple silicon the x86-64 build is expected to stop working after it.

![Halo: Combat Evolved's opening cutscene, the Pillar of Autumn, rendered by Xermu in HLE mode](doc/images/halo-pillar-of-autumn.png)

*Halo: Combat Evolved, the opening cutscene (HLE mode).*

## Status

Work in progress. It runs real Xbox software in HLE mode, and many XDK
samples render correctly; commercial titles boot, load and render to varying
degrees.

In headless captures with scripted controller input, seven commercial
titles reach gameplay in HLE mode with graphics and sound: Rayman Arena (a
race), Gunvalkyrie (a mission), Galleon (sailing), Gauntlet Dark Legacy (the
Tower hub), Blowout (the first mission), Turok: Evolution (first-person
gameplay) and Halo: Combat Evolved (the training level, past the opening
cutscene). Known issues: Gauntlet Dark Legacy runs far below real time
in-game (the GPU time is fragment shading), and Halo's opening cutscene is
slow; both are being worked on.

- **CPU core** — Pentium III (Coppermine) instruction set: x87, MMX and SSE.
  Later extensions raise #UD, as on the real CPU.
  - Paging with a soft TLB.
  - Self-modifying code detection with page protection and self-checking traces.
  - Block linking and an indirect-branch cache.
  - Deterministic when device threads are off: the guest clocks (RDTSC, PTIMER,
    kernel time) run on emulated time. A regression test checks this.
  - Counting loops and loops that poll the ACPI timer are fast-forwarded only
    when the result is provably the same as running them: a counting loop's
    exit iteration is computed exactly, and repeated timer polls within one
    device tick are skipped. This made Cromwell's start-up about 6 times
    faster, with identical state hashes.
- **Kernel**
  - HLE kernel with a synthesized `xboxkrnl.exe` image at its real address:
    exports, data exports, and patch detection.
  - Dispatcher objects, timers, DPCs and APCs, a file system backed by host
    folders, and real FATX-style partitions. The scheduler runs the
    highest-priority ready thread; DPCs and kernel timers follow the console
    results recorded in the kernel test suite.
  - The open guest kernel in `oxkrnl/` ([doc/design/oxkrnl.md](doc/design/oxkrnl.md)). In a
    headless capture, Halo reaches its first level under it, Blowout its first
    level and Kabuki Warriors its map screen. Its resident image ends at physical
    0x4A000 (titles such as Halo need free pages below 0x61000); it answers
    SMC events (eject, power, AV pack), re-reads a swapped disc, selects
    Ultra DMA modes, and programs the video encoder per video standard.
  - Measured with the [Xbox kernel test suite](https://github.com/Cxbx-Reloaded/xbox_kernel_test_suite)
    (results recorded on a console): of its 87 original tests, HLE passes 85
    and oxkrnl 84; of the 378 tests of its expanded version (pull request
    126), HLE passes 331 and oxkrnl 332.
  - Alternatively, boots through the [nboxkrnl](https://github.com/ergo720/nboxkrnl)
    replacement kernel, a real `xboxkrnl.exe`, or a BIOS ROM. Without an MCPX
    ROM, an X-code interpreter does the hidden ROM's work, so the open
    Cromwell BIOS boots to its menu.
- **NV2A**
  - The push buffer is parsed by a compute shader, the single consumer, one
    workgroup copying each draw's state. Fast paths for plain register
    writes and draws cut the GPU parse time of an in-game window of Gauntlet
    Dark Legacy from 9.0 s to 3.85 s (Intel Xe, two interleaved runs); on
    Mesa's Intel driver a pipelined submission path runs 29 % more steps of
    the BumpEarth sample in the same time.
  - The same parser source also compiles as C++ and runs on the CPU; their
    frames match on the titles and golden suites compared.  By default each
    title measures both (Settings → General → Push buffer parser: Auto) and
    keeps the faster; on an Intel Xe that is the CPU, by 2.5 to 35 times
    on the XDK samples measured.
  - GPU waits give up after 60 seconds and report a lost device instead of
    hanging.
  - Vertex programs and fixed-function transform and lighting.
  - Texture stages, including dependent reads.
  - Depth, stencil and blending in the fragment shader, with exact
    per-draw state.
  - Scanout of the guest framebuffer; software-method traps and flips as on hardware.
  - Checked against hardware captures (`nxdk_pgraph_tests`): in the last full
    sweep 3520 of 3861 compared images matched exactly; a later fix of the
    bump-environment matrix added 70 more (Bump_map 32 of 41, Bump_env_lum
    36 of 42). Recent fixes include line width and smoothing (Line_width
    61 of 61), signed texture channels and blending, multisample and
    alpha-to-coverage control, colour-space conversion, combiner outputs
    naming the same register, fog truncation, DOT_ZW depth, vertex-program
    NaN and overflow results, and PTIMER reads exact to the CPU step.
- **APU**
  - Voice processor: PCM and Xbox ADPCM voices with envelopes into the mixbins.
  - DSP56300 emulation of the global and encode processors, interpreted and
    compiled to x86-64. Compared with register and memory results captured
    on MCPX silicon, 527 of 562 cases match (the rest are core-fault cases).
    Instruction cycle counts follow the DSP56300 manual's Table A-1.
  - AC'97 output DMA to the host sound device. When the host device runs
    short of samples (the title running below real time), the output fades
    out and back in instead of clicking.
  - Host 5.1 output, taken from the six speaker rings the console's
    DirectSound mix writes, and a console audio mode setting (stereo,
    surround, Dolby Digital) that titles read from the EEPROM. The title is
    always heard: where the guest's own output is silent (the surround and
    Dolby Digital encoder programs need ROM data Xermu does not have), the
    six rings play, downmixed on a stereo device. 5.1 is offered only when
    the output device reports six or more channels. Measured headless in Ultra
    Bust-A-Move, Halo and Galleon; not yet tried on a real 5.1 device.
- **Devices** — USB OHCI with a hub and an Xbox controller. The controller is
  driven by the host keyboard, mouse or gamepads. The NVNet Ethernet
  controller, with an optional user-mode NAT to the internet.
  - The console's PCI layout and BAR sizing; the DVD drive as the primary
    IDE slave, as on the console.
  - The 8254 PIT and MC146818 RTC modelled clock by clock from their data
    sheets; the ADM1032 temperature sensor on the SMBus; the ACPI block,
    8237 DMA registers and other legacy ports a BIOS touches; SMC events
    reach the kernel as an SCI on IRQ 12.
  - Bus timing: port I/O and MMIO accesses to the MCPX's PCI functions take
    bus time; IDE PIO and DMA transfers take the time their selected mode
    implies (`XERMU_IDE_TIMING=instant` or the **Fast disc loading**
    setting skips it, inaccurately; not while online); the CPU reads the
    PIT, ACPI timer and TSC to the step; the RTC's update cycle follows the
    MC146818A data sheet. The bus costs and the MCPX's RTC timing are
    estimates or data-sheet values, not console measurements.
  - The SMC's DVD tray, eject and power buttons and AV pack, and the video
    standard in the EEPROM (NTSC-M, NTSC-J, PAL-I, PAL-M, PAL-60) with the
    refresh rate it implies (50 Hz PAL is unit-tested; a 576-line title is
    not yet tried).
- **Frontend**
  - A title library that opens on start: the last title is one key press away.
  - One settings panel, with configurable input bindings, 64/128/256 MB of
    RAM, and the speaker layout and console audio mode.
  - Console controls: eject and close the tray, insert a disc, the next disc
    of a multi-disc set (found from file names such as "(Disc 2 of 3)"),
    and power off, from the quick menu, the bar over a running title and
    hotkeys; under HLE and the open kernel.
  - Settings for the AV pack, HDTV video modes (480p/720p/1080i/widescreen,
    applied when the EEPROM has none saved, or always with "Override
    EEPROM"), the video standard (Auto follows an imported EEPROM) and fast
    disc loading.
  - Presentation presets (Faithful, Authentic, Custom with CRT and signal
    settings): the settings are in, the effects themselves are planned; the
    picture is shown unprocessed for now.
  - A headless capture mode for testing, and a scripted UI test
    (`--ui-script`) run under both kernels.

Design notes are in [doc/design/cpu-jit.md](doc/design/cpu-jit.md) (CPU core),
[doc/design/xbox-machine.md](doc/design/xbox-machine.md) (Xbox devices and kernel modes) and
[doc/design/nv2a-renderer.md](doc/design/nv2a-renderer.md) (renderer). The
history is in [doc/design/status.md](doc/design/status.md). Planned work, including features other Xbox
emulators have, is listed in [doc/design/roadmap.md](doc/design/roadmap.md).

## Building

Requires CMake ≥ 3.21 and a C++20 compiler: GCC, Clang or MSVC, on x86-64
Linux, FreeBSD or Windows, or Apple Clang on macOS (CI builds on macOS 15,
Intel and Apple silicon; see [macOS](#macos)). The tree also builds on
aarch64 Linux, where CMake reports that there is no CPU backend and labels
the tests that run guest code `needs-cpu-backend`
(`cmake/toolchains/zig-linux-aarch64.cmake` cross-compiles with zig). Zydis, SDL3, Dear ImGui, the Vulkan headers, volk and glslang
are fetched by CMake. NASM is needed only for the assembly tests.

Running the frontend needs a Vulkan 1.2 GPU or driver with
`fragmentStoresAndAtomics`. That includes every desktop driver, lavapipe and
MoltenVK. Fragment-shader interlock, `drawIndirectCount`, `multiDrawIndirect`
and host-memory import are used when the driver has them. Without them the
renderer falls back to slower paths: without interlock, overlapping blended
primitives of one draw may differ in a few pixels. See
[GPU requirements and fallbacks](doc/design/nv2a-renderer.md#gpu-requirements-and-fallbacks).

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
ctest --test-dir build -j4 -LE known-failure --output-on-failure
```

On Windows, use the Visual Studio generator (`cmake -B build -A x64`) and
`--config Release`.

On FreeBSD 14 (amd64), base clang builds it after
`pkg install cmake ninja pkgconf git nasm vulkan-loader libX11 libXext libXrandr libXcursor libXi libXfixes libXScrnSaver libxkbcommon wayland wayland-protocols evdev-proto`
(add `llvm19` for `lld-link`, which builds the guest kernel in `oxkrnl/`).
The frontend also needs a Vulkan driver at run time.

### macOS

The JIT generates x86-64 code, so Xermu is an x86-64 program on every Mac:
CMake builds `x86_64` by default, and on Apple silicon the build and the app
run under Rosetta 2 (`softwareupdate --install-rosetta`). The frontend is
`build/Xermu.app`. macOS has no system Vulkan: the app loads MoltenVK from
its `Contents/Frameworks`, or else a Vulkan SDK's loader. Homebrew's
`molten-vk` is arm64 only on Apple silicon and cannot be loaded by an x86-64
process; use the pinned universal release instead:

```bash
brew install ninja nasm
packaging/macos/fetch-moltenvk.sh "$PWD/moltenvk"
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DXERMU_MOLTENVK="$PWD/moltenvk/libMoltenVK.dylib"
cmake --build build -j4
build/Xermu.app/Contents/MacOS/Xermu --vulkan-info   # the Vulkan library and devices it finds
```

Tested so far, in CI on macOS 15: the CPU and device tests pass on Intel and
under Rosetta 2, and the packaged app starts and finds its GPU on Apple
silicon. No title has been run on a Mac yet, and macOS 12 to 14 are the
deployment target but untested.

On macOS, settings, logs and the data folder are in
`~/Library/Application Support/Xermu/Xermu/`, and the emulated hard disk in
`~/Library/Application Support/xermu/hdd`.

| Option | Default | Meaning |
|---|---|---|
| `XERMU_BUILD_FRONTEND` | on (top level) | `xermu` frontend and `xermu_capture` (SDL3, ImGui, Vulkan) |
| `XERMU_BUILD_TESTS` | on (top level) | tests and `test_runner` |
| `XERMU_BUILD_EXAMPLES` | on (top level) | examples of the public CPU interface |
| `XERMU_WARNINGS_AS_ERRORS` | off | warnings as errors (CI turns it on) |
| `XERMU_DISASM` | off | disassembly in the instruction trace (Zydis formatter) |
| `XERMU_STATIC_RUNTIME` | off | link the C++ runtime statically (release packages) |
| `XERMU_VERSION_OVERRIDE` | (git describe) | version string shown by `xermu --version` and in the window title |

When Xermu is included in another project with `add_subdirectory()`, only the
libraries are built.

## Releases

Release packages are built by the `Release` GitHub Actions workflow
(`.github/workflows/release.yml`):

- **Linux:** `xermu-<version>-linux-x86_64.tar.gz` and an AppImage. Needs
  glibc as new as the build image's (Ubuntu 24.04), which current SteamOS
  has; everything else that comes from the system (Vulkan driver, display,
  audio) is loaded at run time. See [Steam Deck / SteamOS](#steam-deck--steamos).
- **Windows:** `xermu-<version>-windows-x86_64.zip`. `xermu.exe` needs no other
  files or the Visual C++ redistributable.
- **macOS:** `xermu-<version>-macos-x86_64.dmg` with `Xermu.app` (built for
  macOS 12 or newer; Apple silicon runs it under Rosetta 2), MoltenVK
  included; see [macOS](#macos) for what has been tested. It is
  signed ad hoc, not notarised: the first start needs **Open Anyway** in
  System Settings → Privacy & Security (the image's README says how). CI
  starts the image on an Intel and an Apple silicon runner
  (`.github/workflows/macos-package.yml`); on the Intel runner only up to
  loading MoltenVK, whose device set-up aborts on that machine's old GPU.

Pushing a tag `v*` attaches the packages to a draft GitHub Release for review;
running the workflow by hand produces them as workflow artifacts. A package
holds `xermu`, this README, the licence and an empty `data` folder (on macOS
the data folder is the per-user one above): no kernels, BIOS images or keys,
which must come from your own console. To build one
locally:

```bash
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DXERMU_STATIC_RUNTIME=ON
cmake --build build --target xermu
cd build && cpack          # .tar.gz on Linux, .zip on Windows
```

On macOS, `packaging/macos/make-dmg.sh build/Xermu.app xermu.dmg` signs the app
and makes the disk image, and `packaging/macos/check-app.sh` checks it.

`xermu --version` prints the version (`git describe`); `xermu --vulkan-info`
lists the Vulkan library and devices it finds, and whether each can run the
NV2A renderer.

## Running

```bash
./build/xermu                       # title library
./build/xermu path/to/default.xbe   # boot one title directly (HLE)
./build/xermu path/to/game.iso      # boot an XISO directly (HLE; not yet tried from the GUI)
./build/xermu path/to/game.7z       # boot the disc or game folder in an archive (HLE)
./build/xermu 'set.zip!/Disc 2.iso' # a path inside an archive: "!/" after the archive
```

On first start the library suggests folders to scan for `.xbe` files; add your
own under **Settings (F2) → General**. Enter or a click launches a title.
Dropping an `.xbe`, a title folder (with a `default.xbe`) or an XISO on the
window starts it; dropping another folder adds it to the library. A title
needs its whole game folder (or its XISO), not just the `.xbe`: see
[Getting a title running](#getting-a-title-running).

| Key | Action |
|---|---|
| Click in the game | capture the mouse |
| Esc | release the mouse |
| F1 | the library over the running title (paused); F1 or Esc there goes back to it, starting a title replaces it |
| F2 | settings |
| F3 | FPS / emulation speed overlay |
| F5 | restart the title |
| F6 | pause / resume |
| F7 | eject / close the DVD tray |
| F8 | next disc of a multi-disc set |
| F9 | power button |
| F11 | fullscreen |
| F12 | screenshot (PNG in the `screenshots` folder next to `xermu.ini`) |

The keys can be changed under **Settings → Hotkeys**.

The default controller mapping is:

| Input | Xbox control |
|---|---|
| WASD | left stick |
| Mouse | right stick |
| Right mouse button | left trigger |
| Left mouse button | right trigger |
| Space | A |
| C | B |
| R | X |
| E | Y |
| Return | Start |
| Tab | Back |
| Q / Z | Black / White |
| 1–4, mouse wheel | D-pad |

Everything can be rebound, and SDL gamepads work too.

A gamepad also drives the UI. In the library the D-pad picks a title and A
launches it. **Holding Back + Start for a second** (or pressing the Guide
button) opens the controller menu; until the hold completes the buttons
reach the title as usual, so its own Back + Start combinations still work.
The menu pauses the title and offers resume, restart,
screenshot, back to the library, settings, fullscreen, the FPS overlay and
quit, and in the library opening a title or disc image and adding a library
folder. B closes the menu, the settings and the file browser. The settings
pause a running title too (however they are opened), and while the menu, the
settings or the browser are open the gamepad drives them, not the title. While a
gamepad is in use, the files are picked in Xermu's own browser instead of
the desktop's dialog, and the bar over a running title stays hidden until
the mouse moves. `--fullscreen` and `--windowed` choose how Xermu starts;
**Settings → General → UI scale** sets the size of the menus (Auto follows
the display; builds from 2026-12-01 on).

Other boot modes:

```bash
./build/xermu --nboxkrnl nboxkrnl.exe game.xbe   # nboxkrnl replacement kernel
./build/xermu --kernel xboxkrnl.exe game.xbe     # a kernel image, booted from its entry point
./build/xermu --xkernel build/oxkrnl/xboxkrnl.exe [game.xbe]  # the open kernel (oxkrnl/), title optional
./build/xermu --bios bios.bin [--mcpx mcpx.bin]  # full boot from the reset vector
```

With `--bios`, `--kernel` and `--xkernel`, `--dvd game.iso` puts a disc image (an
XISO, a full disc dump or another ISO) in the emulated DVD drive, read by the
guest kernel; a disc in an archive and a game folder (put in as an Xbox disc
image built from its files) are taken too (untested with a guest kernel); **Settings → General → DVD drive** keeps one there.  HLE mode
reads the title's folder as D: instead (see
[Getting a title running](#getting-a-title-running)).

ROMs, kernels and games are not included.

### Getting a title running

- **Use the whole game folder.** In the default (HLE) mode the folder that
  holds the XBE is the title's D: drive (its DVD). Load `default.xbe` from
  inside the complete, extracted game folder, with all the game's files and
  folders next to it as on the disc. A lone `.xbe` copied somewhere else
  starts, but cannot find its data and may show only a black screen. Xermu
  then shows a notice naming the first file the title could not find on D:,
  or says so when nothing has appeared after 15 seconds of emulated time.
- **Or load the XISO.** A disc image (`.iso`, `.xiso`) opened or dropped
  on the window, or picked from the library (which lists XISOs next to
  XBEs), starts the `default.xbe` inside it, with the image as D:. No
  dashboard is needed; with one (`xboxdash.xbe` in the `data` folder) the
  launcher's **Open XISO...** boots the image through it instead. (Direct
  XISO boots are tested headless; opening one from the window is not yet
  tried.)
- **Or load a compressed image.** CCI (`.cci`) and CSO (`.cso`) images,
  also split ones (`Game.1.cci`, `Game.2.cci`, ...; either part opens the
  whole image), are read as the disc they hold, a block at a time. (Tested
  only with images built by the unit test to the formats' layouts, read
  from XboxToolkit's CCI reader and stellar-cso's `ciso.py`; not yet with
  images made by those tools, nor in a title boot.)
- **Or load it from an archive.** A `.zip`, `.7z`, `.rar`, `.tar` (also
  `.tar.gz`, `.tar.xz`), `.cab`, or a lone `.gz` / `.xz` / `.lzma` file
  holding a disc image or a game folder works in place of the image or
  folder, also nested (an archive in an archive). A path inside an archive
  puts `!/` after the archive's name, as in `games.7z!/Halo/default.xbe` or
  `set.zip!/inner.7z!/Disc 2.iso`; an archive named alone stands for its
  first disc: an Xbox disc image, then a folder with a `default.xbe`, then
  any other disc image. The library lists the discs, game folders and other
  XBEs it finds in archives. Members are decoded as they are read, in the
  background, into a cache (`~/.cache/xermu/vfs` on Linux, `%LOCALAPPDATA%\Xermu\cache\vfs`
  on Windows, `~/Library/Caches/Xermu/vfs` on macOS; `XERMU_VFS_CACHE` moves
  it, `XERMU_VFS_CACHE_LIMIT_GB` caps it, 64 GB by default), so a title starts
  without waiting for the whole archive and starts at once the next time.
  (Tested headless: zip, 7z, tar.xz and lone .xz archives, nesting, and HLE
  boots of a zipped XDK sample and of a game folder in a solid 7z, which
  end in the same state as the extracted copies. Not yet tried: `.rar` and
  `.cab` archives, opening archives from the window, and archives in the
  DVD drive of the BIOS and guest-kernel boots.)
- **No BIOS or kernel files needed.** HLE mode emulates the kernel itself;
  BIOS images, kernels and keys are only for the other boot modes above.
- **Settings are behind F2.** Newer settings, such as **Settings → General →
  UI scale**, need a build from 2026-12-01 or later. There are no published
  releases yet, so build from `main` (see [Building](#building)).

To report a problem, include your OS, GPU (and driver), the Xermu commit
(`xermu --version`), the title, and a log of the run (see
[Logging](#logging)): set **Settings → General → Logging → Log level** to
Info or Debug (or start with `xermu --log-level info path/to/default.xbe`)
and attach `xermu.log` from the folder shown there.

### Network and Insignia

The emulated Ethernet port has no cable by default. With **Settings (F2) →
Network → Online (NAT)** (or `XERMU_NET=nat`), it is connected through a NAT
inside Xermu, like a console behind a home router. The console gets
10.0.2.15 by DHCP, looks names up through this computer's resolver, and
reaches the internet over UDP and TCP (connections it opens). Xbox Live,
and so [Insignia](https://insignia.live/), runs over UDP. Connections into
the console and system link to other consoles are not supported.

Online services identify a console by the serial number, MAC address and
online key in its EEPROM. To use Insignia, import **your own console's**
EEPROM dump (`eeprom.bin`, 256 bytes) under **Settings → Network → EEPROM**
(browse, or drop the file on the window: Xermu recognises a dump by its size
and checksum, and shows its serial number, MAC and checksums).
Signing up also needs that console's hard disk, as with other emulators.
The EEPROM's HDD key is encrypted with the BIOS's EEPROM key. It is
decrypted only if you also give your own BIOS's 16-byte EEPROM key. No
EEPROMs, keys or accounts ship with Xermu, and the online key is never
written to the log. Follow Insignia's own instructions to sign up; no
credentials are entered in Xermu. The Network tab shows the guest's link,
its DHCP lease, DNS answers and the last network error while a title runs.
Network settings apply when a title starts; the tab offers **Apply and
restart title** when they differ from the running title's.

**Online, games run unmodified and at real-time speed.** A game patched to
run its logic faster (a 60 or 120 FPS unlock, a tick-rate or physics patch)
moves in steps that the unmodified games of other players, on consoles or
emulators, cannot follow: its players seem to teleport. The same happens
between players using different patches, and with a machine that runs
faster than real time. So Xermu holds the guest's clocks to the wall clock
(the 733 MHz CPU clock, 59.94 Hz vblank and kernel time never run ahead): in
the frontend always, in the headless capture tool while the network is on.
Any future patch, cheat, frame-rate unlock or
fast-forward feature must pass the online-safe gate
(`xbox::online_safe_allows()`, `src/xbox/online_session.hpp`) and is refused
while online. Presentation-only enhancements, such as the render scale, stay
available. An XBE on disk that does not match its own section digests (a
patched game) gets a warning when it goes online.

**Title updates are blocked by default.** When a title signs in and is told
to update, it downloads the update to the hard disk and from then on runs it
instead of the disc. Xermu keeps the update out: the title finds no update
on the disk, an installer finds no room for it (and gives up with its own
error), and a relaunch into an update starts the disc version instead, with
a notice. Nothing on the disk is deleted. Set **Settings → Network → Title
updates: Allow** (or `XERMU_TITLE_UPDATES=allow`) to let titles update as
on a console; Insignia may refuse sign-in to titles that need an update.
Details: [doc/design/xbox-machine.md](doc/design/xbox-machine.md) (Title updates).

### Logging

For now the log goes to the console at debug level, as during development.
`[log]` in `xermu.ini`, the command line and **Settings → General → Logging**
change that. Choosing a level there (any choice but Default, Debug
included) or with `--log-level` also writes the log to `xermu.log` next to
`xermu.ini` (8 MB, the previous one kept as `xermu.log.1`); the Logging
settings show the file's path and open its folder:

| OS | Log file |
|---|---|
| Windows | `%APPDATA%\Xermu\Xermu\xermu.log` |
| Linux | `~/.local/share/Xermu/Xermu/xermu.log` |
| macOS | `~/Library/Application Support/Xermu/Xermu/xermu.log` |

```bash
./build/xermu --log-level info game.xbe          # error, warning, info, debug (and xermu.log); off
./build/xermu --log-file my.log game.xbe         # write the log to this file
./build/xermu --debug game.xbe                   # the console, whatever the settings
```

```ini
[log]
level = default        # default (console only for now), off, error, warning, info, debug
file =                 # empty: xermu.log next to xermu.ini
```

Production builds will default to no logging, and to the log file alone
when it is turned on, with `--debug` for the console. That is a one-line
switch, `kProductionLogging` in `src/frontend/log_config.hpp`; see the logging section (2.12) of
[doc/design/cpu-jit.md](doc/design/cpu-jit.md).  The headless tools below always log to the
console.

### Headless tools

- `test_runner` runs assembly test binaries or XBEs without a window, using
  the CPU-side GPU command processor:
  `test_runner [--ram 64|128|256] [--run-steps N] game.xbe`.
- `xermu_capture` (also `xermu --headless`) runs a title with the Vulkan
  renderer offscreen and writes native-resolution PNGs:
  `xermu_capture --out dir --capture-at 200,1000 game.xbe`.
  `XERMU_LOG=error|warning|info|debug` sets its log level (default warning).
  `--raster-from N` is a diagnostic fast-forward: before step N the GPU
  pusher only parses the push buffer and draws nothing. Guest surfaces are
  not rendered there and occlusion queries report no pixels, so a title that
  reads them may behave differently before step N. Frames after N matched a
  full run for the titles tried (Zapper and the XDK sample VisibilityTest) (with `XERMU_DEVICE_THREADS=0`); that
  is not guaranteed for every title.

### Environment variables

| Variable | Effect |
|---|---|
| `XERMU_HDD_DIR` | host folder backing the virtual hard disk |
| `XERMU_DEVICE_THREADS=0` | run device emulation on the CPU thread (deterministic) |
| `XERMU_BOOT_TIME=<unix-seconds>` | set the console clock at boot (UTC; default: the host clock; never earlier than 2002-01-01) |
| `XERMU_INSN_TRACE=translate\|execute` | instruction trace |
| `XERMU_HLE_TRACE=1` | trace every HLE kernel call (default: the first 16 per ordinal) |
| `XERMU_GPU_PUSHER_TRACE=1..4` | renderer/push-buffer diagnostics |
| `XERMU_AUDIO=0` | no host audio |
| `XERMU_AUDIO_WAV=file` | write the audio output to a WAV file |
| `XERMU_AUDIO_SURROUND=1` | host 5.1 output (headless tools; the frontend has a setting) |
| `XERMU_AUDIO_MODE=surround\|dolby_digital` | console audio mode (headless tools; the frontend has a setting) |
| `XERMU_POLL_FF=0` | do not skip repeated timer-poll loop iterations |
| `XERMU_INLINE_IF=0` | cycle time: run every CLI / STI as a stop to the run loop, not in the trace (A/B checks) |
| `XERMU_CPU_STATS=<seconds>` | log the CPU's costly paths every window and in total: run-loop dispatches by cause (privileged instruction, fault, link budget, unlinked exit, indirect branch; the busiest trace → target pairs in the total), interrupts, device ticks (and those while halted), HLE calls, translations and invalidations, self-checking traces, soft-TLB hits (and those with the guest flags live) and misses, page-straddling accesses, MMIO accesses (busiest regions), host exceptions by cause and the time in the fault handler (`src/cpu/cpu_stats.hpp`) |
| `XERMU_JIT_DUMP=<dir>` | write each trace's host code to `<dir>/<eip>_<n>.bin` (e.g. for `ndisasm -b 64`) |
| `XERMU_NO_BMI2=1` | paged guests: the soft-TLB lookup that parks the guest flags even where the host has BMI2 (to compare it with the flag-free one) |
| `XERMU_IDE_TIMING=accurate\|instant` | IDE transfer timing (default `accurate`; `instant` is faster and inaccurate, ignored while online) |
| `XERMU_VIDEO_STANDARD=auto\|ntsc-m\|ntsc-j\|pal-i\|pal-m` | the console's video standard (default `auto`: the imported EEPROM's, else NTSC-M) |
| `XERMU_PAL60=1` | PAL 60 Hz (with PAL-I) |
| `XERMU_PUSHER=auto\|cpu\|gpu` | parse the push buffer on the CPU or the GPU, or (`auto`, default) measure both on the title and keep the faster (overrides the setting) |
| `XERMU_VK_IMPORT=0` | mirror guest RAM into Vulkan instead of importing it |
| `XERMU_VK_DISABLE=interlock,dic,mdi,import\|all` | test the renderer's fallbacks for missing GPU features |
| `XERMU_VK_PIPELINE_STATS=1` | log the driver's statistics of each compiled draw pipeline (instructions, spills, SIMD width; drivers with `VK_KHR_pipeline_executable_properties`) |
| `XERMU_NET=nat` | connect the network port through the user-mode NAT |
| `XERMU_TITLE_UPDATES=block\|allow` | keep title updates from being installed or run (default `block`), or allow them |
| `XERMU_EEPROM=file` | import your console's EEPROM dump (headless tools; the frontend has a setting) |
| `XERMU_EEPROM_KEY=file` | your BIOS's EEPROM key, to decrypt the EEPROM's HDD key |

### Steam Deck / SteamOS

Not yet tried on a Steam Deck: the steps and the behaviour below are how
Xermu is written to work there.

Use the AppImage from the releases: it needs no installation and runs on
SteamOS's read-only system (it takes the Vulkan driver, audio, display and
glibc from SteamOS).

1. In **Desktop Mode**, download `xermu-<version>-linux-x86_64.AppImage`,
   e.g. to `~/Applications`, and make it executable (Properties →
   Permissions → *Is executable*, or `chmod +x`).
2. In Steam, **Games → Add a Non-Steam Game to My Library… → Browse**, pick
   the AppImage (set the file type to *All files*). Leave **Compatibility**
   off: Xermu is a native Linux program, not one for Proton.
3. Optional: put your titles in a folder such as `~/Games/Xbox` (found on
   first start) or on the microSD card (under `/run/media/`), and add the
   folder from the controller menu → **Add a library folder…**.

In **Gaming Mode** Xermu starts in fullscreen with a 150 % UI scale and
controller-first: the library takes the D-pad, holding Back + Start (View +
Menu on the Deck) for a second opens the controller menu, and **Quit Xermu** in that menu
closes it (as does Steam → Exit game). The Steam and ··· buttons stay
Steam's. Steam's default *Gamepad* controller layout is the right one; the
Deck's controls reach Xermu as an Xbox-style gamepad. Use Steam's on-screen
keyboard (Steam + X) to type, e.g. in the library's search box.

In **Desktop Mode**, start Xermu through Steam as well, so that the Deck's
controls act as a gamepad (without Steam they act as mouse and keyboard).
On a Deck (`SteamDeck=1`) Xermu also starts in fullscreen and at 150 %;
`--windowed` (in the shortcut's launch options) and **UI scale** override
that.

Where things live (the same on any Linux):

| What | Where |
|---|---|
| Settings (`xermu.ini`), log (`xermu.log`, when enabled) | `~/.local/share/Xermu/Xermu/` |
| Screenshots | `~/.local/share/Xermu/Xermu/screenshots/` |
| Virtual hard disk (saves) | `~/.local/share/xermu/hdd/` (or `$XERMU_HDD_DIR`) |
| `data` folder (kernels, BIOS, dashboard for the other boot modes) | `data/` next to the AppImage, or `~/.local/share/Xermu/Xermu/data/` |

## Using the CPU core as a library

The core builds as the static library `xermu_cpu`. Its public interface is
[include/xermu/cpu.hpp](include/xermu/cpu.hpp):

- guest RAM, MMIO and port I/O callbacks;
- interrupt and tick hooks;
- register access;
- `run()` / `request_exit()`.

```cmake
add_subdirectory(external/Xermu)
target_link_libraries(my_emulator PRIVATE xermu_cpu)
```

```cpp
xermu::Cpu cpu({xermu::MemoryMode::handlers});
cpu.add_mmio(0xFE000000, 0x1000, my_read, my_write, &my_device);
cpu.load(0x1000, code, code_size);
xermu::Registers r = cpu.registers();
r.eip = 0x1000;
cpu.set_registers(r);
cpu.run();
```

`xermu::Config` selects the RAM size (a multiple of 64 KB, up to 256 MB) and
the memory mode:

- `fastmem` (default): guest RAM and MMIO share one 4 GB host address window,
  and MMIO is handled through host page faults;
- `handlers`: every guest memory access calls into the core, which serves RAM
  directly and everything else through the callbacks. Slower, but needs no
  host address-space tricks.

[examples/hello_cpu.cpp](examples/hello_cpu.cpp) is a complete small machine.

For lib86cpu users, `xermu_lib86cpu` provides lib86cpu's API on top of the
core: put `include/lib86cpu-compat` on the include path and link it. See
[doc/design/cpu-library.md](doc/design/cpu-library.md).

## Repository layout

| Path | Contents |
|---|---|
| `src/cpu/` | JIT, executor, fault handler, privileged-instruction emulation |
| `src/api/`, `src/compat/` | `xermu::Cpu` and the lib86cpu-compatible shim |
| `src/xbox/` | Xbox hardware: NV2A, APU and DSP, USB, AC'97, PIC/PIT, SMBus, IDE, PCI, … |
| `src/xbox/hle/` | HLE kernel, XBE loader, host-backed file system, boot logic |
| `oxkrnl/` | open guest-side Xbox kernel (`xboxkrnl.exe`, clang-built, standalone); see [doc/design/oxkrnl.md](doc/design/oxkrnl.md) |
| `src/gpu/` | Vulkan NV2A renderer and its shaders |
| `src/frontend/`, `src/main.cpp` | library, settings, input mapping, window |
| `src/tests/`, `tools/` | unit tests, NASM test suites, fuzzer, benchmarks, capture scripts |

CI builds and tests every push with GCC, Clang (ASan/UBSan), MSVC, a
MinGW build run under Wine, and on FreeBSD.

## License

Xermu is licensed under the GNU General Public License v3.0 or later; see
[LICENSE](LICENSE). Third-party dependencies keep their own licences.
