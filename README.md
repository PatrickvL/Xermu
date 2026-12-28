# Xermu — Recreating the original Xbox, from the silicon up

**Website:** <https://patrickvl.github.io/Xermu/>

Xermu is an original-Xbox emulator that measures itself against real
consoles. It is a work in progress with no releases yet: it is not fully
accurate, not complete, and many titles still run below real-time speed.

## Measured on the console's terms

| Test (results from real hardware) | Xermu | Measured |
|---|---|---|
| [nxdk_pgraph_tests](https://github.com/abaire/nxdk_pgraph_tests) golden images, 131 suites | 4,154 of 4,198 pages match (98.95 %), differences only at raster edges; both push-buffer parsers give identical images | 2026-12-23, commit 82a44dd1 |
| [Xbox kernel test suite](https://github.com/Cxbx-Reloaded/xbox_kernel_test_suite), expanded | 338 of the 339 tests it counts, under the HLE kernel and oxkrnl alike, and 339 of 339 with the retail public key from a BIOS the user supplies (XcVerifyPKCS1Signature needs it); 39 of its 378 tests skip themselves | 2026-12-23, commit d8cb15e7 |
| [nxdk_low_level_nv2a_tests](https://github.com/abaire/nxdk_low_level_nv2a_tests) | 86 of 86, with both push-buffer parsers | 2026-12-23, commit d8cb15e7 |
| DSP56300 test programs with results captured on MCPX silicon ([dsp56300](https://github.com/xemu-project/dsp56300) goldens) | 527 of 562 cases match; the other 35 are known core-fault cases | 2026-12-23, commit d8cb15e7 |
| [Emusyne hardware research](https://github.com/raddad772/emusyne-hw-research) probe (registers and pixels read on consoles), HLE kernel | 62 of the 143 sections that have a console reference match; the others differ, among them in point and line rasterisation, depth and w-buffer values and texture filter rounding | 2026-12-28, commit 04717f9a |
| [nxdk_low_level_cpu_tests](https://github.com/abaire/nxdk_low_level_cpu_tests) (x87, MMX, SSE, TestFloat) | 15 of 15 | 2026-12-23 |
| Linux kselftests under Xbox Linux 5.8 | 57 of 65; rtcpie fails because Xbox Linux forces the PIT clocksource (no high-resolution timers), and passes with `clocksource=tsc` | 2026-12-23 |
| Titles reaching gameplay in test runs | more than thirty ([list](doc/guide/compatibility.md)) | 2026-12 |

## Why another Xbox emulator?

- **Hardware is the reference.** Output is checked against captures and
  measurements from real consoles. Where no test exists yet, Xermu writes
  one and sends it upstream.
- **Near-native CPU, real machine underneath.** Most guest x86 code runs
  almost unchanged on x86-64, while memory, devices and timing are emulated
  rather than patched over.
- **The NV2A's own arithmetic.** Vulkan shaders interpret the GPU state as
  data and follow the chip's rounding, combiners and vertex programs.
- **Five ways to boot.** A built-in HLE kernel, Xermu's own open guest
  kernel ([oxkrnl](doc/design/oxkrnl.md)), nboxkrnl, or a full BIOS boot.
- **In the open.** The full development history is public, and commit
  messages name the source of each fact.

## The approach

The original Xbox was, in many ways, a PC disguised as a game console. Its
Pentium III processor speaks a familiar x86 language, but its graphics,
audio and system architecture combine into a surprisingly sophisticated
machine. Reproducing that machine faithfully, without sacrificing
performance, is a fascinating engineering challenge. Xermu takes an
unusually direct approach to solving it.

Rather than translating every instruction through a conventional emulation
pipeline, Xermu uses a specialised, guided JIT compiler that lets most
original Xbox x86 code execute almost natively on modern x86-64 processors.
Guest registers are kept in host registers, and instructions are rewritten
or assisted only where the differences between the two machines require it.
This preserves much of the original execution model while avoiding
unnecessary emulation overhead.

The same hardware-oriented philosophy extends throughout the console. The
NV2A graphics processor is reproduced using Vulkan, with shaders
implementing the original GPU's arithmetic and rendering behaviour,
including its depth, stencil, blending and texture operations. The MCPX
audio processor, including its two Motorola DSP56300 cores, receives
dedicated instruction-level emulation and compilation. Rather than relying
on visual approximations or game-specific workarounds, the objective is to
reproduce the actual behaviour of the hardware.

This is supported by an equally interesting approach to accuracy: measuring
the original Xbox and treating its behaviour as the reference
specification. Graphics output is compared against real hardware captures,
while CPU, kernel and peripheral behaviour are investigated and tested
independently. Differences are not simply hidden behind compatibility
hacks; they become opportunities to understand the machine more deeply. The
result is a project where graphics precision, processor behaviour, memory
handling and kernel interfaces are all part of the same engineering effort.

And this is not merely theoretical work. More than thirty games have
reached gameplay in test runs, which should not be confused with complete
compatibility, full-speed performance or a finished release; see
[Status](#status) for the titles and the details.

Xermu also goes beyond simply replacing the console's operating system with
a collection of high-level shortcuts. It includes oxkrnl, an open
replacement for the original Xbox kernel, alongside high-level kernel
emulation and multiple boot paths, extending all the way to booting through
a full BIOS. The project also develops reusable CPU emulation technology,
with potential applications beyond the original Xbox itself.

There is considerable depth behind this work. The source code, test
results and development process are publicly accessible. Recent work
illustrates the level of detail involved: refining polygon offsets, fog,
point sizes, line rendering, blits, render-target behaviour, texture
handling and guest-memory safety. These are not cosmetic improvements; they
address the small hardware-specific details that distinguish an
approximation from a faithful reproduction.

What makes Xermu particularly interesting is the combination of its
ambitions. It pursues near-native CPU execution without abandoning hardware
accuracy, a GPU implementation that takes the original rendering rules
seriously, and a validation process grounded in measurements of actual
hardware. Each part reinforces the others: a fast execution model makes
ambitious emulation practical, while detailed hardware research makes
correctness measurable rather than subjective.

Xermu is still under active development, and full compatibility,
performance and accuracy remain substantial challenges. It is an ambitious
attempt to recreate the original Xbox as a machine, not just imitate the
games it runs: the goal is not simply to get games running, but to
understand and reproduce the machine properly. If its approach succeeds,
the result could be much more than another Xbox emulator: it could become
one of the most technically faithful and performant ways to experience,
investigate and preserve the original console.

| | |
|:---:|:---:|
| ![Turok: Evolution, first-person in the jungle, rendered by Xermu](doc/images/turok-evolution.jpg) | ![Gunvalkyrie, a mission in a canyon, rendered by Xermu](doc/images/gunvalkyrie.jpg) |
| *Turok: Evolution (HLE kernel)* | *Gunvalkyrie (HLE kernel)* |
| ![Crazy Taxi 3: High Roller, driving a taxi, rendered by Xermu](doc/images/crazy-taxi-3.jpg) | ![Kabuki Warriors, a fight on a stage, rendered by Xermu](doc/images/kabuki-warriors.jpg) |
| *Crazy Taxi 3: High Roller (HLE kernel)* | *Kabuki Warriors (HLE kernel)* |
| ![Zapper: One Wicked Cricket, the first level, rendered by Xermu](doc/images/zapper.jpg) | ![Rayman Arena, a race, rendered by Xermu](doc/images/rayman-arena.jpg) |
| *Zapper: One Wicked Cricket (HLE kernel)* | *Rayman Arena (HLE kernel)* |
| ![Fuzion Frenzy, a four-player minigame, rendered by Xermu](doc/images/fuzion-frenzy.jpg) | ![Halo: Combat Evolved, a crewman on the Pillar of Autumn, rendered by Xermu](doc/images/halo-oxkrnl.jpg) |
| *Fuzion Frenzy (guest kernel, oxkrnl)* | *Halo: Combat Evolved (guest kernel, oxkrnl)* |

*Frames from headless test runs with scripted controller input, at the
console's 640×480. More on the [website](https://patrickvl.github.io/Xermu/).*

## Status

Work in progress, with no releases yet. In test runs, more than thirty
titles, among them Halo: Combat Evolved, Turok: Evolution, Crazy Taxi 3, Half-Life 2,
Grand Theft Auto III and The Elder Scrolls III: Morrowind, reach gameplay in
HLE mode, the default; many run below real-time speed. Under Xermu's own
kernel, Halo reaches its first level and Fuzion Frenzy a minigame. See
[Compatibility](doc/guide/compatibility.md) for the list.

- **Kernels:** a built-in HLE kernel (no console files needed), Xermu's own
  open guest kernel ([oxkrnl](doc/design/oxkrnl.md)), nboxkrnl, or a full
  BIOS boot.
- **Graphics:** one push-buffer parser source is compiled for the CPU (the
  default) and as a Vulkan compute shader, and both give identical images;
  drawing runs in Vulkan on a render thread; the guest sees the results a fixed emulated
  time later ([lag model](doc/design/nv2a-renderer.md#lag-model-and-render-thread)).
  Method and pusher errors, vertex decoding, pixel conversions, sample
  points and polygon offset were corrected against results measured on a
  console.
- **Accuracy:** see [the table above](#measured-on-the-consoles-terms).
- **Media:** game folders, Xbox disc images and archives, streamed.
- **Frontend:** a title library, one settings panel, rebindable keyboard,
  mouse and gamepad input, console controls (eject, discs, power), video
  standards (NTSC-M, NTSC-J, PAL-I, PAL-M, PAL 60 Hz), an activity overlay,
  controller input recording, community game patches
  ([Settings > Patches](doc/guide/settings.md#game-patches)), online play
  through Insignia with [fair-play rules](doc/guide/settings.md#fair-play-online).
- **Hosts:** x86-64 Linux (where titles are tested), Windows and FreeBSD
  (built and tested in CI), and macOS (built and tested in CI until
  2026-12-07, when the macOS jobs were switched off; no title run on a Mac
  yet). ARM64 is planned.

Labelled preview builds are planned. A full release waits until Xermu runs
faster than the real console, is fully accurate, and runs every title out of
the box.

## Background

Xermu is written by Patrick van Logchem ([PatrickvL](https://github.com/PatrickvL)),
who has worked on Xbox emulators since 2008, on Dxbx and Cxbx-Reloaded; the
[about page](https://patrickvl.github.io/Xermu/about.html) has the history,
and how AI assistance is used.

- **Written for Xermu.** The code is Xermu's own, not taken from other
  emulators. The exceptions are listed: the nboxkrnl files ported into the
  open guest kernel, and the tables derived from other projects, are in
  [oxkrnl/NOTICE](oxkrnl/NOTICE); libraries such as SDL3, Dear ImGui and
  glslang are build dependencies under their own licences. Leaked Microsoft
  source code and debug symbols are not used.
- **Learned from open sources.** Other emulators, open kernels and NV2A
  documentation were studied for how the hardware behaves, within their
  licences; each is named under [Credits](#credits), and commit messages
  name the source of a fact where one was used.
- **Checked against consoles.** The reference is results measured on real
  hardware: abaire's NV2A test suites, the Xbox kernel test suite and the
  Emusyne hardware probe. Where a question had no answer yet, Xermu wrote
  new tests and sent them upstream: as of 2026-12-18, 39 merged pull requests
  to [nxdk_pgraph_tests](https://github.com/abaire/nxdk_pgraph_tests), more
  to abaire's other test suites, kernel API tests proposed to the
  [Xbox kernel test suite](https://github.com/Cxbx-Reloaded/xbox_kernel_test_suite),
  and fixes merged into [nboxkrnl](https://github.com/ergo720/nboxkrnl).

## Quick start

```bash
git clone https://github.com/PatrickvL/Xermu.git && cd Xermu
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
./build/xermu                         # the title library
./build/xermu path/to/default.xbe     # or a game folder, disc image or archive
```

You need CMake 3.21+, a C++20 compiler and a GPU with a Vulkan 1.2 driver.
No BIOS or kernel files are needed. ROMs, kernels and games are not
included. Press F2 (or Ctrl+Comma) for settings, F1 (or Ctrl+O) for the library, ? for every shortcut.

## Documentation

- **[User guide](doc/guide/README.md):** [getting started](doc/guide/getting-started.md),
  [running titles](doc/guide/running-titles.md), [controls](doc/guide/controls.md),
  [settings](doc/guide/settings.md), [compatibility](doc/guide/compatibility.md),
  [FAQ](doc/guide/faq.md).
- **[Design notes](doc/design/README.md):** [architecture](doc/design/architecture.md),
  [CPU and timing](doc/design/cpu-jit.md), [renderer](doc/design/nv2a-renderer.md),
  [audio](doc/design/apu.md), [kernels](doc/design/kernels.md),
  [building and testing](doc/design/building.md), [roadmap](doc/design/roadmap.md).

Xermu's CPU core can also be used on its own, as a library or as a drop-in
for lib86cpu users such as [nxbx](https://github.com/ergo720/nxbx): see
[cpu-library.md](doc/design/cpu-library.md).

## Credits

Xermu learns from other projects without copying their code, except for the
nboxkrnl files ported into oxkrnl ([oxkrnl/NOTICE](oxkrnl/NOTICE)). What each
was used for: [architecture.md](doc/design/architecture.md#references).

- Emulators: [xemu](https://github.com/xemu-project/xemu) (GPL-2.0),
  [Cxbx-Reloaded](https://github.com/Cxbx-Reloaded/Cxbx-Reloaded) (GPL-2.0-or-later),
  [nxbx](https://github.com/ergo720/nxbx) (GPL-3.0-only),
  [xbased](https://github.com/crazyriddler/xbased) (GPL-3.0-or-later),
  [Xenia](https://github.com/xenia-project/xenia) (BSD-3-Clause) and, for
  reference only, [Emusyne](https://github.com/raddad772/emusyne)
  (PolyForm Noncommercial).
- Kernels: [nboxkrnl](https://github.com/ergo720/nboxkrnl) (GPL-2.0-or-later).
- NV2A documentation: [envytools](https://github.com/envytools/envytools),
  [nouveau](https://nouveau.freedesktop.org/) (Linux and Mesa) and nxdk's
  [pbkit](https://github.com/XboxDev/nxdk), all MIT.
- Results measured on consoles: [Emusyne hardware research](https://github.com/raddad772/emusyne-hw-research),
  raddad772 (results and notes CC-BY-4.0, probe code GPL-2.0-or-later);
  abaire's [nxdk_pgraph_tests](https://github.com/abaire/nxdk_pgraph_tests) (MIT)
  and [nxdk_low_level_nv2a_tests](https://github.com/abaire/nxdk_low_level_nv2a_tests)
  (public domain); the [Xbox kernel test suite](https://github.com/Cxbx-Reloaded/xbox_kernel_test_suite)
  (GPL-3.0), which checks the kernels.
- Gamepad mappings: the community [SDL_GameControllerDB](https://github.com/mdqinc/SDL_GameControllerDB)
  (zlib), fetched at build time and built into the frontend.

Game patches are not included: on request, Xermu fetches them from their
sources into the user's folder and shows each patch's author, source and
licence.

Title metadata is not included either: on request (Settings > Library >
Title names), Xermu fetches the names, regions, editions and release dates
from [xdb](https://github.com/xemu-project/xdb) (xemu project, no licence
stated) and [GameDB-XBOX](https://github.com/niemasd/GameDB-XBOX) (Niema
Moshiri, GPL-3.0) into the user's folder.

## License

GNU General Public License v3.0 or later; see [LICENSE](LICENSE). The guest
kernel's files in `oxkrnl/` are GPL-2.0-or-later (see [oxkrnl/NOTICE](oxkrnl/NOTICE)). Third-party dependencies keep their
own licences.
