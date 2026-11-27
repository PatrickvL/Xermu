#pragma once
// ---------------------------------------------------------------------------
// nv2a.hpp — NV2A GPU register file + PFIFO DMA pusher.
//
// Per-block flat register arrays indexed by block-relative offset / 4,
// matching the PGRAPH / APU pattern.  Named constants in per-block
// namespaces mirror NV2A register documentation.
// ---------------------------------------------------------------------------
#include "address_map.hpp"
#include <chrono>
#include <cstdint>
#include <cstring>
#include <cstdio>

namespace xbox {

// ===================== Per-Block Register Offset Constants ==================
// Offsets are relative to each block's base within the NV2A MMIO range.
// Block bases (from NV2A_BASE): PMC +0x000000, PBUS +0x001000,
// PFIFO +0x002000, PVIDEO +0x008000, PTIMER +0x009000, PFB +0x100000,
// PGRAPH +0x400000, PCRTC +0x600000, PRAMDAC +0x680000.

namespace pmc {
static constexpr uint32_t BOOT_0    = 0x000;   // chip ID (NV2A derivative)
static constexpr uint32_t INTR_0    = 0x100;   // master interrupt status (computed)
static constexpr uint32_t INTR_EN   = 0x140;   // master interrupt enable
static constexpr uint32_t ENABLE    = 0x200;   // subsystem enable

// BOOT_0 default: NV2A chip revision
static constexpr uint32_t NV2A_CHIP_ID     = 0x02A000A1;

// PMC_INTR_0 bit assignments (per xemu / NV2A hardware docs)
static constexpr uint32_t INTR_PFIFO  = (1u << 8);
static constexpr uint32_t INTR_PGRAPH = (1u << 12);
static constexpr uint32_t INTR_PVIDEO = (1u << 16);
static constexpr uint32_t INTR_PTIMER = (1u << 20);
static constexpr uint32_t INTR_PCRTC  = (1u << 24);
static constexpr uint32_t INTR_PBUS   = (1u << 28);
static constexpr uint32_t INTR_SW     = (1u << 31);
} // namespace pmc

namespace pbus {
static constexpr uint32_t INTR       = 0x100;   // PBUS interrupt status (W1C)
static constexpr uint32_t INTR_EN    = 0x140;   // PBUS interrupt enable
static constexpr uint32_t REG_0      = 0x200;   // bus control register 0
static constexpr uint32_t FBIO_RAM   = 0x218;   // FBIO RAM type (DDR indicator)
static constexpr uint32_t DEBUG_1    = 0x084;   // debug register 1

static constexpr uint32_t FBIO_DDR_SDRAM = 0x00000003;  // DDR SDRAM type value
} // namespace pbus

namespace pfifo {
// Base PFIFO registers (block-relative 0x0000-0x0FFF)
static constexpr uint32_t INTR            = 0x0100;
static constexpr uint32_t INTR_EN         = 0x0140;
static constexpr uint32_t RUNOUT_STATUS   = 0x0400;
static constexpr uint32_t CACHES          = 0x0500;
static constexpr uint32_t MODE            = 0x0504;
// CACHE1 registers (block-relative 0x1000-0x1FFF)
// Offsets match xemu / NV2A hardware documentation.
static constexpr uint32_t CACHE1_PUSH0         = 0x1200;
static constexpr uint32_t CACHE1_PUSH1         = 0x1204;  // channel ID + mode
static constexpr uint32_t CACHE1_PUT           = 0x1210;  // internal cache PUT pointer
static constexpr uint32_t CACHE1_STATUS        = 0x1214;
static constexpr uint32_t CACHE1_DMA_PUSH      = 0x1220;
static constexpr uint32_t CACHE1_DMA_FETCH     = 0x1224;
static constexpr uint32_t CACHE1_DMA_STATE     = 0x1228;
static constexpr uint32_t CACHE1_DMA_INSTANCE  = 0x122C;
static constexpr uint32_t CACHE1_DMA_PUT       = 0x1240;
static constexpr uint32_t CACHE1_DMA_GET       = 0x1244;
static constexpr uint32_t CACHE1_REF           = 0x1248;
static constexpr uint32_t CACHE1_DMA_SUBROUTINE = 0x124C;
static constexpr uint32_t CACHE1_PULL0         = 0x1250;
static constexpr uint32_t CACHE1_PULL1         = 0x1254;
static constexpr uint32_t CACHE1_GET           = 0x1270;
static constexpr uint32_t CACHE1_ENGINE        = 0x1280;
static constexpr uint32_t CACHE1_DMA_DCOUNT    = 0x12A0;
static constexpr uint32_t CACHE1_DMA_GET_JMP_SHADOW = 0x12A4;
// Base PFIFO registers
static constexpr uint32_t RAMHT         = 0x0210;
static constexpr uint32_t RAMFC         = 0x0214;
static constexpr uint32_t RAMRO         = 0x0218;
static constexpr uint32_t DMA           = 0x0508;

// Status bits
static constexpr uint32_t STATUS_IDLE     = 0x10;    // CACHE1_STATUS / RUNOUT idle
static constexpr uint32_t DMA_PUSH_ENABLE = 0x01;    // CACHE1_DMA_PUSH enable bit
} // namespace pfifo

namespace pvideo {
static constexpr uint32_t INTR     = 0x100;    // PVIDEO interrupt status (W1C)
static constexpr uint32_t INTR_EN  = 0x140;    // PVIDEO interrupt enable
static constexpr uint32_t BUFFER   = 0x700;    // active buffer select (bit 4)
static constexpr uint32_t STOP     = 0x704;    // stop overlay
static constexpr uint32_t BASE0    = 0x900;    // buffer 0 base address
static constexpr uint32_t BASE1    = 0x904;    // buffer 1 base address
static constexpr uint32_t LIMIT0   = 0x908;    // buffer 0 limit
static constexpr uint32_t LIMIT1   = 0x90C;    // buffer 1 limit
static constexpr uint32_t LUMINANCE0 = 0x910;  // buffer 0 luminance range
static constexpr uint32_t LUMINANCE1 = 0x914;  // buffer 1 luminance range
static constexpr uint32_t CHROMINANCE0 = 0x918;// buffer 0 chrominance range
static constexpr uint32_t CHROMINANCE1 = 0x91C;// buffer 1 chrominance range
static constexpr uint32_t OFFSET0  = 0x920;    // buffer 0 offset
static constexpr uint32_t OFFSET1  = 0x924;    // buffer 1 offset
static constexpr uint32_t SIZE_IN0 = 0x928;    // buffer 0 input size
static constexpr uint32_t SIZE_IN1 = 0x92C;    // buffer 1 input size
static constexpr uint32_t POINT_IN0 = 0x930;   // buffer 0 input point
static constexpr uint32_t POINT_IN1 = 0x934;   // buffer 1 input point
static constexpr uint32_t DS_DX0   = 0x938;    // buffer 0 horizontal scale
static constexpr uint32_t DS_DX1   = 0x93C;    // buffer 1 horizontal scale
static constexpr uint32_t DT_DY0   = 0x940;    // buffer 0 vertical scale
static constexpr uint32_t DT_DY1   = 0x944;    // buffer 1 vertical scale
static constexpr uint32_t POINT_OUT0 = 0x948;  // buffer 0 output point
static constexpr uint32_t POINT_OUT1 = 0x94C;  // buffer 1 output point
static constexpr uint32_t SIZE_OUT0  = 0x950;  // buffer 0 output size
static constexpr uint32_t SIZE_OUT1  = 0x954;  // buffer 1 output size
static constexpr uint32_t FORMAT0  = 0x958;    // buffer 0 format (color, pitch)
static constexpr uint32_t FORMAT1  = 0x95C;    // buffer 1 format
} // namespace pvideo

namespace ptimer {
static constexpr uint32_t INTR     = 0x100;    // PTIMER interrupt status (W1C)
static constexpr uint32_t INTR_EN  = 0x140;    // PTIMER interrupt enable
static constexpr uint32_t NUM      = 0x200;    // numerator
static constexpr uint32_t DEN      = 0x210;    // denominator
static constexpr uint32_t TIME_0   = 0x400;    // low 32 bits of ns counter (computed)
static constexpr uint32_t TIME_1   = 0x410;    // high 24 bits of ns counter (computed)
static constexpr uint32_t ALARM_0  = 0x420;    // alarm low 32 bits
} // namespace ptimer

namespace pfb {
static constexpr uint32_t CFG0     = 0x200;    // framebuffer config (RAM size)
static constexpr uint32_t CFG0_64MB = 0x03070103;  // 64 MB RAM configuration
} // namespace pfb

namespace pgraph_ctl {
static constexpr uint32_t INTR       = 0x100;
static constexpr uint32_t INTR_EN    = 0x140;
static constexpr uint32_t CTX_STATUS = 0x170;
static constexpr uint32_t FIFO       = 0x720;
} // namespace pgraph_ctl

namespace pcrtc {
static constexpr uint32_t INTR     = 0x100;    // vblank interrupt status (W1C)
static constexpr uint32_t INTR_EN  = 0x140;    // vblank interrupt enable
static constexpr uint32_t START    = 0x800;    // framebuffer start address
static constexpr uint32_t CONFIG   = 0x804;    // display config (bpp, width)
static constexpr uint32_t RASTER   = 0x808;    // current raster line (read-only)

static constexpr uint32_t NTSC_TOTAL_LINES = 525;  // NTSC total scanlines/frame
} // namespace pcrtc

namespace pramdac {
static constexpr uint32_t NVPLL     = 0x500;   // core PLL
static constexpr uint32_t MPLL      = 0x504;   // memory PLL
static constexpr uint32_t VPLL      = 0x508;   // video PLL
static constexpr uint32_t PLL_TEST  = 0x514;   // PLL test register
static constexpr uint32_t FP_DEBUG0 = 0x600;   // flat-panel debug 0
static constexpr uint32_t GENERAL_CTRL = 0x600; // general control
static constexpr uint32_t FP_TMDS   = 0x8C0;   // TMDS control
static constexpr uint32_t TV_SETUP  = 0x700;   // TV encoder setup
static constexpr uint32_t TV_VTOTAL = 0x720;   // TV vertical total lines
static constexpr uint32_t TV_VSKEW  = 0x724;   // TV vertical skew
static constexpr uint32_t TV_VSYNC_D = 0x728;  // TV vsync delay
} // namespace pramdac

// ========================== NV2A State =====================================

struct Nv2aState {
    // --- Per-block register arrays (indexed by block-relative offset / 4) ---
    static constexpr uint32_t PMC_COUNT     = 0x400  / 4;  // 256 slots
    static constexpr uint32_t PBUS_COUNT    = 0x400  / 4;
    static constexpr uint32_t PFIFO_COUNT   = 0x2000 / 4;  // 2048 slots (0x002000-0x003FFF)
    static constexpr uint32_t PVIDEO_COUNT  = 0xA00  / 4;  // covers up to 0x960
    static constexpr uint32_t PTIMER_COUNT  = 0x800  / 4;
    static constexpr uint32_t PFB_COUNT     = 0x600  / 4;  // covers tile regs at 0x240+
    static constexpr uint32_t PGRAPH_COUNT  = 0x2000 / 4;  // covers tile regs at 0x900+
    static constexpr uint32_t PCRTC_COUNT   = 0x1000 / 4;
    static constexpr uint32_t PRAMDAC_COUNT = 0x1000 / 4;

    uint32_t pmc_regs[PMC_COUNT]         = {};
    uint32_t pbus_regs[PBUS_COUNT]       = {};
    uint32_t pfifo_regs[PFIFO_COUNT]     = {};
    uint32_t pvideo_regs[PVIDEO_COUNT]   = {};
    uint32_t ptimer_regs[PTIMER_COUNT]   = {};
    uint32_t pfb_regs[PFB_COUNT]         = {};
    uint32_t pgraph_regs[PGRAPH_COUNT]   = {};
    uint32_t pcrtc_regs[PCRTC_COUNT]     = {};
    uint32_t pramdac_regs[PRAMDAC_COUNT] = {};

    // PRAMIN: Private Raster Memory (GPU instance memory).
    // Mapped at NV2A_BASE + 0x700000 (1 MB). Contains RAMHT, RAMFC, RAMRO,
    // and GPU object instances used by PFIFO and PGRAPH.
    //
    // On real Xbox, PRAMIN maps to the GPU instance memory region of physical
    // RAM (returned by MmClaimGpuInstanceMemory). We support this by letting
    // pramin_ram/pramin_ram_base redirect PRAMIN accesses to guest RAM.
    static constexpr uint32_t PRAMIN_SIZE = 1024 * 1024;  // 1 MB
    uint8_t pramin[PRAMIN_SIZE] = {};

    // Guest RAM backing for PRAMIN. When set, PRAMIN accesses go to
    // guest RAM at pramin_ram_base instead of the internal pramin[] array.
    uint8_t* pramin_ram      = nullptr;   // pointer to guest RAM
    uint32_t pramin_ram_base = 0;         // guest PA of GPU instance memory
    uint32_t pramin_ram_size = 0;         // size of GPU instance memory

    // PTIMER: free-running nanosecond counter, from the host clock (as in
    // xemu): time since the NV2A was created, plus an offset set by guest
    // writes to TIME_0/TIME_1.
    std::chrono::steady_clock::time_point ptimer_epoch = std::chrono::steady_clock::now();
    int64_t ptimer_offset = 0;
    uint64_t ptimer_ns() const {
        const auto elapsed = std::chrono::steady_clock::now() - ptimer_epoch;
        return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count() + ptimer_offset);
    }
    void set_ptimer_ns(uint64_t ns) { ptimer_offset += int64_t(ns) - int64_t(ptimer_ns()); }

    // PBUS PCI config space mirror (offsets 0x800-0x8FF within PBUS block).
    // On real NV2A, PBUS[0x800+reg] mirrors the GPU's own PCI config space.
    uint8_t pbus_pci_mirror[256] = {};

    // Pointer to PGRAPH state shadow (set by xbox_setup, used for diag reads).
    struct PgraphState;  // forward decl — full definition in pgraph.hpp
    void* pgraph_ptr = nullptr;

    // PCRTC vblank
    uint32_t vblank_counter = 0;
    static constexpr uint32_t VBLANK_PERIOD = 600;  // ticks between vblanks (~1ms at tick_period=1024)

    // Captured initial DMA_GET at the moment DMA push is first enabled.
    // Used by the GPU compute shader to know where to start parsing.


    // GPU method handler — called for each (subchannel, method, data) tuple.
    using MethodHandler = void(*)(void* user, uint32_t subchannel,
                                  uint32_t method, uint32_t data);
    MethodHandler method_handler = nullptr;
    void*         method_user    = nullptr;

    // FIFO thread notification — called when DMA_PUT or enable registers
    // are written so the NV2A processing thread can wake up.
    using FifoNotify = void(*)(void* user);
    FifoNotify fifo_notify      = nullptr;
    void*      fifo_notify_user = nullptr;

    // IRQ callback — called by nv2a_update_irq() to assert/deassert PCI INTA#.
    // On Xbox, NV2A PCI INTA# is routed to PIC IRQ 3.
    using IrqCallback = void(*)(void* user, bool level);
    IrqCallback irq_callback = nullptr;
    void*       irq_user     = nullptr;

    // Diagnostic counters for PFIFO activity.
    uint32_t diag_methods  = 0;
    uint32_t diag_dwords   = 0;
    uint32_t diag_jumps    = 0;
    uint32_t diag_calls    = 0;

    // tick_fifo's own GET position (independent of GPU shader GET)
    uint32_t fifo_get      = 0;
    bool     fifo_get_valid = false;
    uint32_t gpu_shader_get = 0;  // GPU compute shader's DMA_GET position

    // Per-subchannel notifier DMA context instance (for NOTIFY handling).
    uint32_t notifier_ctx[8] = {};

    Nv2aState() {
        pmc_regs[pmc::BOOT_0 / 4]             = pmc::NV2A_CHIP_ID;
        pmc_regs[0x044 / 4]                   = pmc::NV2A_CHIP_ID; // BOOT_42 mirror
        pmc_regs[pmc::ENABLE / 4]             = 0xFFFFFFFF;  // all subsystems enabled
        pbus_regs[pbus::FBIO_RAM / 4]         = pbus::FBIO_DDR_SDRAM;
        ptimer_regs[ptimer::NUM / 4]           = 1;
        ptimer_regs[ptimer::DEN / 4]           = 1;
        pfb_regs[pfb::CFG0 / 4]               = pfb::CFG0_64MB;
        pfifo_regs[pfifo::CACHE1_STATUS / 4]   = pfifo::STATUS_IDLE;
        pfifo_regs[pfifo::RUNOUT_STATUS / 4]   = pfifo::STATUS_IDLE;
        // PGRAPH: FIFO access enabled (bit 0=1) — PGRAPH accepts methods.
        pgraph_regs[pgraph_ctl::FIFO / 4]      = 1;
        // PGRAPH: STATUS = 0 means idle (all bits indicate busy units).
        pramdac_regs[pramdac::NVPLL / 4]       = 0x00011C01;
        pramdac_regs[pramdac::MPLL / 4]        = 0x00011801;
        pramdac_regs[pramdac::VPLL / 4]        = 0x00031801;

        // PBUS PCI config space mirror — mirrors NV2A's own PCI config.
        // NV2A = bus 0, dev 2, fn 0:
        //   Vendor 0x10DE, Device 0x02A0, Class 03/00/00, Rev A1.
        //   BAR0 = 0xFD000000 (NV2A MMIO).
        auto pci_w16 = [&](uint8_t off, uint16_t v) { memcpy(pbus_pci_mirror + off, &v, 2); };
        auto pci_w32 = [&](uint8_t off, uint32_t v) { memcpy(pbus_pci_mirror + off, &v, 4); };
        pci_w16(0x00, 0x10DE);         // Vendor ID
        pci_w16(0x02, 0x02A0);         // Device ID
        pci_w16(0x04, 0x0007);         // Command: I/O, Mem, BusMaster
        pci_w16(0x06, 0x00B0);         // Status: cap list, 66MHz, fast B2B
        pbus_pci_mirror[0x08] = 0xA1;  // Revision
        pbus_pci_mirror[0x09] = 0x00;  // Prog IF
        pbus_pci_mirror[0x0A] = 0x00;  // Subclass
        pbus_pci_mirror[0x0B] = 0x03;  // Class (VGA)
        pbus_pci_mirror[0x0E] = 0x00;  // Header type 0
        pci_w32(0x10, 0xFD000000);     // BAR0 (NV2A MMIO, memory)
        pci_w32(0x14, 0xF0000000);     // BAR1 (FB aperture, prefetchable)
        pbus_pci_mirror[0x3C] = 3;     // Interrupt line (IRQ 3)
        pbus_pci_mirror[0x3D] = 1;     // Interrupt pin (INTA#)
    }

    void tick_timer() {
        // Check PTIMER alarm: if alarm is set and time >= alarm, set INTR bit 0.
        uint32_t alarm_lo = ptimer_regs[ptimer::ALARM_0 / 4];
        if (alarm_lo != 0) {
            uint32_t time_lo = (uint32_t)(ptimer_ns() & 0xFFFFFFE0u);
            if (time_lo >= alarm_lo)
                ptimer_regs[ptimer::INTR / 4] |= 1;
        }
        if (++vblank_counter >= VBLANK_PERIOD) {
            vblank_counter = 0;
            if ((pcrtc_regs[pcrtc::INTR_EN / 4] & 1) && !(pcrtc_regs[pcrtc::INTR / 4] & 1)) {
                pcrtc_regs[pcrtc::INTR / 4] |= 1;
            }
        }
        update_irq();
    }

    // Aggregate sub-block interrupts into PMC_INTR_0 and assert/deassert
    // PCI INTA# (PIC IRQ 3). Mirrors xemu's nv2a_update_irq().
    void update_irq() {
        uint32_t& pending = pmc_regs[pmc::INTR_0 / 4];

        // PFIFO
        if (pfifo_regs[pfifo::INTR / 4] & pfifo_regs[pfifo::INTR_EN / 4])
            pending |= pmc::INTR_PFIFO;
        else
            pending &= ~pmc::INTR_PFIFO;

        // PCRTC
        if (pcrtc_regs[pcrtc::INTR / 4] & pcrtc_regs[pcrtc::INTR_EN / 4])
            pending |= pmc::INTR_PCRTC;
        else
            pending &= ~pmc::INTR_PCRTC;

        // PTIMER
        if (ptimer_regs[ptimer::INTR / 4] & ptimer_regs[ptimer::INTR_EN / 4])
            pending |= pmc::INTR_PTIMER;
        else
            pending &= ~pmc::INTR_PTIMER;

        // PVIDEO
        if (pvideo_regs[pvideo::INTR / 4] & pvideo_regs[pvideo::INTR_EN / 4])
            pending |= pmc::INTR_PVIDEO;
        else
            pending &= ~pmc::INTR_PVIDEO;

        // PBUS
        if (pbus_regs[pbus::INTR / 4] & pbus_regs[pbus::INTR_EN / 4])
            pending |= pmc::INTR_PBUS;
        else
            pending &= ~pmc::INTR_PBUS;

        // Assert/deassert PCI INTA# (routed to PIC IRQ 3 on Xbox).
        // PMC_INTR_EN bit 0 is a global master enable (not per-bit mask).
        if (irq_callback) {
            bool level = (pending != 0) && (pmc_regs[pmc::INTR_EN / 4] & 1);
            irq_callback(irq_user, level);
        }

        // Sync key registers to fastmem-committed NV2A memory so direct
        // reads from JIT code see correct values (no VEH dispatch needed).
        if (fastmem_nv2a) {
            memcpy(fastmem_nv2a + 0x000100, &pending, 4);  // PMC_INTR_0
            memcpy(fastmem_nv2a + 0x600100, &pcrtc_regs[pcrtc::INTR / 4], 4);
            memcpy(fastmem_nv2a + 0x600140, &pcrtc_regs[pcrtc::INTR_EN / 4], 4);
        }
    }

    // Pointer to NV2A register memory in the fastmem window (if committed).
    // Set by the emulator after init. NULL if not using fastmem NV2A.
    uint8_t* fastmem_nv2a = nullptr;

    // ---------------------------------------------------------------
    // PFIFO DMA pusher
    // ---------------------------------------------------------------
    // Budget per tick — generous since we only advance GET, no method dispatch.
    static constexpr uint32_t MAX_DWORDS_PER_TICK = 256 * 1024;

    // Resolve the DMA context object from PRAMIN to get the push buffer
    // physical base address.  DMA_GET/DMA_PUT are byte offsets relative
    // to this base.
    uint32_t resolve_dma_base() const {
        uint32_t inst_reg = pfifo_regs[pfifo::CACHE1_DMA_INSTANCE / 4];
        uint32_t inst_addr = (inst_reg & 0xFFFF) << 4;

        // Read 3 dwords from PRAMIN at inst_addr.
        // Try pramin_ram first (guest RAM backing), then internal pramin[].
        // If the pramin_ram read yields zeros (common when DMA objects were
        // written before MmClaimGpuInstanceMemory configured pramin_ram),
        // fall back to the internal pramin[] array.
        uint32_t flags = 0, limit = 0, frame = 0;
        if (pramin_ram && inst_addr + 12 <= pramin_ram_size) {
            memcpy(&flags, pramin_ram + pramin_ram_base + inst_addr, 4);
            memcpy(&limit, pramin_ram + pramin_ram_base + inst_addr + 4, 4);
            memcpy(&frame, pramin_ram + pramin_ram_base + inst_addr + 8, 4);
        }
        // Fallback: read from internal pramin[] if primary read got zeros.
        if (flags == 0 && frame == 0 && inst_addr + 12 <= PRAMIN_SIZE) {
            memcpy(&flags, pramin + inst_addr, 4);
            memcpy(&limit, pramin + inst_addr + 4, 4);
            memcpy(&frame, pramin + inst_addr + 8, 4);
        }

        // NV_DMA_ADDRESS: standard NV2A format (matches xemu).
        // frame[31:12] provides bits [31:12], flags[31:20] provides bits [11:0].
        uint32_t base = (frame & 0xFFFFF000u) | ((flags >> 20) & 0xFFF);
        return base & 0x07FFFFFFu;  // mask to 128 MB
    }

    void tick_fifo(const uint8_t* ram, uint32_t ram_size_bytes) {
        auto& dma_push = pfifo_regs[pfifo::CACHE1_DMA_PUSH / 4];
        auto& push0    = pfifo_regs[pfifo::CACHE1_PUSH0 / 4];
        auto& dma_get  = pfifo_regs[pfifo::CACHE1_DMA_GET / 4];
        auto& dma_put  = pfifo_regs[pfifo::CACHE1_DMA_PUT / 4];
        auto& status   = pfifo_regs[pfifo::CACHE1_STATUS / 4];
        auto& subr     = pfifo_regs[pfifo::CACHE1_DMA_SUBROUTINE / 4];

        if (!(dma_push & pfifo::DMA_PUSH_ENABLE)) return;
        if (!(push0 & 1)) return;
        // Initialize fifo_get from dma_get once push is first enabled with data
        if (!fifo_get_valid && dma_put != 0) {
            fifo_get = dma_get;
            fifo_get_valid = true;
        }
        if (!fifo_get_valid) return;
        if (fifo_get == dma_put) { status = pfifo::STATUS_IDLE; return; }
        status = 0;

        uint32_t dma_base = resolve_dma_base();
        uint32_t get = fifo_get;
        uint32_t put = dma_put;
        uint32_t consumed = 0;

        while (get != put && consumed < MAX_DWORDS_PER_TICK) {
            uint32_t phys = dma_base + get;
            if (phys >= ram_size_bytes || phys + 4 > ram_size_bytes) break;

            uint32_t hdr;
            memcpy(&hdr, ram + phys, 4);
            get += 4;
            consumed++;

            if (hdr == 0) continue;  // NOP

            // OLD_JUMP: bits[31:29]=001, bits[1:0]=00
            if ((hdr & 0xE0000003u) == 0x20000000u) {
                uint32_t target = hdr & 0x1FFFFFFFu;
                get = target;
                diag_jumps++;
                continue;
            }

            // JUMP (new style): bits[1:0]=01
            if ((hdr & 3) == 1) {
                uint32_t target = hdr & 0xFFFFFFFCu;
                get = target;
                diag_jumps++;
                continue;
            }

            // CALL: bits[1:0]=10
            if ((hdr & 3) == 2) {
                if (!(subr & 1)) {
                    subr = (get & 0x1FFFFFFC) | 1;
                    get = hdr & 0xFFFFFFFCu;
                    diag_calls++;
                }
                continue;
            }

            if (hdr == 0x00020000u) {
                // RETURN: restore GET from saved address.
                if (subr & 1) {
                    get = subr & 0x1FFFFFFC;
                    subr = 0;
                }
                continue;
            }

            // Method commands — advance GET past data dwords.
            // Intercept key methods (SET_REFERENCE) for synchronization.
            // Increasing: (hdr & 0xE0030003) == 0
            // Non-increasing: (hdr & 0xE0030003) == 0x40000000
            uint32_t masked = hdr & 0xE0030003u;
            if (masked == 0 || masked == 0x40000000u) {
                uint32_t count  = (hdr >> 18) & 0x7FF;
                uint32_t method = (hdr >> 2) & 0x7FF;  // method offset / 4
                uint32_t subchan = (hdr >> 13) & 0x7;
                uint32_t skip   = count * 4;
                if (dma_base + get + skip > ram_size_bytes) break;

                // Diagnostic: log first N unique methods seen
                {
                    static uint32_t seen_methods[64] = {};
                    static int seen_count = 0;
                    if (seen_count < 64) {
                        bool found = false;
                        for (int i = 0; i < seen_count; ++i)
                            if (seen_methods[i] == method) { found = true; break; }
                        if (!found) {
                            seen_methods[seen_count++] = method;
                            fprintf(stderr, "[diag] method=0x%03X (off=0x%04X) subchan=%u count=%u\n",
                                    method, method*4, subchan, count);
                        }
                    }
                }

                // SET_REFERENCE (method 0x0050, i.e. method>>2 = 0x14)
                // Updates CACHE1_REF so CPU fence polls succeed.
                if (method == 0x14 && count >= 1) {
                    uint32_t ref_val;
                    memcpy(&ref_val, ram + dma_base + get, 4);
                    pfifo_regs[pfifo::CACHE1_REF / 4] = ref_val;
                }

                // NV097_SET_REFERENCE (method 0x1D70, method>>2 = 0x75C)
                // Updates PGRAPH REF_CNT register at NV2A offset 0x400B10.
                // Does NOT update PFIFO CACHE1_REF (that's only method 0x14).
                if (method == 0x75C && count >= 1) {
                    uint32_t ref_val;
                    memcpy(&ref_val, ram + dma_base + get, 4);
                    pgraph_regs[0xB10 / 4] = ref_val;
                    // Stop after writing fence so game can poll before next epoch
                    get += skip;
                    consumed += count;
                    goto fifo_done;
                }

                // SET_CONTEXT_DMA_NOTIFIES (method 0x0180, method>>2 = 0x60)
                // Track notifier DMA context per subchannel.
                if (method == 0x60 && count >= 1) {
                    uint32_t ctx_inst;
                    memcpy(&ctx_inst, ram + dma_base + get, 4);
                    notifier_ctx[subchan] = ctx_inst;
                }

                // NOTIFY (method 0x0104, method>>2 = 0x41)
                // Write completion status to notifier area in RAM.
                if (method == 0x41 && count >= 1) {
                    uint32_t notify_type = 0;
                    memcpy(&notify_type, ram + dma_base + get, 4);
                    uint32_t inst = notifier_ctx[subchan];
                    if (inst != 0) {
                        // Resolve DMA object from PRAMIN
                        uint32_t inst_off = inst << 4;
                        uint32_t n_flags = 0, n_frame = 0;
                        if (pramin_ram && inst_off + 12 <= pramin_ram_size) {
                            memcpy(&n_flags, pramin_ram + pramin_ram_base + inst_off, 4);
                            memcpy(&n_frame, pramin_ram + pramin_ram_base + inst_off + 8, 4);
                        }
                        if (n_flags == 0 && n_frame == 0 && inst_off + 12 <= PRAMIN_SIZE) {
                            memcpy(&n_flags, pramin + inst_off, 4);
                            memcpy(&n_frame, pramin + inst_off + 8, 4);
                        }
                        uint32_t notif_base = (n_frame & 0xFFFFF000u) | ((n_flags >> 20) & 0xFFF);
                        notif_base &= 0x07FFFFFFu;
                        uint32_t entry_off = notif_base + notify_type * 16;
                        if (entry_off + 16 <= ram_size_bytes) {
                            // Write status=0 (completed) at DW3 (offset+12)
                            uint32_t zero = 0;
                            memcpy(const_cast<uint8_t*>(ram) + entry_off + 12, &zero, 4);
                        }
                    }
                }

                // NV097_SET_SURFACE_COLOR_OFFSET (method 0x0208, method>>2 = 0x82)
                if (method == 0x82 && count >= 1) {
                    uint32_t surf_off;
                    memcpy(&surf_off, ram + dma_base + get, 4);
                    pgraph_regs[0x208 / 4] = surf_off;  // surface color offset
                }
                // NV097_SET_SURFACE_PITCH (method 0x020C, method>>2 = 0x83)
                if (method == 0x83 && count >= 1) {
                    uint32_t pitch_val;
                    memcpy(&pitch_val, ram + dma_base + get, 4);
                    pgraph_regs[0x20C / 4] = pitch_val;
                }
                // NV097_SET_SURFACE_FORMAT (method 0x0200, method>>2 = 0x80)
                if (method == 0x80 && count >= 1) {
                    uint32_t fmt_val;
                    memcpy(&fmt_val, ram + dma_base + get, 4);
                    pgraph_regs[0x200 / 4] = fmt_val;
                }

                get += skip;
                consumed += count;
                diag_methods += count;
            }
            // else: unknown command, skip header only
        }
    fifo_done:
        diag_dwords += consumed;
        fifo_get = get;
        fifo_get_valid = true;
        // Update CACHE1_DMA_GET register to reflect processed position.
        pfifo_regs[pfifo::CACHE1_DMA_GET / 4] = get;
        // Write GET back to RAMFC in guest RAM (real HW DMA pusher does this).
        if (pramin_ram) {
            uint32_t ramfc_reg = pfifo_regs[0x0214 / 4];
            uint32_t ramfc_base = ((ramfc_reg >> 12) & 0x1FFF) << 4;
            uint32_t channel = pfifo_regs[pfifo::CACHE1_PUSH1 / 4] & 0x1F;
            uint32_t ctx_off = ramfc_base + channel * 64;
            uint32_t ram_addr = pramin_ram_base + ctx_off + 4; // +4 = GET offset in RAMFC entry
            if (ram_addr + 4 <= pramin_ram_base + pramin_ram_size) {
                memcpy(pramin_ram + ram_addr, &get, 4);
            }
        }
        if (get == put)
            status = pfifo::STATUS_IDLE;
    }
};

// ========================== MMIO Handlers ==================================

static uint32_t nv2a_read(uint32_t pa, unsigned /*size*/, void* user) {
    auto* nv = static_cast<Nv2aState*>(user);
    uint32_t off = pa - NV2A_BASE;

    // --- PMC (0x000000) ---
    if (off < 0x001000) {
        // PMC_INTR_0 is maintained by update_irq(), read directly.
        if (off / 4 < Nv2aState::PMC_COUNT) return nv->pmc_regs[off / 4];
        return 0;
    }
    // --- PBUS (0x001000) ---
    if (off < 0x002000) {
        uint32_t r = off - 0x001000;
        // PCI config space mirror at PBUS offsets 0x800-0x8FF.
        if (r >= 0x800 && r < 0x900) {
            uint32_t v;
            memcpy(&v, nv->pbus_pci_mirror + (r - 0x800), 4);
            return v;
        }
        if (r / 4 < Nv2aState::PBUS_COUNT) return nv->pbus_regs[r / 4];
        return 0;
    }
    // --- PFIFO (0x002000) ---
    if (off < 0x004000) {
        uint32_t r = off - 0x002000;
        // DMA_STATE is computed: busy if push enabled and GET != PUT.
        if (r == pfifo::CACHE1_DMA_STATE) {
            bool busy = (nv->pfifo_regs[pfifo::CACHE1_DMA_PUSH / 4] & pfifo::DMA_PUSH_ENABLE) &&
                        (nv->pfifo_regs[pfifo::CACHE1_DMA_GET / 4] !=
                         nv->pfifo_regs[pfifo::CACHE1_DMA_PUT / 4]);
            return busy ? 1u : 0u;
        }
        // Emulator extension (not on hardware; PFIFO 0x1F00-0x1F0C is unused):
        // DMA pusher statistics for tests.
        if (r == 0x1F00) return nv->diag_methods;
        if (r == 0x1F04) return nv->diag_dwords;
        if (r == 0x1F08) return nv->diag_jumps;
        if (r == 0x1F0C) return nv->diag_calls;
        if (r / 4 < Nv2aState::PFIFO_COUNT) return nv->pfifo_regs[r / 4];
        return 0;
    }
    // --- PVIDEO (0x008000) ---
    if (off >= 0x008000 && off < 0x009000) {
        uint32_t r = off - 0x008000;
        if (r / 4 < Nv2aState::PVIDEO_COUNT) return nv->pvideo_regs[r / 4];
        return 0;
    }
    // --- PTIMER (0x009000) ---
    if (off >= 0x009000 && off < 0x00A000) {
        uint32_t r = off - 0x009000;
        if (r == ptimer::TIME_0) return (uint32_t)(nv->ptimer_ns() & 0xFFFFFFE0u);
        if (r == ptimer::TIME_1) return (uint32_t)(nv->ptimer_ns() >> 32) & 0x1FFFFFFFu;
        if (r / 4 < Nv2aState::PTIMER_COUNT) return nv->ptimer_regs[r / 4];
        return 0;
    }
    // --- PFB (0x100000) ---
    if (off >= 0x100000 && off < 0x101000) {
        uint32_t r = off - 0x100000;
        if (r / 4 < Nv2aState::PFB_COUNT) {
            uint32_t val = nv->pfb_regs[r / 4];
            // Status registers (0x400+): auto-clear busy/pending bits.
            // On real NV2A, these clear within a few cycles after being set.
            if (r >= 0x400) val &= ~0x00010000u;
            return val;
        }
        return 0;
    }
    // --- PGRAPH control (0x400000) ---
    if (off >= 0x400000 && off < 0x402000) {
        uint32_t r = off - 0x400000;
        if (r / 4 < Nv2aState::PGRAPH_COUNT) return nv->pgraph_regs[r / 4];
        return 0;
    }
    // --- PCRTC (0x600000) ---
    if (off >= 0x600000 && off < 0x601000) {
        uint32_t r = off - 0x600000;
        // RASTER: current scanline (computed from vblank_counter).
        // NTSC: 525 lines total, 480 visible. Map counter to scanline.
        if (r == pcrtc::RASTER) {
            uint32_t line = (nv->vblank_counter * pcrtc::NTSC_TOTAL_LINES) / Nv2aState::VBLANK_PERIOD;
            return line;
        }
        if (r / 4 < Nv2aState::PCRTC_COUNT) return nv->pcrtc_regs[r / 4];
        return 0;
    }
    // --- PRAMDAC (0x680000) ---
    if (off >= 0x680000 && off < 0x681000) {
        uint32_t r = off - 0x680000;
        if (r == pramdac::FP_DEBUG0) return 0x00000101;  // hardwired
        if (r / 4 < Nv2aState::PRAMDAC_COUNT) return nv->pramdac_regs[r / 4];
        return 0;
    }
    // --- PRAMIN (0x700000) ---
    if (off >= 0x700000 && off < 0x800000) {
        uint32_t r = off - 0x700000;
        // If guest RAM backing is set, redirect to GPU instance memory in RAM.
        if (nv->pramin_ram && r + 4 <= nv->pramin_ram_size) {
            uint32_t v;
            memcpy(&v, nv->pramin_ram + nv->pramin_ram_base + r, 4);
            return v;
        }
        if (r + 3 < Nv2aState::PRAMIN_SIZE) {
            uint32_t v;
            memcpy(&v, nv->pramin + r, 4);
            return v;
        }
        return 0;
    }
    // --- USER (0x800000): GPU channel control area ---
    // Each channel is 64KB. Xbox uses channel 0.
    // Register 0x40 = DMA_PUT, 0x44 = DMA_GET, 0x48 = REF (mirrors PFIFO CACHE1).
    if (off >= 0x800000) {
        uint32_t chan_off = off & 0xFFFF;
        if (chan_off == 0x44) {
            // Return the furthest GET position between tick_fifo and GPU shader
            uint32_t fg = nv->fifo_get_valid ? nv->fifo_get : nv->pfifo_regs[pfifo::CACHE1_DMA_PUT / 4];
            uint32_t sg = nv->gpu_shader_get;
            uint32_t result = (sg > fg) ? sg : fg;
            return result;
        }
        if (chan_off == 0x40)
            return nv->pfifo_regs[pfifo::CACHE1_DMA_PUT / 4];
        if (chan_off == 0x48)
            return nv->pfifo_regs[pfifo::CACHE1_REF / 4];
        static int user_diag = 0;
        if (user_diag < 5) { user_diag++; fprintf(stderr, "[diag] USER read: chan_off=0x%X\n", chan_off); }
        return 0;
    }

    return 0;
}

static void nv2a_write(uint32_t pa, uint32_t val, unsigned /*size*/, void* user) {
    auto* nv = static_cast<Nv2aState*>(user);
    uint32_t off = pa - NV2A_BASE;



    // --- PMC (0x000000) ---
    if (off < 0x001000) {
        if (off == pmc::INTR_0) {
            // W1C: clear bits written as 1.
            nv->pmc_regs[off / 4] &= ~val;
            nv->update_irq();
            return;
        }
        if (off / 4 < Nv2aState::PMC_COUNT) nv->pmc_regs[off / 4] = val;
        if (off == pmc::INTR_EN) nv->update_irq();
        return;
    }
    // --- PBUS (0x001000) ---
    if (off < 0x002000) {
        uint32_t r = off - 0x001000;
        if (r == pbus::INTR) { nv->pbus_regs[r / 4] &= ~val; nv->update_irq(); return; }
        // PCI config space mirror at PBUS offsets 0x800-0x8FF.
        if (r >= 0x800 && r < 0x900) {
            memcpy(nv->pbus_pci_mirror + (r - 0x800), &val, 4);
            return;
        }
        if (r / 4 < Nv2aState::PBUS_COUNT) nv->pbus_regs[r / 4] = val;
        return;
    }
    // --- PFIFO (0x002000) ---
    if (off < 0x004000) {
        uint32_t r = off - 0x002000;
        // W1C interrupt status
        if (r == pfifo::INTR) {
            nv->pfifo_regs[r / 4] &= ~val;
            nv->update_irq();
            return;
        }
        // Store register first
        if (r / 4 < Nv2aState::PFIFO_COUNT) nv->pfifo_regs[r / 4] = val;
        if (r == pfifo::INTR_EN) nv->update_irq();

        // DMA_GET is the pusher's position: a write moves it.
        if (r == pfifo::CACHE1_DMA_GET) {
            nv->fifo_get = val;
            nv->fifo_get_valid = true;
        }
        // Diagnostic: DMA_GET writes
        if (r == pfifo::CACHE1_DMA_GET) {
            static int get_diag = 0;
            if (get_diag < 10) { get_diag++; fprintf(stderr, "[diag] PFIFO DMA_GET write: val=0x%X (count=%d)\n", val, get_diag); }
        }

        // When DMA_PUT is written directly (Xbox D3D uses PFIFO CACHE1_DMA_PUT
        // at 0xFD003240 rather than USER channel PUT at 0xFD800040), ensure push
        // is enabled. Do NOT seed GET — the kernel sets GET via RAMFC context.
        if (r == pfifo::CACHE1_DMA_PUT) {
            static int put_diag_count = 0;
            if (put_diag_count < 10) { put_diag_count++; fprintf(stderr, "[diag] PFIFO DMA_PUT write: val=0x%X (count=%d)\n", val, put_diag_count); }
            nv->pfifo_regs[pfifo::CACHE1_DMA_PUSH / 4] |= pfifo::DMA_PUSH_ENABLE;
            nv->pfifo_regs[pfifo::CACHE1_PUSH0 / 4] |= 1;
        }

        // When CACHE1_PUSH1 is written (channel select), load DMA_PUT/DMA_GET
        // from the channel's RAMFC context in PRAMIN.  Enabling PUSH0 loads
        // it too, but only while CACHE1 holds no pointers: hardware does not
        // reload the context there, and pointers written directly to
        // CACHE1_DMA_PUT/GET must survive.
        const bool cache1_empty = nv->pfifo_regs[pfifo::CACHE1_DMA_PUT / 4] == 0 &&
                                  nv->pfifo_regs[pfifo::CACHE1_DMA_GET / 4] == 0;
        if (r == pfifo::CACHE1_PUSH1 || (r == pfifo::CACHE1_PUSH0 && (val & 1) && cache1_empty)) {
            // Read RAMFC base from NV_PFIFO_RAMFC register.
            // bits[24:12] = PRAMIN base address >> 4 (in 16-byte units on NV2A)
            uint32_t ramfc_reg = nv->pfifo_regs[0x0214 / 4]; // PFIFO offset 0x0214
            uint32_t ramfc_base = ((ramfc_reg >> 12) & 0x1FFF) << 4;  // byte offset in PRAMIN
            uint32_t channel = nv->pfifo_regs[pfifo::CACHE1_PUSH1 / 4] & 0x1F;
            // NV2A: 64 bytes per channel context in RAMFC
            uint32_t ctx_off = ramfc_base + channel * 64;
            // Try reading from pramin_ram first, then internal pramin[].
            uint32_t put = 0, get = 0;
            if (nv->pramin_ram) {
                uint32_t ram_addr = nv->pramin_ram_base + ctx_off;
                if (ram_addr + 64 <= nv->pramin_ram_base + nv->pramin_ram_size) {
                    memcpy(&put, nv->pramin_ram + ram_addr + 0, 4);
                    memcpy(&get, nv->pramin_ram + ram_addr + 4, 4);
                }
                fprintf(stderr, "[diag] RAMFC load: pramin_ram=%p base=0x%X ctx_off=0x%X ram_addr=0x%X -> PUT=0x%X GET=0x%X\n",
                    (void*)nv->pramin_ram, nv->pramin_ram_base, ctx_off, ram_addr, put, get);
            } else {
                fprintf(stderr, "[diag] RAMFC load: pramin_ram=NULL, using internal pramin[]\n");
            }
            if (put == 0 && get == 0 && ctx_off + 64 <= Nv2aState::PRAMIN_SIZE) {
                memcpy(&put, nv->pramin + ctx_off + 0, 4);
                memcpy(&get, nv->pramin + ctx_off + 4, 4);
                fprintf(stderr, "[diag] RAMFC fallback: pramin[0x%X] -> PUT=0x%X GET=0x%X\n", ctx_off, put, get);
            }

            if (put != 0 || get != 0) {
                nv->pfifo_regs[pfifo::CACHE1_DMA_PUT / 4] = put;
                nv->pfifo_regs[pfifo::CACHE1_DMA_GET / 4] = get;
                // RAMFC context loaded — push is active.
                nv->pfifo_regs[pfifo::CACHE1_DMA_PUSH / 4] |= pfifo::DMA_PUSH_ENABLE;
                nv->pfifo_regs[pfifo::CACHE1_PUSH0 / 4] |= 1;
                fprintf(stderr, "[diag] RAMFC loaded: ch=%u PUT=0x%X GET=0x%X (ramfc_reg=0x%X ramfc_base=0x%X)\n",
                    channel, put, get, ramfc_reg, ramfc_base);
            }
        }

        bool notify = (r == pfifo::CACHE1_DMA_PUT  ||
                       r == pfifo::CACHE1_PUSH0     ||
                       r == pfifo::CACHE1_DMA_PUSH  ||
                       r == pfifo::CACHE1_DMA_GET);


        if (notify && nv->fifo_notify)
            nv->fifo_notify(nv->fifo_notify_user);
        return;
    }
    // --- PVIDEO (0x008000) ---
    if (off >= 0x008000 && off < 0x009000) {
        uint32_t r = off - 0x008000;
        if (r == pvideo::INTR) { nv->pvideo_regs[r / 4] &= ~val; nv->update_irq(); return; }
        if (r / 4 < Nv2aState::PVIDEO_COUNT) nv->pvideo_regs[r / 4] = val;
        if (r == pvideo::INTR_EN) nv->update_irq();
        return;
    }
    // --- PTIMER (0x009000) ---
    if (off >= 0x009000 && off < 0x00A000) {
        uint32_t r = off - 0x009000;
        if (r == ptimer::INTR) { nv->ptimer_regs[r / 4] &= ~val; nv->update_irq(); return; }
        if (r == ptimer::TIME_0) {
            nv->set_ptimer_ns((nv->ptimer_ns() & ~0xFFFFFFFFull) | (val & 0xFFFFFFE0u));
            return;
        }
        if (r == ptimer::TIME_1) {
            nv->set_ptimer_ns((nv->ptimer_ns() & 0xFFFFFFFFull) | (uint64_t(val & 0x1FFFFFFFu) << 32));
            return;
        }
        if (r / 4 < Nv2aState::PTIMER_COUNT) nv->ptimer_regs[r / 4] = val;
        if (r == ptimer::INTR_EN) nv->update_irq();
        return;
    }
    // --- PFB (0x100000) ---
    if (off >= 0x100000 && off < 0x101000) {
        uint32_t r = off - 0x100000;
        if (r / 4 < Nv2aState::PFB_COUNT) nv->pfb_regs[r / 4] = val;
        return;
    }
    // --- PGRAPH control (0x400000) ---
    if (off >= 0x400000 && off < 0x402000) {
        uint32_t r = off - 0x400000;
        if (r == pgraph_ctl::INTR) { nv->pgraph_regs[r / 4] &= ~val; nv->update_irq(); return; }
        // REF_CNT (0xB10) is read-only — only written via NV097_SET_REFERENCE method
        if (r == 0xB10) return;
        if (r / 4 < Nv2aState::PGRAPH_COUNT) nv->pgraph_regs[r / 4] = val;
        if (r == pgraph_ctl::INTR_EN) nv->update_irq();
        return;
    }
    // --- PCRTC (0x600000) ---
    if (off >= 0x600000 && off < 0x601000) {
        uint32_t r = off - 0x600000;
        if (r == pcrtc::INTR) { nv->pcrtc_regs[r / 4] &= ~val; nv->update_irq(); return; }
        if (r / 4 < Nv2aState::PCRTC_COUNT) nv->pcrtc_regs[r / 4] = val;
        if (r == pcrtc::START) {
            static int pcrtc_diag = 0;
            if (pcrtc_diag++ < 3)
                fprintf(stderr, "[diag] PCRTC_START write: 0x%X\n", val);
        }
        if (r == pcrtc::INTR_EN) nv->update_irq();
        return;
    }
    // --- PRAMDAC (0x680000) ---
    if (off >= 0x680000 && off < 0x681000) {
        uint32_t r = off - 0x680000;
        if (r / 4 < Nv2aState::PRAMDAC_COUNT) nv->pramdac_regs[r / 4] = val;
        return;
    }
    // --- PRAMIN (0x700000) ---
    if (off >= 0x700000 && off < 0x800000) {
        uint32_t r = off - 0x700000;
        if (nv->pramin_ram && r + 4 <= nv->pramin_ram_size) {
            memcpy(nv->pramin_ram + nv->pramin_ram_base + r, &val, 4);
            return;
        }
        if (r + 3 < Nv2aState::PRAMIN_SIZE)
            memcpy(nv->pramin + r, &val, 4);
        return;
    }
    // --- USER (0x800000): GPU channel control area ---
    if (off >= 0x800000) {
        uint32_t chan_off = off & 0xFFFF;
        if (chan_off == 0x40) {
            static int user_put_count = 0;
            if (user_put_count < 10) { user_put_count++; fprintf(stderr, "[diag] USER PUT write: val=0x%X (count=%d)\n", val, user_put_count); }
            // DMA_PUT: update PFIFO registers and ensure push is enabled.
            // Do NOT seed GET here — in nboxkrnl mode, the kernel initializes
            // GET=0 (via RAMFC) and fills the push buffer from 0..PUT.
            // Seeding GET=PUT would skip all initial commands.
            nv->pfifo_regs[pfifo::CACHE1_DMA_PUT / 4] = val;
            nv->pfifo_regs[pfifo::CACHE1_DMA_PUSH / 4] |= pfifo::DMA_PUSH_ENABLE;
            nv->pfifo_regs[pfifo::CACHE1_PUSH0 / 4] |= 1;
            if (nv->fifo_notify)
                nv->fifo_notify(nv->fifo_notify_user);
        }
        return;
    }
}

} // namespace xbox
