# Kernels and boot modes

An Xbox title calls the console's kernel (`xboxkrnl.exe`) for memory,
threads, files, video modes and the rest. Xermu can provide that kernel in
several ways:

| Mode | Command line | What runs the kernel |
|---|---|---|
| **HLE** (default) | `xermu game.xbe` | Xermu's host-side kernel in C++ (`src/systems/microsoft/xbox/hle/`) |
| **oxkrnl** | `--xkernel build/oxkrnl/xboxkrnl.exe [game.xbe]` | Xermu's open guest kernel (`oxkrnl/`), as guest code |
| **nboxkrnl** | `--nboxkrnl nboxkrnl.exe game.xbe` | [nboxkrnl](https://github.com/ergo720/nboxkrnl), as guest code, with a host interface |
| **Kernel image** | `--kernel xboxkrnl.exe game.xbe` | a kernel image booted from its entry point with the oxkrnl hand-off |
| **BIOS** | `--bios bios.bin [--mcpx mcpx.bin]` | whatever the BIOS carries, from the reset vector |

The guest-kernel modes read titles from a disc image in the emulated DVD
drive (`--dvd`), as a console does; HLE reads the title's folder or image
directly as D:.

## Measured against the kernel test suite

The [Xbox kernel test suite](https://github.com/Cxbx-Reloaded/xbox_kernel_test_suite),
whose expected results were recorded on a console, runs as ctests when its
XBE is supplied (`XERMU_TEST_KERNEL_SUITE_XBE`, `XERMU_TEST_KERNEL_SUITE_FULL_XBE`;
skipped otherwise). The tests' minimum pass counts are:

| Suite | HLE | oxkrnl |
|---|---|---|
| original, 87 tests | 85 (`hle_kernel_test_suite`) | 84 (with `XERMU_TEST_KERNEL_SUITE_MIN=84`) |
| expanded, 378 tests | 331 (`hle_kernel_test_suite_full`) | 331 (`xkernel_test_suite`) |

Two public-key tests need the retail XBE public key, found at run time in a
BIOS image you supply (`XERMU_TEST_KERNEL_SUITE_BIOS`); without one they are
reported as skipped.

Measured on 2026-12-15 (main 1df399f to 5e8dde5), expanded suite, no retail
key: HLE and oxkrnl both pass 332, 1 fails (319 RtlWalkFrameChain walks 11
frames where 8 are expected), 2 skip for the missing key and 43 are skipped by
the suite itself.

Measured on 2026-12-23 (main d8cb15e7), the suite's expand-kernel-api-tests
build of 2026-12-18: HLE and oxkrnl both pass 338 of the 339 tests it
counts (39 skip themselves); XcVerifyPKCS1Signature fails with the debug key
and passes on both kernels with the retail key from a user's BIOS. A newer
build of the suite (a pull request branch at 5b3173d, 100 tests counted),
run on 2026-12-27 (main 7d0ca25e): 97 of 100 on both kernels
([status.md](status.md#kernels)).

## HLE kernel

`src/systems/microsoft/xbox/hle/`: the XBE loader points each kernel thunk at a stub that
traps (`INT 0x20`) into C++ implementations of the exports, and a
synthesized `xboxkrnl.exe` image at the real kernel address carries the
export table, data exports and the structures titles look at. It is the
fast mode and needs no files from a console.

- Dispatcher objects, timers, DPCs and APCs; the scheduler runs the
  highest-priority ready thread. DPC and kernel-timer behaviour follows the
  console results recorded in the kernel test suite.
- The title's DVD is a host folder, a disc image or an archive; the hard
  disk is a host folder with FATX-style partitions; disc and hard-disk reads
  take the drive's time (`XERMU_IDE_TIMING=instant` skips it, offline).
- Relaunches (`XLaunchNewImage`) stop every thread and boot the new XBE in
  a fresh machine; title updates are kept out by default
  ([xbox-machine.md](xbox-machine.md), Title updates).
- User memory (`NtAllocateVirtualMemory`) is mapped at VA = PA, each
  reservation a 64 KB-aligned block of RAM. When such a reservation fails
  (a title making many small ones, such as Jet Set Radio Future), page
  mapping switches on: that reservation and later ones get their own VAs in
  0x40000000–0x7FFDFFFF and take RAM only when committed, in 64 KB clusters
  while one is free, else in scattered 4 KB pages. Where the host can map at
  that granularity the pages are also mapped into the fastmem window, so JIT
  code reaches them directly. Kernel calls that take title buffers handle
  pages that are not adjacent in RAM. `XERMU_HLE_PAGED_VM=1` maps pages from
  boot, `=0` never.
- Title keys (LAN, signature and alternate signature keys, for save
  signatures and system link) are derived from the title's certificate
  under the user's own certificate key (`XERMU_CERT_KEY`, or the second half
  of a 32-byte EEPROM key file); without one under a zero key, which
  matches no console. oxkrnl gets the key from the loader the same way.
- XBE integrity checks for the online warning, EEPROM import, the console
  language and video settings.
- `XERMU_HLE_TRACE=1` traces every kernel call (by default the first 16 per
  ordinal).

HLE uses cycle time, as the guest kernels do
([cpu-jit.md](cpu-jit.md#214-guest-time)); `XERMU_CYCLE_TIME=0` brings back
the step timing model.

## oxkrnl

Xermu's own open-source kernel, in `oxkrnl/` (GPL-2.0-or-later, built with
clang for i386 and `lld-link`). It is freestanding and does not depend on
Xermu's sources, so it can become a separate project and, later, run on a
modded console. It boots with cycle-time timing. Its goals, layout,
toolchain, tests, port plan and the titles tested under it are in
[oxkrnl.md](oxkrnl.md); [kernel-sources.md](kernel-sources.md) compares the
open-source kernel sources it ports from.

## nboxkrnl

[nboxkrnl](https://github.com/ergo720/nboxkrnl) is a GPL-2.0 re-implementation
of the kernel by ergo720 and others, built as a 32-bit PE at `0x80010000`.
It runs as guest code, programs the hardware itself, and talks to the
emulator through I/O ports `0x200`–`0x210`, which do not exist on a console
(`src/systems/microsoft/xbox/nboxkrnl_host.hpp`):

| Port | Name | Purpose |
|---|---|---|
| 0x200 | `DBG_STR` | guest address of a debug string |
| 0x201 | `MACHINE_TYPE` | Xbox, Chihiro or development kit |
| 0x202 | `ABORT` | stop emulation |
| 0x203–0x205 | clock increment, boot time | time since boot |
| 0x206–0x208, 0x20A | `IO_START`, `IO_RETRY`, `IO_QUERY`, `IO_CHECK_ENQUEUE` | asynchronous file I/O packets, served by the host (`nboxkrnl_io.hpp`) |
| 0x20D–0x20E | XBE path | the launch path |
| 0x20F–0x210 | ACPI time | the ACPI timer |

`src/systems/microsoft/xbox/nboxkrnl_boot.hpp` loads the PE and builds its page tables;
`nboxkrnl_keys.hpp` passes the EEPROM and certificate keys;
`nboxkrnl_paths.hpp` sets up the XBE path and partitions. The kernel itself
is not part of Xermu: build it from its repository.

## Kernel images and BIOS boots

`--kernel` boots a kernel PE through the oxkrnl hand-off
(`src/systems/microsoft/xbox/xkernel_boot.hpp`). `--bios` starts at the reset vector with the
flash ROM; with `--mcpx` the hidden boot ROM runs, and without it an X-code
interpreter (`src/systems/microsoft/xbox/mcpx_boot.hpp`) does its work, which is enough for
the open Cromwell BIOS to boot to its menu. Files for these modes must come
from your own console, or be open-source.
