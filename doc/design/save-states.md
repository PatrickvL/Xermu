# Save states (steps 1 to 7 built; guest-kernel hard disk built, BIOS round trip open)

Status: written 2026-12-22, put on hold, taken off hold on 2027-01-01.
Step 1 is built (see "Step 1: what is built"), then the HLE kernel and its hard disk (steps 4 and 5; see "HLE kernel and hard disk: what is built"),
then xermu_capture's and the frontend's use of them (steps 6 and 7; see "xermu_capture and the frontend: what is built").
Step 2 (NV2A) and step 3 (APU, AC97, USB, NVNet, PCI configuration, SMBus, ACPI, IDE, legacy I/O, the flash) are built (see "NV2A, APU and AC97: what is built"
and "The other MCPX devices: what is built"). Ford Racing 2 and The Simpsons Road Rage save, load and run on as an unbroken run (tested to 6 s).
The idle check is left for the I/O port and MMIO handler tables only.

## How to add a device

A device's state is **one function**, next to the device, that lists its fields.
The same list saves, loads, checks a file before a load changes anything, and hashes.
Saving and loading cannot drift apart.
The PIT is the example (src/chip/io/i8254.hpp):

```cpp
template<class Ar> void state(Ar& ar, I8254Channel& c) {
    ar(c.mode_bits, c.mode, c.rw, c.bcd, c.cr, c.ce, c.ol, c.status, c.ol_latched, c.status_latched,
       c.null_count, c.write_msb, c.read_msb, c.loaded, c.strobe, c.load_out, c.out, c.gate, c.st, c.rises);
}
template<class Ar, class Clock> void state(Ar& ar, I8254<Clock>& p) {
    ar(p.ch, p.counted, p.synced, p.ch0_due);
}
```

and **one line** in `SECTIONS` (src/systems/microsoft/xbox/save_state.cpp):

```cpp
section(save_section::PIT, 1, "PIT (8254)", [](auto& ar, Machine& m) { ar(m.hw.pit); }),
```

with its 4cc in `save_section` (save_state.hpp).
That is all a device writes. The rules:

1. **Fields.** `ar(...)` takes any number of fields: integers, bool, enums, float and double, C arrays (also multi-dimensional),
   std::array, std::vector, std::deque, std::string, std::pair, `save_state::slice(arr, from, to)` (part of an array),
   std::map, std::set, std::unordered_map and std::unordered_set (written in key order, so an unordered container
   gives the same bytes on every host; a load refuses keys out of order or repeated), and nested structs. A nested struct needs its own `state()` in the struct's namespace (found by argument-dependent lookup),
   as `I8254Channel` above does for `p.ch`.
   Integers are written little-endian at their own width, so the file does not depend on the host's layout or padding.
   Do not write a struct as one blob.
2. **Host-only members are left out:** pointers, links (`IrqLine`, clocks), caches, threads, renderer objects.
   A load writes into the live device, so those members stay as the machine set them up.
   If one must be rebuilt from the loaded fields, give the section a `post_load` (the fifth argument of `section`):
   `void post_load(Machine& m)`, run once after every section is loaded. Only where needed.
3. **Version.** When the field list changes, raise the section's version by one (the `1` above).
   An older state is then refused, naming the section and both versions. There is no migration code.
   A `static_assert` on the struct's size next to the section table catches a field added without a list change (PIT, PIC).
4. **Checks beyond the types.** The core already refuses a short or overlong section, a bool that is not 0 or 1,
   and a count past the end. For a value the device must check (an index, a range), read it into a local with
   `ar.local(x)`, call `ar.check(cond, "what is wrong")`, and assign it to the device under `if (ar.stores())`.
   The CPU and RAM sections (save_state.cpp) do this. A load reads every section twice:
   a dry pass that checks and stores nothing, then the pass that applies.
   So a check must depend only on what was read, never on the live device.
5. **Nothing else.** Framing, the version check, zstd, the checksum, the key, and every error message are in the core
   (src/core/save_state_format.hpp, save_state.cpp). A device has no save or load code of its own.
6. **Then** remove the device from `device_fingerprints` (the idle check of unserialised devices) and its counters from `state_idle`.
   Move the counters into its own list.
   Events its work posts need a registered kind (`save_state_register_event_kind`, or the built-in list in save_state.cpp).

Two uses:
- **Testing:** snapshot at a menu or in gameplay, and let later runs resume from it instead of booting each time.
- **Users:** save and load slots.

Both need an exact state. Loading a state and running on must give the same guest behaviour as the original run.

## What a state holds

- **CPU:** GuestContext (GPRs, EFLAGS, segments, control registers, FXSAVE area, MSRs, TSC, cycle counters) and the paging registers.
  TLB and JIT code are not saved; they are invalidated on load and rebuilt.
- **RAM:** non-zero pages only.
- **Clock and events:** device_time and the DeviceEventQueue.
  Function pointers in queued events become registered event-kind ids. Events are re-posted in (due, seq) order on load.
- **Devices:**
  - PIC, PIT, CMOS, DMA, port 92, UART, ACPI, PCI config and BARs;
  - both SMBus controllers and their devices (SMC, EEPROM, ADM1032, video encoder);
  - flash / MCPX ROM mapping;
  - both OHCIs, the hub and the XID devices;
  - AC97, the APU (VP, GP, EP and the DSP56300 cores);
  - IDE/ATA with drive mechanics and DVD state;
  - NVNet;
  - NV2A: PMC, PBUS, PFIFO with CACHE1, PGRAPH, PTIMER, PCRTC and PRAMDAC, RAMIN, and the renderer's control state (vertex shader program and constants).
- **Kernels:**
  - HLE: XboxSystem (threads, DPCs, objects and handles, heap, scheduler) and HleFs open handles, saved by path and position
    (built: see "HLE kernel and hard disk: what is built").
  - oxkrnl and BIOS boots: everything is guest RAM, the devices and the hard disk (HDDB). nboxkrnl's boots are not marked
    (its host I/O bridge holds state no section describes).
- **Timing work:** no sections.
  - HLE call time keeps no guest state. `XbeHeap::call_time` is a setting and is in the key (`hle_call_time`).
  - The GPU cost model's in-flight work (`Nv2aVkRenderer::cost_batches`) is empty once the drain has run, with its prices final.
    A save is refused otherwise (`save_busy`), and debug builds assert. A lag model commit event may still be queued after a barrier committed its run early;
    it is saved (kind `NVLG`) and does nothing when it fires.

Never saved: host GPU objects, host code, or host caches.

## Format

- **Header:** magic, format version, Xermu version and commit, timestamp, step count, device_time, and the reproducibility key.
  A thumbnail PNG sits outside the hashed part.
- **Body:** zstd-compressed sections, each `{4cc id, version, length}`. Every read is bounds-checked.
- **Refusal:** a state whose key or section versions don't match is refused with a clear message, never loaded partly.

### Reproducibility key

The key covers every input that affects the guest:
- the XBE hash and the disc or archive identity;
- the kernel kind and build (BIOS SHA-1) and the MCPX ROM hash;
- the EEPROM (its contents are in the state; its hash is in the key);
- patches (ids and hashes);
- board, RAM size, AV pack, video standard and PAL60;
- IDE timing and cycle-time mode;
- CPU and GPU model options (GPU model, lag ticks, render thread or pusher choice, where guest-visible), HLE call time, and device threads;
- HDD identity, initial hash and overlay generation, and memory units;
- controller ports and input script;
- the boot time (XERMU_BOOT_TIME).

Presentation settings are not in the key: scaling, filters, display preset, audio output and surround, and window or frontend state.

A test enumerates XboxOptions, so a new guest-affecting option can't be left out of the key.

## Save: drain first

1. Stop at a step boundary.
2. Flush the GPU lag effects (barrier). The render thread commits all its jobs, and the GPU goes idle.
3. Write back every resident GPU resource, owned page and mirror to guest RAM.
4. Commit due device and APU work, and save the rest of the event queue.
   Steps 2 to 4 repeat (the drain hooks, then the due device events) until a pass does no work, at most 8 passes; a machine still busy then is refused.
5. Flush cached CPU stores.
6. Serialise.

## Load

1. Tear down the renderer's host caches and the JIT.
2. Restore all sections.
3. Re-arm memory watches and protections.
4. Resume.

## Disks

- The EEPROM is in the state.
- **Guest-kernel hard disks** (oxkrnl, BIOS boots; `tracked_disk.hpp`, section HDDB): attach_hdd wraps the disk in a
  TrackedDisk. At the first write to a 64 KB chunk it keeps the chunk's old bytes (an undo copy). A state holds the chunks
  that differ from the disk as attached. A load writes them, and puts the undo copies back for the other chunks written
  since. That is exact in process. It is also exact in a new process for a disk generated in RAM: the same generated disk
  is the base, named in the key's `hdd`.
  - An image written in place (raw, qcow2) keeps `<image>.xermu-gen` beside it, never inside it:
    - a write session id (random, new at the first write after each attach);
    - the SHA-1 of each chunk that session wrote.
    A write marks its chunk's hash unknown in the file before the image changes, and the hashes are taken at a flush, a
    save and detach.
  - In a new process a state loads only under three conditions:
    - its session is the image's;
    - each chunk the session wrote is in the state, or hashes now as it did at the save;
    - no chunk's hash is unknown.
    Otherwise it is refused with "the hard disk image was written after this state was saved". So a title that wrote its
    disk after the save (a game save, a cache) blocks the older states, as on the HLE hard disk.
  - Writes by other programs are caught only in chunks the file lists. An image copied without its file refuses the
    original's states.
  - The unit tests (test_save_state, "guest kernel hard disk") cover these cases.
  - Ford Racing 2 under oxkrnl, with the disk in RAM and on a new qcow2 image written in place: a new process loads the
    state at 3.3 s, and its save at 8 s is byte-identical to the saving run's. No BIOS boot was run.
- **Host-folder HDDs** (the HLE kernel's): these can't be snapshotted.
  - The state holds a digest of the persistent partitions (1, 2) and refuses to load on a mismatch.
  - The scratch partitions (3-5) and the boot sectors are state content, which a load puts back.
  Built; see "HLE kernel and hard disk". Memory units work the same way.

## Online play

Save and load are disabled while an online session is active (online_session_active()).

## Determinism

A known problem: the APU worker's GP DSP scratch DMA reads live guest RAM at host time (mcpx_apu.hpp, around line 983). With device threads on, a DirectSound command spin can see data a frame early or late, so two runs can differ.

Until reads like this are validated, save and load run with device threads off.

## API

- Plain per-device save and load functions (free functions or templates). No virtuals, MSVC-safe, zero cost when unused.
- `xermu_capture --save-state-at <guest ms> <file>` and `--load-state <file>`.

## Test

Save at step N from boot. Then resume from a state saved at step M < N and save again at step N. The two states must be byte-identical except for the timestamp and thumbnail.

## Risks

- HLE host state: hle_kernel is large, and its objects and handles need careful enumeration.
- Event function pointers need a registry.
- APU and render-thread work may be in flight at save time.
- Watches and JIT state after load.
- Save and load speed with 128 or 256 MB of RAM.
- Completeness of the key.

## Steps

1. **Done** (see below): the format, CPU, RAM, PIC, PIT, CMOS, the clock and the event queue. The guest kernels' boots are marked (capture, the frontend). An oxkrnl title round trip passes; no BIOS boot was run.
2. NV2A drain and rebuild: **done** (see "NV2A, APU and AC97").
3. APU, AC97, USB, IDE, SMBus with the EEPROM, NVNet, PCI configuration, ACPI, legacy I/O and the flash: **done**.
4. **Done** (see "HLE kernel and hard disk"): HLE objects and HleFs.
5. HDD overlays: **done** for the HLE hard disk and the guest kernels' disks (HDDB, see "Disks").
6. xermu_capture: **done** (see "xermu_capture and the frontend"). Timing scripts: a replayed input script's events have no registered kind yet, so a save refuses while one is queued.
7. Frontend slots and shortcuts: **done**. Off during online play (the core refuses while the network is on).

## Step 1: what is built

Code:
- src/core/save_state_format.hpp: the archives (Writer, Reader with a dry mode, Hasher) and section framing.
- src/systems/microsoft/xbox/save_state.hpp and .cpp: the file, the key, the drain, the sections, the idle check.
- `state()` functions in i8254.hpp, i8259.hpp and mc146818.hpp.
- src/tests/test_save_state.cpp (ctest `save_state`).
- zstd 1.5.7 is fetched by cmake/archive_deps.cmake. libchdr's bundled copy decodes only.
  libchdr and the qcow2 reader now use this one, so the build has a single zstd.

**File.** "XERMUSAV", then:
- the format version (1);
- the header: Xermu version and commit, timestamp, guest steps (`device_time * tick_period + tick_counter`), device_time, and the key as name/value pairs;
- the body (sections `{4cc, version, u64 length}`) as one zstd frame, preceded by its raw and compressed lengths;
- a SHA-1 of everything before it;
- the thumbnail PNG, outside the checksum.

**Sections:**
- `CPU ` (version 2): GuestContext's architectural state, and the run loop's state between runs: tick_counter, pending boundary work without a debugger's bits, step_after_, pending_irq, uncharged I/O steps, and shutdown.
  Version 2 adds the code pages data was written next to: the count of such stores and whether the page's traces check themselves (see the findings under "HLE kernel and hard disk").
- `RAM `: the size and the non-zero 4 KB pages.
- `PIC `, `PIT `, `CMOS`.
- `CLCK`: device_time, tsc_last, tick_accum.
- `EVNT`: the queue's seq and now, then the events as {kind id, due, seq, arg} in (due, seq) order. The kinds are registered; the APU frame (`APUF`) is built in.
- `IDLE` (removed): counters that unserialised devices advance on their own while idle (the NV2A's vblank and PTIMER, the APU's and ACI's pacing,
  the NIC's wire clock and timer). Each went to its device's section; the section is gone.

**Refusals (the save or load names the reason):**
- the boot was not marked (`save_state_mark_boot`; no boot path calls it yet);
- the network or an online session is on;
- host hooks on guest code, or HLE time cells in RAM, without an HLE kernel that boot_hle set up;
- cycle time is off;
- RAM write watches are set (the HLE kernel's kernel-image patch watches, which only report, are allowed);
- the HLE kernel's own blockers (see "HLE kernel and hard disk");
- a queued event with no registered kind, another machine's event, or an event still being worked on;
- an unserialised device that is not as it was at the boot mark. The idle check is a hash of its guest-visible fields.
  It now covers the I/O and MMIO handler tables only (every device has its section).
  UsbDevice's control-transfer fields are private and not in the hash.

A load also refuses:
- a bad checksum, magic or format version, or a file cut short;
- any key field that differs, is missing or is unknown (named, with both values; `hle_host_granule` also says the state comes from a
  host with an X KB allocation granule and this host uses Y KB, from the values);
- an unknown, duplicate or missing section, or a section at another version. These name the build that wrote the state (the header's
  version: git describe, from the frontend and xermu_capture), e.g. "state written by v0.1.0-preview.2-14-gabc; section NV2A (…) v1,
  this build needs v2";
- a section that is short, too long or has bad values. The whole file is checked before the machine changes.

**Device threads** are stopped before a save's or load's checks (they read device state), and stay off after one that goes through (see Determinism). A refused save or load starts them again as they were, so the machine runs on as before. A save runs every check that does not need the drain before it.

**Load:** after the dry pass, it stops device threads, drops translations and code-page protection, writes every section into the live machine, runs post_load hooks, then drops translations and the soft TLB again and re-syncs #NM.

**Test** (`save_state`, in fastmem and handlers mode): a hand-assembled guest with paging, PIT IRQ 0 through the PIC, RDTSC, CMOS reads and two queued test events.
- Runs A, B and C as in "Test" above give byte-identical states at N. B's and A's end results equal those of a run that was never stopped.
- Corrupt files are refused with the machine unchanged: a flipped byte, a cut file, and bad sections behind a valid checksum.
- Key mismatches are refused (boot time, program, AV pack, RAM size).
- Blockers: an unregistered event, cycle time off (a used NV2A, IDE, port 61 and flash now save and load).
- Every guest-visible option changes the key.

**Findings while building it:**
- Under cycle time, `run()`'s step limit counts CPU cycles, not guest time. In the test guest, guest time advanced about 4.4 times as fast as the limit.
  To stop at a guest time, runs shrink as the target nears (the test's `run_to`).
- Without cycle time, guest time counts trace dispatches. Those depend on the JIT state a load rebuilds, so states need cycle time.
- Drain step 5 ("flush cached CPU stores") does not fit the CachedStores model. The cached flash lines are guest stores the chip never saw, dropped at WBINVD, so they must be saved, not flushed.
  The flash's section (`FLSH`) saves them.
- An idle NV2A still changes guest-visible state. PTIMER_INTR bit 0 sets when TIME_0 passes ALARM_0, even while masked, and the vblank counters run. Hence `IDLE`.
- CMOS `init()` takes the host's wall time; only the boot paths apply XERMU_BOOT_TIME. The key takes the RTC boot time as marked.
- The test guest gives the same results in fastmem and handlers mode, so the memory mode is not in the key. This is not shown for all guests.

## HLE kernel and hard disk: what is built

Code:
- `state()` functions next to the types: XboxSystem and ThreadSlot (hle/bootstrap.hpp), XbeHeap and its nested types (hle/hle_kernel.hpp),
  HlePaging, PhysPages, SehFrames, XisoImage::Entry, and HleFs with its handles (hle/hle_fs.hpp).
- The archive (src/core/save_state_format.hpp) gained std::deque and the ordered and unordered maps and sets, which the kernel's tables use.
- Four sections in save_state.cpp, and the test's HLE part.

**Sections** (all version 1; each holds a flag that says whether the machine runs the HLE kernel, and a load refuses a state from the other kind of machine):
- `HLES` (HLE scheduler and threads): XboxSystem's threads (registers, EIP, EFLAGS, FS base, FPU area, quantum, blocked state) and the scheduler's fields,
  the executor's HLE halt flag, the HLE IDT, and the KeTickCount / interrupt time / system time cells' addresses and the boot system time.
  The thread indices are checked against the thread count.
  Left out, as boot values: the XBE info, the EEPROM copy, the video-mode patch flag, and a log flag.
- `HLEK` (HLE kernel): XbeHeap (objects and handles, threads waiting and their deadlines, APCs, timers, DPCs, ISRs, I/O completions,
  pool and virtual memory with the physical page lists, image pages, SEH frames, the time and console state),
  HlePaging, and the executor's system, user and image page tables (as sparse entries, each checked to be in RAM and present).
  Left out: host pointers and callbacks, the inputs the key already covers (MAC, region, language, audio flags, call time, XBE path and digest),
  logs and statistics. Its `post_load` points the context at the page tables, links the SEH frames to their park flag again,
  and rebuilds the host fastmem mappings of the user and image ranges (host-only; they follow from the page tables).
- `HLEF` (HLE file system): the open handles (device index, a path relative to that device's folder, position, access, sharing,
  directory enumeration state), the symbolic links, the guest file times and creation order, the free handle slots, and the DVD tray.
  A host path is never in the file: each is saved as (device, relative path), so a state moves between hosts and OSes.
  A load checks that every open regular file still exists, and its `post_load` opens the files again (read-write where the handle is writable).
- `HDD ` (hard disk, HLE): the sectors written to raw partition volumes (HleFs keeps them in memory; the only copy-on-write layer the HLE hard disk has),
  and a SHA-1 digest of the persistent partitions' host folders. It covers every file and folder of Partition1-2 by relative
  path, with its kind, size and contents hash, plus partition0.bin. It holds no host times, so a backup, copy, sync or virus
  scan that leaves names and contents alone keeps the states loadable. A load refuses when the digest differs, saying the
  state predates the disk's contents (load a newer state, or restore the disk).
  - Version 3: the scratch partitions (Partition3-5: the utility and cache drives X:, Y:, Z:) and all five PartitionN.fatx
    boot sectors are state content, not digest input.
    - A title may format them at each boot. Turok mounts its utility drive with XMountUtilityDrive at every boot, and XAPI
      writes a new FATX boot sector whose bytes 4-7 are a clock-derived volume ID (found on the Windows machine).
    - In version 2 that made the digest differ after any later session, so a frontend load (a restart into the state)
      was refused.
    - The files this process wrote (`HleFs::written_`, moved and dropped with the guest times) are held whole. The other
      files are held by their SHA-1 and must be on the disk as they were. Folders are listed.
    - A load removes what the state does not list, writes the held files and the boot sectors, and sets the host times
      from the guest times.
  - Version 2 also held the scratch partitions and boot sectors in the digest. Version 1 also held the host times.

**Why a digest, not the contents.** The HLE hard disk is host folders that the guest writes in place, so no overlay exists to snapshot,
and its contents can be gigabytes (game data, saves, caches). The digest is what makes a load exact with the least code:
a state loads only onto the folders it was saved with, byte for byte.
Each file's contents hash is kept with its size and host time (HddContentHashes), trusted while both match, and persisted in
`<hdd_dir>.content-hashes` (beside the folder, outside what the guest sees), so a file is read once per version. Files the guest writes through HleFs are marked dirty and hashed
again at the next digest (their host time is the guest's, which a guest can set back). When a session starts, a thread hashes
what the file lacks, so a first save need not read the disk.
Measured (Linux, warm page cache, a 102 MB dashboard hard disk of 95 files): 0.55-0.62 s with nothing kept, 0.8-1.0 ms with the hashes
kept (the same session, a new session from the file, or a first save 3 s after the start), 0.51-0.66 s after every file got a new host time.
A 26 MB folder of 284 files: 0.28 s and 5 ms. A multi-GB folder was not measured; at this rate (about 170 MB/s) its first hash takes seconds,
which the warm-up thread takes off the save unless the save comes first. Reverting the folders to a save's contents (a snapshot of them) is for when the frontend needs
several slots on one hard disk (step 7).

**Key:** `hle_host_granule`, the host fastmem granule under the HLE kernel (empty without it).
The HLE allocator lays pages out by it, so a state from a host with another granule (Windows 64 KB, Linux 4 KB) would place memory differently: it is refused.

**Save refusals** with the HLE kernel:
- an ISR or DPC is running (a save falls between two run_step calls);
- a relaunch is pending (HalReturnToFirmware with a launch path);
- a thread stopped on an exception nothing handled;
- an open file or folder outside the emulated drives (it has no portable name);
- another disc was put in since boot (the key names the boot's disc only);
- HLE hooks or time cells in RAM without an XboxSystem that boot_hle set up.

The kernel-image patch watches (xbe::watch_kernel_image) only report patches, so they no longer refuse a save; a load's own RAM writes are not reported to them.

**Test** (`save_state`): a generated XBE under HLE with two threads: the main thread allocates and frees pool, reads the performance counter,
sets a synchronization event every fourth round and sleeps 0.5 ms; a worker it creates waits on the event with a 3 ms timeout, hashes the counter and sleeps 2 ms.
- A saves at M and at M + K; B boots, loads the state at M and saves at M + K; C runs M + K from boot. A, B and C are byte-identical, and the guest's results match.
- A corrupt state is refused with the machine unchanged; a pending relaunch refuses the save.
- The hard disk: a sector written to a raw volume reads back after a load, a file open for writing is open again at its position and writable,
  and a load onto folders changed since the save is refused with the machine unchanged.
- A chain: leg 1 saves, then three times a new machine loads the last state, runs a leg and saves; the fourth leg's state equals an
  unbroken run's. A machine that saves, runs two more legs, loads the state back and runs the rest ends with the unbroken run's state.

**Findings while building it:**
- Guest time depended on JIT state that a load did not restore. A code page that data is written next to becomes a self-check page
  after 64 such stores (Executor::note_data_write_fault); its traces then end after every store, so the run loop's checks between dispatches
  (the HLE scheduler's quantum end) fall at other instructions. A machine that loaded a state was one cycle behind within two scheduler steps.
  The CPU section now carries the per-page store counts and self-check flags (version 2). That the run loop's timing depends on trace shapes at all is an executor matter;
  the test's XBE keeps data on its code page so that this stays covered.
- A load checks host files (the open files exist, the hard disk digest matches) that are outside the state. They stay the same between
  the dry pass and the apply pass, so rule 4 still holds in effect, but a file removed between the two passes would fail the apply pass.
- HleFs's file times come from guest_times_ where the guest set them; the digest holds no times.

## xermu_capture and the frontend: what is built

Code:
- save_state.hpp: `save_state_key_difference` (the load's field-by-field comparison, with a field to skip) and `save_state_boot_time_env` (a state's boot time as `XERMU_BOOT_TIME`).
- boot_hle fills `XboxSystem::state_id`: the XBE's SHA-1 as read, the disc (the XDVDFS root and mastering time), `kernel` "hle",
  `patches` (the patched XBE's SHA-1 when a game patch applied, and the trainer's), and the call time.
  The host adds `gpu_model` (`PusherSync::state_key`: sync or lag and its ticks, the render thread, the cost model, the pusher)
  and `input_script` (`InputScript::digest`). `hdd` and `memory_units` stay empty: the `HDD ` section holds the hard disk's digest.
- `PusherSync::drain_for_save` and `save_busy`: the drain hook (`SaveDrainHook {fn, busy, user}`; `fn` returns whether it did work).
  Under the lag model a save lands only where no run is pending: `drain_for_save` never commits a run before it is due, and `save_busy` answers
  "lag model not settled" (`save_not_settled`). Measured on Ford Racing 2, The Simpsons Road Rage, Ford Mustang and Spyro: the longest unsettled stretch was 0.2-0.3 ms of guest time.
- The HLE boot is marked when the machine is set up and before it runs: xermu_capture when a state option is given, the frontend at every HLE start (start_emu).
  Other boots are not marked, so the core refuses them ("this boot path does not support save states yet").
- `EmuThread::post_even_paused`: work between slices that also runs while the title is paused.

**xermu_capture.** `--save-state-at T FILE` (repeatable) saves at the end of the first step at or past guest millisecond T where the lag model is settled
(it tries again after each step while the refusal is "lag model not settled"). The saved line gives the step and guest time, and T next to them.
Any other refusal prints the core's reason and the run goes on. States from the capture carry timestamp 0, so the same run writes the same file.
`--load-state FILE` checks the file, sets `XERMU_BOOT_TIME` to the state's boot time, boots, marks, and loads before the first step;
a refusal ends the run with `end=load-refused`. Steps count from the load.
The hard disk must be the one saved with: xermu_capture's temporary hard disk is new in each run, so both runs need the same `XERMU_HDD_DIR`.

**Frontend** (doc/guide/controls.md, "Save states"): a State menu in the running bar and two hotkeys, Shift+F4 (save) and F4 (load), on the menu's slot (1-4).
F5 and F7, the usual pair, are Restart and Eject here.
Slots are `<user data dir>/states/<title id>/slot<N>.xsav` (an XBE without a title ID: `xbe-` and 16 hex digits of its SHA-1); a save is written aside and then renamed over the slot.
- A save reads back the picture shown (without the UI) for a 160-pixel-wide thumbnail, then runs on the emulation thread between slices, also while paused.
  While the lag model is not settled it is posted again, at most 64 times, before the refusal is shown.
  The core refuses or saves; the notice shows its reason as it is.
- A load reads the file and its header, compares the key with the running machine's (marked at its start) except the boot time,
  then starts the title again with the state's boot time and loads before the first slice. A refusal then (the hard disk's digest, a device not as at boot)
  says so in a dialog; the title has started from the beginning. Loading is off while input is recorded or replayed (both start at the boot).
- After a save or load that went through, the device-threads setting is put back (the caller's job; the APU's frames are on the CPU thread either way).
- Several slots on one HLE hard disk: the refusal stays. A state loads only onto the folders it was saved with, so once the title writes to its hard disk
  (a game save, a cache), older slots are refused with the core's message, which says why. Nothing snapshots the folders.
- A title that relaunched (XLaunchNewImage, a dashboard): its states name the image it relaunched into, and a load starts the session's first title, so they are refused (key field `program`).

**What is refused today**, in practice: a host USB device passed through
(named with its port: its host handles are not serialised), the network, a queued input replay, nboxkrnl boots (not marked).

**Test** (`save_state_runs`, tools/save_state_test.py; uses the GPU, skipped without Vulkan): the HLE test XBE (test_save_state --write-xbe).
- xermu_capture: A saves at 150 and 400 ms and runs to 0.6 s; B loads A's first state in a new process (no `XERMU_BOOT_TIME` of its own), saves at 400 ms and runs to 0.6 s;
  C runs to 0.6 s without states. B's state at 400 ms is byte-identical to A's; A, B and C end with the same guest time, EIP and last picture (md5),
  and A's steps equal the steps before its save plus B's, and C's. D saves at 400 ms only: its state equals A's (`test_save_state --same-state`:
  every section). Each run has its own new hard disk; B a copy of A's, made without the files' times.
- `--cross-parser`: A and C run the CPU command parser, B loads under the GPU parser (the sync GPU model, `XERMU_PUSHER=cpu` / `gpu`).
- `--title FILE`: the same check on a title (saves at 3 and 5 s, ends at 6 s, a picture a second), then the queued-commits check:
  E saves at 3 s with `--save-state-barrier` (xermu_capture, a test: the save waits for a step with GPU runs pending and commits them early,
  so their commit events, `NVLG`, are queued in the state) and at 5 s; F loads E's first state and saves at 5 s: byte-identical, both end alike.
  Without a step with GPU runs pending from 3 s on, that check says so and is skipped (Ford Racing 2).
  ctest runs it on the file `XERMU_SAVE_STATE_TITLE` names, if set.
- The frontend (--ui-script, the default ports: a controller in port 1): Shift+F4 saves to slot 1, F4 loads it (the title starts again into the state),
  an empty slot's load says so.
- Rolling snapshots and debugging (below): G, H, M and the frontend's snapshots and control pipe.
- Tools: `test_save_state --same-state A B` (the sections that differ) and `--events FILE...` (the queued events' kinds).

## Rolling snapshots and debugging: what is built

For short round trips while debugging: states taken on their own every few seconds, the newest kept, and a running
process that takes "save now" and "load this one" from a tool. All of it is off unless asked for.

**Rolling snapshots** (frontend/snapshots.hpp, shared by xermu_capture and the frontend): a state every T guest seconds, at the
first slice end at or past each multiple of T (from a load's time on, the next multiple), named `guest_<guest ms, 10 digits>.xsav`.
The state is made on the emulation thread (the core needs the machine between slices); the file is written by `SnapshotWriter`, a
thread of its own, aside then renamed, after which the folder keeps the newest N by write time (not by guest time: after a load into
an earlier time, the new run's snapshots are kept over the old run's later ones; a snapshot at a guest time an older file has replaces it).
- A save the GPU's lag model is not settled for is tried again (xermu_capture: after the next step; the frontend: up to 64 slices, as a
  slot's save, then the next due time). Any other refusal is logged once and stops the rolling snapshots until the title starts again.
- Disk: at most N files (N × the state's size; the setting shows the use, or an estimate at N from the mean size). A snapshot that would
  leave the disk with less than 1 GB free is not written: the snapshots stop with a notice (`kSnapshotMinFree`; xermu_capture
  `--snapshot-min-free MB`).
- xermu_capture: `--snapshot-every S [--snapshot-keep N] [--snapshot-dir DIR]` (default 8 kept, `<--out>/snapshots`); timestamp 0, as
  `--save-state-at`, so a run gives the same files. `--load-state` takes any of them.
- Frontend: Settings > Emulation > Rolling snapshots (`snapshot_every` seconds, 0 = off, the default; `snapshot_keep`, default 8, 1-64;
  applied at once), `--snapshot-every`, `--snapshot-keep`, `--snapshot-dir` for a session. Files in `<user data dir>/states/<title>/auto/`.
  The State menu's Snapshots lists them (guest time, when written), newest first; a click loads one as a slot loads (the title starts
  again into it). No thumbnail: a slot's thumbnail is the frame loop's readback, which the snapshots leave alone, and the menu shows none.

**xermu_capture's GDB monitor** (doc/design/gdb-stub.md, "Monitor commands"): `monitor save-state FILE`, `monitor load-state FILE`,
`monitor snapshots`. A save or load runs at the end of the current step, then the guest stops. The load goes into the running machine
(no restart): its key must be this run's, boot time included.

**The frontend's control pipe** (frontend/control_pipe.hpp): `xermu --control-pipe NAME` listens for `list`, `save [FILE]` and
`load FILE`, one per line, each answered with lines ending in one that starts with `ok` or `error`. A save is made as the
rolling ones are (also while paused) and answered once written; a load is a slot's load (the title starts again into it), answered
once the state is in or refused.

```text
> save before.xsav                  (sent on \\.\pipe\xermu-dbg, or xermu-dbg.sock)
ok saved C:\Users\...\states\4D530004\before.xsav guest 12.345 s
> load before.xsav
ok loaded C:\Users\...\states\4D530004\before.xsav guest 12.345 s
```

Why a pipe, and not the alternatives:
- *Not the GDB stub in the frontend*: that stays xermu_capture's (a decision; a debugger owns the run loop, the frontend's emulation
  thread runs on its own).
- *Not `--ui-script` fed while running*: the script is a test's plan of UI actions and checks with its own timing and pass/fail result;
  reading it live would make a file (or stdin) a second input path into the UI, and a file has no owner check or answer channel. A
  tool needs an answer (the file written, the refusal) per command.
- *Not TCP*: a port on loopback is open to every local user and process; it would need a token. A named pipe and a Unix socket carry
  the OS's own access control.
- The pipe: local and owner-only. Windows: `\\.\pipe\NAME`, one instance (`FILE_FLAG_FIRST_PIPE_INSTANCE`: a name another process
  holds is refused, so nothing can squat it first and answer for Xermu), an access list with this user's SID alone, remote clients refused
  (`PIPE_REJECT_REMOTE_CLIENTS`). Unix: `NAME.sock` in `$XDG_RUNTIME_DIR` (else `$TMPDIR`, else `/tmp`), mode 0600, the client's
  credentials checked (`SO_PEERCRED`, `getpeereid`); a file already there that is not this user's socket is refused, not replaced.
- Three commands, nothing else: no file reads or writes but states. FILE ends in `.xsav` and resolves inside the title's
  states folder or inside `--snapshot-dir` (a scratch folder for a tool session); `..` and absolute paths elsewhere are refused.
  Below the folder, no link or junction is followed, even one that leads back inside: a plain rule for a debug channel, which does not
  depend on how far the host resolves links (`host_shows_link`, state_path.cpp: the reparse-point attribute, in the entry and in its
  folder's listing; a listed name that cannot be opened, a link that leads nowhere). The folder itself may be a link (a redirected
  profile folder): it is resolved once by the host (`real_path`: GetFinalPathNameByHandleW, realpath), not by
  `std::filesystem::weakly_canonical`, which follows no links in libc++ on Windows; the result must still resolve inside it.
  A link the host does not show as one is not refused: under Wine (CI's zig + Wine job) neither directory nor file links
  show as reparse points, so there the rule does nothing, and test_frontend says so when it skips those checks. The
  boundary that holds everywhere is the pipe's own (this user only, no remote clients): whoever can make links in the
  states folder already has the user's rights. A save replaces such a link at the file's own name (the file is written aside, then renamed
  over the name); a load reads through it.
- The server thread only queues a command and waits (at most 120 s) for the UI thread, which takes the commands once a frame
  (`App::control_tick`), so everything the pipe does goes through the same code as the menu.

**Tests** (tools/save_state_test.py, `save_state_runs`):
- G: `--snapshot-every 0.1 --snapshot-keep 3`, saves at 550 ms too: 3 kept, the others deleted; its snapshot past 400 ms equals A's
  state at 400 ms (`--same-state`); H loads G's middle snapshot in a new process and saves at 550 ms: byte-identical to G's, same end.
- M: `--gdb`: `monitor save-state` at attach with a breakpoint set (lifted around the save), `monitor snapshots`, paths outside the
  folder refused, `monitor load-state` of G's middle snapshot into the running process; after a detach, its save at 550 ms is G's.
- The frontend: `--snapshot-every 1 --snapshot-keep 2 --snapshot-dir DIR --control-pipe NAME`: the pipe's list (2 snapshots), refusals,
  save and load (the title starts again into the state); then the State menu's newest snapshot; 2 kept at the end.
- test_frontend: names, the newest kept by write time, the use text, the clock, the path rules (`..`, absolute outside, links and junctions at any level, out or back inside, a link leading nowhere, the folder itself a junction, other
  extensions), the free-space floor, the writer, the settings, and the pipe on the host (a round trip, a second owner refused, a dropped
  command answered with an error, nothing after stop). test_gdb_stub: `qRcmd`.

## NV2A, APU and AC97: what is built

Each device has one `state(ar, device)` next to it and one line in SECTIONS (save_state.cpp), after `HDD `. All at version 1.
- `APU ` (mcpx_apu.hpp, mcpx_dsp.hpp, dsp56300.hpp, mcpx_apu_vp.hpp): the MCPX audio registers, voices, VP state (filters, HRTF, mix),
  the GP and EP DSPs (registers, X/Y/P memories, DMA and interrupt state) and their DMA engines, the frame pacing, and an APU frame job in flight, whole.
  post_load drops both DSPs' decoded instructions.
- `ACI ` (ac97_controller.hpp): the AC97 controller's and codec's registers, the channels, frame pacing and S/PDIF counters.
- `NV2A` (nv2a.hpp, version 2): `Nv2aState`: the register files, RAMIN, PTIMER's offset and alarm check, PCRTC and vblank, the PFIFO run and CACHE1,
  the PGRAPH context state, and (version 2) the stalled fetcher's and the idle poll's keys: what they cache was computed from guest RAM, which may have
  changed since. post_load resets the host's PTIMER cache.
- `PGRS` (nv2a_pgrs.hpp, version 2): the renderer's guest state, independent of the parser: the state buffer without its host-only areas
  (the batch-local areas; version 2 also the drawn-row flags, which each batch's surface load starts anew), the CPU parser's
  evaluation state, the ZPASS list sequence, and the lag model's sequence, GPU end, ZPASS total and (version 2) the last run's due time
  (the next run is not due earlier; after a barrier's early commits it can lie ahead). The host sets `XboxHardware::nv2a_save` (`PusherSync::save_link`);
  without a renderer the section is empty.
  Load: quiesce (the lag model's barrier, the render worker idle), then the renderer resets its state, writes the saved state into every state slot,
  drops its parser, surface and pending-store caches.
- The parser is not in the key: a state saved under the CPU parser loads under the GPU parser (tested on the test XBE and on Ford Racing 2).
- Refused at save (and asserted in debug): a report, a render or a surface write-back still in flight, or cost batches, after the drain.

Tested: ctest `save_state` (an APU test with a GP program running: A/B/C byte-identical; the drain loop settling, giving up after 8 passes, and refusing a busy hook),
`save_state_runs`, `save_state_test.py --cross-parser`, and `--title` on Ford Racing 2 and The Simpsons Road Rage (see the next section).

## The other MCPX devices: what is built

One `state()` next to each device, one SECTIONS line each, version 1, after `PGRS`:
- `USB0` (save_state.cpp state_usb0; ohci.hpp, usb_device.hpp, usb_hub.hpp, xid_gamepad.hpp): which controller ports hold a controller (a load plugs
  or pulls to match; the port devices and the 1.0 board's hub are the key's and must match), the OHCI, the internal hub, each controller's hub and
  gamepad and each port device (a USB device's address, configuration and control pipe stage), the rumble values and the Steel Battalion controller's LEDs.
  A host device passed through refuses the save (UsbDevice::host_device).
- `USB1`: its OHCI. `NVNT` (nvnet.hpp): registers, PHY, the wire and the frames on it, the receive queue, the timer.
- `PCI ` (pci.hpp): CONFIG_ADDRESS, the reset control byte, the configuration spaces; post_load maps every function's BARs again (PciBarMap::update).
- `SMBS` (mcpx_smbus.hpp, smbus.hpp, pic16lc_smc.hpp, at24c02.hpp, adm1032.hpp, tv_encoder.hpp): both host controllers, the SMC (fans, LEDs,
  scratch, interrupt, tray, power request), the EEPROM with its write cycle, the ADM1032, the video encoder's registers; post_load tells the host
  the encoder changed (its video mode).
- `ACPI` (mcpx_acpi.hpp): the PM1/GPE0 registers, the SCI level, GPIO, the other registers, the timer's status bit.
- `IDE ` (ata_controller.hpp, ata_device.hpp, drive_mechanics.hpp): both channels' buses, each device's task file, the command in flight
  (data phase, buffer, bus master), the tray, and the hard disk's and DVD drive's mechanics (head, read-ahead, buffer). The images are the key's;
  a load checks each device is the same kind and size. The HLE kernel's title-media reads take their time from the DVD drive's model, so it is
  needed for HLE titles too.
- `DMA ` (misc_io.hpp): both 8237 controllers' address and count registers, mode, command, mask, request and flip-flop, and the page registers.
- `MISC` (misc_io.hpp): port 61 (PIT gate 2, speaker) and the POST code port, and port 92.
- `UART` (ns16550.hpp): the 16550's registers.
- `FLSH` (lpc_flash.hpp, cached_stores.hpp): the flash chip's command state, its contents only when written since boot (the key holds the boot
  image's SHA-1, so an unwritten flash costs nothing), and the CPU's cached flash stores. A state without contents is refused on a flash written
  since boot (restart the title, then load). The MCPX ROM is read-only: the key holds its SHA-1.

Findings from the title runs (each a difference between a saving run, or a loaded one, and an unbroken run):
- The host FXSAVE stores the host code address of the last x87 instruction (bytes 8-15): states hold zero there (`state_fxsave_image`), for
  the CPU and each HLE thread.
- The lag model's last due time, the stalled-fetcher and idle-poll keys, and the DVD drive's mechanics are guest-timing state (see above).
- A run's hard disk folder had to be new or a copy with the files' times kept, while the digest held them (HDD version 1).
- Turok (Windows machine): slot loads in the frontend were refused after a later session, because its utility drive's new
  boot sector changed the digest (HDD version 3; see above). The capture round trips passed because no session ran in
  between to format the drive again. The earlier fix to the digest (the bytes hashed, not the listed size, c69d9e32)
  did not address this cause. A listing that lags behind a written file (Windows) remains a possible separate risk.
- A load drops every translation, so the code pages lost their write protection and stores next to code stopped faulting: the self-check
  counts went on differently (Galleon: 320 against 20 faults on one page by 17.8 s). The CPU section (version 3) carries the code footprint
  (Executor::code_footprint: per page, its code bytes and whether it is write-protected), set again after the load's last flush.
- The PGRS state buffer held two host values: the control block's dirty list past its count (all of it once it overflowed), entries of
  earlier batches that nothing reads, and the GPU parser's loop budget, which adapts to host time. A save writes zero for both.
- A title may write to the hard disk after the save that B loads: save_state_test.py runs A0, which ends at A's save at M
  (xermu_capture --end-after-saves), and B takes A0's hard disk (F takes E0's).
- Fable, loaded at 6.6 s (a plain save) or 6.67 s (a barrier save), matched the unbroken run in every section at 7.305 s and was
  one CPU cycle off at 7.310 s. Dispatch logs of both runs put it at a page fault: the loaded run met it as the first instruction of a
  dispatch, which the run loop counted as one cycle (a dispatch charged at least one), the unbroken run through a link inside a longer
  dispatch, which added nothing. A guest exception now costs one cycle wherever it lands (Executor::run).

**Title round trips** (save_state_test.py --title with --times, --m-when, --n-when). xermu_capture --save-state-when C makes the next save wait
for a step where C holds: `reads` (title media or hard disk reads in the drive), `usb` (retired USB transfers not yet written back), `voice`
(a voice switched on that no APU frame has played yet). Each save prints what was in flight. Tested, B's later state byte-identical to A's
and A, B and C ending alike (steps, EIP, last picture):

| Title | Save at M (in flight) | Save at N (in flight) | Queued commits (E/F) |
|---|---|---|---|
| Galleon | 1.0 s, reads=1 | 17.8 s, a voice starting (5 voices) | pass |
| Gauntlet | 1.0 s, a USB transfer | 15.0 s, 5 voices | pass |
| Midtown Madness 3 | 1.3 s, reads=1 | 12.6 s, 4 voices starting | skipped (E's barrier after N) |
| Spyro: A Hero's Tail | 1.1 s, reads=1 | 15.0 s, reads=1, 9 voices | pass |
| Ford Mustang Racing | 3.0 s, reads=1, 4 voices | 15.0 s, 4 voices | pass |
| Fable | 1.7 s, reads=1 | 15.0 s, reads=1, 5 voices | pass |

Gauntlet, Spyro, Mustang and Fable switched on no voice from 2-5 s to 25 s, so their N saves wait for nothing.

Tested (built with gcc 12, Release, -Werror): `save_state_test.py --title` on Ford Racing 2 (the queued-commits check skipped: no step with GPU runs
pending from 3 s on) and on The Simpsons Road Rage (both checks); `--title --cross-parser` on Ford Racing 2; `save_state_runs` with a controller
in port 1.
