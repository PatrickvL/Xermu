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

*Frames from headless test runs with scripted controller input, at the
console's 640×480.*

## Status

Work in progress, with no releases yet. In test runs, titles such as Halo:
Combat Evolved, Turok: Evolution, Crazy Taxi 3, Rayman Arena, Gauntlet: Dark
Legacy and The Elder Scrolls III: Morrowind reach gameplay with graphics and
sound in HLE mode, the default; many run below real-time speed. See
[Compatibility](doc/guide/compatibility.md) for the list.

- **Kernels:** a built-in HLE kernel (no console files needed), Xermu's own
  open guest kernel (oxkrnl), nboxkrnl, or a full BIOS boot.
- **Media:** game folders, Xbox disc images and archives, streamed.
- **Frontend:** a title library, one settings panel, rebindable keyboard,
  mouse and gamepad input, console controls (eject, discs, power), online
  play through Insignia with [fair-play rules](doc/guide/settings.md#fair-play-online).
- **Hosts:** x86-64 Linux (where titles are tested), Windows, FreeBSD and
  macOS (built and tested in CI; no title run on a Mac yet). ARM64 is
  planned.

Releases for end users wait until Xermu runs faster than the real console,
is fully accurate, and runs every title out of the box.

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

Xermu learns from other projects without copying their code: [xemu](https://github.com/xemu-project/xemu),
[Cxbx-Reloaded](https://github.com/Cxbx-Reloaded/Cxbx-Reloaded),
[nxdk_pgraph_tests](https://github.com/abaire/nxdk_pgraph_tests),
[nboxkrnl](https://github.com/ergo720/nboxkrnl), [nxbx](https://github.com/ergo720/nxbx)
and [Xenia](https://github.com/xenia-project/xenia). The
[Xbox kernel test suite](https://github.com/Cxbx-Reloaded/xbox_kernel_test_suite)
checks its kernels.

## License

GNU General Public License v3.0 or later; see [LICENSE](LICENSE). The guest
kernel's files in `oxkrnl/` are GPL-2.0-or-later (see [oxkrnl/NOTICE](oxkrnl/NOTICE)). Third-party dependencies keep their
own licences.
