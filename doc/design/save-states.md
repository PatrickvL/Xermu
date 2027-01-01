# Save states (step 1 built)

Status: written 2026-12-22, put on hold, taken off hold on 2027-01-01.
Step 1 is built (see "Step 1: what is built"); steps 2-7 are design.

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
   std::array, std::vector, std::string, std::pair, `save_state::slice(arr, from, to)` (part of an array),
   and nested structs. A nested struct needs its own `state()` in the struct's namespace (found by argument-dependent lookup),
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
  - HLE: XboxSystem (threads, DPCs, objects and handles, heap, scheduler) and HleFs open handles, saved by path and position.
  - oxkrnl and BIOS boots: NboxkrnlState and the I/O bridge only; everything else is guest RAM.
- **Timing work:** no sections.
  - HLE call time keeps no guest state. `XbeHeap::call_time` is a setting and is in the key (`hle_call_time`).
  - The GPU cost model's in-flight work (`Nv2aVkRenderer::cost_batches`, the lag model's posted commit event) is empty once the drain has run, because the drain waits for every run to commit.
    The cost model asserts this in debug builds after the drain (cost_batches empty, no pending commit event); that assert lands with the cost model.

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
5. Flush cached CPU stores.
6. Serialise.

## Load

1. Tear down the renderer's host caches and the JIT.
2. Restore all sections.
3. Re-arm memory watches and protections.
4. Resume.

## Disks

- The EEPROM is in the state.
- **HDD images:** a copy-on-write overlay snapshot (qcow2 snapshot or raw delta), recorded by generation.
- **Host-folder HDDs:** these can't be snapshotted. The state records their generation and refuses to load on a mismatch. Memory units work the same way.

## Online play

Save and load are disabled while an online session is active (online_session_active()).

## Determinism

A known problem: the APU worker's GP DSP scratch DMA reads live guest RAM at host time (mcpx_apu.hpp, around line 983). With device threads on, a DirectSound command spin can see data a frame early or late, so two runs can differ.

Until reads like this are validated, save and load run with device threads off.

## API

- Plain per-device save and load functions (free functions or templates). No virtuals, MSVC-safe, zero cost when unused.
- `xermu_capture --save-state-at <step> <file>` and `--load-state <file>`.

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

1. **Done** (see below): the format, CPU, RAM, PIC, PIT, CMOS, the clock and the event queue. The oxkrnl XDK sample check is still open: no boot path marks its boot yet.
2. NV2A drain and rebuild.
3. APU, USB, IDE, SMBus and EEPROM.
4. HLE objects and HleFs.
5. HDD overlays.
6. xermu_capture and timing-script support.
7. Frontend slots and shortcuts. Off during online play.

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
- `CPU `: GuestContext's architectural state, and the run loop's state between runs: tick_counter, pending boundary work without a debugger's bits, step_after_, pending_irq, uncharged I/O steps, and shutdown.
- `RAM `: the size and the non-zero 4 KB pages.
- `PIC `, `PIT `, `CMOS`.
- `CLCK`: device_time, tsc_last, tick_accum.
- `EVNT`: the queue's seq and now, then the events as {kind id, due, seq, arg} in (due, seq) order. The kinds are registered; the APU frame (`APUF`) is built in.
- `IDLE`: counters that unserialised devices advance on their own while idle. These are the NV2A vblank phase and count, PTIMER's step and alarm check, PTIMER_INTR, PMC_INTR_0, the APU and ACI frame pacing, and the NIC's wire clock and timer.

**Refusals (the save or load names the reason):**
- the boot was not marked (`save_state_mark_boot`; no boot path calls it yet);
- the network or an online session is on;
- the HLE kernel is present (step 4);
- host hooks on guest code, or HLE time cells in RAM;
- cycle time is off;
- RAM write watches are set;
- a queued event with no registered kind, another machine's event, or an event still being worked on;
- an unserialised device that is not as it was at the boot mark. The idle check is a hash of its guest-visible fields.
  It covers NV2A, APU, AC97, IDE, both USBs, NVNet, flash/MCPX ROM with the CPU's cached flash lines, PCI config, SMBus devices, legacy I/O, ACPI, and the I/O and MMIO handler tables.
  UsbDevice's control-transfer fields are private and not in the hash.

A load also refuses:
- a bad checksum, magic or format version, or a file cut short;
- any key field that differs, is missing or is unknown (named, with both values);
- an unknown, duplicate or missing section, or a section at another version;
- a section that is short, too long or has bad values. The whole file is checked before the machine changes.

**Device threads** are stopped before a save's or load's checks (they read device state), and stay off after one that goes through (see Determinism). A refused save or load starts them again as they were, so the machine runs on as before. A save runs every check that does not need the drain before it.

**Load:** after the dry pass, it stops device threads, drops translations and code-page protection, writes every section into the live machine, runs post_load hooks, then drops translations and the soft TLB again and re-syncs #NM.

**Test** (`save_state`, in fastmem and handlers mode): a hand-assembled guest with paging, PIT IRQ 0 through the PIC, RDTSC, CMOS reads and two queued test events.
- Runs A, B and C as in "Test" above give byte-identical states at N. B's and A's end results equal those of a run that was never stopped.
- Corrupt files are refused with the machine unchanged: a flipped byte, a cut file, and bad sections behind a valid checksum.
- Key mismatches are refused (boot time, program, AV pack, RAM size).
- Blockers: a used NV2A, a used IDE and port 61, an unregistered event, cycle time off.
- Every guest-visible option changes the key.

**Findings while building it:**
- Under cycle time, `run()`'s step limit counts CPU cycles, not guest time. In the test guest, guest time advanced about 4.4 times as fast as the limit.
  To stop at a guest time, runs shrink as the target nears (the test's `run_to`).
- Without cycle time, guest time counts trace dispatches. Those depend on the JIT state a load rebuilds, so states need cycle time.
- Drain step 5 ("flush cached CPU stores") does not fit the CachedStores model. The cached flash lines are guest stores the chip never saw, dropped at WBINVD, so they must be saved, not flushed.
  Step 1 covers them in the flash idle check; the flash's own section must save them.
- An idle NV2A still changes guest-visible state. PTIMER_INTR bit 0 sets when TIME_0 passes ALARM_0, even while masked, and the vblank counters run. Hence `IDLE`.
- CMOS `init()` takes the host's wall time; only the boot paths apply XERMU_BOOT_TIME. The key takes the RTC boot time as marked.
- The test guest gives the same results in fastmem and handlers mode, so the memory mode is not in the key. This is not shown for all guests.
