# Open-source Xbox kernel sources: a port comparison for `oxkrnl/`

A subsystem-by-subsystem comparison of the available open-source original-Xbox
kernel implementations, to decide what Xermu's own guest kernel (`oxkrnl/`,
see [oxkrnl.md](oxkrnl.md)) can **port** instead of writing from scratch.

This is analysis only. Nothing in `oxkrnl/` or elsewhere is changed by it.

> **Update: oxos is removed as a reference.**  oxos is reported to have been
> built partly by decompiling Cerbios, a closed-source *modified retail* Xbox
> BIOS that contains Microsoft's copyrighted 2BL and kernel.  Code derived
> from that decompilation is derived from Microsoft code, whatever licence
> label oxos carries, and reading it to write "our own" version would not be
> clean.  So oxos is neither ported nor read nor imitated for `oxkrnl/`.  The
> real-hardware driver references (IDE/ATAPI, NV2A/encoder, PHY) are **xemu**
> (register-level models) and **Cromwell** (github.com/XboxDev/cromwell,
> GPL-2.0, a clean legal BIOS).  The oxos survey below is kept only as the
> record of what was compared; its "reference" recommendations are void.

## Sources compared

| Short name | Path | What it is | Licence | Role here |
|---|---|---|---|---|
| **oxkrnl/** | `oxkrnl/` (this repo) | Xermu's own guest kernel — the target. ~1.75 kLOC, phase 1. | GPL-2.0-or-later (new files, user decision) | target |
| **nboxkrnl** | [github.com/ergo720/nboxkrnl](https://github.com/ergo720/nboxkrnl) | ergo720's standalone guest `xboxkrnl.exe` for the nxbx emulator. ~27 kLOC kernel code (+3.4k `winerror.hpp`). Real guest code, MSVC ABI. | GPL-2.0-**or-later** (94 files); 2 LGPL-2.0-or-later (SHA); 1 BSD-2-Clause | **primary port source** |
| **Cxbx-R** | [Cxbx-Reloaded](https://github.com/Cxbx-Reloaded/Cxbx-Reloaded), `src/core/kernel` | Host-side HLE emulator kernel (`EmuKrnl*.cpp`). ~30 kLOC. Runs on the host, reaches guest memory through emulation; heavy logging macros; parts derive from ReactOS. | GPL-2.0-or-later (ReactOS parts GPL-2.0-or-later) | **reference** (semantics, layouts, export table — already the source of `exports.inc`) |
| **xemu** | [github.com/xemu-project/xemu](https://github.com/xemu-project/xemu) | QEMU-derived full-system emulator: hardware *device models*, not a kernel. | GPL-2.0-or-later | **reference** (register behaviour only) |
| **oxos** | (not linked) | Clean-room reimplementation `oxoskrnl.exe` that boots retail games on real consoles 1.0–1.6. ~37 kLOC, monolithic BIOS (FS, drivers, UI, FTP, trainers). | **GPL-2.0-only** (version 2, *not* "or-later"); no per-file SPDX headers; carries Microsoft-derived *data* | **not used** (Cerbios provenance, see the update above) |

### Licensing frame

`oxkrnl/` new files are GPL-2.0-or-later (user decision; `oxkrnl.md` and
`NOTICE` say so).
Under GPL-2.0-or-later:

- **nboxkrnl** (GPL-2.0-or-later, plus LGPL-2.0-or-later SHA and one
  BSD-2-Clause file) — fully compatible, ported files keep their SPDX header
  and copyrights, listed in `oxkrnl/NOTICE`. Fixes stay upstreamable.
- **Cxbx-R / xemu** (GPL-2.0-or-later) — compatible to port where code is
  self-contained; mostly used as reference.
- **oxos** (GPL-2.0-**only**) — combinable, but importing v2-only code **pins
  the whole combined kernel to GPL-2.0-only**, removing the "or-later" upgrade
  path chosen for `oxkrnl/`. It also lacks the per-file SPDX/copyright headers
  the port convention needs, and bundles Microsoft-derived data (video-encoder
  and pad-calibration tables, the 16-byte certificate key) that must **not** be
  copied. **Superseded:** oxos is not used at all (Cerbios provenance).

## The 75%+ convergence hypothesis: confirmed

The core NT-derived routines are near-identical across all three code sources
because they all target the same ABI and descend from the same Cxbx/xemu
reverse-engineering heritage. Spot-check, `KeInitializeDpc`:

- nboxkrnl and oxos bodies are **byte-identical** (`Dpc->Type = DpcObject;
  Dpc->Inserted = FALSE; ...`).
- Cxbx-R is the same core wrapped in `LOG_FUNC_*` macros.

This holds for the leaf dispatcher/object/Rtl/time routines generally: the
divergence is **not** in the algorithms but in the *runtime boundary* — where
each project meets hardware or a host:

- **nboxkrnl** executes on real/emulated guest hardware for Ke/Ki/Ex/Mm/Ob/Ps/
  Rtl/Hal/Av, but its **I/O bottom half is a host hypercall**: `hdd`/`cdrom`/
  `fatx` call `SubmitIoRequestToHost(...)` over nxbx's port protocol instead of
  driving IDE. So nboxkrnl has **no real IDE/ATAPI driver**.
- **Cxbx-R** replaces the boundary with host emulation throughout (native
  handles, host files, host threads) — unportable as code, excellent as a spec.
- **oxos** drives **real hardware everywhere** (`inb/outb` to 0x1F0, bus-master
  DMA, SMBus, NV2A, OHCI, NVNet) — the only source with working real-hardware
  drivers, but incompatible licensing (above).

So ~75% of the *export surface* (the NT core) is directly portable from
nboxkrnl; the remaining ~25% is the hardware-driver bottom (IDE/ATAPI, NV2A/
encoder bring-up, PHY), where nboxkrnl is absent and oxos/xemu are references.

## Subsystem comparison

LOC are approximate (`.cpp`+`.hpp`/`.h`, rounded). "Best source" is for porting
into `oxkrnl/`.

### Ke / Ki — scheduler, dispatcher, DPC, APC, timers, traps, SEH

| | |
|---|---|
| **Sources** | nboxkrnl `src/ke/` (3.8k: thread 511, timer 402, wait 374, thunk 419, kernel 372, apc 211, irql 180, interrupt 113, dpc 90, mutant/semaphore/event ~250, `ke.hpp` 711) + `src/ki/` (1.6k: hw_exp 372+200, init 230, seh 192+113, div_exp 189, ki 129+197). Cxbx-R `EmuKrnlKe.cpp` 2.6k + `EmuKrnlKi.cpp` 1.3k. oxos `src/core/` 4.2k (scheduler, thread, wait, timer, dpc, apc, exceptions, float_state, processor). |
| **Similarity** | Very high at the routine level (dispatcher objects, `KeWaitForSingleObject`, DPC/timer queues follow the NT design in all three). Divergence: context switch and real-IRQL↔PIC masking differ in asm detail; nboxkrnl is already guest asm (MS inline / `__declspec(naked)`), oxos uses `context_switch.S`. |
| **Best source** | **nboxkrnl ke/ki** — real guest code, MSVC ABI (clang MS-asm), GPL-2.0-or-later with SPDX, already the layout reference for `exports.inc`. Matches `oxkrnl/`'s existing `ki.cpp`/`clock.cpp` idioms. Cxbx-R as semantic cross-check. |
| **oxkrnl/ has / needs** | Has: DPC objects, `KeInitializeTimerEx`/`KeSetTimer`/`KeCancelTimer`, IRQL bookkeeping, `KeGetCurrentThread` stub, 1 ms clock. Needs (plan #1): real threads + context switch + scheduler, full dispatcher objects (events/semaphores/mutants/timers), `KeWaitFor*`, APC queue, real IRQL↔PIC, `KeConnectInterrupt`, exception dispatch/SEH, FPU/SSE switching. |
| **Effort** | **Port with adaptation** (replace nboxkrnl's nxbx hooks; keep asm). |

### Ex — pool, events, mutants, interlocked, rwlocks

| | |
|---|---|
| **Sources** | nboxkrnl `src/ex/` 2.6k (pool 1793, ex 229+268, rwlock 112, mutant/event/exp_sup ~160). Cxbx-R `EmuKrnlEx.cpp` 825. oxos `src/runtime/` (pool.cpp in `src/memory/`, sync.cpp) + `src/objects/`. |
| **Similarity** | High. `ExAllocatePoolWithTag` and the interlocked/critical-section helpers converge; nboxkrnl's `pool.cpp` is a full standalone pool allocator (large). |
| **Best source** | **nboxkrnl ex** — complete, guest-side, GPL-2.0-or-later. |
| **oxkrnl/ has / needs** | Has: `ExAllocatePool(WithTag)`/`ExFreePool` (over its 2 MB pool). Needs (plan #4): real pool allocator, critical sections, `Ex*Interlocked*`, `ExQueryNonVolatileSetting`, `RtlRaiseException`. |
| **Effort** | **Port largely as-is** (pool) / **port with adaptation** (settings → EEPROM via Hal). |

### Mm — VADs, pool backing, contiguous/system memory, PFN

| | |
|---|---|
| **Sources** | nboxkrnl `src/mm/` 2.6k (mm 736+293, mi 690+224, vad_tree 623+61). Cxbx-R `memory-manager/` VMManager 2486 + PhysicalMemory 758 + PoolManager 359, `EmuKrnlMm.cpp` 554. oxos `src/memory/` 2.1k (init, memory, pool, virtual). |
| **Similarity** | Moderate. The *exported* Mm API converges; the *implementation* diverges most here — nboxkrnl runs a real guest PFN/VAD manager over paging; Cxbx-R's VMManager emulates on the host. nboxkrnl's VAD tree is the natural fit for real paging. |
| **Best source** | **nboxkrnl mm** for the guest implementation (VAD tree, PFN, contiguous); **Cxbx-R VMManager** as the detailed semantic reference (address-space map, placement policy). |
| **oxkrnl/ has / needs** | Has: `MmAllocateContiguousMemory(Ex)`, `MmFreeContiguousMemory`, `MmGetPhysicalAddress`, `MmMap/UnmapIoSpace`, a page bitmap + paging takeover. Needs (plan #3): `NtAllocate/Free/Query/ProtectVirtualMemory` (VADs), `MmAllocateSystemMemory`, kernel stacks, `MmQueryStatistics`, `MmPersistContiguousMemory`, `MmClaimGpuInstanceMemory`, page protection, RAM sizing from PFB. |
| **Effort** | **Port with adaptation** (wire nboxkrnl VAD/PFN onto `oxkrnl/`'s existing paging + bitmap). |

### Ob — object manager, handle table, directories, symlinks

| | |
|---|---|
| **Sources** | nboxkrnl `src/ob/` 1.2k (ob 441+227, obp 455+91). Cxbx-R `EmuKrnlOb.cpp` 1.3k. oxos `src/objects/` 1.4k (object_manager, handle_objects). |
| **Similarity** | High — handle table + object directory + parse procedures follow NT closely in all. |
| **Best source** | **nboxkrnl ob** (one file carries a BSD/other notice — check header on port). |
| **oxkrnl/ has / needs** | Has: none. Needs (plan #5): object manager, handle table, `NtClose`, `ObReferenceObjectBy{Handle,Name}`, directories, symbolic links. |
| **Effort** | **Port largely as-is**. |

### Ps — thread/process objects

| | |
|---|---|
| **Sources** | nboxkrnl `src/ps/` 0.5k (ps 296, psp 81). Cxbx-R `EmuKrnlPs.cpp` 547. oxos `src/core/system_threads.cpp` + `thread.cpp`. |
| **Similarity** | High; thin layer over Ke threads. |
| **Best source** | **nboxkrnl ps** (depends on Ke port landing first). |
| **oxkrnl/ has / needs** | Has: none (`PsCreateSystemThreadEx` is the first stub XAPI hits). Needs (plan #2): `PsCreateSystemThread(Ex)`, `PsTerminateSystemThread`, thread objects. |
| **Effort** | **Port largely as-is** (after Ke). |

### Rtl — strings, time, compression, error mapping

| | |
|---|---|
| **Sources** | nboxkrnl `src/rtl/` 3.5k (error 1423 = `RtlNtStatusToDosError` tables, rtl 784+318, string_* ~416, exp_sup 338+28, comparison 146). Cxbx-R `EmuKrnlRtl.cpp` 2.3k. oxos `src/runtime/` 1.8k (string, time, status, sprintf, int64, memory). |
| **Similarity** | Very high — pure, freestanding algorithms (counted strings, time conversion, interlocked). This is the most portable subsystem of all and a candidate for header-only sharing with the HLE (per oxkrnl.md §Sharing). |
| **Best source** | **nboxkrnl rtl** (guest, GPL-2.0-or-later). Some routines trace to Wine/ReactOS — keep headers. |
| **oxkrnl/ has / needs** | Has: `RtlZero/Fill/Move/CompareMemory` (in `rt.cpp`), plus freestanding memcpy/printf. Needs (plan #4): `Rtl` strings, time, compression helpers, `RtlNtStatusToDosError`, `RtlRaiseException`, `RtlUnwind`. |
| **Effort** | **Port largely as-is**. |

### Hal — PIC/PIT, SMBus, SMC, interrupt vectors

| | |
|---|---|
| **Sources** | nboxkrnl `src/hal/` 1.8k (interrupt 839 = real PIC masking/EOI, halp 343+106 = SMBus/SMC/tray, hal 271+109, hw_io 148). Cxbx-R `EmuKrnlHal.cpp` 857. oxos `src/hardware/chipset/` (smbus, eeprom, interrupts_timers, port_io) + `src/core/interrupts.cpp`. |
| **Similarity** | High at the API; nboxkrnl already programs the **real** 8259 PIC (`outb` to 0x20/0xA0, EOI, per-IRQL masks) and real SMBus/SMC — exactly `oxkrnl/`'s "real hardware only" goal. oxos equivalent, also real. |
| **Best source** | **nboxkrnl hal** — real PIC/SMBus/SMC, GPL-2.0-or-later. xemu as the register-behaviour reference for SMBus/SMC; oxos as a second real-hardware reference. |
| **oxkrnl/ has / needs** | Has: `HalReadWritePCISpace`, `HalReturnToFirmware` (halts), PIC+PIT programming in `clock.cpp`/`hal.cpp`. Needs (plan #6): SMBus driver (EEPROM, SMC tray/LED/reset), `HalGetInterruptVector`, `HalBootSMCVideoMode`, `HalRead/WriteSMCScratchRegister`, real `HalReturnToFirmware` (SMC reset). |
| **Effort** | **Port with adaptation**. |

### Av — display mode, TV encoder

| | |
|---|---|
| **Sources** | nboxkrnl `src/av/av.cpp` 240. Cxbx-R `EmuKrnlAv.cpp` 408 (+ `EmuKrnlAvModes.h` tables). oxos `src/hardware/video/` 1.5k (nv2a, video) + encoder tables. |
| **Similarity** | Low in implementation — the Av exports are a thin API over NV2A CRTC/RAMDAC + an encoder over SMBus, and real bring-up differs sharply from an emulator stub. nboxkrnl's Av is light (it relies on the host). |
| **Best source** | **Reference** mix: Cxbx-R Av **mode tables**, xemu nv2a/encoders for register behaviour, Cromwell (GPL) for a real encoder bring-up sequence. The encoder/calibration tables oxos carries are Microsoft-derived *data* — rederive from Cxbx-R/xemu, do not copy oxos's. |
| **oxkrnl/ has / needs** | Has: none. Needs (plan #7): `AvSetDisplayMode`, `AvSendTVEncoderOption`, `AvGet/SetSavedDataAddress`. |
| **Effort** | **Reimplement** (adapt nboxkrnl's Av API shell; drive real NV2A/encoder from references). |

### Io — device/file objects, IRPs, Nt file APIs

| | |
|---|---|
| **Sources** | nboxkrnl `src/io/` 6.0k: **upper half portable** (io 911+240, iop 704+724, fsc 389+65, raw 430+36); **bottom half is a host shim** (hdd 346+66, cdrom 74+73 call `SubmitIoRequestToHost` over nxbx ports). Cxbx-R `EmuKrnlIo.cpp` 1.65k (host files). oxos `src/io/` 2.0k (device, file, io_requests) over real drivers. |
| **Similarity** | Upper layers (IRP routing, device/file objects, `IoCreateFile`, completion) converge and are portable; the hardware boundary does not. |
| **Best source** | **nboxkrnl io upper layers** (IRPs, file objects, device queues, `fsc`) — GPL-2.0-or-later, real guest code. The bottom half must be **rewritten** as real IDE/ATAPI (next row). |
| **oxkrnl/ has / needs** | Has: none. Needs (plan #8): I/O manager, device/file objects, IRPs, `IoCreateFile`, Nt file APIs, completion. |
| **Effort** | **Port with adaptation** (upper) + **reimplement** (bottom). |

### IDE / ATAPI driver (the bottom half)

| | |
|---|---|
| **Sources** | nboxkrnl: **none** (host hypercall). oxos `src/hardware/ide/` (ide_channel, hard_disk, dvd_drive — real `inb/outb` 0x1F0/0x170, bus-master DMA, ATAPI READ(10), LBA48). xemu `hw/ide` for register behaviour. |
| **Similarity** | n/a — this is the one place with no NT lineage; it's a real ATA/ATAPI driver. |
| **Best source** | **Reference**: xemu `ide` (register truth) + Cromwell's IDE driver as the real-hardware example (oxos: not used). Licensing blocks copying oxos; **reimplement**. |
| **oxkrnl/ has / needs** | Needs (plan #9): ATA PIO then DMA (HDD), ATAPI READ(10) 2048-byte reads (DVD). |
| **Effort** | **Reimplement**. |

### Fs — FATX, XDVDFS (on-disk parsing)

| | |
|---|---|
| **Sources** | nboxkrnl `io/hdd/fatx.cpp` 1160+72, `io/cdrom/xdvdfs.cpp` 662+53, `io/raw/` 430. Cxbx-R `EmuKrnlFs.cpp` 109 (+ host `EmuFile.cpp`). oxos `src/filesystems/` 5.8k (fatx, exfat, xdvdfs, udf, raw, cache) — far broader (exFAT/UDF are oxos extensions, not retail-kernel features). |
| **Similarity** | High for FATX/XDVDFS on-disk structures (the format is fixed). nboxkrnl's parsing is self-contained above its host-shim reads, so it ports cleanly onto a real IDE driver. |
| **Best source** | **nboxkrnl fatx + xdvdfs** parsing (GPL-2.0-or-later, self-contained, host-testable per oxkrnl.md §Testing #4). oxos as a second reference. Skip exFAT/UDF (not retail-kernel behaviour). |
| **oxkrnl/ has / needs** | Needs (plan #10): FATX (HDD partitions), XDVDFS (DVD), raw partitions. |
| **Effort** | **Port with adaptation** (retarget reads to the new IDE driver). |

### Xe — section loader, launch

| | |
|---|---|
| **Sources** | nboxkrnl `src/xe/` 0.5k (xe 342, xbe.hpp 133). Cxbx-R `EmuKrnlXe.cpp` 256. oxos `src/titles/` 1.6k (title_loader, launcher, netboot, tracer). |
| **Similarity** | Moderate; `XeLoadSection`/`XeUnloadSection` refcounts converge, launch/relaunch mechanics differ by platform. |
| **Best source** | **nboxkrnl xe**; Xermu HLE relaunch notes for `LaunchDataPage`. |
| **oxkrnl/ has / needs** | Has: XBE map + thunk resolution + `XeImageFileName`/`LaunchDataPage` data exports (`xbe.cpp`). Needs (plan #11): `XeLoad/UnloadSection` refcounts, DVD launch, relaunch. |
| **Effort** | **Port with adaptation**. |

### Xc — crypto (SHA-1, RC4, HMAC, RSA)

| | |
|---|---|
| **Sources** | nboxkrnl `src/xc/` 0.5k (crypto 184, **sha 201 = LGPL-2.0-or-later** from Wine, xc.hpp 109). Cxbx-R `EmuKrnlXc.cpp` 733. oxos `src/crypto/` 0.7k (crypto, public_key). |
| **Similarity** | Very high — public algorithms. nboxkrnl's SHA is the Wine implementation (LGPL-2.0-or-later: compatible, keep header). |
| **Best source** | **nboxkrnl xc** (keep the LGPL SHA header); own code for any missing RSA PKCS#1. |
| **oxkrnl/ has / needs** | Needs (plan #12): SHA-1, RC4, HMAC, RSA verify, key exchange. |
| **Effort** | **Port largely as-is**. |

### Nt — remaining Nt* objects over Ke/Ob

| | |
|---|---|
| **Sources** | nboxkrnl `src/nt/` 1.3k (file 394, memory 365, objects 169, mutant 68, services 43, control 40). Cxbx-R `EmuKrnlNt.cpp` 2.9k. oxos folds these into objects/io. |
| **Similarity** | High — thin wrappers over Ke/Ob/Io once those exist. |
| **Best source** | **nboxkrnl nt**. |
| **oxkrnl/ has / needs** | Needs (plan #13): remaining Nt* (events, semaphores, timers, I/O completion). |
| **Effort** | **Port largely as-is** (after Ke/Ob/Io). |

### Phy — NVNet MII link

| | |
|---|---|
| **Sources** | nboxkrnl: no dedicated Phy (network is title-side). Cxbx-R `EmuKrnlPhy.cpp` 322. oxos `src/hardware/ethernet/phy.cpp`. |
| **Similarity** | Low; small, hardware-specific. |
| **Best source** | **Reference**: xemu/Xermu nvnet + Cxbx-R Phy; Cromwell where it covers the PHY. |
| **oxkrnl/ has / needs** | Needs (plan #14): `PhyInitialize`, `PhyGetLinkState`. |
| **Effort** | **Reimplement** (small). |

### Dbg — DbgPrint, breakpoints

| | |
|---|---|
| **Sources** | nboxkrnl `src/dbg/` 0.1k. Cxbx-R `EmuKrnlDbg.cpp` 178 + `EmuKrnlKd.cpp` 44. oxos `src/debugger/` (full GDB stub — out of scope). |
| **Similarity** | Trivial. |
| **Best source** | **Own** (oxkrnl/ already has `DbgPrint`/`debug.cpp`). |
| **oxkrnl/ has / needs** | Has: `DbgPrint`, `KeBugCheck(Ex)`, Kd flags. Needs (plan #15): `DbgBreakPoint(WithStatus)`, `DbgPrompt`. |
| **Effort** | **Reimplement** (trivial). |

## Summary

### How much is directly portable

Counting by the port plan's subsystems and export surface:

- **Port largely as-is** (~40% of remaining work): Ob, Ps, Rtl, Ex pool, Xc,
  Nt — pure NT-derived code from nboxkrnl, GPL-2.0-or-later with SPDX headers.
- **Port with adaptation** (~40%): Ke/Ki, Mm, Hal, Io upper half, Fs
  (FATX/XDVDFS), Xe, Ex settings — port nboxkrnl, replace its nxbx host hooks
  with Xermu's real-hardware register access and `oxkrnl/`'s existing paging/
  clock/PCI code.
- **Reimplement** (~20%): the IDE/ATAPI driver bottom half, Av (NV2A/encoder
  bring-up), Phy, Dbg — nboxkrnl is absent here; xemu and Cromwell are references.

**Overall ~75–80% of the kernel can come from nboxkrnl** (as-is or adapted),
which matches the user's expectation. The ~20–25% that must be written is the
real-hardware driver layer — and under Xermu's LLE emulation most of that
(video, IDE) is forgiving enough that phase 2/3 can defer polished real-hardware
bring-up. The NT heritage means the three code sources genuinely converge at the
routine level; they diverge only at the hardware/host boundary.

### Recommended port source per subsystem

| Subsystem | Port from | Reference |
|---|---|---|
| Ke/Ki, Ex, Mm, Ob, Ps, Rtl, Xc, Nt, Io (upper), Fs, Xe, Hal | **nboxkrnl** | Cxbx-R (semantics, VMManager), xemu (registers) |
| IDE/ATAPI, Av, Phy | **reimplement** | xemu (register truth), Cxbx-R tables, Cromwell (real-hw example) |
| Dbg | **own** (already present) | — |

### Recommended porting order

Follow oxkrnl.md's plan (already ordered by XAPI start-up needs); it aligns with
nboxkrnl's dependency graph: **Ke/Ki → Ps → Mm → Ex/Rtl → Ob → Hal → Av → Io
(upper) → IDE/ATAPI → Fs → Xe → Xc → Nt → Phy → Dbg.** Port Rtl early as a
freestanding, host-testable block (it has the fewest dependencies and the
highest reuse). Keep the IDE/ATAPI driver just ahead of Fs.

### Licensing cautions

1. **Update `oxkrnl/NOTICE` and `oxkrnl.md`** to the GPL-2.0-or-later decision
   (both still say new files are GPL-3.0-or-later with the decision "open").
2. **nboxkrnl** ports keep their SPDX header + copyright, gain a "ported from
   nboxkrnl @ <commit>" line, and are listed in `oxkrnl/NOTICE`. Watch the
   non-GPL files: `xc/sha.cpp` (LGPL-2.0-or-later, Wine/Mavroyanopoulos) and the
   one BSD-2-Clause file — both compatible, both must keep their own headers.
3. **oxos** is GPL-2.0-**only**: copying its code would pin `oxkrnl/` to v2-only
   and forfeit "or-later". It also has no per-file SPDX headers. Use it as a
   read-only reference; do **not** copy its video-encoder / pad-calibration
   tables or certificate key (Microsoft-derived data).
4. Cxbx-R/xemu are GPL-2.0-or-later — compatible, used mainly as reference.

### Would adopting oxos wholesale beat porting into `oxkrnl/`?

**No.** oxos is genuinely good — not "vibe-coded": it is a disciplined
clean-room reimplementation with a documented DMCA wall, per-feature spec files
(`spec/stock`, `spec/oxos_internal`), host unit tests, xemu regression suites,
and **verified retail-game support on real consoles 1.0–1.6** (Halo 2,
dashboards, 63 milestones, all 364 retail exports implemented). Its core
routines are, as shown, identical to nboxkrnl's. As engineering it is the most
complete of the sources.

But adopting it wholesale is wrong for Xermu's `oxkrnl/`:

- **Licence.** GPL-2.0-only forecloses the GPL-2.0-or-later choice and removes
  the ability to feed fixes back to nboxkrnl under or-later. nboxkrnl's
  licensing is strictly better for this project.
- **Scope mismatch.** oxos is a full replacement BIOS — exFAT, UDF, a file
  manager, FTP server, trainers, toasts, a GDB stub, a web server, boot video,
  kernel-module/extension systems, netboot (~37 kLOC, far beyond the retail
  kernel). `oxkrnl/`'s goal is a *binary-compatible retail `xboxkrnl.exe`*, not
  a dashboard. Most of oxos would be dead weight or behaviour that *diverges*
  from retail (oxos documents many deliberate deviations from the stock kernel).
- **Provenance / attribution.** No per-file SPDX or copyright headers, so every
  ported file would need attribution reconstructed — exactly what nboxkrnl
  already provides cleanly.
- **Architecture fit.** nboxkrnl shares `oxkrnl/`'s standalone-guest,
  MSVC-ABI-under-clang, nxbx-style boot model and is already the source of
  `exports.inc` and the structure layouts; porting it is incremental and keeps
  the HLE/LLE sharing story intact.

**Verdict:** keep building `oxkrnl/` by porting **nboxkrnl** for the NT core and
HAL, and use **xemu and Cromwell** (not oxos, see the update at the top) as the real-hardware
driver reference for the parts nboxkrnl lacks — IDE/ATAPI, NV2A/encoder
bring-up, PHY — reimplementing rather than copying them.
