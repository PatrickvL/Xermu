# The open Xbox kernel (`oxkrnl/`)

A freestanding, open-source replacement for the original Xbox kernel
(`xboxkrnl.exe`) that runs as guest code: under Xermu's full-system (LLE)
emulation now, on a modded console later.  Xermu's host-side HLE kernel
(`src/systems/microsoft/xbox/hle/`) stays as the fast mode.

## Goals and non-goals

Goals:

- **Binary compatible with retail XBEs.**  Same image base (0x80010000),
  all 378 exports at their ordinals with the original calling conventions
  and argument sizes, the structure layouts titles touch (KPCR, KTHREAD,
  dispatcher objects, DPCs, timers) and the same NTSTATUS behaviour.
- **Real hardware only.**  Drivers program the Xbox's registers (PIC, PIT,
  ACPI timer, CMOS, PCI, SMBus, IDE/ATAPI, NV2A, ...).  No emulator-only
  I/O ports.  If Xermu lacks a register the kernel needs, Xermu's device
  model gets it (as it got the COM1 UART), checked against xemu or the
  hardware.
- **Standalone.**  `oxkrnl/` is its own CMake project with its own headers
  and toolchain; it includes nothing from Xermu's `src/`.  It could move to
  its own repository unchanged.  Its only interface to a loader is the
  entry state the 2BL leaves plus an optional boot information block.
- **Testable.**  Milestones on the debug serial port; every phase is
  checked by booting XDK samples under Xermu and comparing with HLE.

Non-goals (for now):

- Running on an unmodified retail console (impossible, see below).
- Kernel debugger (KD), devkit-only exports beyond stubs, Chihiro and
  devkit hardware variants.
- Replacing the HLE kernel: it stays the default and fast mode.
- MSVC builds.  clang only (the MSVC ABI is used, so porting MSVC code
  from nboxkrnl stays easy).

## Layout

```
oxkrnl/
  CMakeLists.txt              standalone project -> xboxkrnl.exe
  NOTICE                      origin and licence of everything not written here
  cmake/clang-i386-xbox.cmake toolchain: clang + lld-link, i386 PE, freestanding
  cmake/gen_exports.cmake     .def file and stubs from the export table
  include/xboxkrnl/           freestanding headers, also usable by host code
    exports.inc               X-macro table: ordinal, name, convention, arg bytes, return kind
    types.h                   NT types and kernel structure layouts (32-bit on any host)
    ntstatus.h                status codes
    xbe.h                     XBE image layout
    bootinfo.h                loader hand-off (XkBootInfo)
  src/                        the kernel: entry.S, isr.S, ki, hal, clock, mm, xbe, debug, rt
  tools/gen_exports_table.py  regenerates exports.inc from Cxbx-Reloaded/nboxkrnl
```

Xermu side (small, separate commits): `src/chip/io/ns16550.hpp` (COM1),
`src/systems/microsoft/xbox/xkernel_boot.hpp` (loader), `pe::load_pe(..., va_to_pa)`,
`src/tests/test_xkernel_boot.cpp`, and an `ExternalProject` in the top
`CMakeLists.txt` (`XERMU_BUILD_KERNEL=AUTO|ON|OFF`).

## Toolchain

- **Compiler:** clang (14 or newer) with `--target=i686-pc-windows-msvc`:
  COFF objects with the MSVC ABI (stdcall `_Name@N`, fastcall `@Name@N`,
  MS inline-asm blocks and `__declspec(naked)` available for nboxkrnl
  code).  C++20, `-ffreestanding -nostdlibinc`, no exceptions or RTTI, no
  stack probes or stack protector, `-mno-mmx -mno-sse` (titles own the
  FPU/SSE state).  No C runtime: `rt.cpp` has memcpy/memset/memmove and a
  small printf; 64-bit division helpers (`_aulldiv` etc.) are added when
  needed.
- **Linker:** `lld-link /base:0x80010000 /fixed /subsystem:native
  /entry:KernelEntry /nodefaultlib /def:xboxkrnl.def /Brepro`.  The image
  has a real PE export directory with the ordinals and no names, as
  xboxkrnl.exe has.  Sections use 4 KB alignment (xboxkrnl.exe packs them
  at 0x20; that matters only for flash, see below).
- **Exports:** `include/xboxkrnl/exports.inc` lists every ordinal.  A
  source exports a function by marking it after its definition:

  ```cpp
  extern "C" ULONGLONG XBOXAPI KeQueryPerformanceCounter() { ... }
  XK_EXPORT(KeQueryPerformanceCounter);
  ```

  `XK_EXPORT` checks at compile time that the convention and argument size
  match the table.  At build time `gen_exports.cmake` scans the sources for
  these marks and writes the `.def` file.  It names each stdcall export
  by its exact decorated symbol, `_Name@bytes`, so a definition that lost its `extern "C"` (and
  got C++-mangled) or has another argument size fails to link instead of
  being matched loosely by lld-link.  Every unmarked ordinal gets an
  assembly stub that logs `xboxkrnl: unimplemented <ord> <name> (called
  from <addr>)`, returns `STATUS_NOT_IMPLEMENTED` (NTSTATUS functions) or
  0 (others, so no title mistakes the status for a pointer) and pops the
  arguments as the real function would.  Unimplemented data exports are 64
  zero bytes.
- **Build:** `cmake -S oxkrnl -B build-oxkrnl -G Ninja && cmake --build
  build-oxkrnl` (the toolchain file is the default).  Linux: `apt install
  clang lld llvm ninja-build`; Windows: the LLVM installer and Ninja.
  Inside Xermu's build it is an `ExternalProject` (Ninja or Make), built
  when clang and lld-link are found.  CI builds it standalone on Linux and
  Windows and runs the boot test on Linux.

## Hardware abstraction

| Device | Registers | Kernel use | Phase |
|---|---|---|---|
| 8259A PIC pair | 0x20/0x21, 0xA0/0xA1 (ELCR 0x4D0) | vectors 0x30-0x3F as the original | 1 |
| 8254 PIT | 0x40-0x43, 1.125 MHz input | 1 ms clock (count 1125) | 1 |
| ACPI PM timer | 0x8008 (32-bit) | KeQueryPerformanceCounter, 3.375 MHz | 1 |
| CMOS RTC | 0x70/0x71 (century at 0x7F) | initial KeSystemTime | 1 |
| PCI config | 0xCF8/0xCFC | enumeration, HalReadWritePCISpace | 1 |
| Debug serial | 16550 at 0x3F8 (LPC SuperIO); else port 0xE9 if it reads 0xE9 | all logs | 1 |
| SMBus | 0xC000-0xC00F; SMC 0x10, EEPROM 0x54, encoders 0x45/0x6A/0x70 | EEPROM settings, tray, LEDs, reset, video encoder | 2 |
| NV2A | 0xFD000000: PMC, PFB (RAM size), PCRTC, PRAMDAC; IRQ 3 | AvSetDisplayMode, vblank | 2-3 |
| IDE / ATAPI | 0x1F0, 0x170, bus master 0xFF60; IRQ 14/15 | HDD (FATX), DVD (XDVDFS) | 3 |
| NVNet MII | 0xFEF00000 | PhyInitialize, PhyGetLinkState | 3 |
| USB OHCI, APU, AC'97 | 0xFED00000/0xFED08000, 0xFE800000, 0xFEC00000 | none: titles bring these drivers (XAPI, DirectSound, XNet); the kernel only connects interrupts | - |

Two things a 2BL already did on a real console and the kernel relies on:
MTRRs/cache setup and the memory controller.  Phase 1 takes the RAM size
from the boot information or assumes 64 MB; a real-hardware kernel reads
it from the NV2A PFB.

## Booting under Xermu

The loader hand-off (`include/xboxkrnl/bootinfo.h`) is the 2BL's entry
state plus, optionally, a boot information block:

- the PE at 0x80010000 (physical 0x10000); page directory at physical
  0xF000 mapping low RAM 1:1 and all RAM at 0x80000000 with 4 MB pages;
  protected mode, flat segments, interrupts off, EIP = KernelEntry;
- `EAX = XK_BOOT_MAGIC` ("XKBI"), `EBX` = physical address of an
  `XkBootInfo`: RAM size, the EEPROM and certificate keys (what the 2BL
  passes), and a raw XBE already in RAM with its NT path.

Without the magic the kernel boots with defaults; without an XBE (either
way) it loads the launch XBE, `default.xbe`, from the DVD itself.  The
kernel loads its own GDT, IDT, TSS and page tables at once, so it depends
on nothing else the loader did.

`src/systems/microsoft/xbox/xkernel_boot.hpp` implements this on top of the same machine as
the other LLE modes (`xbox_setup`, `pe::load_pe`): kernel at its link
address, the XBE copied 1 MB below the top of RAM, the boot information
below it.  The run loop is the nboxkrnl one: plain `Executor::run` with
real interrupt delivery from the emulated PIC; no HLE thunks.

The frontend boots a kernel image this way with `--kernel <xboxkrnl.exe>
<title.xbe>`, or `--xkernel <xboxkrnl.exe> [<title.xbe>]` where the title
is optional (the kernel alone); `test_runner --xbox --kernel` does the same
headless.  The emulator thread runs such a boot like nboxkrnl's and stops
when the kernel halts with interrupts off.  (The earlier `--kernel` mode,
which pointed the XBE's thunks at kernel code and started at the XBE without
running the kernel, is gone: it could not load a kernel linked at
0x80010000.)

Today the kernel boots from `test_xkernel_boot` (headless, also the ctest
`xkernel_boot`) and from those flags.  Next step: a BIOS image with this
kernel inside for `--bios`, which exercises the real 2BL hand-off end to end.

## Testing

1. **Boot test (ctest `xkernel_boot`):** boots the kernel with a generated
   XBE that calls DbgPrint, KeQueryPerformanceCounter, a stubbed export,
   MmAllocateContiguousMemory and HalReturnToFirmware, and checks the
   serial output for each milestone (start-up, GDT/IDT, memory manager,
   PCI enumeration, the clock ticking, XBE load, thunks, entry, the stub's
   log, the return to firmware).  Runs in both `XERMU_DEVICE_THREADS`
   modes like every test.
   **Quick reboot (ctest `xkernel_quick_reboot`):** a generated XBE on a
   generated disc persists a launch data page naming itself and a saved
   frame buffer, then calls HalReturnToFirmware(2); the test passes when
   the kernel starts a second time, loads the XBE from the disc and the
   XBE finds the page and the frame buffer at their old addresses with
   their contents.
2. **XDK samples, simplest first** (CreateDevice, then Tri, Vertices,
   Gamepad, ...): `test_xkernel_boot --xbe <sample.xbe>` prints the
   kernel's log.  Each phase is done when the next sample reaches its
   milestone.
3. **Differential against HLE:** both kernels log every call as
   `ordinal name(args) -> result`; a script aligns the two traces of the
   same XBE and reports the first divergence.  Once video works, compare
   `xermu_capture` screenshots of HLE and kernel runs (same renderer).
   The kernel's side exists: `XERMU_XKERNEL_TRACE=1` (the loader sets
   `XK_BOOT_TRACE`) makes the XBE loader point every function thunk at a
   trampoline (`src/trace.cpp`), which logs the first 24 calls of each
   export with thread, arguments, caller, object names and the results,
   and every NTSTATUS error after that; `=all` logs every call.  The build
   writes `xboxkrnl.map` to turn kernel addresses in a log into functions.
   The HLE's `XERMU_HLE_TRACE` gives the other side (ordinals only).
   With the trace on, a processor idle for 5 s of guest time with no
   thread run (every thread blocked) makes the idle thread report each
   thread: state, priority, the objects it waits on and their signal
   states, and the return addresses on its stack.
4. **Host unit tests** for portable kernel code (Rtl strings and time,
   FATX/XDVDFS parsing, crypto): the headers compile on the host, so such
   files can be built into ordinary Xermu tests.
5. **Real hardware**, later: the same serial milestones on a console with
   an LPC SuperIO, POST codes on port 0x80 for an LPC POST card.

## Running on real hardware

A retail console only runs the kernel its BIOS carries.  The MCPX boot ROM
(512 bytes inside the southbridge) decrypts the first boot loader from
flash (RC4 on MCPX 1.0, a TEA-hashed loader from 1.1 on, which the ROM
verifies); the 2BL unpacks the kernel from flash (compressed, and on most
BIOS versions encrypted), writes it to 0x80010000, hands over the EEPROM
key and jumps to its entry.  Nothing on that path accepts unsigned code
without an exploit, so this kernel needs a modded console:

- **Flashed BIOS** (modchip or TSOP flash): a BIOS image whose kernel is
  this one.  Tooling: `oxkrnl/tools/mkbios` (to write) packs
  `xboxkrnl.exe` in the 2BL's format into the user's own BIOS dump, or
  pairs it with a free 2BL (Cromwell-style, GPL) that loads the PE and
  passes an `XkBootInfo`.  No Microsoft code is distributed.
- **Chainloading** (softmod, no flashing; best for development): an XBE
  run under the original kernel disables interrupts, copies this kernel
  to physical 0x10000, rebuilds the 2BL's page tables and jumps to
  KernelEntry with an `XkBootInfo`, like `kexec`.

What the kernel itself must do for real hardware, beyond what Xermu
forgives: size RAM from the NV2A PFB, set up the SMC (LED, fan mode,
reset/power through SMBus), initialise video (encoder over SMBus, NV2A
CRTC) since nothing before the kernel does, program IDE timings, and cope
with missing debug hardware (no SuperIO on a retail board: LED patterns and
POST codes instead).

## Porting from nboxkrnl and Cxbx-Reloaded

- **nboxkrnl** (ergo720; GPL-2.0-or-later, some files BSD-2-Clause or
  LGPL-2.0-or-later) is guest code already: ke/ki (dispatcher, waits,
  APCs, DPCs, timers, scheduler, traps, SEH), ex (pool, events, mutants,
  rwlocks), ob, ps, rtl, mm (VAD tree, PFN), xe, hal (SMBus) port with
  their MSVC asm intact (clang's MS asm support) and their host calls
  replaced.  Its I/O manager talks to nxbx through ports 0x200-0x210
  (`IoRequest` packets): its upper layers (IRPs, file objects, FATX and
  XDVDFS on-disk parsing) port, the bottom is rewritten as real IDE/ATAPI
  drivers.  Its ACPI time and machine-type ports become the PM timer and
  PCI IDs.
- **Cxbx-Reloaded** (GPL-2.0-or-later, parts from ReactOS) is host code:
  mostly the source of truth for semantics, structure layouts and the
  export table (already derived from it); self-contained algorithms (Rtl
  string/time, crypto) port as code.
- **xemu** (GPL-2.0-or-later): register behaviour only, not kernel code.
- **Cromwell** (XboxDev, GPL-2.0, a clean legal BIOS): real-hardware
  initialisation and driver sequences (IDE, video encoder, NV2A CRTC),
  with xemu's models as the register specification.
- **oxos is not used, not even as a reference.**  It is reported to be
  built partly by decompiling Cerbios, a modified retail BIOS that contains
  Microsoft's 2BL and kernel, so its code is derived from Microsoft code
  whatever its licence says, and reading it to write our own would not be
  clean.  Code already in `oxkrnl/` was written without it.
- **Which source per subsystem** (doc/kernel-sources.md): about 75-80%
  of the kernel can come from nboxkrnl, as-is (Ob, Ps, Rtl, Ex pool, Xc,
  Nt) or adapted to real hardware (Ke/Ki, Mm, Hal, Io upper half, Fs, Xe,
  Ex settings); the rest is reimplemented with xemu's registers and Cxbx-R's
  tables as the specification and Cromwell as the real-hardware example
  (the IDE/ATAPI bottom half, Av, Phy) or is
  ours already (Dbg).  The first phase-2 batch wrote Ke/Ki, Ps, Ob, Mm and
  SEH from the specification (GPL-2.0-or-later like nboxkrnl, so either
  side can take code from the other); from here on missing pieces are
  ported from nboxkrnl first, and nboxkrnl's versions replace ours where
  they are more complete (its timer table, Ob name space, VAD tree).
- **Special licences inside nboxkrnl:** `xc/sha.cpp` is
  LGPL-2.0-or-later (from Wine) and one file is BSD-2-Clause; both keep
  their own headers when ported.
- **Attribution:** a ported file keeps its original SPDX line and
  copyright notices, gains a line saying it was ported and from which
  upstream commit, and is listed in `oxkrnl/NOTICE`.  Changes to it are
  made under its own licence (all are compatible with Xermu's GPL-3.0),
  which keeps fixes upstreamable to nboxkrnl.
- **Ported files are the kernel's own now.**  They include only oxkrnl's
  headers (`kernel.h`, `ke.h`, `ex.h`, `rtl.h`, `nt.h`, `ob.h`, `io/`,
  `include/xboxkrnl/`); there is no compatibility header.  They keep the
  NT vocabulary nboxkrnl writes in (`PVOID`, `TRUE`, `NT_SUCCESS`,
  `STATUS_*`, `InitializeListHead`, `KernelMode`, ...), which `kernel.h`
  and `ke.h` define as the kernel's NT names, so most upstream lines still
  apply unchanged.  Ported code sits in files named by subsystem (as
  upstream names them where possible).  To check a later nboxkrnl commit
  against oxkrnl, translate with this table:

  | nboxkrnl | oxkrnl |
  | --- | --- |
  | `types.hpp`, `ke.hpp`, `ex.hpp`, `rtl.hpp`, `nt.hpp`, `ps.hpp` | `kernel.h` (types, `STATUS_*`), `ke.h`, `ex.h`, `rtl.h`, `nt.h` |
  | `ob/ob.hpp`, `ob/obp.hpp` | `ob/ob.hpp`, `ob/obp.hpp`, via `ob.h` |
  | `io/io.hpp`, `io/iop.hpp`, `nt/file.cpp`, `nt/objects.cpp` | `io/io.hpp`, `io/iop.hpp`, `io/file.cpp`, `ob/nt_objects.cpp` |
  | `io/hdd/`, `io/raw/`, `io/cdrom/` | `io/hdd.*`, `io/raw.*`, `io/cdrom.*`, `io/xdvdfs.*` (real ATA/ATAPI below: `io/ata.*`, `io/atapi.*`) |
  | `io/hdd/fatx.cpp` | `io/fatx.cpp` (oxkrnl's own FATX, only the timestamp helpers come from upstream) |
  | `rtl/rtl.cpp` (time conversions), `ex/rwlock.cpp` | `rtl_time.cpp`, `ex_rwlock.cpp` |
  | `EXPORTNUM(n) DLLEXPORT` on a declaration or definition | nothing on declarations; `XK_EXPORT(Name);` / `XK_EXPORT_DATA(Name);` after the definition |
  | `ke/thunk.cpp` table | `include/xboxkrnl/exports.inc` + `cmake/gen_exports.cmake` |
  | `RIP_API_MSG(m)`, `RIP_API_FMT(f, ...)`, `RIP_UNIMPLEMENTED()` | `xk_panic("RIP %s: m", __func__)`, `xk_panic("RIP %s: f", __func__, ...)`, `xk_panic("unimplemented: %s", __func__)` |
  | `KeBugCheckLogEip(code)` | `xk_panic(...)` |
  | `PRIORITY_BOOST_IO` | `IO_NO_INCREMENT` (`io/iop.hpp`) |
  | `bit_scan_forward(&i, m)` | `i = __builtin_ctz(m)` |
  | `INITIALIZE_GLOBAL_KEVENT(e, t, s)` | the initialiser written out (`ObpDefaultObject` in `ob/obp.hpp`) |
  | `ETHREAD` / `KTHREAD`, `&Thread->Tcb` | `XkThread` (one structure; `PETHREAD` = `XkThread*`), `Thread` |
  | `KeInitializeApc(..., PKKERNEL_ROUTINE, ...)` | routine arguments as `void*` |
  | `LARGE_INTEGER::LowPart/HighPart` | `.u.LowPart`/`.u.HighPart` (`QuadPart` unchanged) |
  | `InterlockedIncrement` (MSVC intrinsic) in rwlock | `__atomic_add_fetch` |
  | MSVC `i64` literals, `__try`/`__except` | `ULL` literals; no compiler SEH (the guarded code runs unguarded) |
  | host-hypercall I/O (`SubmitIoRequestToHost`) | real drivers: `io/ata.cpp`, `io/atapi.cpp`, FATX/XDVDFS parsing here |

- **Sources taken so far:** nboxkrnl at 9c81dbf (the first ports), and
  the exports the PatrickvL fork's branch `xermu` (@ 34e7e7b) adds that
  oxkrnl lacked: XcRC4Key/XcRC4Crypt (which now decrypt the EEPROM's
  security section: game region and XboxHDKey from XboxEEPROMKey), the Xc
  RSA/DES stubs, PhyGetLinkState/PhyInitialize (stubs),
  ExReadWriteRefurbInfo, RtlFreeAnsiString, RtlUnicodeStringToAnsiString,
  RtlUpcaseUnicodeChar, NtFlushBuffersFile, NtQueryFullAttributesFile,
  IoDismountVolumeByName and IoMarkIrpMustComplete.  Where that branch
  only stubs what oxkrnl needs, oxkrnl has its own: NtSetSystemTime (the
  clock and the CMOS RTC), IoStartPacket/IoStartNextPacket(ByKey), and
  FATX's IRP_MJ_FLUSH_BUFFERS.
- **Aligned with nboxkrnl upstream master b624049** (2026-11-30): its three
  commits after 9c81dbf were checked against oxkrnl.  6c85da3
  (MmFreeContiguousMemory) and 98b7adf (MmLockUnlockPhysicalPage, a
  no-op in both; MmPersistContiguousMemory, a PTE mark nothing reads yet;
  oxkrnl now keeps such pages across a quick reboot)
  match what oxkrnl does.  b624049 (MmQueryAddressProtect,
  MmSetAddressProtect) showed oxkrnl wrong for system memory: it now
  validates a system protection as nboxkrnl does (read-only or read/write,
  at most one of no-cache and write-combine), MmAllocateContiguousMemoryEx
  refuses other protections, and the protection given at allocation or by
  MmSetAddressProtect is what MmQueryAddressProtect returns for contiguous
  memory.  It is recorded per page, not enforced: contiguous memory stays
  a 4 MB-page read/write map (nboxkrnl writes it to 4 KB PTEs).
- **Licence of new files:** GPL-2.0-or-later (decided), so nboxkrnl,
  Cxbx-Reloaded and other GPL-2.0-or-later projects can take code back.
  Xermu around the kernel stays GPL-3.0-or-later.

## Sharing with the HLE kernel

- **Definitions, not code.**  The structure layouts, status codes, object
  types, the XBE format and the export table are facts both kernels need.
  They live in `oxkrnl/include/xboxkrnl/`: freestanding, C and C++,
  compilable on the host (`XK_GUEST_PTR(T)` keeps pointer fields 32-bit
  on a 64-bit host) and next to `<windows.h>`.  The HLE includes them
  (one-way: Xermu depends on `oxkrnl/include`, never the reverse).
  `xboxkrnl.hpp` (the HLE session's shared offsets header) moves there so
  the kernel can check its structures against the same numbers.
- **The export table** gives the HLE each ordinal's argument bytes, so
  stdcall cleanup can come from the table, and a test can check every HLE
  handler against it.
- **Behaviour knowledge** is shared through the differential tests and a
  common trace format.
- **Not shared:** implementation, now or later (decided).  HLE code runs
  on the host and reaches guest memory through `gptr`; kernel code runs in
  the guest.  The HLE kernel stays the independent fast path, and no
  algorithm is moved into shared code for both.
- **No dependency of Xermu on the kernel** (decided).  `oxkrnl/` stays a
  standalone project.  Xermu may build it (optional, `XERMU_BUILD_KERNEL`)
  and boot it as a guest, but none of Xermu's own code links or requires
  it; the shared header-only definitions above are the only contact.

## Phase 1 status

`oxkrnl/` builds with clang 14 + lld 18 to a 36 KB `xboxkrnl.exe`:
47 exports implemented, 331 stubs.  Under Xermu it starts, sets up GDT,
IDT, TSS and its KPCR, takes over paging (RAM at 0x80000000, devices
identity mapped, a page bitmap, a 2 MB pool), programs the PIC and PIT,
lists the PCI devices, runs the 1 ms clock (tick count, interrupt and
system time from the RTC, timers with DPCs, the ACPI performance counter),
maps the XBE, resolves its thunks against its own export directory, sets
up TLS and `XeImageFileName`, and calls the entry point.

Implemented: DbgPrint, KeBugCheck(Ex), Kd flags; KeQueryPerformanceCounter/
Frequency, KeQuerySystemTime, KeQueryInterruptTime, KeStallExecutionProcessor,
KeDelayExecutionThread, KeInitializeDpc, KeInsertQueueDpc, KeRemoveQueueDpc,
KeInitializeTimerEx, KeSetTimer(Ex), KeCancelTimer, KeTickCount,
KeTimeIncrement, KeSystemTime, KeInterruptTime; KeGetCurrentThread,
KeGetCurrentIrql, KfRaiseIrql, KfLowerIrql, KeRaiseIrqlToDpcLevel;
MmAllocateContiguousMemory(Ex), MmFreeContiguousMemory, MmGetPhysicalAddress,
MmMapIoSpace (devices, the NV2A aperture and RAM), MmUnmapIoSpace, ExAllocatePool(WithTag), ExFreePool;
HalReadWritePCISpace, HalReturnToFirmware (halts); RtlZeroMemory,
RtlFillMemory, RtlMoveMemory, RtlCompareMemory; XboxKrnlVersion,
XboxHardwareInfo, XboxEEPROMKey, XeImageFileName, LaunchDataPage.

**CreateDevice (XDK tutorial 1)** under `test_xkernel_boot --xbe`: the
debug XBE loads (5 sections, 77 kernel thunks resolved, none unknown) and
its entry point runs.  XAPI's start-up calls `PsCreateSystemThreadEx`
(stub: fails), then `RtlNtStatusToDosError` (stub: 0), then writes
through the thread it never got and page-faults (CR2 = 4); the kernel
reports the fault and stops.  Ps (with Ke threads) is therefore first in
the plan below.  In the same log the ACPI timer advances about 45,000
ticks per 10 ms of PIT time: Xermu's device clocks do not yet agree with
the 3.375 MHz the original kernel assumes.

Limits: no scheduler (one thread; DPCs run at once; delays sleep in place),
IRQLs are bookkeeping, the XBE comes from the loader, all sections are
loaded, HalReturnToFirmware halts.

## Phase 2 status (first part)

Plan items 1-6 are in, with parts of 7, 8, 11, 12 and 13 (203 exports
implemented, 175 stubs):

- **Ke/Ki** (`thread.cpp`, `dispatch.cpp`, `wait.cpp`, `apc.cpp`,
  `clock.cpp`, `interrupt.cpp`, `swap.S`): 32 priorities, round robin
  with a 20-tick quantum, preemption by higher priorities, FXSAVE per
  thread on every switch, the boot thread as idle thread and a reaper.
  As in NT (and nboxkrnl), a woken thread below priority 16 is boosted to
  base + the waker's increment (at most 15) unless boosts are disabled,
  each wait charges 3 ticks of quantum, and a spent quantum takes a boost
  one step back towards the base.
  IRQLs drive two software interrupts: below DISPATCH_LEVEL the DPC queue
  then rescheduling, below APC_LEVEL kernel APCs.  Dispatcher state is
  only touched at DISPATCH_LEVEL (the dispatcher lock), never in a
  hardware ISR; timers expire in a timer DPC.  Events, semaphores,
  mutants, timers and threads with wait-any/wait-all, timeouts, alerts,
  kernel and user APCs, suspend/resume through the suspend APC.  Interrupt
  objects for titles' drivers (the original IRQL = 26 - level mapping).
- **SEH** (`seh.cpp`, `seh.S`): CPU exceptions and RtlRaiseException
  through FS:[0], RtlUnwind.  Not yet: the guard registration around
  handler calls (nested exceptions, collided unwinds).
- **Ps/Ob/Nt**: PsCreateSystemThread(Ex) with the image's TLS template,
  a handle table, NtClose and the Nt sync objects (unnamed).
- **Mm** (`vm.cpp`): VADs in the user range (nboxkrnl's AVL VAD tree,
  `vad_tree.cpp`, which tiles the range with free and reserved VADs; the
  host-side ctests `oxkrnl_vad_tree(_oom)` check it against a model),
  commit by page, the Mm queries, a pool that grows by 64 KB regions of
  pages (256 KB at boot), the page allocator's tables in pages of their
  own so that the image ends below physical 0x61000, the NV2A instance memory at 0x03FE0000 reserved at boot (and its
  copy at the top of 128 MB); MmClaimGpuInstanceMemory frees what D3D does
  not keep and returns the end of it with 64 KB of padding, as the original.
  This needs PRAMIN mapped as on the hardware, which Xermu does for kernel
  boots: the last MB of RAM, addressed from the top down in 64-byte blocks
  (offset X at top - (X & ~63) - 64 + (X & 63); nxbx's model, measured on a
  retail console), so D3D's offsets padding .. padding + size are the kept
  part.  (With Xermu's old linear PRAMIN at 0x03FE0000 these semantics made
  titles that draw stall under the GPU pusher.)
- **Hal/Ex/Rtl/Xc/Io/Av/Xe**: SMBus with the EEPROM read at boot and
  ExQueryNonVolatileSetting, read/write locks (ported from nboxkrnl),
  critical sections, strings, SHA-1/HMAC, symbolic links, the CRTC start,
  section reference counts.

Tests: ctest `xkernel_selftest` (19 checks run in the guest: threads,
event ping-pong, timeouts and delays, timer DPCs, semaphores and
mutants, wait-all, round robin, preemption, suspend, critical sections,
kernel and user APCs, exceptions, RtlUnwind) besides `xkernel_boot`.

**CreateDevice**: XAPI's start-up thread runs, creates the title's main
thread and ends; the main thread runs until it opens its first file
(`NtOpenFile`), which fails for want of file systems, and XAPI stops
with HalReturnToFirmware(2).  Next: the I/O manager and the drivers
(items 8-10).  Xermu's IDE model needs ATAPI READ(10) and a disc image
for the DVD path.

Timing note: Xermu's PIT counts at 1.125 MHz, the Xbox's 8254 clock
(nboxkrnl's PIT_COUNTER_1MS = 1125; xemu's PIT_FREQ 1125001): the
kernel's 1125 counts make a 1 ms tick, and 10 ticks measure 33,750 ACPI
PM timer ticks.

## Phase 2 status (I/O)

Items 8-10 are in for the hard disk and the DVD drive:

- **Io** (`io/io.cpp`, `io/iop.cpp`, `io/file.cpp`, ported from nboxkrnl;
  `io/nt_file.cpp`, own): device and file objects, IRPs, IoCreateFile,
  NtCreateFile/OpenFile/ReadFile/WriteFile/QueryInformationFile/
  QueryVolumeInformationFile, and NtQueryDirectoryFile,
  NtSetInformationFile (position on synchronous handles in the I/O
  manager; rename opens its target directory with IO_OPEN_TARGET_DIRECTORY)
  and NtDeleteFile.
- **ATA** (`io/ata.cpp`): LBA28 on the primary channel, up to 256 sectors
  per command, by bus-master DMA (READ/WRITE DMA, a descriptor table built
  from the buffer's pages, `io/idex.cpp`), completion polled; PIO (a DRQ
  block per sector) for buffers the bus master cannot use.  Run on the
  emulated drive only; the transfer mode is not programmed.  `io/hdd.cpp`, `io/raw.cpp`:
  partitions and raw volumes.
- **FATX** (`io/fatx.cpp`, own): mount, open and create, read and write
  (gaps zero-filled), FCBs shared by a file's handles with real share
  checks, timestamps (RtlTimeFieldsToTime/RtlTimeToTimeFields ported to
  `rtl_time.cpp`), directory enumeration one entry per request with
  wildcards, set information (times, attributes, end of file, allocation),
  overwrite/supersede, delete (disposition, FILE_DELETE_ON_CLOSE, on the
  last handle) and rename/move.
- **CD-ROM** (`io/atapi.cpp`, own; `io/cdrom.cpp`, ported from nboxkrnl):
  `\Device\CdRom0` and `\??\CdRom0:` on the primary channel (slave, beside the disk).  ATAPI
  PACKET commands, PIO with byte-count-limited DRQ blocks (sector reads by
  bus-master DMA, as for the disk), polled, REQUEST
  SENSE on a CHECK CONDITION mapped to NTSTATUS (no disc, not ready, LBA
  out of range, media changed).  IRP_MJ_READ with READ(10); the IOCTLs:
  drive geometry (READ CAPACITY), check verify (TEST UNIT READY), SCSI
  pass-through (the DVD authentication page comes from the drive), eject
  and load.
- **XDVDFS** (`io/xdvdfs.cpp`, ported from nboxkrnl's IRP side, the disc
  parsing own): mounts the volume descriptor at sector 32; lookup down
  the directory trees; file and raw volume reads with a one-sector cache;
  directory enumeration with wildcards; file and volume information;
  device controls passed down to the CD-ROM.  Read-only.
  NtDeviceIoControlFile and NtFsControlFile reach the drivers.
- **Disc swap**: the ATAPI driver counts a media generation, bumped on
  UNIT ATTENTION 28/00 (the command is sent once more, except for SCSI
  pass-through) and when the SMC reports the tray moving.  A volume whose
  mount generation is behind dismounts: its handles fail with
  STATUS_VOLUME_DISMOUNTED, the next open mounts the disc now in the drive
  (an open that meets the leaving volume is parsed again), and check
  verify reports the change once (STATUS_VERIFY_REQUIRED).  The self-test
  swaps discs through the eject button (the boot test answers it).
- **SMC events** (`smbus.cpp`): EXTSMI# (GPE0 bit 1, the SCI on IRQ 12)
  queues a DPC that reads INTERRUPT_REASON: the eject button opens or
  closes the tray (TRAY_EJECT), tray movements count in
  HalReadSMCTrayState, the power button runs HalInitiateShutdown (the
  shutdown notifications, then SMC POWER_OFF 0x80), A/V pack changes
  reach AV_QUERY_AV_CAPABILITIES.  `test_xkernel_boot --smc-events`
  drives them from the host (`--panel S:eject|power|av=PACK`).
- **Launch from the disc**: without an XBE in the boot information the
  kernel loads `\Device\CdRom0\default.xbe` itself, reading the headers
  and sections straight to their addresses, and names it in
  XeImageFileName.  The kernel makes no `D:`; XAPI maps it to the
  directory of XeImageFileName.
- **Asynchronous I/O**: the Nt file calls take handles opened without
  FILE_SYNCHRONOUS_IO_*.  Completion writes the caller's status block,
  signals its event or else the file object (the handle is waitable), and
  queues the APC routine as a user APC, which runs on an alertable wait;
  NtUserIoApcDispatcher calls ReadFileEx/WriteFileEx's completion routine.
  The drivers still finish every request before returning, so nothing is
  pending yet; a pending request would complete through the same path.
- **Volume handles**: FATX passes device controls to the partition, reads
  and writes the partition's sectors on a volume handle and dismounts on
  FSCTL_DISMOUNT_VOLUME; a partition no file system recognises opens as a
  raw volume.  That is how XAPI formats the utility drive (Z:).
- Kernel-mode requests: IoBuild(A)SynchronousFsdRequest,
  IoBuildDeviceIoControlRequest, IoSynchronousFsdRequest,
  IoSynchronousDeviceIoControlRequest, IoQueryFileInformation and
  IoQueryVolumeInformation.
- Not yet: a FATX data cache (only FAT sectors are kept), deep cycle
  checks for directory moves, IRQ-driven disk
  transfers (so no request is ever pending), DVD
  authentication itself (the drive model answers as authenticated).

`xkernel_selftest` has 122 checks (120 with the Focus encoder); the FATX ones run against a 1 MiB FATX
partition the boot test attaches to the primary master, the CD-ROM and
XDVDFS ones against a 48-sector XDVDFS disc in the DVD drive, seven check
AvSetDisplayMode's CRTC, PRAMDAC and encoder set-up (Conexant, or Focus in
`xkernel_selftest_128mb`) and one MmClaimGpuInstanceMemory.
`test_xkernel_boot --dvd <iso>` (no `--xbe`) boots the kernel with a disc
and lets it start the disc's `default.xbe`; for such title boots it
attaches a formatted hard disk (partitions 1-5, FATX with 16 KiB clusters:
XAPI refuses a data partition with other clusters; 512 MiB for the data
partition, 16 MiB for the others).

**CreateDevice from a disc** (an XISO holding it as `default.xbe`): the
kernel mounts XDVDFS, loads the XBE from `\Device\CdRom0`, and XAPI's
start-up gets through: it opens `E:\` (partition 1), checks its size,
creates `TDATA\<title id>` and `UDATA\<title id>` with `TitleMeta.xbx`,
links T: and U:, and the title reaches Direct3D's device creation.

**CreateDevice renders** under the kernel: D3D sets the NV2A up itself
(PMC, PTIMER, PFIFO with RAMHT/RAMFC/RAMRO, the instance objects through
the PRAMIN window, PGRAPH, the tiles), connects its vblank/PGRAPH
interrupt (bus level 3) with HalGetInterruptVector/KeConnectInterrupt,
claims the instance memory and sets the display mode.  Its push buffer is
consumed, its software-method traps are serviced by its ISR and DPC, and
it presents a frame every vblank: the scan-out flips between its two
buffers at 60 Hz of guest time, and xermu_capture shows the same fading
clear colour as under HLE (at the same frame, about 10% fewer frames per
guest second: the kernel's own work).  The GET-pointer poll at 0x1EED7 is
D3D waiting for the next vblank, where a run's step budget usually ends;
the NV2A MMIO trace of both boots (XERMU_NV2A_MMIO=1) differs only in the
addresses of contiguous memory (the boot then had 128 MB).  Checks:

    test_xkernel_boot --dvd cd.iso --expect-frames 4     # headless, no GPU
    xermu_capture --xkernel build/oxkrnl/xboxkrnl.exe --dvd cd.iso --capture-at 1000

Kernel boots get a retail console's 64 MB unless the configuration asks
for 128 MB (`--ram 128` in both tools, the frontend's RAM setting); the
self-test runs with both.  Under `--xkernel` a capture step is that many
guest instructions run straight through, idle loop and ISRs included,
while an HLE step is a scheduler step of the host-side kernel: the same
step number is about the same point in a title, not exactly (CreateDevice:
84 frames at step 1000 under the kernel, 93 under HLE).

and the ctest `xkernel_title` with `-DXERMU_TEST_KERNEL_XBE=<CreateDevice.xbe>`.
The next XDK samples present frames too, booted from a disc with their
media (`tools/mkxiso.py` takes directories): Vertices, Matrices, Lights,
Textures and Gamepad (which needed MmLockUnlockBufferPages for XAPI's USB
driver, now a no-op as pages never move; MmCreate/DeleteKernelStack came
with it).  `-DXERMU_TEST_KERNEL_SAMPLES=<XDK>/Samples/Compiled` adds a
ctest `xkernel_<sample>` for each of them (`tools/xkernel_title_test.py`
builds the disc).  A frame is a write of PCRTC_START: Gamepad presents by
copying, to the same scan-out address every vblank.  Its first 15 or so
frames each wait for the vblank in D3D's busy loop on the pusher's GET
(0x27D87, the pusher held at FLIP_STALL until the vblank handler advances
READ_3D): about 12M instructions a frame, as a 733 MHz CPU spends, so the
controller page appears after about 200M instructions (HLE, which
fast-forwards spins, shows it by capture step 150; the kernel at about
step 210).  From then on the title idles between frames and presents at
every vblank (some 1000 frames per 10M instructions, the idle loop's HLT
fast-forwarding device time), so `xkernel_Gamepad` requires 1000 frames.
`test_xkernel_boot` prints where the GPU and the interrupt lines stand
when it stops (PMC/PGRAPH/PCRTC interrupts, the flip counters, CACHE1
GET/PUT, the PIC), and with `XERMU_XKERNEL_PROGRESS=1` the frames and
device time every 10M instructions.
An XBE can be booted as if it sat on the hard disk:
`XERMU_XKERNEL_LAUNCH_PATH=\Device\Harddisk0\Partition1\default.xbe`
names it so, and `test_xkernel_boot` then writes the XBE into that
partition's root on the fresh FATX disk, with the files
`XERMU_XKERNEL_HDD_FILES` lists (`name=host path;...`).  The optional
`xkernel_test_suite` ctest (cache variable `XERMU_TEST_KERNEL_SUITE_XBE`,
the Xbox kernel test suite's default.xbe built with the expanded tests of
its pull request 126) boots the suite that way with a config.txt that
turns off its video output, its per-check lines and its timings; the
whole suite (378 tests) then runs in about 104M instructions, and at
least `XERMU_TEST_KERNEL_SUITE_MIN` (331) of its tests must pass.
In the 2026-12-15 run RtlWalkFrameChain failed (11 frames where a console
was seen walking 8); in the 2026-12-23 run (main d8cb15e7, the suite build
of 2026-12-18) it passed, and only XcVerifyPKCS1Signature failed, for want
of the retail key ([kernels.md](kernels.md#measured-against-the-kernel-test-suite)).  XcVerifyPKCS1Signature and XePublicKeyData
need the retail XBE public key, which Xermu does not ship: oxkrnl's
XePublicKeyData has the key header and a zero modulus unless the loader
hands it the key (`XK_BOOT_HAVE_PUBKEY`).  `boot_xkernel` takes it from
the user's own BIOS image (`BootConfig::key_bios_path`, else
`XERMU_KEY_BIOS`, else the BIOS path; `src/systems/microsoft/xbox/bios_pubkey.hpp` finds
the blob by its structure, in plain view or under the user's RC4 keys).
Without one the suite run reports those two as skipped (needs user
data); with `XERMU_TEST_KERNEL_SUITE_BIOS` set they must pass as well.
With `--expect-frames` the test also checks that the GPU pusher's view of
instance memory (guest RAM as its shader reads it) matches the PRAMIN
window's over the whole MB: the headless runs use the CPU pusher, which
alone could not see a title stall on the GPU pusher.  The full GPU check
stays a capture under the GPU lock:

    python3 tools/gpu_lock.py -- build/xermu_capture --xkernel build/oxkrnl/xboxkrnl.exe \
        --dvd Vertices.iso --capture-at 300     # under the machine's GPU lock; about 26 draws
With the GPU pusher (xermu_capture --xkernel, step 600) Vertices,
Matrices, Lights and Textures render as under HLE (50 frames against 55,
same images up to animation phase).  Gamepad shows its controller page at
step 215 as under HLE (both with the same garbled glyphs around some
labels, a renderer issue); captures far past that are slow because each
step then holds about a hundred rendered frames (the idle title, above),
which is why a 600-step capture ran for half an hour.
AvSetDisplayMode programs the scan-out the title asks for: the RAMDAC's
pixel format (GENERAL_CONTROL), the CRTC's pixel depth, pitch and display
size (through PRMCIO, extended registers unlocked) and PCRTC_START; Xermu
shows the mode from those registers when no HLE kernel reported one.  The
size follows the pitch (the height is the standard one for the width, as
the HLE assumes).

**Av** (`av.cpp`, `av_encoder.cpp`): when the mode changes,
AvSetDisplayMode also programs what a real console needs.  The mode comes
from the frame buffer's width, the SMC's AV pack, the EEPROM's video
standard and the user's AV_FLAGS: 1920 wide is 1080i, 1280 wide 720p,
narrower 480p (HDTV pack with AV_FLAGS_HDTV_480p, or VGA), 576i (PAL-B/G/I
at 50 Hz) or 480i.  720p and 1080i need the HDTV or VGA pack: on composite,
S-video, RF and SCART AvSetDisplayMode refuses them (STATUS_INVALID_PARAMETER,
scan-out unchanged; what a console's kernel does there is not known).  Its raster is the standard timing (480i/480p 858 x 525
at 27 MHz, SD modes as progressive frames at the field rate for the
encoder's flicker filter; 576i 864 x 625; 720p 1650 x 750 and 1080i
2200 x 1125 at 74.25 MHz), a smaller frame buffer centred in it.  The NV2A
gets it in the PRAMDAC's flat-panel timing registers (0x680800-0x680838)
and the CRTC (CR00-07, 09, 10-19, 1A, 25, 28, 2D), in the order of
Cromwell's SetGPURegister.  The encoder, probed at boot (Conexant at 0x45,
Focus at 0x6A, Xcalibur at 0x70), gets Cromwell's register sets
(`conexant.c`, `focus.c`) for the mode, computed in integers: SD timing,
PLL, burst, subcarrier and WSS clock per TV standard; the HDTV and VGA
sets.  The Xcalibur is detected, not programmed (no reference set-up but
a register dump, which is not used).  The Conexant inserts widescreen
signalling on SD outputs for the _16x9 Modes and AV_OPTION_WIDESCREEN
(registers from its datasheet, Conexant 100381B; payload per ETS 300 294
and IEC 61880), and so does the Focus (the FS453/4 hardware reference's
register map, with the bits of the FS450 datasheet at the same offsets;
Cromwell's 4:3 data match that layout).  A 576-line PAL-I Mode (six TV-mode index values, facts of
the interface) gets a 576-line frame buffer; otherwise the height follows
the width.  Not done: the NV2A's interlaced scan-out for 1080i (dropped: Xermu
shows whole frames, so it would only change field timing) and WSS on the
Xcalibur (no public datasheet).  Xermu's SMBus models the three encoders
as register files, one present (`XboxOptions::video_encoder`).
AvSendTVEncoderOption (`av_options.cpp`) is ported from nboxkrnl's
`xermu` branch: the capability query (AV pack, factory standard and
refresh, the user's flags), which the mode also uses, and the Conexant's
flicker and luma filters.

## Quick reboot

HalReturnToFirmware(2) (`src/reboot.cpp`), what XLaunchNewImage ends
with, restarts the kernel in place, without the host:

- At the first entry, before anything writes them, KernelEntry copies the
  initialised part of the image's writable sections into a stash.  The
  stash, the hand-over block, a page directory and a stack for the restart
  are in a section of their own, `.xkkeep`, which is never put back.
- The reboot runs the routines registered with
  HalRegisterShutdownNotification, then, with interrupts off, stops what
  titles drive themselves: NV2A interrupts and the pusher (the display
  keeps scanning out), the APU's interrupts, sample counter and DSPs, the
  AC'97 bus masters, both OHCI controllers, the network controller and the
  IDE bus masters.  Their drivers set them up again in the next image.
- The hand-over block records what stays: the launch data page, the pages
  marked with MmPersistContiguousMemory that are still allocated, and the
  allocation of the AvSetSavedDataAddress frame buffer, as runs split where
  allocations start (each can still be freed).  It also holds the boot
  information for the next boot, with the launch path (`dir;file` becomes
  `dir\file`) as the XBE to load from the media.
- On the reboot's page directory and stack it puts the writable sections
  back (zero past their initialised part) and enters KernelEntry again.
  The memory manager reserves the kept runs before anything else and keeps
  them persisted; LaunchDataPage and AvGetSavedDataAddress return them in
  the next image.  Everything else starts fresh.
- Without a launch path the console would start the dashboard; there is
  none, so the kernel halts.  Other routines still halt.

Tested by `xkernel_quick_reboot` (above).  The host needs nothing for it;
test_xkernel_boot stops on the kernel's "halting" line, no longer on any
HalReturnToFirmware.  Not yet seen on a retail title.

## Games under the kernel

Retail titles and XDK samples boot from discs built of their extracted
directories (`tools/mkxiso.py out.iso default.xbe=<xbe> <dir>=<path> ...`)
with `test_xkernel_boot --dvd out.iso --expect-frames N --steps N`, traced
with `XERMU_XKERNEL_TRACE=1` and compared with an HLE run of the same XBE
(`test_runner`, `XERMU_HLE_TRACE`).  283 of the 378 exports are implemented,
every one the tested titles and the XDK samples import.  IdexChannelObject is the
IDE channel object (`io/idex.cpp`, Cxbx-Reloaded's IDE_CHANNEL_OBJECT
layout): every ATA and ATAPI command starts through its
StartPacketRoutine and ends through its StartNextPacketRoutine, one at a
time on the channel, so XAPI can hold the channel before a reboot as it
does on a console (it swaps both routines and waits while CurrentIrp is
set).  Hard disk commands had no lock before; two threads could
interleave on the task file.  Status at 1.5 G guest instructions (about two guest
seconds), the gaps each title found first, all fixed:

| Title | Frames | Kernel gaps it found |
|---|---|---|
| Smashing Drive | 137 in 2 G; the Namco logo renders (capture, step 300) | utility drive format (FATX volume IOCTLs, volume reads and writes, FSCTL_DISMOUNT_VOLUME, raw volumes); a commit without a base; asynchronous I/O (ReadFileEx) |
| Ultra Bust-A-Move | 101 | RAM at 0xF0000000; a drive letter opened without a path; ExQueryNonVolatileSetting(XC_MAX_ALL) |
| AMF Extreme Bowling | 92 in 2 G | none |
| Zapper | 70 | none |
| The Simpsons: Road Rage | 56 | INT 2D (debug prints) |
| Kabuki Warriors | 229 | INT 2D; the handle table past 64 handles; suspend/resume cycles |
| Galleon | 16 | IoQueryVolumeInformation; it copies its resources to Z:, which needs `XERMU_XKERNEL_CACHE_MB=256` (then no disk-full errors; still copying at 2 G) |
| Gunvalkyrie | 5 (loading) | suspend/resume cycles |
| Gauntlet Dark Legacy | 5 (loading) | none (its reads at the end of a file get STATUS_END_OF_FILE, as NT returns) |
| Rayman Arena | 3 (loading) | NtDuplicateObject |
| Halo | 1 | its map cache needs `XERMU_XKERNEL_CACHE_MB=256` (then no disk-full errors; still copying at 2 G) |
| Namco Museum | 89 after 5.2 G | none: after loading its menu script it waits on time() (5 million calls, as under HLE) for about 5 G instructions, then loads the games' graphics and presents |
| Turok Evolution | 60 | none (its probes for loose text files fail as they should; the text is in its archives) |

The test disk's data partition has 512 MiB, the shell partition 16 MiB
and the three cache partitions a retail disk's 750 MiB each
(`xbox::xkernel_title_disk`; held in RAM with zero pages mapped as
written).  With a 16 MiB data partition Halo asks for 2600 free blocks
before it will save; with 16 MiB cache partitions Halo's map cache and
Blowout's copy of its sound archive fail.  `XERMU_XKERNEL_CACHE_MB` (16
to 750) makes the cache partitions smaller in `test_xkernel_boot` and
`xermu_capture`.

In `xermu_capture --xkernel` runs (tested 2026-12-01): Halo, with
750 MiB cache partitions, reaches its main menu by step 2000, then,
with START and A presses, saves a profile, takes the difficulty select and
reaches its first level from about step 10000.  Blowout reaches its mission
select by step 6500, once its save enumeration can open names relative to
an open directory handle.  Neither has been played further.

**Page protection**: committed user pages carry their protection in the
PTEs (read-only clears the write bit, with CR0.WP so ring 0 honours it;
PAGE_NOACCESS unmaps the page and keeps its frame; NOCACHE and
WRITECOMBINE set PCD/PWT; PAGE_GUARD is not enforced).  Contiguous memory
keeps its 4 MB read/write map, its protection recorded per page.

## Port plan (phase 2 on)

Ordered by what XAPI's start-up and the XDK samples need.  Source of truth
per subsystem: **port** = code taken over, **ref** = semantics/layouts,
**reimplement** = written here from those specifications.  Items 1-6 are
done (see Phase 2 status); next are 8-10, then 7.

| # | Subsystem | Work | Source of truth | Milestone |
|---|---|---|---|---|
| 1 | Ke/Ki | threads, context switch, scheduler, dispatcher objects (events, semaphores, mutants, waitable timers), KeWaitFor*, APCs, DPC queue and real IRQLs, KeConnectInterrupt, exception dispatch to titles (SEH, RtlUnwind), FPU/SSE switching | port nboxkrnl ke/ki; ref Cxbx, ReactOS | XAPI start-up thread runs |
| 2 | Ps | PsCreateSystemThread(Ex), PsTerminateSystemThread, thread objects | port nboxkrnl ps | CreateDevice reaches main() |
| 3 | Mm | NtAllocate/Free/Query/ProtectVirtualMemory (VADs), MmAllocateSystemMemory, kernel stacks, MmQueryStatistics, MmPersistContiguousMemory, MmClaimGpuInstanceMemory, page protection, RAM sizing from PFB | port nboxkrnl mm; ref Cxbx VMManager | XAPI heap created |
| 4 | Ex/Rtl | critical sections, Rtl strings/time/compression helpers, ExQueryNonVolatileSetting, Ex*Interlocked*, RtlRaiseException | port nboxkrnl ex/rtl; ref Cxbx | samples' CRT start-up |
| 5 | Ob | object manager, handle table, NtClose, ObReferenceObjectByHandle/Name, directories, symbolic links | port nboxkrnl ob | named objects work |
| 6 | Hal | SMBus driver (EEPROM, SMC: tray, LED, reset for HalReturnToFirmware), HalGetInterruptVector, HalBootSMCVideoMode, HalRead/WriteSMCScratchRegister | port nboxkrnl hal; ref xemu smbus/smc | settings read, reboot works |
| 7 | Av | AvSetDisplayMode, AvSendTVEncoderOption, AvGet/SetSavedDataAddress: NV2A CRTC/RAMDAC + encoder over SMBus | **reimplement**: Cxbx Av tables, xemu nv2a/encoders, Cromwell | CreateDevice shows its clear colour |
| 8 | Io | I/O manager: device/file objects, IRPs, IoCreateFile, Nt file APIs, completion | port nboxkrnl io core; ref Cxbx | file opens reach a driver |
| 9 | IDE/ATAPI | ATA PIO then DMA for the HDD, ATAPI READ(10) for the DVD (Xermu needs 2048-byte ATAPI reads and an XISO-backed DVD) | **reimplement**: xemu ide, Cromwell; nboxkrnl hdd/cdrom upper halves | sectors read from both drives |
| 10 | Fs | FATX (HDD partitions), XDVDFS (DVD), raw partitions | port nboxkrnl fatx/xdvdfs parsing; ref xboxdevwiki | samples load media files |
| 11 | Xe | XeLoadSection/XeUnloadSection reference counts, launching from the DVD (XkBootInfo's XBE becomes optional), relaunch with LaunchDataPage | port nboxkrnl xe; ref Xermu HLE relaunch notes | dashboard-free launch from DVD |
| 12 | Xc | SHA-1, RC4, HMAC, RSA PKCS#1 verify, key exchange | port nboxkrnl xc (sha.cpp keeps its LGPL header); own code where missing | XBE signature/section checks |
| 13 | Nt | remaining Nt* objects (events, semaphores, timers, I/O completion) over Ke/Ob | port nboxkrnl nt | API coverage |
| 14 | Phy | PhyInitialize, PhyGetLinkState over NVNet MII | **reimplement**: xemu/Xermu nvnet, Cxbx, Cromwell | XNet link up |
| 15 | Dbg | DbgBreakPoint(WithStatus), DbgPrompt | own | - |

Alongside: the frontend `--xkernel` flag; a call-trace format shared with
the HLE and the trace-diff script; the HLE including
`oxkrnl/include/xboxkrnl`; and on the Xermu side, the PIT input clock
(see the timing note above).  Real-hardware track, lower priority: RAM sizing, SMC LEDs and
POST codes, the chainloader XBE, `mkbios`.
