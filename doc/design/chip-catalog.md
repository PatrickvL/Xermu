# Chips as a reusable catalog

Plan for making Xermu's device models reusable outside the Xbox machine,
without making anything slower. The long-term aim is that Xermu's chips can
join the catalog of [cermu](https://github.com/PatrickvL/cermu), a
multi-system emulator, so that other machines of the 32-bit x86 era (Chihiro,
PCs of that time, x86 arcade boards) can be built from the same parts.
Nothing here is implemented yet unless the phase table says so.

## Where the chips stand

Before phase 1 each device was a header-only state struct in `src/xbox/`: `PicPair`,
`PitState`, `CmosState`, `SmbusState`, `AtaController`, `UsbOhci`, `Ac97State`,
`ApuState`, `Nv2aState`, `NvNetState`, `FlashState`, `AcpiState` and the rest.
None of them referred to the machine object (`XboxSystem`); `XboxHardware` in
`src/xbox/setup.hpp` composes them by hand. Their links to the outside were
already small:

- interrupts: `using IrqCallback = void(*)(void* user, bool level)` plus a
  user pointer (NV2A, APU, AC'97, USB, NVNET);
- guest memory: a raw `uint8_t*` and a size, for DMA;
- registers: each chip's own read/write functions, routed by the machine.

What tied them to the Xbox, and what phase 1 changed:

| Coupling | Where | Effect | After phase 1 |
|---|---|---|---|
| Xbox address constants | `address_map.hpp`, inside ac97, apu, nv2a, flash, pci | bases fixed at compile time | gone from the generic chips and the APU (they decode offsets); nv2a, pci open |
| One device clock and event queue | `device_clock.hpp`, `device_events.hpp` (pit, acpi, ac97, nv2a, …) | a chip assumes Xermu's tick rate | the generic chips take a `Clock` template parameter or a rate; the APU takes the machine's tick rate (`tick_hz`) and runs on the device runtime, now in `src/core` (`device_events.hpp`, `device_time.hpp`); nv2a open |
| Chip-to-chip includes | pit, cmos, smbus, acpi include `pic.hpp`; misc_io includes `pit.hpp` | the PIC type instead of an interrupt line | `IrqLine`; no chip includes another chip's type |
| Host services | ide: vfs/disc, drive_mechanics, io_activity; apu: audio_sink, surround_tap; `cpu/log.hpp` | Xermu's disc, audio and log layers pulled in | AC'97 audio through a Host policy, IDE activity through a callback; ide keeps `vfs/disc` and all keep `cpu/log.hpp` (the logging hook); the APU hands the GP's mix to the host through a per-frame callback (`McpxApu::MixOut`); the S0 statistics counter is in `src/core` |
| No common interface | each chip's own read/write/reset signatures | no uniform reset, save state, debug view or registry | `ChipInfo` per chip and static handlers; reset, save state and registry are phase 2 |
| NV2A and the renderer | `Nv2aState`, PGRAPH, render thread, state slots, texture cache; the executor's halt sync | the largest, most Xbox-specific knot | open |

## Phase 1 per chip

The shared links are in `src/chip/chip_link.hpp` (`IrqLine`, `GuestMemory`,
`ChipInfo`); `src/systems/microsoft/xbox/chips.hpp` instantiates the chip templates with the
Xbox's device clock (`DeviceClockRef`, `device_clock.hpp`) and audio host.
The files are named in the table as they were when each chip was done; the
layout below gives their places now.

| Chip | File | Decoupled | State |
|---|---|---|---|
| 8259A PIC pair | `pic.hpp` | no Xbox includes; other chips reach it through `irq_line(n)`; `ChipInfo` | done |
| 8254 PIT | `pit.hpp` | `I8254<Clock>`: `IrqLine` for OUT 0 instead of `pic.hpp`; its 1.125 MHz input through the machine's `Clock`, no `device_clock.hpp`; registers by offset (`port & 3`) | done |
| MC146818A RTC/CMOS | `cmos.hpp` | `IrqLine` instead of `pic.hpp` (raised by `tick()` and register writes, lowered by reading C); clock given as tick count and rate; ports by offset | done |
| 16550A UART | `uart.hpp` | COM1 base moved to the machine; `ChipInfo`; output to a sink or the log (cold) | done |
| Flash (SST49LF040-compatible) | `flash.hpp` | no `address_map.hpp`: decodes the low address bits; the MCPX boot ROM overlay (an MCPX part, not the flash's) moved to the machine (`McpxRom`, `bios_read`) | done |
| MCPX SMBus host, 24C02 EEPROM | `smbus.hpp`, `eeprom.hpp` | `IrqLine` instead of `pic.hpp` (IRQ 11 chosen by the machine); the EEPROM write cycle in ms with the machine's clock rate, not 716 kHz ticks; `ChipInfo` for both. `eeprom.hpp` is the Xbox's EEPROM content format (sections, checksums, keys), not a chip: unchanged | done |
| MCPX ACPI block | `acpi.hpp` | `McpxAcpi<Clock>`: SCI as an `IrqLine` instead of `pic.hpp`; PM timer through the machine's `Clock`, no `device_events.hpp`; registers by offset in the block, not at 0x8000; dead `set_time` dropped | done |
| OHCI USB host controller | `ohci.hpp`, `usb_device.hpp`, `xid_gamepad.hpp` | split from `usb.hpp`: controller, generic USB device and hub, Xbox controller (XID); `Ohci<Clock>`: frame timer units derived from the machine's tick rate (exact, compile time) instead of 716 kHz constants; `IrqLine` and `GuestMemory` instead of callbacks and raw RAM fields | done |
| IDE (ATA/ATAPI), drive mechanics | `ide.hpp`, `drive_mechanics.hpp` | `IrqLine` per channel (IRQ 14/15 chosen by the machine) and `GuestMemory`; activity counters through a callback (the machine feeds `io_activity`), no `io_activity.hpp`; the drives' tick rate set by the machine, not 716 kHz constants; disc images stay on `vfs` (not Xbox code) | done |
| AC'97 (ACI) and codec | `ac97.hpp`, `ac97_codec.hpp` | `Ac97Controller<Clock, Host>`: `IrqLine` (IRQ 6 chosen by the machine), `GuestMemory`; the host side (audio sink type, default sink, output tap and its notices) is a Host policy (`XboxAudioHost` in `chips.hpp`), so no `audio_sink.hpp`/`surround_tap.hpp` include; the codec's mixer registers are their own `Ac97Codec`; handlers decode offsets, no `ACI_*` constants | done |
| SMBus devices split | `mcpx_smbus.hpp`, `pic16lc_smc.hpp`, `at24c02.hpp`, `adm1032.hpp`, `tv_encoder.hpp` + `tv_encoder_traits.hpp` | the controller is `McpxSmbus<Bus>`; each device is its own struct with register-level methods; the Xbox board (`smbus.hpp`: `XboxSmbusDevices`) composes them and maps the protocols; the built-in EEPROM image moved to `XboxEeprom::init_default` (one checksum function instead of two) | done |
| DSP56300 core, MCPX DSP glue | `dsp56300.hpp`, `dsp56300_jit.cpp`, `mcpx_dsp.hpp` | split from `apu_dsp.hpp`: the core (`Dsp56300`, an alias of `dsp563xx::Core`; interpreter and x86-64 JIT) has no MCPX or machine includes; its memory sizes, X alias window, Y ROM region and peripheral space are set per instance by the owner (the peripheral space through function pointers, as before); `ChipInfo`. The MCPX side (`McpxDsp`: peripheral registers, DMA, bootstrap, frame handshake) reaches guest memory through the APU's callbacks, as before. No code change: same `.text` size | done |
| MCPX APU | `mcpx_apu.hpp`, `mcpx_apu_vp.hpp`, `surround_frame.hpp` | moved from `apu.hpp`, `apu_vp.hpp`: `IrqLine` (IRQ 5 chosen by the machine) and `GuestMemory`; registers by offset in BAR 0, no `xbox_constants.hpp`; the device tick rate set by the machine (`tick_hz`), no `device_clock.hpp`; the surround tap through `MixOut` callbacks (once per frame), no `surround_tap.hpp`. Still on Xermu's device runtime (`DeviceWorker`, `DeviceEventQueue` in `src/core`), so not usable outside Xermu as is | done |
| Splits for the layout | `flash.hpp` + `lpc_flash_traits.hpp`, `cmos.hpp`, `usb_hub.hpp`, `ata_device.hpp` | `LpcFlash<Part>` with one trait per flash part (`Sst49lf040`); `Mc146818<Bank>` with the MCPX's extended bank as a trait (`McpxCmosBank`); `UsbHub` in its own header; the ATA device (with `AtaBus`, which its bus-master DMA runs on) apart from the controller (`AtaChannel`, `AtaController`) | done |

## Layout

`src/chip/` holds the generic chips (namespaces: see Naming), one CMake INTERFACE
target per folder (`chip_io`, `chip_bus_smbus`, …). The `chip_headers`
target compiles each header on its own, and CMake stops if one includes
`src/systems`. A part is named only where code comments or data sheets confirm
it.

```
src/chip/
  chip_link.hpp                IrqLine, GuestMemory, ChipInfo
  mcu/pic16lc_smc.hpp          Pic16lcSmc: the Xbox SMC (PIC16LC, SMBus 0x10)
  io/i8259.hpp                 I8259; PicPair: two cascaded
  io/i8254.hpp                 I8254<Clock>
  io/mc146818.hpp              Mc146818<Bank>, the extended bank as a trait
  io/ns16550.hpp               Ns16550 (16550A UART)
  io/adm1032.hpp               Adm1032 temperature sensor (SMBus 0x4C)
  bus/smbus/mcpx_smbus.hpp     McpxSmbus<Bus>
  bus/usb/ohci/ohci.hpp        Ohci<Clock>
  memory/at24c02.hpp           At24c02: 24C02-class serial EEPROM
  memory/lpc_flash/            LpcFlash<Part>, one trait per flash part
  sound/ac97/                  Ac97Controller<Clock, Host>, Ac97Codec
  sound/mcpx_apu/               mcpx_apu.hpp (McpxApu), mcpx_apu_vp.hpp (voice processor),
                               surround_frame.hpp (the GP's mix of one frame),
                               mcpx_dsp.hpp (McpxDsp: the MCPX glue around a DSP56300 core)
  dsp/dsp563xx/                dsp56300.hpp (Dsp56300 = dsp563xx::Core), dsp56300_jit.cpp
  storage/ata/                 ata_controller.hpp (AtaChannel, AtaController),
                               ata_device.hpp (AtaBus, AtaDevice), drive_mechanics.hpp
  video/tv_encoder/            TvEncoder; CX25871, FS454, Xcalibur traits
  chipset/mcpx/mcpx_acpi.hpp   McpxAcpi<Clock>
src/devices/usb/
  usb_device.hpp, usb_hub.hpp (Hub), xid_gamepad.hpp (XidGamepad, XboxController)
src/core/                      the machine-independent device runtime, global namespace as
                               cermu's src/core: device_events.hpp (DeviceEventQueue,
                               DeviceWorker), device_time.hpp, s0_counter.hpp
```

`AtaBus` sits with the device, not the controller, because the device runs
the bus-master DMA on it. Not created yet (no empty folders):

- later: `cpu/famx86`, `bus/pci`,
  `network/nvnet`, `gpu/famnv`, `chipset/mcpx` composing the MCPX's
  functions; `devices/usb/xbox_memory_unit.hpp`;
- future: `io/i8042`, `io/i8237`, `io/ioapic`, `io/hpet`, `bus/lpc`, `bus/isa`,
  `storage/wd_fdc`, `network/ne2000`, `network/rtl8139`, `gpu/voodoo`,
  `gpu/s3`, `video/vga`, `chipset/nforce`, `chipset/piix`.

`src/systems/microsoft/xbox/` keeps the machine (moved from `src/xbox/` in
phase 2): `xbox_system.hpp` (was `setup.hpp`), `xbox_constants.hpp` (was
`address_map.hpp`), `chips.hpp`,
`smbus.hpp` (the board's SMBus devices), `eeprom.hpp` (the Xbox's EEPROM
layout and crypto on top of the 24C02), boot, `hle/`, `kernel/` and the
threads.

## Naming

Namespaces follow the folder paths:

| Level | Namespace | Kind | Why |
|---|---|---|---|
| Catalog root | `chip`, `device` | regular | the catalog's own names, apart from any machine's |
| Category (`io`, `mcu`, `bus`, `memory`, `sound`, `storage`, `video`, `chipset`, `dsp`; later `cpu`, `network`, `gpu`) | `chip::io`, … | inline | `chip::io::I8254` and the short `chip::I8254` both work; a clash of two short names is a compile error, which keeps them unique |
| Grouping sub-folder (`bus/smbus`, `bus/usb`, `video/tv_encoder`, `chipset/mcpx`) | `chip::bus::usb`, … | inline | grouping only: `chip::bus::usb::Ohci` is `chip::Ohci` |
| Family folder or chip with constant groups (`ata`, `lpc_flash`, `ohci`, `ac97`, `mcpx_smbus`, `pic16lc_smc`, `adm1032`, `dsp563xx`, `mcpx_dsp`; later `famnv`) | `chip::ata::cmd`, `chip::lpc_flash::cmd`, … | regular | the family stays in the constant's name; the chip class sits in the category, so `chip::AtaController` and `chip::ata::cmd` both hold |
| Device bus | `device::usb` | regular | the bus stays in the name: `device::usb::Hub`, `device::usb::XidGamepad`, `device::usb::XboxController`, `device::usb::UsbDevice` |
| Machine | `systems::microsoft::xbox` | `systems` regular, maker inline, system regular | `systems::xbox` works; `namespace systems::inline microsoft::xbox {` in the sources; `xbox/xbox_parts.hpp` holds using-declarations for the chips and devices the machine uses; `xbox/chips.hpp` keeps aliases only for the templates bound to the Xbox (`PitState`, `CmosState`, `FlashState`, `AcpiState`, `OhciState`, `Ac97State`, `SmbusState`) |

- A chip's class is named as its file: `I8254` (i8254.hpp), `I8259` and `PicPair`, `Mc146818`, `Ns16550`, `At24c02`, `LpcFlash`, `Ohci`, `AtaController`, `AtaDevice`, `Ac97Controller`, `Ac97Codec`, `Dsp56300`, `McpxApu`, `McpxDsp`, `McpxSmbus`, `McpxAcpi`, `Adm1032`, `TvEncoder`, `Pic16lcSmc`. Variant traits are named after the part: `Sst49lf040`, `Cx25871`, `Fs454`, `Xcalibur`, `McpxCmosBank`.
- Shared links sit at the root: `chip::IrqLine`, `chip::GuestMemory`, `chip::ChipInfo`.
- No namespace aliases or using-directives at header top level; in .cpp files and function scope, `namespace ata = chip::ata;` is fine.
- cermu adopts the `chip` scheme (phase 2 decision); Xermu does not alias it away.

## Rule: bind at compile time on hot paths, use interfaces only at cold boundaries

No change may make Xermu slower. Register accesses, the push-buffer parser,
DMA and the interrupt lines therefore never go through a virtual call.

1. **Chips are templates on traits and a host policy.**
   `template<const PitTraits& T, class Host> struct I8254`. The traits are a
   `constexpr` struct per variant, as cermu's chip families use them (for
   example `CRTCTraits`); `if constexpr` selects the variant's code. `Host`
   supplies RAM, interrupt lines, events and logging as inline functions. The
   machine instantiates the concrete types, so the generated code is what
   direct struct access gives today.
2. **Interrupts go through `IrqLine`.** A small value type (function pointer
   plus user pointer) that a chip raises and lowers; it replaces the direct
   `pic.hpp` includes.
3. **Memory is a `GuestMemory` view.** Base, size and mask, with an optional
   slow path for DMA that lands on MMIO. The fast path stays a raw pointer.
4. **Each chip states its own clock.** Rates are given in the chip's clock
   and scheduled through the host's event queue. The Xbox device tick becomes
   a machine trait, not a constant the chips include.
5. **The machine owns the address map.** Chips expose register offsets only;
   PCI BARs already relocate.
6. **Host services are injected interfaces.** Disc and VFS, audio sink,
   presenter, network: called per sector, buffer or frame, where a virtual
   call costs nothing measurable.
7. **The cold side goes through an adapter.** `ChipAdapter<T>` wraps a
   concrete chip for a registry, debugger, GUI and save states (cermu's
   `ChipBase` and `ChipInfo`). Only that side uses virtual calls.
8. **Every step is measured.** DT=0 frame md5s stay the same, a locked A/B
   timing shows no slowdown, and the hot functions keep their code size.

## The NV2A as an NV-family chip

The NV2A shares its engine layout (PMC, PFIFO, PGRAPH, PTIMER, PRAMIN) and
its 3D class (Kelvin) with the NV20-class GeForce3 and GeForce4 Ti, as
envytools and nouveau document per generation. A `famnv` template with
traits per variant could cover them:

| Trait | NV2A (Xbox) | NV20 (GeForce3) | NV25 (GeForce4 Ti) |
|---|---|---|---|
| 3D class | 0x97 (Kelvin) | 0x97 | 0x597 |
| Memory | unified with system RAM | local VRAM, AGP | local VRAM, AGP |
| Vertex units, combiner stages | NV2A's | NV20's | NV25's |
| Instance memory | top of RAM | VRAM | VRAM |
| VGA, VBIOS | none | needed | needed |

The renderer's register-combiner and vertex-program translation would carry
over. A PC card needs much more around the 3D core: VGA modes, a VBIOS, AGP,
local VRAM, and the wider use Windows drivers make of the chip. NV04/NV10
(Celsius) share the PFIFO/PGRAPH/PTIMER structure with a different 3D class.

## Phases

| Phase | Work | State |
|---|---|---|
| 1 | Decouple inside Xermu (rules 1-8): the generic PC parts first (8259 PIC, 8254 PIT, MC146818 CMOS, 16550 UART, EEPROM, flash, SMBus, AC'97, OHCI USB, IDE), then the DSP56300, the APU and the NV2A | generic parts, the DSP56300 core and the MCPX APU done, in `src/chip`; NV2A open |
| 2 | Adopt cermu's frame: `ChipBase`, registries, system registry, session, config; chips move into cermu's catalog layout, Xermu builds against it. The machine moves too: `src/xbox` to `src/systems/microsoft/xbox/` (`setup.hpp` to `xbox_system.hpp`, `address_map.hpp` to `xbox_constants.hpp`), namespace `systems::xbox`; Chihiro in `systems/arcade/sega/chihiro`, PCs in `systems/pc/` | machine move done; the rest planned |
| 3 | Two tiers of chips: cycle/pin-level (cermu today) and transaction-level (sized reads/writes, DMA bursts; Xermu today); cermu's bus-cycle interface gains the second form | planned |
| 4 | An x86 CPU family (`famx86`) from Xermu's JIT core, already a library ([cpu-library.md](cpu-library.md)), with traits for i386, i486, Pentium and P6; a PC needs complete real mode, V86 and the paging and FPU variants (untested today) | planned |
| 5 | New systems from the catalog: Chihiro, then a PC of the era (adds 8237 DMA, 8042, VGA, ISA/PCI, floppy, `famnv` variants), x86 arcade boards | planned |

cermu is GPL-3.0-or-later, the same as Xermu (cermu ed8f0cecc, LICENSE and
NOTICE); oxkrnl's GPL-2.0-or-later is compatible.
