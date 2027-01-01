# Xermu design notes

Technical notes on how Xermu works, for contributors. They change with the
code; for using Xermu, see the [user guide](../guide/README.md).

| Note | Contents |
|---|---|
| [architecture.md](architecture.md) | the parts and how they fit, principles, references |
| [cpu-jit.md](cpu-jit.md) | the CPU core: trace JIT, memory, SMC, faults, logging, machine lifetime, guest time |
| [xbox-machine.md](xbox-machine.md) | the Xbox devices, networking and the online-safe gate, title updates, XBE loader |
| [device-threading.md](device-threading.md) | device threads and how their results are committed |
| [nv2a-renderer.md](nv2a-renderer.md) | the Vulkan NV2A renderer, GPU requirements and fallbacks, accuracy checks |
| [nv2a-xemu-lessons.md](nv2a-xemu-lessons.md) | NV2A accuracy lessons from xemu's fixes and what hardware settled |
| [apu.md](apu.md), [apu-vp-best-guesses.md](apu-vp-best-guesses.md) | sound: APU, DSPs, AC'97, host output; undocumented voice-processor guesses |
| [kernels.md](kernels.md) | HLE, oxkrnl, nboxkrnl, kernel images, BIOS boots; the kernel test suite |
| [oxkrnl.md](oxkrnl.md), [kernel-sources.md](kernel-sources.md) | the open guest kernel; a comparison of the kernel sources it ports from |
| [memory-manager.md](memory-manager.md) | how the stock kernel hands out physical pages: PFN database, free lists, contiguous claims, relocation |
| [chip-catalog.md](chip-catalog.md) | plan: chips as a reusable catalog (cermu), decoupled without slowdown; NV2A as an NV-family chip |
| [cpu-library.md](cpu-library.md) | the CPU core as a library, and the lib86cpu shim for nxbx |
| [gdb-stub.md](gdb-stub.md) | the GDB remote stub: packets served, cost when off, tests |
| [save-states.md](save-states.md) | save states: how to add a device, contents, format and reproducibility key, drain, determinism, steps (step 1 built) |
| [arm64-host.md](arm64-host.md) | plan for ARM64 hosts (Apple silicon, Windows on ARM, Linux, Android) |
| [building.md](building.md) | building, options, tests, CI, packages, headless tools, command line, environment variables, repository layout |
| [compat-reports.md](compat-reports.md) | the Report compatibility dialog: the service-neutral report, its targets (EmuReady, web forms), privacy rules |
| [releases.md](releases.md) | plan: releases, versioning and branches, the update check per OS, tools to evaluate (waits for the release bar) |
| [status.md](status.md) | measured state per area, with the commits that recorded it |
| [testing.md](testing.md) | every test suite: what it covers, score, date, commit, how to run it; open hardware questions |
| [roadmap.md](roadmap.md) | planned work |
