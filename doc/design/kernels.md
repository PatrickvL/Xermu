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
skipped otherwise). Two public-key tests need the retail XBE public key,
found at run time in a BIOS image you supply (`XERMU_TEST_KERNEL_SUITE_BIOS`);
without one they are reported as skipped. Minimum pass counts, scores and
skips: [testing.md](testing.md#xbox-kernel-test-suite).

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
  of a 32-byte EEPROM key file), else, only when the user opts in (the
  setting **Certificate key from BIOS**, `xermu_capture
  --cert-key-from-bios`, `XERMU_CERT_KEY_BIOS=1`; off by default), the one
  in the user's own BIOS (`--bios`, a BIOS in data/, or `XERMU_KEY_BIOS`, as
  for the XBE public key; in the frontend, for a title's boot, the BIOS,
  MCPX ROM and RC4 key file it found for BIOS boots); without one under a zero key, which matches no
  console. Opt-in because it changes every title's keys: saves signed under
  the zero key (a title's save signatures use XboxSignatureKey) do not
  verify under the BIOS's key, and the other way round; a title may then
  call such a save damaged.
  oxkrnl gets the key from the loader the same way. The boot log says only
  `certificate key: from file`, `from BIOS` or `zero`. Not opted in, no
  BIOS is read for the key at all. The buffers that held the BIOS, the MCPX
  ROM, an RC4 key or the key itself are zeroed (volatile stores) before
  they are reused or freed.
- The certificate key in a BIOS (`bios_cert_key.hpp`): the 2BL keeps the
  EEPROM key at +0x6C and the certificate key at +0x7C of the decrypted 2BL
  (public: xbox-scene's "Understanding the Xbox boot process / flash
  structures"), the two the 2BL hands the kernel. The 2BL is the 24 KB
  below the image's top 512 bytes, RC4-decrypted with the key in the user's
  MCPX 1.0 ROM (or an RC4 key file), or in plain view. A candidate is taken
  without knowing the key in advance when the region decrypts to a 2BL
  (the magic 0x7854794A at +0x5FE4, which the MCPX ROM itself checks), the
  field is not one repeated byte (erased), and, when the user's EEPROM is
  given, the EEPROM key beside it verifies that EEPROM's security-section
  HMAC (the kernel's own check); else the key stays zero. MCPX 1.1 BIOSes
  (their 2BL is decrypted by the FBL) are not read. The key is read
  locally and held in memory only: not written, sent or logged.
  Titles read them through their imports (ordinals 353, 325, 354);
  system link depends on XboxLANKey (an HLE kernel that leaves it empty
  reaches only copies of itself, xbased issue 642). Two instances of the same
  title on one system link need the same certificate key (or both none)
  and a network that carries LAN broadcasts between them: the NAT does
  not, the bridged backend (roadmap 2.3) is to. Not yet tried.
- XBE integrity checks for the online warning, EEPROM import, the console
  language and video settings.
- `XERMU_HLE_TRACE=1` traces every kernel call (by default the first 16 per
  ordinal).

HLE uses cycle time, as the guest kernels do
([cpu-jit.md](cpu-jit.md#214-guest-time)); `XERMU_CYCLE_TIME=0` brings back
the step timing model.

Kernel call time (on by default since 2027-01-02; `XERMU_HLE_CALL_TIME=0`
turns it off): each kernel call that returns to its caller
is charged, as device time, the cycles the retail kernel's export took under
cycle time (`hle/hle_call_cost.hpp`). Exports whose work follows a size
argument (copies, fills, file reads and writes) get a per-KiB term. A wait is
charged its CPU part once, when it returns; the wait itself is the
scheduler's. The table (`hle/hle_call_costs.inc`) holds numbers only. It is
generated by `tools/gen_hle_call_costs.py` from `xermu_capture` runs under a
user-supplied BIOS with `XERMU_KCALL_METER=FILE`
(`src/tools/kernel_call_meter.hpp`). Exports the runs never called carry
their family's median. The costs are as accurate as the uncalibrated P6
cycle table. With it on, loops that poll only a time query that changes
with device ticks (KeQueryInterruptTime, KeQueryPerformanceFrequency,
KeQuerySystemTime) skip to the next tick like the timer-port polls, their
iterations charged. KeQuerySystemTime stores through its argument and pops
it, overwriting that stack slot until the next iteration's push: the skip's
check holds such stores aside and accepts the iteration only if every one is
back to what memory holds at its end (at most 16 per iteration).
KeQueryPerformanceCounter moves within a tick, so its loops run as written.

The default was chosen after two speed measurements. The first was a census of 16 in-game titles, one 45 s window per
setting. The second was an A/B/B/A recheck of four outliers:
- AMF Extreme Bowling: about 2% faster with it on.
- Jurassic Park Operation Genesis: 12-13% slower. The title submits more draws per guest second with it on, a different
  workload rather than overhead.
- Spyro: inconclusive.
- Unreal Championship: not comparable, because the two settings reach different spots.

States saved with it off are refused with it on, and the reverse, because the setting is the save-state key field
`hle_call_time`.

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
| 0x203–0x205 | clock increment, boot time | time since boot, on device time: the clock interrupt's KeInterruptTime increment and KeTickCount |
| 0x206–0x208, 0x20A | `IO_START`, `IO_RETRY`, `IO_QUERY`, `IO_CHECK_ENQUEUE` | asynchronous file I/O packets, served by the host (`nboxkrnl_io.hpp`) |
| 0x20D–0x20E | XBE path | the launch path |
| 0x20F–0x210 | ACPI time | the ACPI timer (the PM timer's count on device time) |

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
