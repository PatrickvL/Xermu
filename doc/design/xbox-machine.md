# Xbox machine: devices, XBE loader, kernel modes

Notes on the emulated Xbox hardware in `src/systems/microsoft/xbox/`: the address map, the
NV2A's register blocks, the APU's place in the machine, the legacy and MCPX
devices, networking and the online-safe gate, the flash ROM and the XBE
loader. The section numbers are historical. The renderer is described in
[nv2a-renderer.md](nv2a-renderer.md), sound in [apu.md](apu.md), the kernel
modes in [kernels.md](kernels.md), device threads in
[device-threading.md](device-threading.md).

#### 5.15 Xbox Physical Address Map ✅
```
Guest PA          Size       Type
──────────────────────────────────────────
0x00000000       64/128 MB   RAM (retail/devkit)
0x0C000000       128 MB      RAM mirror (NV2A tiling)
0xF0000000         1 MB      Flash ROM
0xFD000000        16 MB      NV2A GPU registers (MMIO)
0xFE800000         4 MB      APU / AC97 (MMIO)
0xFEC00000         4 KB      AC'97 controller, ACI (MMIO)
0xFED00000         4 KB      USB0 OHCI (MMIO); USB1 at 0xFED08000
0xFEF00000         1 KB      NVNet Ethernet (MMIO), IRQ 4
0xFF000000         1 MB      BIOS shadow (Flash alias)
```

Implemented in `src/systems/microsoft/xbox/` component files with `xbox_setup()` in `src/systems/microsoft/xbox/xbox_system.hpp`:
- **RAM mirror** at 0x0C000000: reads/writes alias main RAM (modulo 64 MB).
- **Flash ROM** at 0xF0000000: 1 MB read-only, defaults to 0xFF (empty).
- **BIOS shadow** at 0xFF000000: maps to Flash ROM.
- **NV2A GPU**: the register blocks (5.16) and the Vulkan renderer.
- **APU**: voice processor, GP/EP DSPs and mixbins (5.17, [apu.md](apu.md)).
- **AC'97 controller (ACI)**: the codec's registers (a Wolfson WM9709:
  all 0 but its vendor ID, no writes taken, as a console reads them) and the bus master
  block: channel registers whose reset bit clears itself, Global Status
  reporting the primary codec ready, a free codec access semaphore, and output DMA to the host
  audio sink ([apu.md](apu.md)).  Named constants in the `ac97::` namespace.
- **PCI configuration space**: I/O ports 0xCF8/0xCFC with Xbox device table
  (Host Bridge, LPC, SMBus, NV2A, APU, USB×2, IDE, AGP bridge).  Named
  constants in `pci_cfg::` namespace.  All devices have correct BARs, IRQ lines,
  and class codes.  AGP bridge has Type 1 header with secondary bus.  Non-existent
  devices return 0xFFFFFFFF per PCI spec.
- **SMBus**: I/O ports 0xC000–0xC00E, status/control/address/data registers,
  the EEPROM (0x54), SMC (0x10), video encoder and temperature sensor (5.18).
- **PIC**: full 8259A dual PIC (§5.18).
- **PIT**: full 8254 timer, ch0 → IRQ 0 (§5.18).
- **System Port B**: stub (timer 2 output bit).
- **Debug console**: I/O port 0xE9 (bochs-style putchar).

Where a detail in these notes disagrees with the code, the code is right:
the sections were written as the devices were built.
`MAX_IO_PORTS` increased from 16 to 64.

#### 5.16 NV2A GPU
**Priority: CRITICAL for games** — 16 MB of MMIO registers at `0xFD000000`.
Responsible for all graphics. The NV2A is an NV20-class GPU (GeForce 3 derivative).
This is by far the largest single implementation effort.

**Architecture:** per-block flat register arrays in `Nv2aState`, each indexed by
block-relative offset / 4.  Named constants in per-block namespaces (`pmc::`,
`pfifo::`, `ptimer::`, `pfb::`, `pcrtc::`, `pramdac::`, `pgraph_ctl::`, `pvideo::`,
`pbus::`).  Block routing in `nv2a_read`/`nv2a_write` maps the full NV2A offset to
the correct block array.  Special cases: W1C for interrupt status registers,
computed `PMC_INTR_0` and `PFIFO_CACHE1_DMA_STATE`, and PTIMER time reads from
the 64-bit nanosecond counter.  PFIFO CALL/RETURN uses the hardware-accurate
`CACHE1_DMA_SUBROUTINE` register (bits[28:2] = return addr, bit[0] = active).

**PTIMER (freerunning counter)** ✅ DONE

`Nv2aState::ptimer_ns` is a 64-bit monotonic nanosecond counter, advanced by
100 ns per executor tick (via `hw_tick_callback`).  MMIO reads:

| Register           | Offset     | Behaviour                                 |
|--------------------|-----------|-------------------------------------------|
| `PTIMER_NUMERATOR` | 0x009200  | Read/write clock multiplier               |
| `PTIMER_DENOMINATOR`| 0x009210 | Read/write clock divider                  |
| `PTIMER_TIME_0`    | 0x009400  | Low 32 bits of counter (bits [4:0] = 0)   |
| `PTIMER_TIME_1`    | 0x009410  | High 29 bits of counter (ns >> 32)        |
| `PTIMER_INTR_0`    | 0x009100  | Interrupt status (alarm fires bit 0)  |

This prevents Xbox kernel and game busy-wait loops that spin on PTIMER.

**PCRTC (vblank interrupt)** ✅ DONE

Periodic vblank interrupt (~60 Hz) from the NV2A CRTC:

- `PCRTC_INTR_0` (0x600100): bit 0 = vblank pending.  Write-1-to-clear.
- `PCRTC_INTR_EN_0` (0x600140): bit 0 = vblank interrupt enable.
- `PMC_INTR_0` (0x000100): read-only summary; bit 24 = PCRTC pending.
- `PMC_INTR_EN_0` (0x000140): master interrupt enable; bit 24 = PCRTC.
- **IRQ delivery**: when vblank fires and both PCRTC and PMC enables are set,
  the combined tick callback raises IRQ 1 on the PIC.  Games receive the
  interrupt, clear PCRTC_INTR_0 via W1C, send EOI to PIC.
- **Tick rate**: VBLANK_PERIOD = 16667 ticks (~60 Hz at 1 tick/trace).

**PFIFO (command FIFO engine)**

The DMA pusher reads NV2A push buffer commands from guest RAM. In the
running machine the push buffer is parsed by the renderer's parser (on the
CPU or the GPU, see [nv2a-renderer.md](nv2a-renderer.md#parsing-the-push-buffer)),
on the emulation thread; `Nv2aState::gpu_pusher` makes the older CPU-side
pusher described here (`tick_fifo`, with a pluggable `MethodHandler`) step
aside. That older pusher and `src/systems/microsoft/xbox/nv2a_thread.hpp` (a PFIFO thread that
is never started) remain for unit tests.

Command format:

- **INCREASING** (type 0): `count` data dwords dispatched to consecutive
  methods starting at `method` (method, method+4, method+8, …).
- **NON_INCREASING** (type 4): `count` data dwords all dispatched to the
  same `method` (used for FIFO-style registers like vertex data submission).
- **JUMP** (bit [31:30] = 01): redirects DMA_GET to the target address.
- **CALL** (bits [1:0] = 10): saves DMA_GET to subroutine return register,
  jumps to target address. Single-level (no nested calls).
- **RETURN** (0x00020000): restores DMA_GET from saved return address.
- **NOP** (all-zero dword): silently skipped.

Each dispatched method calls `method_handler(user, subchannel, method, data)`.
When no handler is installed (default), methods are counted but discarded.
Diagnostic counters exposed as emulator extension registers:

| Extension Register    | Offset     | Description                      |
|-----------------------|-----------|----------------------------------|
| `FIFO_METHODS`       | 0x003F00  | Cumulative methods dispatched    |
| `FIFO_DWORDS`        | 0x003F04  | Cumulative dwords consumed       |
| `FIFO_JUMPS`         | 0x003F08  | Cumulative JUMP commands         |
| `FIFO_CALLS`         | 0x003F0C  | Cumulative CALL commands         |

Standard PFIFO registers:| Register              | Offset     | Behaviour                        |
|-----------------------|-----------|----------------------------------|
| `PFIFO_INTR_0`       | 0x002100  | Interrupt status (W1C)           |
| `PFIFO_INTR_EN_0`    | 0x002140  | Interrupt enable                 |
| `PFIFO_CACHES`       | 0x002500  | Reassign enable (bit 0)          |
| `PFIFO_MODE`         | 0x002504  | Per-channel DMA/PIO mode         |
| `CACHE1_PUSH0`       | 0x003200  | Push access enable (bit 0)       |
| `CACHE1_PUSH1`       | 0x003210  | Channel ID (bits 4:0)            |
| `CACHE1_DMA_PUSH`    | 0x003220  | DMA pusher enable (bit 0)        |
| `CACHE1_DMA_STATE`   | 0x003228  | Bit 0 = busy (GET ≠ PUT)        |
| `CACHE1_DMA_PUT`     | 0x003240  | DMA put pointer                  |
| `CACHE1_DMA_GET`     | 0x003244  | DMA get pointer                  |
| `CACHE1_PULL0`       | 0x003250  | Pull access enable (bit 0)       |
| `CACHE1_STATUS`      | 0x003214  | Bit 4 = empty (init: 0x10)       |
| `PFIFO_RUNOUT_STATUS`| 0x002400  | Bit 4 = empty (init: 0x10)       |

**PGRAPH (3D engine)**

The push buffer's methods are parsed by the renderer (`src/gpu/`, see
`nv2a-renderer.md`): its register file holds each method's value at the
method's slot (`src/gpu/nv2a_slot_table.hpp`).

| Register              | Offset     | Behaviour                        |
|-----------------------|-----------|----------------------------------|
| `PGRAPH_INTR`        | 0x400100  | Interrupt status (W1C)           |
| `PGRAPH_INTR_EN`     | 0x400140  | Interrupt enable mask            |
| `PGRAPH_FIFO`        | 0x400720  | FIFO access enable (bit 0)       |
| `PGRAPH_CTX_CONTROL` | 0x400170  | Channel context status           |

**PRAMDAC (PLL / video clock)** ✅ DONE (stub)

PLL coefficient registers for clock generation.  Defaults match the Xbox
retail hardware (crystal reference = 16.667 MHz):

| Register              | Offset     | Default      | Description           |
|-----------------------|-----------|--------------|-----------------------|
| `NVPLL_COEFF`        | 0x680500  | 0x00011C01   | GPU core PLL (~233 MHz) |
| `MPLL_COEFF`         | 0x680504  | 0x00011801   | Memory PLL (~200 MHz)   |
| `VPLL_COEFF`         | 0x680508  | 0x00031801   | Video pixel PLL (~25 MHz)|
| `PLL_TEST_COUNTER`   | 0x680514  | 0            | PLL test readback       |
| `GENERAL_CONTROL`    | 0x680600  | 0x00000101   | DAC control (read-only) |

#### 5.16a NV2A rendering

The Vulkan renderer that executes PGRAPH work is described in
[nv2a-renderer.md](nv2a-renderer.md).

#### 5.17 APU (Audio Processing Unit) ✅ DONE

The MCPX APU at `0xFE800000`: the voice processor's front end and voice
lists, sample generation into the 32 mixbins, the GP and EP DSP56300 cores
running DirectSound's microcode (interpreter plus JIT) and their DMA, run
on the CPU thread.  The AC'97 controller at `0xFEC00000` plays the result to the
host audio sink (SDL3 in the frontend, a WAV file with `XERMU_AUDIO_WAV`).
Status, signal path, costs and open items: [apu.md](apu.md).

**PCI identity:** Bus 0, Device 3, Function 0 — Vendor 0x10DE, Device 0x01B0.

**Input:** SDL3 gamepads, keyboard and mouse are mapped to up to four
Xbox controllers on the emulated USB OHCI hub (`src/frontend/input_map.hpp`,
`src/systems/microsoft/xbox/usb.hpp`); the mapping is a persisted binding table edited in
**Settings → Input**. The frontend UI is Dear ImGui, drawn over the
presented picture.

#### 5.18 Other Devices ✅ DONE

**8259A PIC (Programmable Interrupt Controller)** ✅ DONE

Dual 8259A PIC (master at 0x20-0x21, slave at 0xA0-0xA1) with full
initialization and operation:

- **ICW1-4 init sequence**: cascade/single mode, vector base programming,
  cascade identity, 8086 mode, auto-EOI option.
- **IRR/ISR/IMR registers**: interrupt request, in-service, and mask registers
  with proper read-back via OCW3.
- **OCW2 EOI**: non-specific and specific end-of-interrupt commands.
- **Priorities**: fully nested; a request interrupts only above every line
  in service.  INTA with nothing pending gives IR7's vector (spurious).
- **Cascade**: slave on master IRQ 2, which follows the slave's INT output;
  slave provides vector on cascade ack (IR7's on the slave if spurious).
- **Edge/level (ELCR 0x4D0/0x4D1)**: read/write, masked as xemu's (PIIX)
  ELCRs: IRQ 0-2, 8 and 13 are edge only.  An edge line latches IRR when
  raised (Xermu devices raise again for each event) and INTA consumes it.  A
  level line (ELCR bit, or LTIM in ICW1) requests while it is held: INTA
  leaves IRR set, so a line still asserted at the EOI interrupts again, and
  ICW1 keeps the held level lines' requests (it clears only edge latches).
  Lowering a line withdraws its request in both modes.  oxkrnl and
  nboxkrnl set the bits of LevelSensitive interrupts (D3D's NV2A IRQ 3);
  nboxkrnl's CMOS IRQ 8 stays edge (masked).  The HLE does not use the
  PIC: it calls ISRs from device state (`line_pending`, bootstrap.hpp).
- **Integration**: `PicPair` struct in `src/chip/io/i8259.hpp`, wired to executor via
  `irq_check`/`irq_ack` function pointers.  Devices call `pic.raise_irq(N)`
  and `pic.lower_irq(N)` to drive lines.  Test-only I/O port 0xEB triggers
  IRQs for testing; `test_pic8259` covers edge against level, a line held
  across INTA, ICW1 re-initialisation, priorities and the cascade.

Remaining devices:

**8254 PIT (Programmable Interval Timer)** ✅ DONE

3-channel 8254 PIT (ports 0x40-0x43), channel 0 wired to IRQ 0 on the PIC:

- **Mode/command register** (port 0x43): channel select, access mode
  (lobyte/hibyte/both), operating mode, BCD/binary.
- **Operating modes**: mode 0 (one-shot interrupt on terminal count),
  mode 2 (rate generator / periodic), mode 3 (square wave).
- **Counter latch**: OCW latch command for reading counter mid-count.
- **Tick callback**: `pit_tick_callback` wired to executor's `tick_fn`,
  called once per trace dispatch.  Decrements ch0 counter; fires IRQ 0
  on the PIC when counter reaches zero.
- **Backward-edge linking suppressed**: `try_link_trace` skips backward
  edges (`target_eip ≤ source_eip`) so loops always return to the run
  loop for device ticks and IRQ delivery.

Remaining devices:
- SMBus — implemented (see below)
- IDE controller — implemented (see below)
- USB OHCI — implemented (see below)
- NVNet Ethernet and the user-mode NAT — implemented (see below)
- PCI configuration space — implemented
- MCPX boot ROM — implemented (see below)

**IDE Controller (ATA)** ✅ DONE

Dual-channel ATA controller (PCI Bus 0, Dev 9) with standard I/O ports
(`src/chip/storage/ata/ata_controller.hpp`):

- **Primary channel** (HDD): 0x1F0–0x1F7 (task file), 0x3F6 (control/alt status), IRQ 14
- **Secondary channel** (DVD): 0x170–0x177 (task file), 0x376 (control/alt status), IRQ 15
- **Bus master** (BAR4 = 0xFF60): command, status, PRD table address; primary at +0, secondary at +8

Only device 0 exists on each channel: with device 1 selected, status reads 0
and commands are ignored.  Port 1 reads ERROR and writes FEATURES (separate
registers); port 7 reads STATUS (acknowledging INTRQ) and writes COMMAND.
Commands complete synchronously; BSY is only seen during a software reset.

**ATA commands (hard disk, LBA28):**

| Command | Opcode | Behaviour |
|---|---|---|
| READ SECTORS | 0x20, 0x21 | PIO data-in, one sector per DRQ block |
| WRITE SECTORS | 0x30, 0x31 | PIO data-out, one sector per DRQ block |
| READ / WRITE MULTIPLE | 0xC4 / 0xC5 | PIO, SET MULTIPLE MODE sectors per block (aborted while disabled) |
| SET MULTIPLE MODE | 0xC6 | 0 (off) or a power of two up to 16 (IDENTIFY word 47); word 59 follows |
| READ / WRITE DMA | 0xC8, 0xC9 / 0xCA, 0xCB | Bus-master DMA |
| READ VERIFY, SEEK, RECALIBRATE | 0x40, 0x41, 0x70, 0x10 | No data; IDNF past the capacity |
| IDENTIFY DEVICE | 0xEC | PIO data-in of the identify block |
| SET FEATURES | 0xEF | Transfer mode (0x03) shows in IDENTIFY words 63 / 88 |
| EXECUTE DEVICE DIAGNOSTIC | 0x90 | Signature, error = 0x01 |
| Power management, FLUSH CACHE, INITIALIZE DEVICE PARAMETERS | 0xE0–0xE7, 0x91 | Succeed; CHECK POWER MODE reports active |
| Unknown | * | ERR + ABRT (status = 0x51, error = 0x04) |

**PIO sequencing** (ATA PIO data-in / data-out protocols): a data-in command
raises DRQ and INTRQ for each block, and none after the last; a data-out
command raises DRQ without INTRQ for the first block, then INTRQ after each
block it took, the last one included.  The sector count counts down and the
LBA registers hold the sector in the buffer, so at the end the count is 0 and
the LBA is the last sector transferred.  A sector count of 0 means 256.  The
data port takes 16- and 32-bit accesses.

**Bus-master DMA:** the transfer runs when both the DMA command is issued and
the bus master is started (either order), through the PRD table in guest RAM
(address, byte count with 0 = 64 KB, end-of-table bit 31).  At the end the
bus-master status has IRQ set and ACTIVE cleared, or ACTIVE still set when the
table describes more than the transfer (PIIX semantics); a table that runs out
first leaves the command waiting; a region outside RAM sets the error bit and
aborts the command.

**Interrupts:** INTRQ is asserted while an interrupt is pending, nIEN is clear
and device 0 is selected; reading STATUS (not the alternate status) clears
it.  It reaches the PIC through `IdeState::set_irq` (xbox_system.hpp).

**Software reset:** SRST set makes the channel busy and ends any transfer;
clearing it loads the signature (sector count / LBA low = 1, LBA mid/high =
0 or 0x14/0xEB for ATAPI), error = 0x01 and status = 0x50.

**Disk backing:** Set `IdeChannel::image_data` / `image_size` to a raw
sector image (512 bytes per sector).  No image, or a sector past its end,
reads as zeros and writes are discarded; past `capacity` (IDENTIFY words
60–61, 16383×16×63 sectors by default) a command fails with IDNF.

**Device identity:** Primary master = "XBOX HDD" (LBA, DMA, multiple up to
16), secondary master = "XBOX DVD" (ATAPI CD/DVD).  The DVD drive aborts ATA
commands other than its own set and shows the PACKET signature.

**DVD drive (ATAPI):** IDENTIFY PACKET DEVICE (ATAPI, CD/DVD, removable,
12-byte packets, DMA), DEVICE RESET, EXECUTE DEVICE DIAGNOSTIC, and PACKET.
PACKET raises DRQ for the packet without INTRQ (DRQ type 00) with interrupt
reason C/D = 1.  A PIO data phase goes in DRQ blocks of at most the byte
count limit given with PACKET (LBA mid/high; 0 or 0xFFFF taken as 0xFFFE),
each with its byte count, interrupt reason I/O and INTRQ; the status phase
has interrupt reason C/D + I/O and INTRQ.  With features bit 0 the data goes
through the bus master instead.  Errors are CHECK CONDITION: ERR, the sense
key in error bits 7:4, the details for REQUEST SENSE.

| Packet command | Opcode | Behaviour |
|---|---|---|
| TEST UNIT READY | 0x00 | NOT READY / MEDIUM NOT PRESENT without a disc |
| REQUEST SENSE | 0x03 | 18-byte fixed-format sense, then cleared |
| INQUIRY | 0x12 | CD/DVD device, removable, "XBOX DVD" |
| START STOP UNIT, PREVENT ALLOW MEDIUM REMOVAL | 0x1B, 0x1E | Succeed |
| READ CAPACITY | 0x25 | Last LBA, 2048-byte blocks |
| READ(10), READ(12) | 0x28, 0xA8 | 2048-byte sectors; LBA OUT OF RANGE past the end |
| SEEK(10) | 0x2B | Range check |
| MODE SENSE(10) | 0x5A | Pages 0x01, 0x2A, 0x3E, 0x3F (all); changeable = none; saved values not supported |
| MODE SELECT(10) | 0x55 | Parameter list taken and ignored |
| Others | * | ILLEGAL REQUEST / INVALID COMMAND OPERATION CODE |

The disc is read only: `IdeChannel::attach_disc` (memory) or `open_disc`
(a file, read on demand).  The BIOS and guest-kernel boots open
`BootConfig::dvd_path` (`--dvd <image>`, or Settings → Drives → DVD drive);
HLE boots keep their host-folder D: and leave the drive empty.  An XISO has the XDVDFS volume descriptor at
sector 32; a full disc dump has its game partition at 0x18300000, which then
becomes LBA 0, as the drive presents it after authentication.  The Xbox
security page (0x3E, the DVDX2 authentication page) reports what a drive
reports for an authenticated Xbox disc (partition area, CDF valid,
authenticated = 1), and zeros for other media; the challenge/response is not
emulated (nboxkrnl and Cxbx-R answer the same way at the IOCTL level; xemu
has no 0x3E page).  No unit attention is posted.

**Tests:** `tests/ide.asm` (init status, task-file R/W, IDENTIFY, SET
FEATURES, unknown command, alternate status, software reset, ATAPI PACKET +
INQUIRY), `tests/ide_dma.asm` (bus-master registers),
`src/tests/test_ide_ata.cpp` (multi-sector PIO, READ/WRITE MULTIPLE, DMA,
nIEN, SRST, device 1, IDNF) and `src/tests/test_ide_atapi.cpp` (the packet
command set, byte-count-limited PIO, DMA, sense data, a synthetic XDVDFS
image in memory and in a file).

**SMBus Controller** ✅ DONE

I/O ports 0xC000–0xC00F (MCPX), devices on the I²C bus:

**Architecture:** flat `uint8_t regs[16]` array indexed by `(port & 0xF)`,
with named constants in the `smbus::` namespace.  Reads return `regs[r]`,
writes store `regs[r] = val`.  STATUS is W1C; CONTROL write triggers the
SMBus transaction (auto-complete with status bit 4 set).

- **EEPROM (24C02)** at address 0x54: 256-byte Xbox EEPROM with factory defaults
  — game region (NTSC-NA), serial number, MAC address, video standard
  (NTSC-M), language (English), DVD region.  Byte read and byte write.
- **SMC (PIC16LC)** at address 0x10: system management controller stub.
  Reports the board's version (5.18a; "P05" = retail 1.1 by default), tray state (closed), CPU/MB
  temperatures, AV pack (HDTV, 0x01 as in xemu).  Write commands silently accepted.
- **Video encoder**: one of Conexant CX25871 (0x45), Focus FS454 (0x6A) or
  Xcalibur (0x70): the board's (5.18a), unless `XboxOptions::video_encoder_custom`
  picks one (the frontend's `video_encoder_custom = board|conexant|focus|xcalibur`).  The one
  present is a 256-byte register file as in xemu (byte, word, send/receive
  and block-read protocols); the absent two do not acknowledge: status bit
  2 (protocol error) instead of the done bit.
- **Protocol**: address + command + data registers, control write triggers
  transaction, status W1C with done bit.

**USB OHCI Controllers** ✅

Two OHCI USB host controllers (PCI Bus 0, Dev 4 and Dev 5), each with a
4 KB MMIO register space:

- **USB0** at `0xFED00000`: gamepad ports 1-2
- **USB1** at `0xFED08000`: gamepad ports 3-4

OHCI operational registers:

| Register            | Offset | Behaviour                                |
|---------------------|--------|------------------------------------------|
| `HcRevision`        | 0x00   | Read-only: 0x0110 (OHCI 1.1)            |
| `HcControl`         | 0x04   | Host controller functional state          |
| `HcCommandStatus`   | 0x08   | Bit 0 = reset (auto-clear, re-inits)     |
| `HcInterruptStatus` | 0x0C   | Interrupt event bits (W1C)                |
| `HcInterruptEnable` | 0x10   | Enable mask                               |
| `HcInterruptDisable`| 0x14   | Write-only: clears enable bits            |
| `HcFmInterval`      | 0x38   | Frame interval (default 0x27782EDF)       |
| `HcFmRemaining`     | 0x3C   | Remaining bit-times of the current 1 ms frame |
| `HcRhDescriptorA`   | 0x48   | NDP = 2 (2 downstream ports)              |
| `HcRhPortStatus[N]` | 0x54+  | Per-port status (hub and controllers attach here) |

PCI config: vendor 0x10DE, device 0x01C2, class 0x0C/0x03/0x10.
BAR0 pre-set to the MMIO base address.

The frame timer follows the OHCI 1.0a specification, and transactions take
their bus time within the frame. A hub on the root port carries the Xbox
controllers driven by the frontend's input mapping.

Tests: `tests/usb.asm` (register defaults, reset, W1C, enable/disable, PCI
readback) and the C++ USB unit tests.

**NVNet Ethernet** ✅

`src/systems/microsoft/xbox/nvnet.hpp`: the MCPX Ethernet controller at `0xFEF00000` (PCI
0:7.0, 10DE:01C3; IRQ 4), driven by XNet's driver, which titles link in.

- Transmit and receive descriptor rings in guest RAM (8 bytes: buffer,
  length, flags).  A frame may span transmit descriptors up to LASTPACKET;
  receive buffers are handed over with AVAIL and come back with the
  frame's length and DESCRIPTORVALID.  `TX_RX_CONTROL` kicks, resets the
  ring pointers and clears the interrupts.
- PHY 1 on the MDIO bus: with a backend attached the link comes up an
  autonegotiation time after a reset, with a MII link-change interrupt.
  `PhyInitialize` and `PhyGetLinkState` (HLE) use the same PHY.
- Receive filtering (broadcast, the MAC, masked multicast, promiscuous);
  `IRQ_STATUS & IRQ_MASK` on IRQ 4, write one to clear.
- A `NetBackend` takes transmitted frames; received frames are queued from
  any thread and moved into the ring every millisecond of device time.
  From the tap bridge, frames arriving while the receiver is stopped, DMA
  is off or the link is down are dropped at the next device tick, the one
  in flight too, so none waits for the receiver to start; the NAT's
  replies wait for it (it answers at once what the guest sent).

`src/systems/microsoft/xbox/net_nat.hpp` is the backend (`XboxOptions::network`): a user-mode
NAT with the guest at 10.0.2.15 (DHCP), the gateway 10.0.2.2 (the host's
127.0.0.1) and DNS at 10.0.2.3 (answered from the host resolver), a host
UDP socket per guest source port, and TCP connections the guest opens made
from the host (non-blocking connect; the bytes relayed in order within the
guest's window, retransmitted toward it).  No ICMP or inbound connections;
LAN broadcasts stay inside.

**Bridged networking** (`src/systems/microsoft/xbox/net_tap.hpp`, `XERMU_NET=tap:NAME`, off by
default): the NIC's frames go to and come from the host tap device NAME,
one frame per read and write, so LAN broadcasts (system link) reach the
segment the user put the tap on: a bridge with the host's LAN interface
(consoles on the LAN), or with other taps (instances on one host). Xermu
opens an existing tap only; it creates and configures nothing, which
would need privileges. The user sets it up once, for example on Linux:

```sh
sudo ip tuntap add dev xermu0 mode tap user $USER   # one per instance
sudo ip link add br0 type bridge                    # or an existing bridge
sudo ip link set xermu0 master br0 && sudo ip link set xermu0 up
sudo ip link set eth0 master br0                    # to reach consoles on the LAN
XERMU_NET=tap:xermu0 xermu ...
```

What the guest's network stack then does on the LAN (DHCP, its own
address) is untried. Each instance on one segment needs its own MAC address,
which comes from the EEPROM: the built-in EEPROM has one fixed MAC, so a
second instance needs another EEPROM (a console's own dump). The network
being on holds the online rules (guest time on the wall clock, no
speed-ups), as with the NAT. Status: frames each way
(`NetBackend::Status::frames_out` / `frames_in`); why a bridge (or the NAT)
did not start is kept in `XboxHardware::net_error`. The frontend shows the
mode, up or down with the reason, the link, the frames and the MAC on the
Network section's Connection page and in the FPS overlay
(`frontend::format_net_status` / `format_net_brief`), and on hosts without
a tap backend says so there.

Other hosts (not built): on Windows, a TAP-Windows6 adapter (OpenVPN's
driver, installed by the user and bridged in the network settings),
opened by name through `\\.\Global\{GUID}.tap` with its media status set
connected, reads and writes overlapped; or Npcap on a LAN adapter
(`pcap_open_live` for reading, `pcap_sendpacket` for writing), which needs
no bridge but the Npcap driver. On macOS, BPF (`/dev/bpf*`, readable once
the user installs Wireshark's ChmodBPF or equivalent) bound to one end of a
`feth` pair the user creates and bridges, or `vmnet.framework` in bridged
mode, which needs an entitlement or root. Each fits the same backend: one
frame per read or write, received frames handed to the NIC from a thread.

The EEPROM (`src/systems/microsoft/xbox/eeprom.hpp`) can be the user's own dump: its serial,
MAC, online key, video standard and user settings back
`ExQueryNonVolatileSetting` and the SMBus EEPROM, and with the user's
EEPROM key its security section (HDD key → `XboxHDKey`, game region).

Tests: `test_nvnet`, `test_net_nat` (host loopback only), `test_net_tap`
(socket pairs standing in for a tap: frames both ways unchanged, a
broadcast between two instances on one segment reaching the other's NIC,
a missing tap refused without creating one), `test_eeprom`.

**Title updates (HLE)** ✅

Online, a title can download a title update and run it from then on.  The
mechanism, read from the XAPI and XONLINE code linked into the titles
(Ultra Bust-A-Move, XDK 5849) and from Cxbx-Reloaded's kernel
(`CxbxKrnl.cpp` XeImageFileName, `XLaunchNewImageA` in
`Xapi.cpp.unused-patches`):

- *Relaunch.*  `XLaunchNewImage` writes `LaunchDataPage`, a 4 KB page from
  `MmAllocateContiguousMemory` (+0 launch type, +4 title id, +8
  `szLaunchPath[520]` as `<directory>;<file>` for `D:\` images or a full
  object name, +0x210 flags, +0x400 launch data), and calls
  `HalReturnToFirmware(QuickReboot)`.  XAPI accepts only `D:\...`,
  `T:\$u\...` (as `\Device\Harddisk0\Partition1\TDATA\<id>\$u\...`) and,
  for the dashboard, `Y:\...`.  The next kernel sets `XeImageFileName` from
  the path (`\Device\CdRom0\default.xbe` on a cold boot from the disc).
- *Install.*  When sign-in reports a required update the title calls
  `XOnlineTitleUpdate`, which relaunches into the update installer:
  `T:\$u\update.xbe` if a valid one is installed, else the disc's
  `D:\update.xbe`.  The installer writes the update to `T:\$u` with a signed
  `contentmeta.xbx`.
- *Run.*  On every boot of an image started from `D:` (`XeImageFileName`
  under the `D:` device), XAPI checks `T:\$u\contentmeta.xbx` (signature,
  title id, the base versions it applies to) and `T:\$u\<own name>` (same
  title id), then relaunches into it with the same launch data.

Xermu's HLE kernel now relaunches: `HalReturnToFirmware(1 or 2)` with a
launch path records the page (`XbeHeap::relaunch`) and halts the CPU; the
frontend boots the image (`plan_relaunch`, `src/systems/microsoft/xbox/hle/relaunch.hpp`)
with the page as its `LaunchDataPage` and `D:` still the disc.  An empty
path (the dashboard) halts as before.  `XeImageFileName` names the running
image.  `xermu_capture` reports a relaunch (`end=relaunch`) without
following it.

The policy (`src/systems/microsoft/xbox/hle/title_updates.hpp`; the frontend's **Title
updates** setting or `XERMU_TITLE_UPDATES=block|allow`) is **block** by
default, online or not:

| What the title does | What it sees when blocked |
|---|---|
| XAPI's start-up check opens `T:\$u\contentmeta.xbx` | `STATUS_OBJECT_PATH_NOT_FOUND` (`T:\$u` itself: `..._NAME_NOT_FOUND`): no update, the disc image runs |
| Enumerates `T:\` or queries `T:\$u` attributes | no `$u` |
| An installer creates `T:\$u` or files in it, or renames into it | `STATUS_DISK_FULL`: its own "not enough space" error, then back to the title |
| Deletes in `T:\$u` | `STATUS_OBJECT_NAME_NOT_FOUND`; nothing is deleted |
| Relaunches into `TDATA\<id>\$u\*.xbe`, or into an image on the hard disk with the disc title's id | the disc image boots instead, with the launch data and `\Device\CdRom0;<disc image>` as its path; logged and shown as a toast.  More than three in a row stop the title with an error |
| Relaunches into another disc image (`D:\other.xbe`) | launched |

Files already in `$u` on the host stay as they are, and `$c`
(downloadable content), `UDATA` (saves) and the rest of `TDATA` are not
touched.  The frontend shows a toast the first time a title is refused.
**allow** behaves as a console: the update installs and runs.  The
trade-off: Insignia (as Xbox Live did) may refuse sign-in to a title that
needs a minimum update; those titles need **allow** to go online.  "Ask"
is not offered: the start-up check runs inside the guest's file I/O,
where the emulator cannot stop to ask.  Of the titles tested, only Ultra
Bust-A-Move links XONLINE (title 4D4A000C, version 1); AMF Extreme
Bowling, Galleon and Namco Museum 50th Anniversary have XAPI's start-up
check but no online library.

Tests: `test_title_updates` (policy parsing, the hidden directory, the
relaunch plan), `test_frontend` (the setting).

**Online fairness: the online-safe gate** ✅

Networked play only works when every machine runs the original game logic
at the original speed.  A title patched to tick faster (FPS unlocks to 60 or
120, tick-rate or physics patches) moves in steps the unmodified game of the
other players cannot follow: on real hardware and other emulators its
players teleport and are nearly impossible to hit; players with different
patches fall out of step with each other the same way.  A machine running
faster than real time is the same problem.  Rules while the network is on
(`src/systems/microsoft/xbox/online_session.hpp`):

- `XboxHardware::online` (an `OnlineSession`) is held while a network
  backend is attached; `xbox::online_session_active()` says whether any
  machine is online.  Every feature that would change guest code or guest
  timing — patches, cheats, frame-rate unlocks, speed-up, fast-forward —
  must call `xbox::online_safe_allows(feature, &why)` and refuse (show
  `why` as a toast) when it returns false.  None exists yet; the gate is
  there so none can be added without it.
- Guest timing stays hardware-accurate: the TSC (733 MHz), vblank (59.94 Hz)
  and kernel time all follow the device clock.  The wall clock at boot (the
  base for `KeQuerySystemTime` and the CMOS RTC) comes from the host's UTC
  time (`XERMU_BOOT_TIME` overrides it for reproducible runs), never from the
  Xbox's launch date: XNet's DHCP stack rejects a lease when the system time
  is before 2002-01-01, which hangs titles such as XCAT at "Initializing
  networking...".  The emulation thread (the frontend, online or not)
  holds the device clock to the wall clock with `RealtimePacer` (sleeping
  while ahead, resynchronising after a stall instead of catching up at
  speed): `XboxHardware::realtime`, checked from the device tick callbacks
  every 1024 ticks (about 1.4 ms of device time), so spin and HLT bursts are
  paced as well.  `xermu_capture` paces only online; offline its device
  clock runs as fast as the host executes.  The executor's spin-loop
  fast-forwarding only skips guest delay loops in device time and does not
  change this.
- Presentation-only enhancements (render scale; texture or mesh replacement
  later) are allowed: they change neither guest code nor guest timing.
- A modified XBE on disk is warned about, not blocked: `xbe_integrity.hpp`
  checks each section against the SHA-1 digest in its header (over the
  32-bit raw size and the data).  The frontend logs and toasts it when such
  a title starts with the network on, and the Network section says so.  Retail
  dumps pass, except a patched one whose `.text` does not match its digest.  A patcher that rewrites the digests too
  breaks the header's RSA signature instead, which Xermu cannot check.

**Network settings (frontend)**

Settings (F2) → Network: **Online (NAT)** (one toggle), **Title updates**
(Block / Allow), the **EEPROM** and its key (file pickers, or drop
`eeprom.bin` on the window: a 256-byte file with a valid factory checksum is
taken as the EEPROM, a 16- or 32-byte key file as its key), with the
serial, MAC, checksums and whether the key decrypts the security section;
a status line for the running guest (NAT or the bridge, up or down, link,
DHCP lease, DNS answers or frames, last error, MAC, from
`NetBackend::status()`), also short in the FPS overlay; `XERMU_NET` and
`XERMU_TITLE_UPDATES` shown as set by the environment; a short Insignia
note with a link.  Settings are saved in `xermu.ini` ([network] mode,
title_updates, eeprom, eeprom_key) and apply when a title starts; when they
differ from the running title's, **Apply and restart title** restarts it.
Headless tools use the environment variables.

**Flash ROM / MCPX Boot ROM** ✅ DONE

Implemented in `src/chip/memory/lpc_flash/lpc_flash.hpp`:

- **Flash ROM** (1 MB at PA `0xF0000000`, aliased at `0xFF000000`):
  read-only MMIO region containing the BIOS image.  Initialized to `0xFF`
  (empty).  `FlashState::load_bios(path)` loads a 256 KB image (mirrored
  4× to fill 1 MB) or a full 1 MB image from a file.
- **MCPX hidden ROM** (512 bytes at PA `0xFFFFFE00`): secret boot ROM baked
  into the MCPX southbridge die.  Contains the x86 reset vector at
  `0xFFFFFFF0`, which decrypts and jumps to the 2BL in flash.
  `FlashState::load_mcpx(path)` loads a 512-byte dump.  When loaded, reads
  in the `0xFFFFFE00–0xFFFFFFFF` range return MCPX data; otherwise they
  return normal flash content from the top of the 1 MB region.
- **HLE mode**: neither image is needed; the XBE loader patches the kernel
  thunk table directly.
- **BIOS boots** (`--bios`, optionally `--mcpx`): execution starts at the
  reset vector `0xFFFFFFF0`. Without an MCPX ROM an X-code interpreter
  (`src/systems/microsoft/xbox/mcpx_boot.hpp`) does the hidden ROM's work, so open BIOSes such
  as Cromwell boot.

4-assertion test (`tests/flash.asm`): 32-bit and sub-word reads from both
the flash base and BIOS shadow regions verify the default `0xFF` fill.

**ACPI GPIO: the TV encoder's field** ✅

Port 0x80C0 bit 5 is the encoder's field pin: it changes at every NV2A
vblank and holds between them (`mcpx_acpi.hpp`, the NV2A's `vblank_count`).
D3D's vblank handler reads it for `D3DDevice_GetDisplayFieldStatus` (the
field is the bit inverted), and XMV playback starts its clock only on an
even field, so a constant level stalls every movie (AMF Bowling 2004 plays
its intro with it). Test: `test_xbox_clocks` "encoder field".

Hardware-only unknowns (not measured on a console; untested):

1. **Field pin in progressive modes.** Whether the pin still toggles, or
   holds a level, at 480p / 720p [Xermu toggles it at every vblank in
   every mode].
2. **Which level is the even field.** The phase of the pin against the
   encoder's first field [Xermu: the bit is set on odd vblank counts; D3D
   then reports the even field].

#### 5.18a Console boards

`board_profiles.hpp` holds the retail boards 1.0, 1.1, 1.2, 1.3, 1.4, 1.5,
1.6 and 1.6b as one table. Each row has the MCPX revision (PCI 0:1.0), the
SMC's PIC version string, the video encoder, the NV2A revision (PMC_BOOT_0's
low byte), whether it has an internal USB hub, the MCPX boot ROM generation,
and the retail kernels it shipped with. Sources: xboxdevwiki "Xboxen Info"
(console records) and "Hardware Revisions". Only the MCPX revision, SMC
version and NV2A revision of 1.0, 1.1, 1.2, 1.3, 1.4 and 1.6 come from
console records; everything else is unverified. 1.5 is a copy of 1.4 (the
wiki says no 1.5 board has been confirmed), and 1.6b a copy of 1.6.
`xbox_apply_board` writes one board into the devices at setup. Reads then go
through the normal config-space, register and SMBus paths.

`resolve_board` makes the choice; `choose_board` logs it (`[board] ...`). In
order:

1. A manual board (setting `board`, capture `--board`).
2. A known real BIOS: its kernel build (`KnownImage::kernel_build`) gives the
   board.
3. Under the HLE kernel or oxkrnl: the title's XDK, read from the XBE header's
   XBOXKRNL library build. The newest retail kernel at or below it gives both
   the board and the `XboxKrnlVersion` build those kernels report.
4. The kernel's own build.
5. The default board, 1.1.

Auto takes the board it finds; a known MCPX boot ROM then holds it to the
boards of that ROM's generation. Boards with a Focus or Xcalibur encoder
are partly supported, and the Settings row and the `[board]` log say what
they lack:
- The Focus's flicker filter registers (FLK, SHP) are reported raw. The
  values the retail kernel writes for D3D's levels are not public.
- The Xcalibur is a register file of 0x90 32-bit registers, written with
  4-byte block cycles; nothing decodes it, because its register meanings
  are not public.
oxkrnl programs the Focus but not the Xcalibur. The HLE kernel programs no
encoder on any board. The scanout applies no guest flicker filter on any
encoder yet. The board never changes within a run: a relaunch keeps the first
image's board.

#### 5.19 XBE Loader ✅

Implemented in `src/systems/microsoft/xbox/hle/xbe_loader.hpp`:

- **XBE header parsing**: validates magic (`XBEH`), extracts base address
  (typically `0x00010000`), section count, entry point, kernel thunk address.
- **Section loading**: copies raw data to virtual addresses, zero-fills padding.
- **XOR key decoding**: entry point and kernel thunk address are XOR-encoded
  with retail (`0xA8FC57AB` / `0x5B6D40B6`) or debug keys. Loader tries retail
  first, falls back to debug.
- **Kernel thunk resolution**: the thunk table is an array of ordinal entries
  (bit 31 set + ordinal number). Each is replaced with the address of an HLE
  stub. Stubs live at guest PA `0x80000`: `MOV EAX, ordinal / INT 0x20 / RET`.
- **TLS directory**: reads TLS raw data range, writes TLS index = 0.
- **HLE kernel**: each thunk entry points at a stub
  (`MOV EAX, ordinal / INT 0x20 / RET`) whose trap the executor hands to the
  HLE kernel in `src/systems/microsoft/xbox/hle/`; stdcall arguments are removed by relocating
  the return address. See [kernels.md](kernels.md#hle-kernel).
- **Integrity**: `src/systems/microsoft/xbox/hle/xbe_integrity.hpp` checks the sections
  against the digests in the XBE's header (used to warn before a modified
  title goes online).

#### 5.20 Kernel modes

The HLE kernel, the open guest kernel (oxkrnl), nboxkrnl, a kernel image and
full BIOS boots are described in [kernels.md](kernels.md). The PE loader
(`src/systems/microsoft/xbox/pe_loader.hpp`) loads kernel images at their fixed base and
resolves exports by ordinal; `--bios` boots from the reset vector
(`0xFFFFFFF0`) with the flash ROM and, optionally, an MCPX ROM.

---
