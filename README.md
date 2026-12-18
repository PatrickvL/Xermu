# Xermu

An original Xbox emulator. Xermu runs the console's x86 code through a JIT
that keeps guest instructions almost native, models the Xbox hardware
(the NV2A GPU, the MCPX audio processor, USB, network, disc drive and the
rest) and renders through Vulkan, with the NV2A's own arithmetic in the
shaders. The aim is output identical to real hardware, at faster than
real-time speed.

**Website:** <https://patrickvl.github.io/Xermu/>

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
- **Graphics:** the NV2A's push buffer is parsed on the CPU and drawn in
  Vulkan on a render thread; the guest sees the results a fixed emulated
  time later ([lag model](doc/design/nv2a-renderer.md#lag-model-and-render-thread)).
  Method and pusher errors, vertex decoding, pixel conversions, sample
  points and polygon offset were corrected against results measured on a
  console.
- **Accuracy, measured 2026-12-15:** 3833 of 3953 nxdk_pgraph_tests images
  bit-exact (96.96 %, 86 of 115 suites fully); 332 of 378 kernel test suite
  tests under HLE and oxkrnl alike (333 with Xermu's test stub public key);
  70 of 78 nxdk_low_level_nv2a_tests.
- **Media:** game folders, Xbox disc images and archives, streamed.
- **Frontend:** a title library, one settings panel, rebindable keyboard,
  mouse and gamepad input, console controls (eject, discs, power), video
  standards (NTSC-M, NTSC-J, PAL-I, PAL-M, PAL 60 Hz), an activity overlay,
  controller input recording, community game patches
  ([Settings > Patches](doc/guide/settings.md#game-patches)), online play
  through Insignia with [fair-play rules](doc/guide/settings.md#fair-play-online).
- **Hosts:** x86-64 Linux (where titles are tested), Windows, FreeBSD and
  macOS (built and tested in CI; no title run on a Mac yet). ARM64 is
  planned.

Releases for end users wait until Xermu runs faster than the real console,
is fully accurate, and runs every title out of the box.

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

Game patches are not included: on request, Xermu fetches them from their
sources into the user's folder and shows each patch's author, source and
licence.

## License

GNU General Public License v3.0 or later; see [LICENSE](LICENSE). The guest
kernel's files in `oxkrnl/` are GPL-2.0-or-later (see [oxkrnl/NOTICE](oxkrnl/NOTICE)). Third-party dependencies keep their
own licences.
