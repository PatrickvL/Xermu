# Save states (design, not built)

Status: design only. Written 2026-12-22, then put on hold; taken off hold on 2027-01-01.
Nothing described here exists in the code yet.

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
- **Timing work in progress:**
  - HLE call guest-time counters (tk-hle-call-time);
  - pipelined GPU cost model state (tk-gpu-cost-pipe).
  The owners name these fields when they land.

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
- CPU and GPU model options (GPU model, lag ticks, render thread or pusher choice, where guest-visible) and device threads;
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

1. The format, CPU, RAM, PIC, PIT, CMOS, the clock and the event queue. Check with an oxkrnl XDK sample.
2. NV2A drain and rebuild.
3. APU, USB, IDE, SMBus and EEPROM.
4. HLE objects and HleFs.
5. HDD overlays.
6. xermu_capture and timing-script support.
7. Frontend slots and shortcuts. Off during online play.
