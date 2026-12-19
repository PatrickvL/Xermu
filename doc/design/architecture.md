# Architecture

Xermu emulates the original Xbox: a 733 MHz Pentium III, NVIDIA's NV2A GPU
and MCPX southbridge (audio, USB, network, IDE), 64 MB of shared RAM, and
the console's kernel. The aim is output identical to real hardware, at
faster than real-time speed; enhancements come later and must not
compromise that.

```
             ┌──────────────────────── emulation thread ────────────────────────┐
 guest code ─▶ CPU core: JIT rewriting x86-32 traces into x86-64 (src/cpu/)    │
             │   │ MMIO, port I/O, interrupts, device ticks on emulated time    │
             │   ▼                                                              │
             │ Xbox machine (src/systems/microsoft/xbox/): PIC, PIT, PCI, SMBus (EEPROM, SMC,     │
             │ video encoder), IDE + DVD, USB OHCI, NVNet + NAT, AC'97, flash  │
             │   │                 │                         │                  │
             │   ▼                 ▼                         ▼                  │
             │ kernel: HLE (C++)   NV2A: push buffer parser  APU ── device thread│
             │ or a guest kernel   (CPU or GPU) ─▶ Vulkan    (voices, GP/EP DSP) │
             └────────────────────────────────────┬─────────────────────────────┘
                                                  ▼
                       frontend thread: scanout, presentation, ImGui UI, input, host audio
```

## Components

| Part | Where | Notes |
|---|---|---|
| CPU core | `src/cpu/` | Guest registers live in host registers; only memory accesses, privileged instructions and control flow are rewritten. Fastmem (one 4 GB host window) with MMIO through host page faults, a soft TLB for paging, self-modifying code detection, block linking. [cpu-jit.md](cpu-jit.md) |
| Guest time | `src/systems/microsoft/xbox/device_clock.hpp` | Device ticks on emulated time; step or cycle-time cost model; held to the wall clock. [cpu-jit.md](cpu-jit.md#214-guest-time) |
| Devices | `src/systems/microsoft/xbox/` | Modelled from data sheets and hardware behaviour, with bus timing. [xbox-machine.md](xbox-machine.md) |
| Kernels | `src/systems/microsoft/xbox/hle/`, `oxkrnl/` | HLE by default; oxkrnl, nboxkrnl, kernel images and BIOS boots. [kernels.md](kernels.md) |
| GPU | `src/gpu/`, `src/systems/microsoft/xbox/nv2a.hpp` | Vulkan renderer with NV2A arithmetic in shaders. [nv2a-renderer.md](nv2a-renderer.md) |
| Audio | `src/chip/sound/mcpx_apu/`, `ac97_controller.hpp` | Voice processor, DSP56300 interpreter and JIT, AC'97 to the host. [apu.md](apu.md) |
| Threads | | The APU and the NV2A render thread run beside the CPU; their results commit on emulated time. [device-threading.md](device-threading.md) |
| Media | `src/vfs/` | Folders, disc images (XISO, CCI, CSO) and archives as discs, streamed. |
| Frontend | `src/frontend/`, `src/main.cpp` | Library, settings, input bindings, console controls, network UI. [User guide](../guide/README.md) |
| Library use | `include/xermu/` | The CPU core alone, or as a lib86cpu drop-in. [cpu-library.md](cpu-library.md) |

## Principles

- **Faithful by default.** Guest-visible behaviour follows the hardware
  (device layout, timing, defaults); kernels are adjusted along when a
  device model changes. Enhancements are options and are labelled.
- **Measure, then place.** Serial, guest-visible work runs on the CPU;
  per-element work runs on the GPU; where both give bit-identical results,
  the faster one on the actual machine is chosen by measurement.
- **One source for CPU and GPU.** New shader code also compiles as C++, with
  a conformance test.
- **Deterministic when asked.** With device threads off, runs repeat
  exactly; nothing of one emulated machine outlives it
  ([cpu-jit.md](cpu-jit.md#213-machine-lifetime)).
- **Fair online play.** While networked, no patches or speed changes; only
  presentation enhancements ([settings](../guide/settings.md#fair-play-online)).
- **Portable.** Every optional Vulkan feature is detected at run time, with
  a fallback.
- **Clean sources.** No Microsoft- or Dolby-derived code or data. Other
  projects are learn-only references, credited by name under
  [References](#references).

## References

Learn-only unless the row says otherwise; licences as stated in each
project's licence file or source headers.

| Project | Licence | Used for |
|---|---|---|
| [xemu](https://github.com/xemu-project/xemu) | GPL-2.0 | hardware behaviour of the NV2A, APU and devices |
| [Cxbx-Reloaded](https://github.com/Cxbx-Reloaded/Cxbx-Reloaded) | GPL-2.0-or-later | kernel behaviour and structure layouts |
| [nboxkrnl](https://github.com/ergo720/nboxkrnl) | GPL-2.0-or-later | a guest kernel to boot; files ported into oxkrnl, listed in [oxkrnl/NOTICE](../../oxkrnl/NOTICE) |
| [nxbx](https://github.com/ergo720/nxbx) | GPL-3.0-only | a lib86cpu user of the CPU core; CMOS and EEPROM details |
| [xbased](https://github.com/crazyriddler/xbased) | GPL-3.0-or-later | root causes of kernel I/O bugs (missing names, pending disc reads), the HRTF tap format, AvSetDisplayMode |
| [Xenia](https://github.com/xenia-project/xenia) | BSD-3-Clause | CPU↔GPU memory sharing techniques |
| [Emusyne](https://github.com/raddad772/emusyne) | PolyForm Noncommercial 1.0.0 | read for reference only; no code (the licence is not GPL-compatible) |
| [Emusyne hardware research](https://github.com/raddad772/emusyne-hw-research), raddad772 | results and notes CC-BY-4.0; probe code GPL-2.0-or-later or PolyForm Noncommercial | console register and pixel values for the NV2A, CPU and PFIFO ([nv2a-renderer.md](nv2a-renderer.md#checking-accuracy)); APU DSP clock, instruction cycles and DMA timing |
| [XODK](https://github.com/kooscode/xodk) | MIT | its GP effects program and driver configuration as a DSP regression test (`tests/xodk`), console cycle costs of the effects |
| [nxdk_pgraph_tests](https://github.com/abaire/nxdk_pgraph_tests) | MIT | NV2A behaviour captured on hardware |
| [nxdk_low_level_nv2a_tests](https://github.com/abaire/nxdk_low_level_nv2a_tests) | public domain (Unlicense) | NV2A register behaviour (PGRAPH RDI, M2MF, PTIMER, PFIFO) |
| [envytools](https://github.com/envytools/envytools) | MIT | NV2A register and method documentation, PGRAPH and pusher errors |
| nouveau ([Linux](https://www.kernel.org/), [Mesa](https://gitlab.freedesktop.org/mesa/mesa)) | MIT | register bit and method names (NSOURCE bits, point sprite modes) |
| [pbkit](https://github.com/XboxDev/nxdk) (nxdk) | MIT | how titles built with nxdk drive the NV2A (RAMHT, pusher error handling) |
| [Xbox kernel test suite](https://github.com/Cxbx-Reloaded/xbox_kernel_test_suite) | GPL-3.0 | kernel behaviour recorded on a console |
