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
             │ Xbox machine (src/xbox/): PIC, PIT, PCI, SMBus (EEPROM, SMC,     │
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
| Guest time | `src/xbox/device_clock.hpp` | Device ticks on emulated time; step or cycle-time cost model; held to the wall clock. [cpu-jit.md](cpu-jit.md#214-guest-time) |
| Devices | `src/xbox/` | Modelled from data sheets and hardware behaviour, with bus timing. [xbox-machine.md](xbox-machine.md) |
| Kernels | `src/xbox/hle/`, `oxkrnl/` | HLE by default; oxkrnl, nboxkrnl, kernel images and BIOS boots. [kernels.md](kernels.md) |
| GPU | `src/gpu/`, `src/xbox/nv2a.hpp` | Vulkan renderer with NV2A arithmetic in shaders. [nv2a-renderer.md](nv2a-renderer.md) |
| Audio | `src/xbox/apu*.hpp`, `ac97.hpp` | Voice processor, DSP56300 interpreter and JIT, AC'97 to the host. [apu.md](apu.md) |
| Threads | | Only the APU runs on a device thread; results commit on emulated time. [device-threading.md](device-threading.md) |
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
  projects are learn-only references, credited by name: xemu, Cxbx-Reloaded,
  nxdk_pgraph_tests, nboxkrnl, nxbx, Xenia.

## References

| Project | Used for |
|---|---|
| [xemu](https://github.com/xemu-project/xemu) | hardware behaviour of the NV2A, APU and devices (learn-only) |
| [Cxbx-Reloaded](https://github.com/Cxbx-Reloaded/Cxbx-Reloaded) | kernel behaviour and structure layouts (learn-only) |
| [nxdk_pgraph_tests](https://github.com/abaire/nxdk_pgraph_tests) | NV2A behaviour captured on hardware |
| [Xbox kernel test suite](https://github.com/Cxbx-Reloaded/xbox_kernel_test_suite) | kernel behaviour recorded on a console |
| [nboxkrnl](https://github.com/ergo720/nboxkrnl), [nxbx](https://github.com/ergo720/nxbx) | a guest kernel to boot, and a lib86cpu user of the CPU core |
| [Xenia](https://github.com/xenia-project/xenia) | CPU↔GPU memory sharing techniques (learn-only) |
