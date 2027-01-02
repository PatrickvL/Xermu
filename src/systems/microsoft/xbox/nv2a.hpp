#pragma once
// ---------------------------------------------------------------------------
// nv2a.hpp — NV2A GPU register file + PFIFO DMA pusher.
//
// Per-block flat register arrays indexed by block-relative offset / 4,
// matching the PGRAPH / APU pattern.  Named constants in per-block
// namespaces mirror NV2A register documentation.
// ---------------------------------------------------------------------------
#include "xbox_constants.hpp"
#include "device_clock.hpp"
#include "nv2a_s0_stats.hpp"
#include "cpu/log.hpp"
#include "gpu/nv2a_ramht.hpp"
#include "gpu/shaders/nv2a_regs.h"
#include <chrono>
#include <cstdint>
#include <cstring>
#include <numeric>
#include <cstdio>
#include <cstdlib>

namespace systems::inline microsoft::xbox {

// ===================== Per-Block Register Offset Constants ==================
// Offsets are relative to each block's base within the NV2A MMIO range.
// Block bases (from NV2A_BASE): PMC +0x000000, PBUS +0x001000,
// PFIFO +0x002000, PVIDEO +0x008000, PTIMER +0x009000, PFB +0x100000,
// PGRAPH +0x400000, PCRTC +0x600000, PRAMDAC +0x680000.

namespace pmc {
static constexpr uint32_t BOOT_0    = 0x000;   // chip ID (NV2A derivative)
static constexpr uint32_t BOOT_42   = 0x044;   // its mirror
static constexpr uint32_t INTR_0    = 0x100;   // master interrupt status (computed)
static constexpr uint32_t INTR_EN   = 0x140;   // master interrupt enable
static constexpr uint32_t ENABLE    = 0x200;   // subsystem enable
// PMC_ENABLE's writable bits (all else reads 0), and its value when a
// title starts: PTIMER, PFB and PCRTC on, PFIFO and PGRAPH off until D3D
// turns them on (Emusyne hardware research, raddad772: pmc_clear, inherit).
static constexpr uint32_t ENABLE_MASK   = 0x13111113;
static constexpr uint32_t ENABLE_LAUNCH = 0x01110000;
static constexpr uint32_t ENABLE_PFIFO  = 1u << 8;
static constexpr uint32_t ENABLE_PGRAPH = 1u << 12;

// BOOT_0: NV2A revision A3, as retail boards 1.0-1.4 read it (xboxdevwiki
// Xboxen Info; dumped on a 1.0 by ergo720 for nxbx).  The X-code table of the early BIOSes picks the core
// PLL by this low byte: A1 gets 191.67 MHz (NVPLL 0x00011701), others
// 233.33 MHz (0x00011C01), which pbkit (nxdk) requires.  XboxHardwareInfo's
// GpuRevision is this low byte: the board's (board_profiles.hpp, set by
// xbox_apply_board; 1.6 boards read D3).
static constexpr uint32_t NV2A_CHIP_ID     = 0x02A000A3;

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
// CACHE0 registers: a one-entry cache for injecting a method by hand.
static constexpr uint32_t CACHE0_PUSH0  = 0x1000;
static constexpr uint32_t CACHE0_PUSH1  = 0x1004;
static constexpr uint32_t CACHE0_PUT    = 0x1010;
static constexpr uint32_t CACHE0_STATUS = 0x1014;
static constexpr uint32_t CACHE0_PULL0  = 0x1050;
static constexpr uint32_t CACHE0_PULL1  = 0x1054;
static constexpr uint32_t CACHE0_HASH   = 0x1058;
static constexpr uint32_t CACHE0_GET    = 0x1070;
static constexpr uint32_t CACHE0_ENGINE = 0x1080;
static constexpr uint32_t CACHE0_ADDR   = 0x1100;
static constexpr uint32_t CACHE0_DATA   = 0x1104;
static constexpr uint32_t CACHE0_STATUS_EMPTY = 0x10, CACHE0_STATUS_FULL = 0x100;
// The bits a CACHE0 register holds (console readback after all ones,
// nxdk_low_level_nv2a_tests PR #25); every other register: all of them.
constexpr uint32_t cache0_writable(uint32_t r) {
    switch (r) {
        case CACHE0_PUSH0: case CACHE0_PULL0: return 0x1;
        case CACHE0_PUSH1:  return 0x1F;
        case CACHE0_PULL1:  return 0x3;
        case CACHE0_PUT: case CACHE0_GET: return 0x4;
        case CACHE0_STATUS: return 0;
        case CACHE0_HASH:   return 0x1FFFF;
        case CACHE0_ENGINE: return 0x33333333;
        case CACHE0_ADDR:   return 0xFFFC;
        default:            return 0xFFFFFFFF;
    }
}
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
static constexpr uint32_t CACHE1_DMA_DATA_SHADOW = 0x12AC;
// Base PFIFO registers
static constexpr uint32_t RAMHT         = 0x0210;
static constexpr uint32_t RAMFC         = 0x0214;
static constexpr uint32_t RAMRO         = 0x0218;
static constexpr uint32_t DMA           = 0x0508;

static constexpr uint32_t DELAY_0       = 0x0040;
static constexpr uint32_t DMA_TIMESLICE = 0x0044;
static constexpr uint32_t RUNOUT_PUT    = 0x0410;
static constexpr uint32_t RUNOUT_GET    = 0x0420;
static constexpr uint32_t SIZE          = 0x050C;
static constexpr uint32_t CACHE1_DMA_CTL = 0x1230;
// What these registers read once PMC_ENABLE has held PFIFO in reset (Emusyne
// hardware research, raddad772: pmc_clear, development kit).
struct RegValue { uint32_t reg, value; };
inline constexpr RegValue RESET_VALUES[] = {
    { RAMHT, 0x00000100 }, { RAMFC, 0x008A0110 }, { DELAY_0, 0 }, { DMA_TIMESLICE, 0x01000000 },
    { SIZE, 0 }, { RUNOUT_PUT, 0 }, { RUNOUT_GET, 0 }, { CACHE1_PUT, 0 }, { CACHE1_GET, 0 },
    { INTR_EN, 0 }, { MODE, 0 }, { DMA, 0 }, { CACHE1_PUSH1, 0 }, { CACHE1_DMA_PUT, 0 },
    { CACHE1_DMA_GET, 0 }, { CACHE1_DMA_INSTANCE, 0 }, { CACHE1_DMA_CTL, 0x80000000 },
    { CACHE1_DMA_STATE, 0 }, { CACHE1_ENGINE, 0 }, { CACHE1_DMA_FETCH, 0x00006078 },
    { CACHE1_DMA_PUSH, 0x00000100 }, { CACHE1_PULL0, 0 }, { CACHE1_PUSH0, 0 }, { CACHES, 0 },
};

// Status bits
static constexpr uint32_t STATUS_IDLE     = 0x10;    // CACHE1_STATUS / RUNOUT idle
static constexpr uint32_t DMA_PUSH_ENABLE = 0x01;    // CACHE1_DMA_PUSH enable bit
static constexpr uint32_t PUSH1_CHID = 0x1F;         // CACHE1_PUSH1 channel id
static constexpr uint32_t INTR_DMA_PUSHER = 0x1000;  // INTR / INTR_EN: DMA pusher error
static constexpr uint32_t DMA_STATE_ERROR = 0xE0000000;   // CACHE1_DMA_STATE [31:29]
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
static constexpr uint32_t COLOR_KEY = 0xB00;   // overlay colour key (X8R8G8B8)
} // namespace pvideo

namespace ptimer {
static constexpr uint32_t INTR     = 0x100;    // PTIMER interrupt status (W1C)
static constexpr uint32_t INTR_EN  = 0x140;    // PTIMER interrupt enable
static constexpr uint32_t NUM      = 0x200;    // numerator
static constexpr uint32_t DEN      = 0x210;    // denominator
static constexpr uint32_t TIME_0   = 0x400;    // low 32 bits of ns counter (computed)
static constexpr uint32_t TIME_1   = 0x410;    // high 24 bits of ns counter (computed)
static constexpr uint32_t ALARM_0  = 0x420;    // alarm low 32 bits (bits 4:0 read 0 once written)
static constexpr uint32_t ALARM_MASK = 0xFFFFFFE0u;
static constexpr uint32_t STANDARD_NUM = 0xDE86;   // 56966
static constexpr uint32_t STANDARD_DEN = 0x1DCD;   // 7629
// TIME advances 32 units per core clock tick scaled by DENOMINATOR / NUMERATOR (the model xemu uses:
// the core clock is 233333324 Hz); NUM 56966 / DEN 7629 give 1 unit per ns.
static constexpr uint64_t CORE_CLOCK_HZ = 233333324ull;
} // namespace ptimer

namespace pfb {
static constexpr uint32_t CFG0     = 0x200;    // framebuffer config (RAM size)
static constexpr uint32_t CFG0_64MB = 0x03070103;  // 64 MB RAM configuration
} // namespace pfb

namespace pgraph_ctl {
static constexpr uint32_t DEBUG_3    = 0x08C;
static constexpr uint32_t INTR       = 0x100;
static constexpr uint32_t NSOURCE    = 0x108;
static constexpr uint32_t INTR_EN    = 0x140;
static constexpr uint32_t CTX_CONTROL = 0x144;  // the channel PGRAPH holds (CHID_VALID) and its time slice
static constexpr uint32_t CTX_USER    = 0x148;  // that channel: CHID [28:24], CHANNEL_3D [0]
static constexpr uint32_t CTX_SWITCH1 = 0x14C;  // the current object: GRCLASS [7:0]
static constexpr uint32_t CTX_STATUS = 0x170;
static constexpr uint32_t STATUS     = 0x700;   // 0: idle, each bit a busy unit
static constexpr uint32_t TRAPPED_ADDR     = 0x704;
static constexpr uint32_t TRAPPED_DATA_LOW = 0x708;
static constexpr uint32_t SURFACE    = 0x710;   // flip counters: READ_3D [26:24], WRITE_3D [22:20], MODULO_3D [30:28]
static constexpr uint32_t INCREMENT  = 0x71C;   // bit 1: advance READ_3D
static constexpr uint32_t FIFO       = 0x720;
static constexpr uint32_t RDI_INDEX  = 0x750;   // select [24:16], dword address [12:2]
static constexpr uint32_t RDI_DATA   = 0x754;   // data port; every access advances the address by one dword
static constexpr uint32_t CTX_POINTER = 0x784;  // context instance (PRAMIN offset / 16) [15:0]
static constexpr uint32_t CTX_TRIGGER = 0x788;  // READ_IN / WRITE_OUT the context (nxdk: CTX_STATUS LOADED / UNLOADED)
static constexpr uint32_t DEBUG_7    = 0x880;   // WRITE_CHECK [11] (nv2a_regs.h)
// RDI selects the vertex constant memory answers (both are 192 vec4s, read and written as
// w, z, y, x per constant, i.e. address bits [1:0] = 3 - component).
static constexpr uint32_t RDI_SELECT_VTX_CONSTANTS0 = 0x17;   // the live constants (what vertex programs read)
static constexpr uint32_t RDI_SELECT_VTX_CONSTANTS1 = 0xCC;   // a second bank, loaded with a context
static constexpr uint32_t RDI_CONSTANT_DWORDS = 192 * 4;
// A channel context (PRAMIN): the vertex constants start at this byte offset, 4 dwords each in w, z, y, x order.
static constexpr uint32_t CTX_VSH_CONSTANTS = 0x231C;

static constexpr uint32_t INTR_ERROR = 1u << 20;
// A subchannel class no method handler knows: the Kelvin subchannels while
// the CPU has written CTX_SWITCH1 GRCLASS 0 (class 0 itself means "not
// known" to the parser and is handled as Kelvin).
static constexpr uint32_t CLASS_NONE = 0x100;
static constexpr uint32_t INCREMENT_READ_3D = 1u << 1;

// Kelvin methods whose value PGRAPH keeps in a register that the CPU reads
// (software method trap handlers): { method byte offset, register }.  D3D's
// Present passes the new framebuffer address through SET_ZSTENCIL_CLEAR_VALUE
// followed by a trapping NO_OPERATION; the handler reads
// NV_PGRAPH_ZSTENCILCLEARVALUE and writes PCRTC_START from it.
// (`shift`: the register holds the method's value shifted left by it.)
struct MethodMirror { uint32_t method, reg, shift = 0; };
inline constexpr MethodMirror METHOD_MIRRORS[] = {
    { NV097_SET_ZSTENCIL_CLEAR_VALUE,  0x1A88 },   // → ZSTENCILCLEARVALUE
    { NV097_SET_COLOR_CLEAR_VALUE,     0x186C },   // → COLORCLEARVALUE (pbkit's PARAMETER_B)
    { NV097_SET_CLEAR_RECT_HORIZONTAL, 0x1864 },   // → CLEARRECTX
    { NV097_SET_CLEAR_RECT_VERTICAL,   0x1868 },   // → CLEARRECTY
    { NV097_SET_TEXTURE_PALETTE,       0x1A34 },   // → TEXPALETTE0 (stage 0's: the one read back on a console)
    // → 0x401A84 bits 2:1: values 0-3 read back 0, 2, 4, 6 on a console
    // (nxdk_low_level_nv2a_tests PR #30; the method changes speed there, not output).
    { NV097_SET_OCCLUDE_ZSTENCIL_EN,   0x1A84, 1 },
    // → NV_PGRAPH_ANTIALIASING (0x401800): the multisample bundle on NV20-class
    // PGRAPH (envytools hwtest pgraph_state.cc, BUNDLE_MULTISAMPLE, mask FFFF0111).
    { NV097_SET_SMOOTHING_CONTROL,     0x1800 },
};
} // namespace pgraph_ctl

namespace pcrtc {
static constexpr uint32_t INTR     = 0x100;    // vblank interrupt status (W1C)
static constexpr uint32_t INTR_EN  = 0x140;    // vblank interrupt enable
static constexpr uint32_t START    = 0x800;    // framebuffer start address
static constexpr uint32_t CONFIG   = 0x804;    // display config (bpp, width)
static constexpr uint32_t RASTER   = 0x808;    // current raster line (read-only)

static constexpr uint32_t NTSC_TOTAL_LINES = 525;  // NTSC total scanlines/frame
}
// PRMCIO (0x601000): the VGA CRTC registers through an index/data byte
// pair (colour addresses).  A kernel sets the scan-out mode there: the
// pixel depth (CR28), the pitch (CR13, CR19, CR25) and the display size
// (horizontal and vertical display end, CR01 and CR12 with overflow bits
// in CR07 and CR25), the extended ones after unlocking them (CR1F).
namespace prmcio {
static constexpr uint32_t CRX = 0x3D4;   // CRTC index (byte)
static constexpr uint32_t CR  = 0x3D5;   // CRTC data of the indexed register (byte)
// Input status 1 (read): bit 3 vertical retrace, bit 0 display disabled
// (blanking); a kernel waits on bit 3 for a frame's retrace.
static constexpr uint32_t INPUT_STATUS_1 = 0x3DA;
static constexpr uint8_t  ST1_DISPLAY_OFF = 0x01, ST1_VRETRACE = 0x08;
} // namespace prmcio

// PRMDIO (0x681000): the VGA DAC palette through byte ports.  The NV2A
// passes every scanned-out colour channel through it (the gamma ramp,
// Direct3D's SetGammaRamp; xemu 69ceec4, Terminator 3 #2955).
namespace prmdio {
static constexpr uint32_t READ_MODE_ADDRESS  = 0x3C7;   // palette index to read (byte)
static constexpr uint32_t WRITE_MODE_ADDRESS = 0x3C8;   // palette index to write (byte)
static constexpr uint32_t PALETTE_DATA       = 0x3C9;   // R, G, B of the index, auto-increment
} // namespace prmdio

namespace pramdac {
static constexpr uint32_t NVPLL     = 0x500;   // core PLL
static constexpr uint32_t MPLL      = 0x504;   // memory PLL
static constexpr uint32_t VPLL      = 0x508;   // video PLL
static constexpr uint32_t PLL_TEST  = 0x514;   // PLL test register
static constexpr uint32_t GENERAL_CTRL = 0x600; // general control (reads 0x101 until written)
static constexpr uint32_t GENERAL_CTRL_ALT_MODE_SEL = 1u << 12;   // 16 bpp: R5G6B5, not X1R5G5B5
// A display-mode handshake: the kernel's mode set toggles bit 0 after it
// programs the CRTC and, before the next mode set, waits for bit 4 to
// equal bit 0 (the hardware's acknowledgement).  The acknowledgement's
// timing is not known: it is given at once.
static constexpr uint32_t MODE_HANDSHAKE     = 0x6A0;
static constexpr uint32_t MODE_HANDSHAKE_REQ = 1u << 0;
static constexpr uint32_t MODE_HANDSHAKE_ACK = 1u << 4;
static constexpr uint32_t FP_TMDS   = 0x8C0;   // TMDS control
static constexpr uint32_t TV_SETUP  = 0x700;   // TV encoder setup
static constexpr uint32_t TV_VTOTAL = 0x720;   // TV vertical total lines
static constexpr uint32_t TV_VSKEW  = 0x724;   // TV vertical skew
static constexpr uint32_t TV_VSYNC_D = 0x728;  // TV vsync delay
} // namespace pramdac

// ========================== NV2A State =====================================

// The display width an AV mode names (AvSetDisplayMode's Mode, bits 8..15:
// the kernel's mode table index, as the AV_MODE_* values Cxbx-Reloaded's
// EmuKrnlAvModes.h lists), 0 for an index not listed there.
inline uint32_t av_mode_width(uint32_t mode) {
    switch ((mode >> 8) & 0xFFu) {
    case 0x01: case 0x03: case 0x05: case 0x07: case 0x0D: case 0x0E: case 0x0F: case 0x10: return 640;
    case 0x02: case 0x04: case 0x06: case 0x08: return 720;
    case 0x0A: return 1280;
    case 0x0C: return 1920;
    default: return 0;
    }
}

struct Nv2aState {
    // --- Per-block register arrays (indexed by block-relative offset / 4) ---
    static constexpr uint32_t PMC_COUNT     = 0x400  / 4;  // 256 slots
    static constexpr uint32_t PBUS_COUNT    = 0x400  / 4;
    static constexpr uint32_t PFIFO_COUNT   = 0x2000 / 4;  // 2048 slots (0x002000-0x003FFF)
    static constexpr uint32_t PVIDEO_COUNT  = 0x1000 / 4;  // covers up to COLOR_KEY (0xB00)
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

    // The hardware's layout instead (kernel boots, whose D3D asks the
    // kernel where instance memory is): PRAMIN is the last MB of RAM,
    // addressed from the top down in 64-byte blocks, the bytes in a block in
    // order: offset X is at RAM top - (X & ~63) - 64 + (X & 63).  So D3D's
    // instance memory, PRAMIN offsets padding .. padding + size, is the top
    // `size` bytes below RAM top - padding, which MmClaimGpuInstanceMemory
    // reports (nxbx's model, measured on a retail console by ergo720).
    uint32_t ram_bytes       = 0;         // guest RAM size (a power of two), set by the machine
    bool     pramin_reversed = false;
    uint32_t pramin_top      = 0;         // RAM size: where PRAMIN offset 0 counts down from
    static constexpr uint32_t PRAMIN_BLOCK = 64;

    // RAM behind the dword at PRAMIN offset `off`, or nullptr (the internal
    // pramin[] array holds it).
    uint8_t* pramin_ptr(uint32_t off) const {
        off &= ~3u;
        if (pramin_reversed) {
            if (!pramin_ram || off >= PRAMIN_SIZE || off + PRAMIN_BLOCK > pramin_top) return nullptr;
            return pramin_ram + (pramin_top - (off & ~(PRAMIN_BLOCK - 1)) - PRAMIN_BLOCK + (off & (PRAMIN_BLOCK - 1)));
        }
        if (pramin_ram && off + 4 <= pramin_ram_size) return pramin_ram + pramin_ram_base + off;
        return nullptr;
    }
    // Where the GPU pusher finds instance memory: the base it adds offsets
    // to, or for the hardware layout the RAM top with bit 0 set.
    uint32_t pramin_gpu_base() const { return pramin_reversed ? (pramin_top | 1u) : pramin_ram_base; }
    // A dword of instance memory as the GPU pusher reads it from guest RAM
    // (pramin_read in pushbuf_parse.comp.glsl: keep the two in step), for
    // tests that check the GPU's view against the PRAMIN window's.
    uint32_t pramin_gpu_read32(uint32_t off) const {
        const uint32_t base = pramin_gpu_base();
        const uint32_t pa = (base & 1u) ? (base & ~1u) - (off & ~63u) - 64u + (off & 60u) : base + (off & ~3u);
        uint32_t v = 0;
        if (pramin_ram && ram_bytes) memcpy(&v, pramin_ram + (pa & (ram_bytes - 1)), 4);   // as ram_read32
        return v;
    }

    // PTIMER: free-running nanosecond counter, plus an offset set by guest
    // writes to TIME_0/TIME_1.  It follows the device clock (device_clock
    // ticks at device_clock_hz, set by the Xbox setup), so guest-visible time
    // depends only on what the guest ran, as the other devices' time does.
    // The device clock is coarser (about 1.4 us) than the timer (32 ns), so
    // each read also moves it at least one timer step past the last value
    // read: back-to-back reads see time pass, as on hardware.  Without a
    // device clock (an NV2A on its own) it falls back to the host clock.
    static constexpr uint64_t PTIMER_STEP_NS = 32;   // TIME_0 bits 4:0 read 0
    const uint64_t* device_clock = nullptr;
    uint32_t device_clock_hz = 0;
    mutable uint64_t ptimer_step_frac = 0, ptimer_step_rem = 0;   // 1e9 / hz, 1e9 % hz
    mutable uint64_t ptimer_last = 0;
    std::chrono::steady_clock::time_point ptimer_epoch = std::chrono::steady_clock::now();
    int64_t ptimer_offset = 0;
    // The clock's time in ns, without the offset:
    // (t / hz) * 1e9 + (t % hz) * 1e9 / hz for device time t.  The device
    // tick reads it every tick (the alarm), so the value is kept for the
    // last t and stepped without divisions when t has advanced by one:
    // the quotient and remainder of (t % hz) * 1e9 / hz grow by those of
    // 1e9 / hz each step.
    struct PtimerClockCache {
        uint64_t t = ~0ull;    // device time of the values below
        uint64_t hz = 0;       // device_clock_hz they were computed for
        uint64_t sec = 0;      // t / hz
        uint64_t sub = 0;      // t % hz
        uint64_t frac = 0;     // sub * 1e9 / hz
        uint64_t rem = 0;      // sub * 1e9 % hz
    };
    mutable PtimerClockCache ptimer_cc;
    uint64_t ptimer_clock_ns() const {
        if (device_clock && device_clock_hz) {
            constexpr uint64_t NS = 1'000'000'000ull;
            const uint64_t t = *device_clock, hz = device_clock_hz;
            PtimerClockCache& c = ptimer_cc;
            if (t != c.t || hz != c.hz) {
                if (t == c.t + 1 && hz == c.hz) {
                    if (++c.sub == hz) {
                        c.sub = c.frac = c.rem = 0;
                        ++c.sec;
                    } else {
                        c.frac += ptimer_step_frac;
                        c.rem  += ptimer_step_rem;
                        if (c.rem >= hz) { c.rem -= hz; ++c.frac; }
                    }
                } else {
                    c.sec = t / hz;
                    c.sub = t % hz;
                    c.frac = c.sub * NS / hz;
                    c.rem  = c.sub * NS % hz;
                    ptimer_step_frac = NS / hz;
                    ptimer_step_rem  = NS % hz;
                    c.hz = hz;
                }
                c.t = t;
            }
            return c.sec * NS + c.frac;
        }
        const auto elapsed = std::chrono::steady_clock::now() - ptimer_epoch;
        return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
    }
    // Guest reads of TIME_0 / TIME_1 see the time to the CPU's step within
    // the tick (sub_tick: Executor::tick_counter, set by the Xbox setup),
    // as the PM timer, PIT and TSC do; device_step_cycles at step 0 is the
    // per-tick value above, so the alarm check (tick_timer) and
    // set_ptimer_ns keep using that.
    const uint32_t* sub_tick = nullptr;
    // The clock's ns as TIME units: x 32 * CORE_CLOCK_HZ / 1e9 * DEN / NUM (a stopped clock for a zero
    // NUMERATOR or DENOMINATOR; hardware behaviour untested).
    uint64_t ptimer_scale(uint64_t ns) const {
        const uint64_t num = ptimer_regs[ptimer::NUM / 4], den = ptimer_regs[ptimer::DEN / 4];
        if (!num || !den) return 0;
        const uint64_t a = 32ull * ptimer::CORE_CLOCK_HZ * den, b = 1'000'000'000ull * num;
#ifdef __SIZEOF_INT128__
        return uint64_t((unsigned __int128)ns * a / b);
#else
        return uint64_t((long double)ns * (long double)a / (long double)b);
#endif
    }
    // Time before the monotonic step (the state a ratio change keeps).
    uint64_t ptimer_raw_ns() const { return ptimer_scale(ptimer_clock_ns()) + uint64_t(ptimer_offset); }
    // A guest write of NUMERATOR / DENOMINATOR: the time does not jump.
    void ptimer_set_ratio(uint32_t reg, uint32_t val) {
        const uint64_t now = ptimer_raw_ns();
        ptimer_regs[reg / 4] = val;
        ptimer_offset = int64_t(now) - int64_t(ptimer_scale(ptimer_clock_ns()));
        alarm_rebase();
    }
    // The alarm fires when TIME_0 crosses it (equals it between two checks), never because it already
    // lies behind: the check compares the TIME_0 of the last check with now.
    uint32_t alarm_prev = 0;
    bool alarm_prev_valid = false;
    // The time the guest has seen: reads may run ahead of the device clock (see ptimer_read_ns).
    uint64_t ptimer_seen_ns() const { const uint64_t ns = ptimer_raw_ns(); return ns > ptimer_last ? ns : ptimer_last; }
    void alarm_rebase() { alarm_prev = uint32_t(ptimer_seen_ns() & ptimer::ALARM_MASK); alarm_prev_valid = true; }
    // True when the alarm lies in (prev, now] on the 32-bit TIME_0 ring.
    static constexpr bool alarm_crossed(uint32_t prev, uint32_t now, uint32_t alarm) {
        const uint32_t advance = now - prev, dist = (alarm & ptimer::ALARM_MASK) - prev;
        return advance != 0 && dist != 0 && dist <= advance;
    }
    // Latch the alarm when TIME_0 moved past it since the last check (TIME_0 reads check too,
    // so a poll never sees TIME_0 past the alarm before INTR_0 bit 0).
    bool alarm_check(uint64_t ns) {
        const uint32_t now = uint32_t(ns & ptimer::ALARM_MASK);
        const bool hit = alarm_prev_valid && alarm_crossed(alarm_prev, now, ptimer_regs[ptimer::ALARM_0 / 4]);
        if (hit) ptimer_regs[ptimer::INTR / 4] |= 1;
        alarm_prev = now;
        alarm_prev_valid = true;
        return hit;
    }
    uint64_t ptimer_read_ns() const {
        if (!(device_clock && sub_tick && device_clock_hz == DEVICE_TICKS_PER_SECOND)) return ptimer_ns();
        uint64_t ns = ptimer_scale(device_step_cycles(*device_clock, *sub_tick, 1'000'000'000ull)) + uint64_t(ptimer_offset);
        if (ns < ptimer_last + PTIMER_STEP_NS) ns = ptimer_last + PTIMER_STEP_NS;
        ptimer_last = ns;
        return ns;
    }
    uint64_t ptimer_ns() const {
        uint64_t ns = ptimer_raw_ns();
        if (device_clock && device_clock_hz) {
            if (ns < ptimer_last + PTIMER_STEP_NS) ns = ptimer_last + PTIMER_STEP_NS;
            ptimer_last = ns;
        }
        return ns;
    }
    void set_ptimer_ns(uint64_t ns) {
        ptimer_offset = int64_t(ns) - int64_t(ptimer_scale(ptimer_clock_ns()));
        ptimer_last = ns > PTIMER_STEP_NS ? ns - PTIMER_STEP_NS : 0;   // the next read is `ns` on
        alarm_prev = uint32_t(ns & ptimer::ALARM_MASK);   // (a time write is no crossing)
        alarm_prev_valid = true;
    }

    // PBUS PCI config space mirror (offsets 0x800-0x8FF within PBUS block).
    // On real NV2A, PBUS[0x800+reg] mirrors the GPU's own PCI config space.
    uint8_t pbus_pci_mirror[256] = {};

    // Display mode from AvSetDisplayMode (HLE): AV mode, D3D format of the
    // framebuffer and its pitch in bytes (0 = not set).  The real kernel
    // programs the CRTC/RAMDAC registers instead, which are not modelled.
    uint32_t av_mode = 0, av_format = 0, av_pitch = 0;

    // PRMCIO: the VGA CRTC registers (CR00-CRFF) and the index selecting one.
    uint8_t crtc_index = 0;
    uint8_t crtc_cr[256] = {};

    // PRMDIO: the DAC palette (256 × R, G, B) and its byte cursors; scanout
    // applies it once the guest has written it (until then: identity).
    uint8_t dac_palette[256 * 3] = {};
    uint16_t dac_write_pos = 0, dac_read_pos = 0;
    bool dac_palette_written = false;

    // PCRTC vblank
    uint32_t vblank_counter = 0;
    // Vblanks since power-on: the TV encoder's field alternates with each
    // (ACPI GPIO 0x80C0 bit 5, acpi.hpp).
    uint64_t vblank_count = 0;
    // Ticks between vblanks without a device clock (unit tests).
    static constexpr uint32_t VBLANK_PERIOD = 600;
    // The refresh rate, refresh_num / refresh_den Hz: 60000/1001 (59.94 Hz,
    // 525-line timing) unless the Xbox setup sets another (xbox_system.hpp
    // xbox_set_refresh: the video standard, the encoder's programmed timing).
    uint64_t refresh_num = 60000, refresh_den = 1001;
    // Lines a frame for the RASTER register when no kernel programmed the
    // CRTC (raster_total): set with the refresh rate (xbox_system.hpp
    // xbox_set_refresh): the encoder's V_LINESI, the HLE display mode's
    // (750 at 720p, 1125 at 1080i), else 625 at 50 Hz and 525 otherwise.
    uint32_t raster_lines = 525;
    // The lines RASTER counts through between vblanks: a kernel-programmed
    // CRTC's vertical total (CR06 with its overflow bits in CR07 / CR25, VGA
    // units: the total less two) when the CRTC is in the TV / flat-panel mode
    // (CR28 depth set) and no HLE display mode is set, else raster_lines.
    // For 1080i the count is per vblank period, not per field: the field
    // timing is not modelled.
    uint32_t raster_total() const {
        if (av_pitch || !(crtc_cr[0x28] & 3)) return raster_lines;
        const uint32_t vt = crtc_cr[0x06] | uint32_t(crtc_cr[0x07] & 0x01) << 8 | uint32_t(crtc_cr[0x07] & 0x20) << 4 |
                            uint32_t(crtc_cr[0x25] & 0x01) << 10;
        return vt ? vt + 2 : raster_lines;
    }
    // Ticks of the current vblank period (VBLANK_PERIOD without a device
    // clock): device_clock_hz x refresh_den / refresh_num is not a whole
    // number of ticks (11945.05 at 59.94 Hz), so each period takes the whole
    // ticks and carries the rest (vblank_rem, in 1 / refresh_num ticks) into
    // the next: 11945 or 11946 ticks, the long-run rate exactly the
    // refresh rate.  (vblank_len 0: not yet started, or the rate changed.)
    uint32_t vblank_len = 0;
    uint64_t vblank_rem = 0;
    uint32_t vblank_period() const {
        if (!device_clock_hz) return VBLANK_PERIOD;
        return vblank_len ? vblank_len : uint32_t(uint64_t(device_clock_hz) * refresh_den / refresh_num);
    }
    void vblank_next_period() {
        if (!device_clock_hz) return;
        const uint64_t t = uint64_t(device_clock_hz) * refresh_den + (vblank_len ? vblank_rem : 0);
        vblank_len = uint32_t(t / refresh_num);
        vblank_rem = t % refresh_num;
    }
    void set_refresh(uint64_t num, uint64_t den) {
        const uint64_t g = std::gcd(num, den);   // (the same rate, the same fraction: the rest is kept)
        if (g) { num /= g; den /= g; }
        if (num == refresh_num && den == refresh_den) return;
        refresh_num = num;
        refresh_den = den;
        vblank_len = 0;
        vblank_rem = 0;
    }
    // Input status 1: the vertical retrace runs from the vblank for the
    // CRTC's retrace length (CR11 end less CR10 start, low 4 bits: the VGA
    // compare), 3 lines (NTSC vertical sync) while it is unprogrammed.
    uint8_t input_status_1() const {
        uint32_t lines = (crtc_cr[0x11] - crtc_cr[0x10]) & 0x0F;
        if (!lines) lines = 3;
        const uint64_t retrace_ticks = uint64_t(vblank_period()) * lines / raster_total();
        return vblank_counter < retrace_ticks ? prmcio::ST1_VRETRACE | prmcio::ST1_DISPLAY_OFF : 0;
    }

    // Captured initial DMA_GET at the moment DMA push is first enabled.
    // Used by the GPU compute shader to know where to start parsing.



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
    uint32_t diag_scanouts = 0;   // PCRTC_START writes: presented frames (and mode sets)
    uint32_t diag_overlay_frames = 0;   // PVIDEO_BUFFER writes that start a buffer: video frames

    // The DMA pusher's GET position (tick_fifo's, or the GPU parser's).
    uint32_t fifo_get      = 0;
    bool     fifo_get_valid = false;
    // The guest wrote CACHE1_DMA_PUT or CACHE1_DMA_GET since the last RAMFC
    // context load: enabling PUSH0 then keeps those pointers, zero or not.
    bool     cache1_pointers_written = false;

    // True while a GPU renderer's compute parser consumes the push buffer
    // (the GPU-driven renderer, see nv2a_vk_renderer.hpp): tick_fifo then
    // leaves it alone, so there is exactly one consumer.  The renderer takes
    // DMA_GET from here before it parses and hands it back with
    // set_dma_get() afterwards.
    bool gpu_pusher = false;
    // The GPU pusher stopped at a software method (PGRAPH ERROR interrupt
    // raised); it resumes once the interrupt is acknowledged and PGRAPH
    // FIFO access is enabled again.
    bool pgraph_trap_pending = false;
    // A draw that wrote nothing trapped (nv2a_method_error.glsl): PGRAPH
    // never goes idle again, the trap is not released (hardware,
    // nxdk_low_level_nv2a_tests PR #22: after the error is cleared and FIFO
    // access given back, and after a DEBUG_0 index / vertex / cache state
    // reset, PFIFO drains and INTR reads 0, PGRAPH_STATUS stays busy until a
    // power cycle).
    bool pgraph_hung = false;
    // Does the pusher still wait at its trap?  Until the CPU has acknowledged
    // the PGRAPH interrupt and given FIFO access back.
    bool trap_holds() const {
        return (pgraph_regs[pgraph_ctl::INTR / 4] & pgraph_ctl::INTR_ERROR) || !(pgraph_regs[pgraph_ctl::FIFO / 4] & 1) ||
               pgraph_hung;
    }
    // PGRAPH takes methods only from the channel it holds: CTX_CONTROL's
    // CHID_VALID and CTX_USER's CHID (envytools: while CHID is not valid,
    // activating an object always raises the context switch interrupt; xemu,
    // nouveau nv10).  With DEBUG_3's HW_CONTEXT_SWITCH the hardware switches
    // itself: not modelled, methods go on as before.
    bool pgraph_holds_channel() const {
        const uint32_t channel = pfifo_regs[pfifo::CACHE1_PUSH1 / 4] & pfifo::PUSH1_CHID;
        return NV_TEST(pgraph_regs[pgraph_ctl::DEBUG_3 / 4], NV_PGRAPH_DEBUG_3_HW_CONTEXT_SWITCH) ||
               (NV_TEST(pgraph_regs[pgraph_ctl::CTX_CONTROL / 4], NV_PGRAPH_CTX_CONTROL_CHID_VALID) &&
                NV_GET(pgraph_regs[pgraph_ctl::CTX_USER / 4], NV_PGRAPH_CTX_USER_CHID) == channel);
    }
    // The pusher waits for a context switch (ctx_switch_holds).
    bool ctx_switch_wait = false;
    // Asked where a pusher run would hand PGRAPH methods: must it wait?
    // While PGRAPH does not hold the pusher's channel it raises
    // CONTEXT_SWITCH, the channel in TRAPPED_ADDR (pbkit's handler loads that
    // channel's context, pb_load_gr_ctx), and the pusher waits until the
    // interrupt is acknowledged and FIFO access given back; then it asks
    // again.  Checked before a run's first method, not per method (the
    // channel changes by CPU writes only); which method it was (TRAPPED_ADDR's
    // method and subchannel) is not modelled.  PGRAPH stays idle (STATUS 0):
    // pbkit's handler waits for that before it loads the context.
    bool ctx_switch_holds() {
        if (pgraph_holds_channel()) { ctx_switch_wait = false; return false; }
        ctx_switch_wait = true;
        uint32_t& intr = pgraph_regs[pgraph_ctl::INTR / 4];
        if (NV_TEST(intr, NV_PGRAPH_INTR_CONTEXT_SWITCH) || !(pgraph_regs[pgraph_ctl::FIFO / 4] & 1)) return true;
        uint32_t& addr = pgraph_regs[pgraph_ctl::TRAPPED_ADDR / 4];
        addr = NV_SET(addr, NV_PGRAPH_TRAPPED_ADDR_CHID, pfifo_regs[pfifo::CACHE1_PUSH1 / 4] & pfifo::PUSH1_CHID);
        intr |= NV_PLACE(NV_PGRAPH_INTR_CONTEXT_SWITCH);
        update_irq();
        return true;
    }
    // CTX_CONTROL as read: TIME expires once PTIMER bit 14 + 3 * MINIMUM_TIME
    // has changed 3 times since it was set (ctx_time_ns), and
    // CHANGE_AVAILABLE is 0 with the device off, else 1 with no valid
    // channel, else 0 while SWITCHING_BUSY or TIME is set (envytools,
    // NV1 PGRAPH; the development kit read 10110000 after pbkit wrote
    // 10010100, Emusyne hardware research, raddad772: ctx_load).
    uint64_t ctx_time_ns = 0;
    uint32_t ctx_control_read() {
        uint32_t& v = pgraph_regs[pgraph_ctl::CTX_CONTROL / 4];
        if (NV_TEST(v, NV_PGRAPH_CTX_CONTROL_TIME)) {
            const uint32_t bit = 14u + 3u * NV_GET(v, NV_PGRAPH_CTX_CONTROL_MINIMUM_TIME);
            if ((ptimer_seen_ns() >> bit) - (ctx_time_ns >> bit) >= 3u) v = NV_SET(v, NV_PGRAPH_CTX_CONTROL_TIME, 0u);
        }
        const bool avail = NV_TEST(v, NV_PGRAPH_CTX_CONTROL_DEVICE_ENABLED) &&
                           (!NV_TEST(v, NV_PGRAPH_CTX_CONTROL_CHID_VALID) ||
                            !(v & (NV_PLACE(NV_PGRAPH_CTX_CONTROL_SWITCHING_BUSY) | NV_PLACE(NV_PGRAPH_CTX_CONTROL_TIME))));
        return NV_SET(v, NV_PGRAPH_CTX_CONTROL_CHANGE_AVAILABLE, avail ? 1u : 0u);
    }
    void ctx_control_write(uint32_t v) {
        pgraph_regs[pgraph_ctl::CTX_CONTROL / 4] = NV_SET(v, NV_PGRAPH_CTX_CONTROL_CHANGE_AVAILABLE, 0u);
        if (NV_TEST(v, NV_PGRAPH_CTX_CONTROL_TIME)) ctx_time_ns = ptimer_seen_ns();
    }
    // The methods PGRAPH took out of CACHE1 and holds (the lag model: a
    // waiting FLIP_STALL and the one behind it): busy, CACHE1's GET past them.
    uint32_t pgraph_held = 0;

    // A DMA pusher error (CACHE1_DMA_STATE [31:29] nonzero) stops the pusher
    // until the guest clears it (pbkit's handler writes DMA_STATE = 0).
    // The guest wrote CACHE1_DMA_STATE (pbkit's pusher error handler writes
    // METHOD_COUNT_0): the pusher's method state takes the written method,
    // subchannel and count before its next run (apply_dma_state_write).
    bool dma_state_written = false;
    // The guest wrote CTX_SWITCH1: a GRCLASS of 0 disables the Kelvin
    // subchannels (their methods do nothing) until a write of another class
    // gives it back (apply_dma_state_write).  kelvin_disabled says whether
    // that is in effect; until then CTX_SWITCH1 reads GRCLASS 0x97, the
    // Kelvin object, so that a read-modify-write restores it (hardware:
    // nxdk_pgraph_tests Context_switch GRZero).
    bool ctx_switch1_written = false;
    bool kelvin_disabled = false;
    uint32_t cache1_methods = 0;   // the pusher's method count CACHE1_GET has taken (apply_pusher_effects)
    bool pusher_error() const { return (pfifo_regs[pfifo::CACHE1_DMA_STATE / 4] & pfifo::DMA_STATE_ERROR) != 0; }
    void raise_pusher_error(uint32_t code) {
        uint32_t& state = pfifo_regs[pfifo::CACHE1_DMA_STATE / 4];
        state = (state & ~pfifo::DMA_STATE_ERROR) | (code << 29);
        pfifo_regs[pfifo::INTR / 4] |= pfifo::INTR_DMA_PUSHER;
        update_irq();
    }
    // tick_fifo stopped inside a method run (at a software method trap):
    // the rest of the run, resumed after the trap.
    struct FifoRun { uint32_t get = 0, method = 0, subchan = 0, left = 0; bool increasing = false; } fifo_run;

    // Runs the GPU pusher now (set by the frontend that owns it).  The GPU
    // pusher normally runs once per emulation step; a GET read can need it
    // sooner, see get_for_cpu().
    using PusherSync = void(*)(void* user);
    PusherSync pusher_sync      = nullptr;
    void*      pusher_sync_user = nullptr;
    bool       pusher_syncing   = false;
    // Counters only (render-thread design S0, nv2a_s0_stats.hpp).
    Nv2aS0Stats s0;

    // The lag model (the default; XERMU_GPU_MODEL=sync: off; render-thread design slice S1;
    // Nv2aLagModel in nv2a_vk_frame.hpp installs these hooks).  The pusher
    // starts at every guest PUT write and stall release, at that device
    // time, and its guest-visible effects are committed a fixed lag later
    // (on the device event queue).  The hooks that run the pusher in the
    // sync model (DMA_GET reads, idle polls, HLT, write flushes) then read
    // committed state only.  A guest write of the pusher's own registers
    // (GET, PUSH0 / PUSH1, DMA_PUSH, SUBROUTINE, the flip counters) is a
    // barrier: the pending effects are committed first.  The sync model
    // (XERMU_GPU_MODEL=sync): the hooks stay null and nothing here changes.
    // INPUT_REG: a guest write of the pusher's registers (enabling it, moving
    // GET), which can start it as a kick does.
    enum PusherInput : uint32_t { INPUT_KICK, INPUT_REL_INTR, INPUT_REL_FIFO, INPUT_INCREMENT, INPUT_REG };
    void (*pusher_input)(void* user, uint32_t kind) = nullptr;
    // `gpu`: also wait until the GPU work the renders left in flight is
    // done (false for a DMA_PUSH write: what the guest reads after it, the
    // pusher's registers and the RAM the jobs wrote, is final or guarded
    // once the jobs are; see Nv2aLagModel::barrier).
    void (*pusher_barrier)(void* user, bool gpu) = nullptr;
    void* lag_user = nullptr;
    // An input whose effects are not committed yet: PGRAPH STATUS and
    // CACHE1_DMA_PUSH read busy meanwhile (bit 0 / bit 4; which bits the
    // guest's idle waits test is not verified on hardware, design H1), and
    // CACHE1_STATUS does not read idle.
    bool lag_busy = false;
    // The pusher's own GET meanwhile (ahead of the register by the pending
    // runs): what DMA_GET reads.  The fetch is at the input's device time, so
    // GET, the fetch pointer on hardware, has moved there; D3D patches a
    // fence slot in the push buffer only while GET reads far enough before
    // it (Smashing Drive waited for a trap from a slot already fetched).
    uint32_t lag_get = 0;
    // The device time the next pending effects commit at (~0: none): the
    // HLE scheduler's GPU wait advances to it.
    uint64_t lag_next_due = ~0ull;
    static bool gpu_model_lag() {
        static const bool on = [] { const char* e = getenv("XERMU_GPU_MODEL"); return !(e && strcmp(e, "sync") == 0); }();
        return on;
    }
    // XERMU_GPU_MODEL=cost: the lag model, with each run's effects committed
    // when a model of the GPU's time (nv2a_cost.glsl) has finished it, and
    // that modelled clock in the report and notifier timestamps.
    static bool gpu_model_cost() {
        static const bool on = [] { const char* e = getenv("XERMU_GPU_MODEL"); return e && strcmp(e, "cost") == 0; }();
        return on;
    }

    // Per-subchannel notifier DMA object handle (for NOTIFY handling).
    uint32_t notifier_ctx[8] = {};
    // Class of the object bound to each subchannel (SET_OBJECT), 0 = unknown.
    uint32_t subchan_class[8] = {};
    // NV097 (Kelvin) semaphore: DMA object handle and byte offset.
    uint32_t semaphore_ctx    = 0;
    uint32_t report_ctx       = 0;   // SET_CONTEXT_DMA_REPORT
    uint32_t semaphore_offset = 0;

    Nv2aState() {
        pmc_regs[pmc::BOOT_0 / 4]             = pmc::NV2A_CHIP_ID;
        pmc_regs[pmc::BOOT_42 / 4]            = pmc::NV2A_CHIP_ID; // BOOT_0 mirror
        pmc_regs[pmc::ENABLE / 4]             = pmc::ENABLE_MASK;  // all subsystems enabled
        pbus_regs[pbus::FBIO_RAM / 4]         = pbus::FBIO_DDR_SDRAM;
        // The ratio a booted Xbox runs PTIMER at (1 reg-time unit per ns; the value
        // nxdk_low_level_nv2a_tests observed in a title), not the 1 / 1 power-on
        // value: nothing programs it under the HLE kernel.
        ptimer_regs[ptimer::NUM / 4]           = ptimer::STANDARD_NUM;
        ptimer_regs[ptimer::DEN / 4]           = ptimer::STANDARD_DEN;
        ptimer_regs[ptimer::ALARM_0 / 4]       = 0xFFFFFFFFu;   // power-on value (reads back unmasked until written)
        pfb_regs[pfb::CFG0 / 4]               = pfb::CFG0_64MB;
        pfifo_regs[pfifo::CACHE1_STATUS / 4]   = pfifo::STATUS_IDLE;
        pfifo_regs[pfifo::RUNOUT_STATUS / 4]   = pfifo::STATUS_IDLE;
        // PGRAPH: FIFO access enabled (bit 0=1) — PGRAPH accepts methods.
        pgraph_regs[pgraph_ctl::FIFO / 4]      = 1;
        // PGRAPH: STATUS = 0 means idle (all bits indicate busy units).
        pramdac_regs[pramdac::NVPLL / 4]       = 0x00011C01;
        pramdac_regs[pramdac::MPLL / 4]        = 0x00011801;
        pramdac_regs[pramdac::VPLL / 4]        = 0x00031801;
        pramdac_regs[pramdac::GENERAL_CTRL / 4] = 0x00000101;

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

    // ---------------------------------------------------------------
    // PGRAPH RDI (NV_PGRAPH_RDI_INDEX / RDI_DATA) and context load
    // ---------------------------------------------------------------
    // The only memories modelled: the vertex constants, select 0x17 (the
    // live constants, kept by whichever pusher parses: rdi_const_read /
    // rdi_const_write reach them, in the state buffer's x, y, z, w dword
    // order) and select 0xCC, a second bank.  A constant upload by method
    // and a context load write both banks; an RDI write only its own
    // (Emusyne hardware research, raddad772: rdi, ctx_load).  So 0xCC reads
    // the live constants, except a dword an RDI write set apart (rdi_bank1,
    // rdi_apart; a later upload by method does not join it again here).
    // Without hooks (no renderer) the live bank is rdi_bank0.  Reads of
    // other selects give 0 and writes are dropped.
    uint32_t (*rdi_const_read)(void* user, uint32_t dword) = nullptr;
    void (*rdi_const_write)(void* user, uint32_t dword, uint32_t value) = nullptr;
    void* rdi_user = nullptr;
    uint32_t rdi_bank0[pgraph_ctl::RDI_CONSTANT_DWORDS] = {};
    uint32_t rdi_bank1[pgraph_ctl::RDI_CONSTANT_DWORDS] = {};
    bool rdi_apart[pgraph_ctl::RDI_CONSTANT_DWORDS] = {};

    // The state-order dword of an RDI address (dword index): w, z, y, x -> 3 - component.
    static constexpr uint32_t rdi_state_dword(uint32_t address) { return (address & ~3u) | (3u - (address & 3u)); }
    uint32_t rdi_live(uint32_t d) { return rdi_const_read ? rdi_const_read(rdi_user, d) : rdi_bank0[d]; }
    void rdi_set_live(uint32_t d, uint32_t v) {
        if (rdi_const_write) rdi_const_write(rdi_user, d, v);
        else rdi_bank0[d] = v;
    }
    uint32_t rdi_bank_read(uint32_t select, uint32_t address) {
        if (address >= pgraph_ctl::RDI_CONSTANT_DWORDS) return 0;
        const uint32_t d = rdi_state_dword(address);
        if (select == pgraph_ctl::RDI_SELECT_VTX_CONSTANTS1) return rdi_apart[d] ? rdi_bank1[d] : rdi_live(d);
        return select == pgraph_ctl::RDI_SELECT_VTX_CONSTANTS0 ? rdi_live(d) : 0;
    }
    void rdi_bank_write(uint32_t select, uint32_t address, uint32_t v) {
        if (address >= pgraph_ctl::RDI_CONSTANT_DWORDS) return;
        const uint32_t d = rdi_state_dword(address);
        if (select == pgraph_ctl::RDI_SELECT_VTX_CONSTANTS1) {
            rdi_bank1[d] = v;
            rdi_apart[d] = true;
        } else if (select == pgraph_ctl::RDI_SELECT_VTX_CONSTANTS0) {
            if (!rdi_apart[d]) rdi_bank1[d] = rdi_live(d);
            rdi_apart[d] = true;
            rdi_set_live(d, v);
        }
    }
    // The RDI_INDEX register's select and dword address, and its value after one access.
    static constexpr uint32_t rdi_select(uint32_t index) { return (index >> 16) & 0x1FFu; }
    static constexpr uint32_t rdi_address(uint32_t index) { return (index & 0x1FFCu) >> 2; }
    static constexpr uint32_t rdi_advance(uint32_t index) {
        return (index & ~0x1FFCu) | ((index + 4u) & 0x1FFCu);   // (no carry into the select)
    }
    static bool rdi_is_constants(uint32_t select) {
        return select == pgraph_ctl::RDI_SELECT_VTX_CONSTANTS0 || select == pgraph_ctl::RDI_SELECT_VTX_CONSTANTS1;
    }
    uint32_t rdi_read_data() {
        uint32_t& index = pgraph_regs[pgraph_ctl::RDI_INDEX / 4];
        const uint32_t select = rdi_select(index);
        if (rdi_is_constants(select)) sync_for_idle_poll(Nv2aS0Stats::POLL_RDI);   // the queued methods first
        const uint32_t v = rdi_bank_read(select, rdi_address(index));
        index = rdi_advance(index);
        return v;
    }
    void rdi_write_data(uint32_t v) {
        uint32_t& index = pgraph_regs[pgraph_ctl::RDI_INDEX / 4];
        const uint32_t select = rdi_select(index);
        if (rdi_is_constants(select)) sync_for_idle_poll(Nv2aS0Stats::POLL_RDI);
        rdi_bank_write(select, rdi_address(index), v);
        index = rdi_advance(index);
    }
    // CHANNEL_CTX_TRIGGER, on the context image at CHANNEL_CTX_POINTER.
    // Word 0 holds the channel's CTX_USER: a load takes it (xemu; pbkit
    // writes CTX_USER's CHID again after its load), a save writes it.  That
    // save is what leaves word 0 at 0 where the development kit read it: the
    // pbkit of its day (before nxdk 090d7c3) saved PGRAPH, CTX_USER 0, into
    // the incoming channel's image before the first load.  A load of a 3D
    // context (word 0's CHANNEL_3D) takes the vertex constants into both
    // banks, of any other none; a save with CTX_USER 0 writes nothing else
    // (Emusyne hardware research, raddad772: ctx_load).  The save of a 3D
    // channel writes the live constants back (untested on hardware); the rest
    // of the image is not modelled.
    uint32_t ctx_image() const {
        return NV_GET(pgraph_regs[pgraph_ctl::CTX_POINTER / 4], NV_PGRAPH_CHANNEL_CTX_POINTER_INST) << 4;
    }
    void pgraph_context_read_in() {
        const uint32_t image = ctx_image(), word0 = pramin_read32(image);
        pgraph_regs[pgraph_ctl::CTX_USER / 4] = word0;
        if (!NV_TEST(word0, NV_PGRAPH_CTX_USER_CHANNEL_3D)) return;
        sync_for_idle_poll(Nv2aS0Stats::POLL_RDI);
        const uint32_t base = image + pgraph_ctl::CTX_VSH_CONSTANTS;
        for (uint32_t i = 0; i < pgraph_ctl::RDI_CONSTANT_DWORDS; ++i) {
            const uint32_t d = rdi_state_dword(i);   // dword i of the context: RDI address i
            rdi_set_live(d, pramin_read32(base + i * 4));
            rdi_apart[d] = false;
        }
    }
    void pgraph_context_write_out() {
        const uint32_t image = ctx_image(), user = pgraph_regs[pgraph_ctl::CTX_USER / 4];
        pramin_write32(image, user);
        if (!NV_TEST(user, NV_PGRAPH_CTX_USER_CHANNEL_3D)) return;
        sync_for_idle_poll(Nv2aS0Stats::POLL_RDI);
        const uint32_t base = image + pgraph_ctl::CTX_VSH_CONSTANTS;
        for (uint32_t i = 0; i < pgraph_ctl::RDI_CONSTANT_DWORDS; ++i)
            pramin_write32(base + i * 4, rdi_live(rdi_state_dword(i)));
    }

    void tick_timer() {
        // PTIMER alarm: INTR bit 0 when TIME_0 crosses ALARM_0 (also while masked).
        alarm_check(ptimer_seen_ns());
        if (++vblank_counter >= vblank_period()) {
            vblank_counter = 0;
            vblank_next_period();
            ++vblank_count;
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

        // PGRAPH
        if (pgraph_regs[pgraph_ctl::INTR / 4] & pgraph_regs[pgraph_ctl::INTR_EN / 4])
            pending |= pmc::INTR_PGRAPH;
        else
            pending &= ~pmc::INTR_PGRAPH;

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
    }

    // ---------------------------------------------------------------
    // PFIFO DMA pusher
    // ---------------------------------------------------------------
    // Budget per tick — generous since we only advance GET, no method dispatch.
    static constexpr uint32_t MAX_DWORDS_PER_TICK = 256 * 1024;

    // Read a dword of instance memory: from pramin_ram (guest RAM backing)
    // when configured and non-zero, else from the internal pramin[] array
    // (DMA objects may have been written before MmClaimGpuInstanceMemory
    // configured pramin_ram).
    uint32_t pramin_read32(uint32_t off) const {
        uint32_t v = 0;
        if (const uint8_t* p = pramin_ptr(off)) memcpy(&v, p, 4);
        if (v == 0 && !pramin_reversed && off + 4 <= PRAMIN_SIZE)
            memcpy(&v, pramin + off, 4);
        return v;
    }
    // A dword written to instance memory (as a PRAMIN window write).
    void pramin_write32(uint32_t off, uint32_t v) {
        if (uint8_t* p = pramin_ptr(off)) memcpy(p, &v, 4);
        else if (off + 4 <= PRAMIN_SIZE) memcpy(pramin + off, &v, 4);
    }

    // Look up an object handle in RAMHT (the hash table PFIFO_RAMHT points
    // at).  Each 8-byte entry is {handle, context}; context bit 31 = valid,
    // bits [15:0] = instance address / 16.  Returns the instance offset in
    // PRAMIN, or ~0u if the handle is not found.  Hashed, with the search
    // length the register sets (gpu/shaders/nv2a_ramht.glsl).
    uint32_t ramht_lookup(uint32_t handle) const {
        return nv2a_ramht::lookup(ramht_reg(), handle, [&](uint32_t o) { return pramin_read32(o); });
    }
    // PFIFO_RAMHT with CACHE1_PUSH1's channel in its spare bits [31:27], as
    // the lookup and the parsers' copy (CTL_RAMHT) take it.
    uint32_t ramht_reg() const {
        return (pfifo_regs[pfifo::RAMHT / 4] & 0x07FFFFFFu) | ((pfifo_regs[pfifo::CACHE1_PUSH1 / 4] & 0x1Fu) << 27);
    }

    // Physical base address of the DMA object at instance offset `inst_off`.
    // NV_DMA_ADDRESS: frame[31:12] provides bits [31:12], flags[31:20]
    // provides bits [11:0] (matches xemu).
    uint32_t dma_object_base(uint32_t inst_off) const {
        uint32_t flags = pramin_read32(inst_off);
        uint32_t frame = pramin_read32(inst_off + 8);
        return ((frame & 0xFFFFF000u) | ((flags >> 20) & 0xFFF)) & 0x0FFFFFFFu;   // up to 256 MB of RAM
    }

    // Base address of the DMA object a method parameter names: an object
    // handle, resolved through RAMHT.  Falls back to treating the value as
    // an instance address / 16 when RAMHT has no entry for it.
    uint32_t dma_handle_base(uint32_t handle) const {
        uint32_t inst = ramht_lookup(handle);
        return dma_object_base(inst != ~0u ? inst : (handle & 0xFFFF) << 4);
    }

    // Resolve the push buffer DMA object (CACHE1_DMA_INSTANCE) to its
    // physical base address.  DMA_GET/DMA_PUT are byte offsets relative
    // to this base.
    uint32_t resolve_dma_base() const {
        return dma_object_base((pfifo_regs[pfifo::CACHE1_DMA_INSTANCE / 4] & 0xFFFF) << 4);
    }

    // Side effects of one method dword that the CPU can observe (fences,
    // notifiers, semaphores) plus the surface registers scanout uses.
    // `method` is the method offset / 4.  Returns true when the pusher
    // should stop after the current batch, so the guest can poll a fence
    // before the next one is processed.  *inert (when given) is set when no
    // case handles the method: then no parameter value would make it do
    // anything, as long as the subchannel's class stays the same.
    bool fifo_method(const uint8_t* ram, uint32_t ram_size_bytes,
                     uint32_t subchan, uint32_t method, uint32_t param,
                     bool* inert = nullptr) {
        auto write_ram32 = [&](uint32_t addr, uint32_t v) {
            if (addr <= ram_size_bytes - 4)
                memcpy(const_cast<uint8_t*>(ram) + addr, &v, 4);
        };
        switch (method) {
        case NV_SET_OBJECT / 4: {  // remember the class bound to the subchannel
            uint32_t inst = ramht_lookup(param);
            subchan_class[subchan] = inst != ~0u ? NV_GET(pramin_read32(inst), NV_PGRAPH_CTX_SWITCH1_GRCLASS) : 0u;
            return false;
        }
        case NV_SET_REFERENCE / 4:  // CACHE1_REF, polled by CPU fences
            pfifo_regs[pfifo::CACHE1_REF / 4] = param;
            return false;
        case NV_SET_CONTEXT_DMA_NOTIFIES / 4:
            notifier_ctx[subchan] = param;
            return false;
        case NV_NOTIFY / 4:  // mark the notifier entry completed
            if (notifier_ctx[subchan] != 0) {
                uint32_t entry = dma_handle_base(notifier_ctx[subchan]) + param * 16;
                write_ram32(entry + 12, 0);  // DW3 = status, 0 = completed
            }
            return false;
        default:
            break;
        }

        // NV044 (pattern) SET_MONOCHROME_COLOR0 (0x0310) is
        // NV_PGRAPH_PATT_COLOR0 (0xB10), verbatim; D3D's fences after a
        // software method poll it.
        uint32_t cls = subchan_class[subchan];
        if (cls == NV04_CONTEXT_PATTERN && method == NV044_SET_MONOCHROME_COLOR0 / 4) {
            pgraph_regs[0xB10 / 4] = param;
            return false;
        }
        // Kelvin (NV097) methods; also applied while the subchannel's class
        // is unknown (RAMHT unreadable), as before SET_OBJECT was tracked.
        if (cls != 0 && cls != NV20_KELVIN_PRIMITIVE) {
            if (inert) *inert = true;
            return false;
        }
        switch (method) {
        // Flip counters: NV_PGRAPH_SURFACE READ_3D [26:24], WRITE_3D [22:20],
        // MODULO_3D [30:28] (the CPU's vblank handler advances READ_3D;
        // FLIP_STALL is tick_fifo's).
        case NV097_SET_FLIP_READ / 4:
        case NV097_SET_FLIP_WRITE / 4:
        case NV097_SET_FLIP_MODULO / 4: {
            uint32_t& surf = pgraph_regs[pgraph_ctl::SURFACE / 4];
            surf = method == NV097_SET_FLIP_READ / 4    ? NV_SET(surf, NV_PGRAPH_SURFACE_READ_3D, param & 7u)
                   : method == NV097_SET_FLIP_WRITE / 4 ? NV_SET(surf, NV_PGRAPH_SURFACE_WRITE_3D, param & 7u)
                                                        : NV_SET(surf, NV_PGRAPH_SURFACE_MODULO_3D, param & 7u);
            return false;
        }
        case NV097_FLIP_INCREMENT_WRITE / 4: {
            uint32_t& surf = pgraph_regs[pgraph_ctl::SURFACE / 4];
            const uint32_t modulo = NV_GET(surf, NV_PGRAPH_SURFACE_MODULO_3D);
            const uint32_t w = modulo ? (NV_GET(surf, NV_PGRAPH_SURFACE_WRITE_3D) + 1u) % modulo : 0u;
            surf = NV_SET(surf, NV_PGRAPH_SURFACE_WRITE_3D, w);
            return false;
        }
        case NV097_SET_CONTEXT_DMA_SEMAPHORE / 4:
            semaphore_ctx = param;
            return false;
        case NV097_SET_CONTEXT_DMA_REPORT / 4:
            report_ctx = param;
            return false;
        case NV097_GET_REPORT / 4:
            // A report, as the GPU pusher writes it (pushbuf_parse): D3D's
            // visibility tests poll its status (Halo waits for them).
            // Pixels are not counted: the ZPASS count is 0.
            if (report_ctx != 0) {
                const uint32_t a = (dma_handle_base(report_ctx) + NV_GET(param, NV097_GET_REPORT_OFFSET)) & 0x0FFFFFFCu;
                const uint64_t ns = ptimer_read_ns();   // PTIMER, as TIME_0 / TIME_1 read it
                write_ram32(a + 0, uint32_t(ns & 0xFFFFFFE0u));
                write_ram32(a + 4, uint32_t(ns >> 32) & 0x1FFFFFFFu);
                write_ram32(a + 8, 0);             // ZPASS pixel count
                write_ram32(a + 12, 0);            // status: done
            }
            return false;
        case NV097_SET_SURFACE_CLIP_HORIZONTAL / 4:
        case NV097_SET_SURFACE_CLIP_VERTICAL / 4:
        case NV097_SET_SURFACE_FORMAT / 4:
        case NV097_SET_SURFACE_PITCH / 4:
        case NV097_SET_SURFACE_COLOR_OFFSET / 4:
        case NV097_SET_SURFACE_ZETA_OFFSET / 4:
            pgraph_regs[method] = param;
            return false;
        case NV097_SET_SEMAPHORE_OFFSET / 4:
            semaphore_offset = param;
            return false;
        case NV097_SET_ZSTENCIL_CLEAR_VALUE / 4:
        case NV097_SET_COLOR_CLEAR_VALUE / 4:
        case NV097_SET_CLEAR_RECT_HORIZONTAL / 4:
        case NV097_SET_CLEAR_RECT_VERTICAL / 4:
        case NV097_SET_TEXTURE_PALETTE / 4:
        case NV097_SET_OCCLUDE_ZSTENCIL_EN / 4:
        case NV097_SET_SMOOTHING_CONTROL / 4:
            for (const auto& m : pgraph_ctl::METHOD_MIRRORS)
                if (m.method == method * 4) pgraph_regs[m.reg / 4] = param << m.shift;
            return false;
        case NV097_BACK_END_WRITE_SEMAPHORE_RELEASE / 4:
            // D3D's fences poll the semaphore in memory.
            if (semaphore_ctx != 0)
                write_ram32((dma_handle_base(semaphore_ctx) + semaphore_offset) & 0x0FFFFFFFu, param);
            return true;
        default:
            if (inert) *inert = true;
            return false;
        }
    }

    // Guest RAM as the last tick_fifo saw it (for resume_fifo).
    const uint8_t* fifo_ram = nullptr;
    uint32_t fifo_ram_size = 0;

    // The guest released a PGRAPH stall (acknowledged a trap, gave FIFO
    // access back, advanced the flip read counter): the pusher continues
    // at once, as on hardware, instead of at the next device tick.  D3D
    // relies on that: its trap handler acknowledges the swap software
    // method and the main thread then reuses push buffer memory right
    // behind it.  (Called on the CPU thread, as tick_fifo is: the
    // Nv2aThread pusher is not started.  The GPU pusher runs through the
    // frontend's hook, as for a DMA_GET read, under its lock.  The release
    // usually comes from the trap's ISR: a trap the run raises again must
    // not end the time slice there (that would abandon the ISR's run), it
    // is taken after the ISR returns.)
    bool pusher_sync_in_release = false;
    // PMC_ENABLE holds PFIFO in reset: its registers take the values a
    // console reads then, the pusher's own state follows them.
    void reset_pfifo() {
        if (pusher_barrier) pusher_barrier(lag_user, true);
        for (const auto& [reg, value] : pfifo::RESET_VALUES) pfifo_regs[reg / 4] = value;
        fifo_get = 0;
        fifo_get_valid = cache1_pointers_written = false;
        fifo_run = {};
        dma_state_written = true;
        pull0_written(0);
        update_irq();
    }
    void resume_fifo(Nv2aS0Stats::Cause cause) {
        if (pusher_input) {   // the lag model: a release is an input event
            if (pull0_stopped) return;   // (the puller's re-enable runs it, CACHE1_PULL0)
            const uint32_t k = cause == Nv2aS0Stats::REL_INTR_ACK    ? INPUT_REL_INTR
                             : cause == Nv2aS0Stats::REL_FIFO_ENABLE ? INPUT_REL_FIFO
                             : cause == Nv2aS0Stats::REL_INCREMENT   ? INPUT_INCREMENT : ~0u;
            if (k != ~0u) pusher_input(lag_user, k);
            return;
        }
        if (gpu_pusher) {
            if (pusher_sync && !pusher_syncing) {
                s0.runs_by_cause[cause].add();
                pusher_syncing = true;
                pusher_sync_in_release = true;
                pusher_sync(pusher_sync_user);
                pusher_sync_in_release = false;
                pusher_syncing = false;
            }
        } else if (fifo_ram) {
            tick_fifo(fifo_ram, fifo_ram_size);
        }
    }

    void tick_fifo(const uint8_t* ram, uint32_t ram_size_bytes) {
        fifo_ram = ram;
        fifo_ram_size = ram_size_bytes;
        auto& dma_push = pfifo_regs[pfifo::CACHE1_DMA_PUSH / 4];
        auto& push0    = pfifo_regs[pfifo::CACHE1_PUSH0 / 4];
        auto& dma_get  = pfifo_regs[pfifo::CACHE1_DMA_GET / 4];
        auto& dma_put  = pfifo_regs[pfifo::CACHE1_DMA_PUT / 4];
        auto& status   = pfifo_regs[pfifo::CACHE1_STATUS / 4];
        auto& subr     = pfifo_regs[pfifo::CACHE1_DMA_SUBROUTINE / 4];

        if (gpu_pusher) return;   // the GPU parser consumes the push buffer
        // A software method trap stalls the pusher until the CPU has
        // handled the PGRAPH interrupt and given FIFO access back (as the
        // GPU pusher, run_gpu_pusher).
        if (pgraph_trap_pending) {
            if (trap_holds()) return;
            pgraph_trap_pending = false;
        }
        if (!(dma_push & pfifo::DMA_PUSH_ENABLE)) return;
        if (!(push0 & 1)) return;
        if (pusher_error()) return;
        // Initialize fifo_get from dma_get once push is first enabled with data
        if (!fifo_get_valid && dma_put != 0) {
            fifo_get = dma_get;
            fifo_get_valid = true;
        }
        if (!fifo_get_valid) return;
        if (fifo_get == dma_put) { status = pfifo::STATUS_IDLE; return; }
        status = 0;
        if (ctx_switch_holds()) return;

        uint32_t dma_base = resolve_dma_base();
        uint32_t get = fifo_get;
        uint32_t put = dma_put;
        uint32_t consumed = 0;

        // Dispatch the parameter dwords of a method run at GET, up to
        // `count`: increasing methods advance by one register per dword,
        // non-increasing ones repeat.  A method no case handles does
        // nothing for any parameter: the rest of a non-increasing run
        // (inline vertex data, ARRAY_ELEMENT16 indices...) is skipped, not
        // dispatched dword by dword.  Kelvin NO_OPERATION (0x0100) with a
        // parameter is a software method: it raises the PGRAPH ERROR interrupt
        // (TRAPPED_ADDR/DATA, NSOURCE = NOTIFICATION) and the pusher stops
        // behind it, the rest of the run kept in fifo_run; FLIP_STALL keeps
        // it (and the pusher) in front of itself.  Returns 0 to go on, 1 to
        // stop after the run (a fence), 2 trapped or stalled.
        auto run_methods = [&](uint32_t method, uint32_t subchan, uint32_t count, bool increasing) -> int {
            const uint32_t skip = count * 4;
            bool stop = false, skipping = false;
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t param;
                memcpy(&param, ram + dma_base + get + i * 4, 4);
                const uint32_t m = increasing ? method + i : method;
                const uint32_t cls = subchan_class[subchan];
                const bool kelvin = cls == 0 || cls == NV20_KELVIN_PRIMITIVE;
                // FLIP_STALL waits, before it runs, until the vblank
                // handler has advanced READ_3D past WRITE_3D.
                if (kelvin && m == NV097_FLIP_STALL / 4) {
                    const uint32_t surf = pgraph_regs[pgraph_ctl::SURFACE / 4];
                    if (NV_GET(surf, NV_PGRAPH_SURFACE_READ_3D) == NV_GET(surf, NV_PGRAPH_SURFACE_WRITE_3D)) {
                        get += i * 4;
                        consumed += i;
                        diag_methods += i;
                        fifo_run = {get, m, subchan, count - i, increasing};
                        return 2;
                    }
                }
                bool inert = false;
                if (!skipping && fifo_method(ram, ram_size_bytes, subchan, m, param, &inert))
                    stop = true;
                if (inert && !increasing) {
                    // (NO_OPERATION and FLIP_STALL still act per dword.)
                    if (!(kelvin && (m == NV097_NO_OPERATION / 4 || m == NV097_FLIP_STALL / 4))) break;
                    skipping = true;
                }
                if (kelvin && m == NV097_NO_OPERATION / 4 && param != 0) {
                    const uint32_t channel = pfifo_regs[pfifo::CACHE1_PUSH1 / 4] & 0x1F;
                    pgraph_regs[pgraph_ctl::TRAPPED_ADDR / 4] = NV_FIELD(NV_PGRAPH_TRAPPED_ADDR_MTHD, m) |
                        NV_FIELD(NV_PGRAPH_TRAPPED_ADDR_SUBCH, subchan) | NV_FIELD(NV_PGRAPH_TRAPPED_ADDR_CHID, channel);
                    pgraph_regs[pgraph_ctl::TRAPPED_DATA_LOW / 4] = param;
                    pgraph_regs[pgraph_ctl::NSOURCE / 4] = 1;
                    pgraph_regs[pgraph_ctl::INTR / 4] |= pgraph_ctl::INTR_ERROR;
                    pgraph_trap_pending = true;
                    update_irq();
                    get += (i + 1) * 4;
                    fifo_run = {get, increasing ? m + 1 : m, subchan, count - i - 1, increasing};
                    consumed += i + 1;
                    diag_methods += i + 1;
                    return 2;
                }
            }
            get += skip;
            consumed += count;
            diag_methods += count;
            return stop ? 1 : 0;
        };

        // The rest of a run a trap interrupted (unless GET was moved since).
        if (fifo_run.left && fifo_run.get != get) fifo_run = {};
        if (fifo_run.left) {
            const FifoRun r = fifo_run;
            fifo_run = {};
            if (dma_base + get + r.left * 4 <= ram_size_bytes &&
                run_methods(r.method, r.subchan, r.left, r.increasing) != 0)
                goto fifo_done;
        }

        while (get != put && consumed < MAX_DWORDS_PER_TICK) {
            uint32_t phys = dma_base + get;
            if (phys >= ram_size_bytes || phys + 4 > ram_size_bytes) break;

            uint32_t hdr;
            memcpy(&hdr, ram + phys, 4);
            get += 4;
            consumed++;

            if (hdr == 0) continue;  // NOP

            // OLD_JUMP: bits[31:29]=001, bits[1:0]=00
            if ((hdr & NV_DMA_CMD_OLD_JUMP_MASK) == NV_DMA_CMD_OLD_JUMP) {
                uint32_t target = hdr & NV_DMA_CMD_OLD_JUMP_ADDRESS;
                get = target;
                diag_jumps++;
                continue;
            }

            // JUMP (new style): bits[1:0]=01
            if (NV_IS(hdr, NV_DMA_CMD_TYPE, JUMP)) {
                uint32_t target = hdr & NV_DMA_CMD_JUMP_ADDRESS;
                get = target;
                diag_jumps++;
                continue;
            }

            // CALL: bits[1:0]=10.  Its error and RETURN's as in nv2a_fetch.hpp:
            // a CALL while one is active stores the return address and stops
            // past it, a RETURN without one stops one word past it.
            if (NV_IS(hdr, NV_DMA_CMD_TYPE, CALL)) {
                const bool in_call = (subr & NV_PFIFO_CACHE1_DMA_SUBROUTINE_STATE) != 0;
                subr = (get & NV_PFIFO_CACHE1_DMA_SUBROUTINE_RETURN_OFFSET) | NV_PFIFO_CACHE1_DMA_SUBROUTINE_STATE;
                if (in_call) { raise_pusher_error(1); goto fifo_done; }   // CALL_SUBR_ACTIVE
                get = hdr & NV_DMA_CMD_JUMP_ADDRESS;
                diag_calls++;
                continue;
            }

            if (hdr == NV_DMA_CMD_RETURN) {
                // RETURN: restore GET from saved address.
                if (!(subr & NV_PFIFO_CACHE1_DMA_SUBROUTINE_STATE)) { get += 4; raise_pusher_error(3); goto fifo_done; }   // RET_SUBR_INACTIVE
                get = subr & NV_PFIFO_CACHE1_DMA_SUBROUTINE_RETURN_OFFSET;
                subr = 0;
                continue;
            }

            // Method commands — advance GET past data dwords.
            // Intercept key methods (SET_REFERENCE) for synchronization.
            uint32_t masked = hdr & NV_DMA_CMD_METHODS_MASK;
            if (masked == 0 || masked == NV_DMA_CMD_NON_INCREASING) {
                uint32_t count  = NV_GET(hdr, NV_DMA_CMD_COUNT);
                uint32_t method = (hdr & NV_DMA_CMD_METHOD_OFFSET) / 4;  // method offset / 4
                uint32_t subchan = NV_GET(hdr, NV_DMA_CMD_SUBCHANNEL);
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
                            xlog::print(xlog::Level::debug, "[diag] method=0x%03X (off=0x%04X) subchan=%u count=%u\n",
                                    method, method*4, subchan, count);
                        }
                    }
                }

                // A fence stops the pusher after its run, so the guest can
                // poll it before the next epoch is processed; a trap right
                // behind the software method.
                if (run_methods(method, subchan, count, masked == 0) != 0)
                    goto fifo_done;
            }
            else { get -= 4; raise_pusher_error(4); goto fifo_done; }   // INVALID_CMD
        }
    fifo_done:
        diag_dwords += consumed;
        set_dma_get(get);
    }

    // DMA_GET as the CPU reads it (USER DMA_GET, PFIFO CACHE1_DMA_GET).
    // The hardware pusher consumes the push buffer as soon as PUT moves; the
    // GPU pusher runs lazily.  While PUT is behind GET (the CPU wrapped the
    // ring and the pusher has not followed yet), a stale GET is what D3D's
    // MakeSpace bases its wait on: it then blocks only on the fence of the
    // first kick-off past half its request and refills push buffer the
    // pusher has not read (which the pusher then reads as commands).  So the
    // pusher catches up first: GET is where a fast GPU would be.
    // Both pushers read GET through here: the hook runs whichever pusher
    // the frontend owns (the GPU pusher installs it; the CPU pusher may).
    // Before the CPU pusher has started, USER DMA_GET reads as PUT (idle).
    // The CPU polls the FIFO / PGRAPH idle state (CACHE1_STATUS,
    // RUNOUT_STATUS, CACHE1_DMA_PUSH, PGRAPH STATUS) before it changes state
    // the queued methods use, e.g. pbkit's pb_assign_tile (the tile
    // registers clip 2D blits: Image_blit BlitBeyondWidth): with the GPU
    // pusher, run it first when the push buffer has unread methods, so the
    // registers read idle only once they are consumed.  Once per
    // (PUT, GET) pair: a pusher stalled at a flip or trap is not re-run for
    // every poll.
    uint32_t idle_sync_put = 0xFFFFFFFFu, idle_sync_get = 0xFFFFFFFFu;
    void sync_for_idle_poll(Nv2aS0Stats::Cause cause) {
        const uint32_t put = pfifo_regs[pfifo::CACHE1_DMA_PUT / 4];
        const uint32_t get = pfifo_regs[pfifo::CACHE1_DMA_GET / 4];
        if (pusher_input) return;   // the lag model: the registers say what is committed
        if (!gpu_pusher || !pusher_sync || pusher_syncing) return;
        if (put == get) { s0.norun_put_eq_get[cause].add(); return; }
        if (put == idle_sync_put && get == idle_sync_get) { s0.norun_same_pair[cause].add(); return; }
        s0.runs_by_cause[cause].add();
        pusher_syncing = true;
        pusher_sync(pusher_sync_user);
        pusher_syncing = false;
        idle_sync_put = put;
        idle_sync_get = pfifo_regs[pfifo::CACHE1_DMA_GET / 4];
    }

    // A guest kernel's idle CPU (Executor::halt_hook, at an HLT and after
    // each fast-forwarded tick): the GPU pusher consumes what the CPU queued
    // before it halted, at once, as hardware does while the CPU sleeps.
    // Otherwise it would run only when the time slice ends, while the HLT
    // fast-forwards the device clock: a title waiting for the GPU (Galleon
    // under oxkrnl at "Loading...") saw thousands of seconds of guest time
    // pass per GPU round trip.  Once per (PUT, GET) pair, as for idle
    // polls: a pusher stalled at a flip or trap is not re-run every tick
    // (the vblank ISR or trap acknowledgement that releases it wakes the
    // CPU and resumes the pusher itself, resume_fifo).
    static bool sync_for_halt(void* self) {
        static_cast<Nv2aState*>(self)->sync_for_idle_poll(Nv2aS0Stats::HALT);
        return false;   // fast-forward on: the GPU work took no guest time
    }

    // A CPU store into a page that draws read (Executor::gpu_flush; the
    // renderer watches the pages of the textures its draws sample, the
    // arrays they fetch and the surfaces they load / store): with
    // the GPU pusher, the methods the guest queued run first, as on hardware
    // the GPU works through them while the CPU goes on.  The renderer reads
    // guest RAM only when it runs (once per emulation step and at syncs),
    // so without this a draw queued before the store would see the stored
    // data.  At most once per kick: the decision uses only guest-visible
    // state the CPU thread changes (a DMA_PUT write since the last flush),
    // never the GET the pusher advances, so where a trace is cut does not
    // depend on host timing.  write_flush_wanted runs in the CPU's fault
    // handler: it only reads.
    bool kicked_since_flush = false;
    uint64_t write_flushes = 0;
    static bool write_flush_wanted(void* self) {
        const auto* n = static_cast<const Nv2aState*>(self);
        // (The lag model: the pusher ran at the kick, its draws are done.)
        return n->gpu_pusher && n->pusher_sync && !n->pusher_syncing && n->kicked_since_flush && !n->pusher_input;
    }
    static void write_flush(void* self) {
        auto* n = static_cast<Nv2aState*>(self);
        if (!write_flush_wanted(self)) return;
        n->kicked_since_flush = false;
        // (Nothing left to read: the pusher ran since the kick.)
        if (n->pfifo_regs[pfifo::CACHE1_DMA_PUT / 4] == n->pfifo_regs[pfifo::CACHE1_DMA_GET / 4]) return;
        n->s0.runs_by_cause[Nv2aS0Stats::WRITE_FLUSH].add();
        n->pusher_syncing = true;
        n->pusher_sync(n->pusher_sync_user);
        n->pusher_syncing = false;
        ++n->write_flushes;
    }

    // A push buffer kick (DMA_PUT written): the pages draws read are
    // watched again (Executor::rearm_gpu_reads), for the draws just queued.
    void (*on_kick)(void* user) = nullptr;
    void* on_kick_user = nullptr;

    // S0 counters at a kick (nv2a_s0_stats.hpp).  With
    // XERMU_PB_STORE_STATS=1 only (PusherSync::install_write_flush sets
    // pb_watch): the pages of the push buffer from the oldest unexecuted
    // entry to PUT are write-protected (Executor::watch_ram_writes), and
    // the guest's stores there are classified by s0_pb_store.
    void (*pb_watch)(void* user, uint32_t pa, uint32_t size) = nullptr;
    void* pb_watch_user = nullptr;
    uint32_t pb_arm_lo = 0, pb_arm_hi = 0;   // last armed span (physical, page-aligned)
    void s0_kick(uint32_t put) {
        s0.kick(put);
        if (!pb_watch) return;
        const uint32_t get = pfifo_regs[pfifo::CACHE1_DMA_GET / 4];
        const uint32_t from = s0.pb_held.load(std::memory_order_relaxed) ? s0.pb_committed.load(std::memory_order_relaxed)
                                                                         : get;
        if (put <= from) return;   // (a wrap: not armed)
        const uint32_t base = resolve_dma_base();
        s0.pb_base.store(base, std::memory_order_relaxed);
        pb_arm_lo = (base + from) & ~0xFFFu;
        pb_arm_hi = (base + put + 0xFFFu) & ~0xFFFu;
        s0.pb_arms.add();
        pb_watch(pb_watch_user, base + from, put - from);
    }
    // A guest store into a RAM-watched page at `pa` (Executor::ram_store_probe,
    // the fault handler; before a GPU write flush runs for it).
    static void s0_pb_store(void* self, uint32_t pa) {
        auto* n = static_cast<Nv2aState*>(self);
        if (pa < n->pb_arm_lo || pa >= n->pb_arm_hi) return;   // not a push buffer page armed here
        auto& s = n->s0;
        const uint32_t off  = pa - s.pb_base.load(std::memory_order_relaxed);
        const uint32_t get  = n->pfifo_regs[pfifo::CACHE1_DMA_GET / 4];
        const uint32_t put  = n->pfifo_regs[pfifo::CACHE1_DMA_PUT / 4];
        const uint32_t held = s.pb_held.load(std::memory_order_relaxed);
        const uint32_t committed = held ? s.pb_committed.load(std::memory_order_relaxed) : get;
        Nv2aS0Stats::StoreClass c = Nv2aS0Stats::PB_OUTSIDE;
        if (off >= committed && off < get) c = Nv2aS0Stats::PB_FETCHED;
        else if (off >= get && off < put) {
            // Within the entries CACHE1 still had room for (entries counted
            // as push buffer dwords, headers included: an estimate).
            const uint32_t room = held < 128 ? 128 - held : 0;
            c = !s.pb_stalled.load(std::memory_order_relaxed) ? Nv2aS0Stats::PB_UNFETCHED
                : (off - get) / 4 < room                      ? Nv2aS0Stats::PB_STALLED_NEAR
                                                              : Nv2aS0Stats::PB_STALLED_FAR;
        }
        s.pb_stores[c].add();
    }

    // CACHE1 with the puller stopped (CACHE1_PULL0 access disabled by the guest): the
    // pusher goes on fetching into CACHE1 and stalls when it is full.  On hardware
    // (nxdk_low_level_nv2a_tests pfifo CACHE1 Depth) words reach CACHE1 in 8-byte
    // aligned pairs, a pair is only taken if CACHE1 then holds at most 127 method data
    // entries (headers are not entries), so a stalled batch holds 127 entries when its
    // header is 8-byte aligned and 126 otherwise, and CACHE1 never reads full.  The
    // parser does not run meanwhile (run_gpu_pusher); what the fetcher would have
    // reached is computed from the push buffer, stopping at a JUMP / CALL / RETURN (not
    // modelled).  CACHE1_PUT and DMA_STATE's method count follow it.
    static constexpr uint32_t PULL_STOP_CACHE1_DEPTH = 127;
    bool pull0_stopped = false;
    uint32_t stall_key_get = ~0u, stall_key_put = ~0u, stall_get = 0, stall_dma_state = 0;
    void pull0_written(uint32_t val) {
        pull0_stopped = !(val & 1);
        stall_key_get = stall_key_put = ~0u;
        if (!pull0_stopped) {
            idle_sync_put = idle_sync_get = 0xFFFFFFFFu;   // run the parser again
            pfifo_regs[pfifo::CACHE1_GET / 4] = pfifo_regs[pfifo::CACHE1_PUT / 4];   // the puller drains CACHE1
        }
    }
    // GET as the stalled fetcher reports it.
    uint32_t stalled_get() {
        const uint32_t put = pfifo_regs[pfifo::CACHE1_DMA_PUT / 4], get = pfifo_regs[pfifo::CACHE1_DMA_GET / 4];
        if (get == stall_key_get && put == stall_key_put) return stall_get;
        const uint32_t base = resolve_dma_base();
        auto word = [&](uint32_t g) {
            uint32_t v = 0;
            if (pramin_ram && ram_bytes) memcpy(&v, pramin_ram + ((base + g) & (ram_bytes - 1) & ~3u), 4);
            return v;
        };
        uint32_t pos = get, entries = 0, left = 0, hdr = 0;
        for (bool jump = false; pos != put && !jump;) {
            uint32_t p = pos, e = entries, l = left, h = hdr;
            for (const uint32_t pair_end = (pos | 4u) + 4u; p != pair_end && p != put; p += 4) {
                if (l) { --l; ++e; continue; }
                h = word(p);
                if ((h & 0xE0000003u) == 0x20000000u || (h & 3u) == 1u || (h & 3u) == 2u) { jump = true; break; }   // JUMP / CALL / RETURN
                l = (h >> 18) & 0x7FF;
            }
            if (e > PULL_STOP_CACHE1_DEPTH) break;   // the pair does not fit
            pos = p; entries = e; left = l; hdr = h;
        }
        stall_key_get = get; stall_key_put = put; stall_get = pos;
        // DMA_STATE: METHOD_TYPE [0] (non-increasing), METHOD [12:2], SUBCHANNEL [15:13], METHOD_COUNT [28:18].
        stall_dma_state = left ? (left << 18) | (hdr & 0xE000u) | (hdr & 0x1FFCu) | ((hdr >> 30) == 2u ? 1u : 0u) : 0u;
        if (entries)
            pfifo_regs[pfifo::CACHE1_PUT / 4] = (pfifo_regs[pfifo::CACHE1_GET / 4] + entries * 4) & 0x3FCu;
        return pos;
    }
    // CACHE1_STATUS from CACHE1's PUT and GET entry indices [9:2]: LOW_MARK EMPTY (bit 4)
    // only when they are equal, HIGH_MARK FULL (bit 8) only at exactly 128 entries
    // (nxdk_low_level_nv2a_tests pfifo CACHE1 Status Flags).
    uint32_t cache1_status_from_put_get() const {
        const uint32_t n = ((pfifo_regs[pfifo::CACHE1_PUT / 4] - pfifo_regs[pfifo::CACHE1_GET / 4]) >> 2) & 0xFFu;
        return n == 0 ? pfifo::STATUS_IDLE : n == 128 ? 0x100u : 0u;
    }

    uint32_t get_for_cpu(bool user_area) {
        const uint32_t put = pfifo_regs[pfifo::CACHE1_DMA_PUT / 4];
        const uint32_t get = pfifo_regs[pfifo::CACHE1_DMA_GET / 4];
        if (pull0_stopped) return stalled_get();
        if (lag_busy) return lag_get;
        if (pusher_sync && !pusher_syncing && put < get && !pusher_input) {
            s0.runs_by_cause[Nv2aS0Stats::GET_WRAP].add();
            pusher_syncing = true;
            pusher_sync(pusher_sync_user);
            pusher_syncing = false;
        } else if (put != get && !pusher_input) {
            // A guest that reads GET with the push buffer unread finds the pusher already
            // through it (as on hardware, where it runs while the CPU does): without this
            // it would wait for the step's end (a ~1.4 ms quantum of guest time).
            sync_for_idle_poll(Nv2aS0Stats::POLL_DMA_GET);
        }
        if (user_area && !gpu_pusher && !fifo_get_valid) return put;
        return pfifo_regs[pfifo::CACHE1_DMA_GET / 4];
    }

    // RAMFC's offset in instance memory: NV_PFIFO_RAMFC bits 8:2 are
    // address bits 16:10 (envytools nv4_pfifo.xml, NV10 and later).  The
    // 4627 kernel's value gives 0x11000, past the first 64 KB of PRAMIN,
    // which the top-down layout puts on the kernel's PFN database.
    uint32_t ramfc_base() const { return (pfifo_regs[pfifo::RAMFC / 4] & 0x1FCu) << 8; }

    // Publish the pusher's GET position: CACHE1_DMA_GET, the RAMFC copy in
    // instance memory (the hardware pusher writes it back too) and the
    // CACHE1 idle status.
    void set_dma_get(uint32_t get) {
        fifo_get = get;
        fifo_get_valid = true;
        pfifo_regs[pfifo::CACHE1_DMA_GET / 4] = get;
        if (pramin_ram) {
            uint32_t channel = pfifo_regs[pfifo::CACHE1_PUSH1 / 4] & 0x1F;
            uint32_t ctx_off = ramfc_base() + channel * 64;
            if (uint8_t* p = pramin_ptr(ctx_off + 4)) memcpy(p, &get, 4);   // +4 = GET in the RAMFC entry
        }
        pfifo_regs[pfifo::CACHE1_STATUS / 4] =
            get == pfifo_regs[pfifo::CACHE1_DMA_PUT / 4] ? pfifo::STATUS_IDLE : 0u;
    }
};

// Save states (doc/design/save-states.md): the NV2A's registers and the
// state of its units outside PGRAPH's method state (that is the renderer's:
// the PGRS section), as the guest sees it between two runs: the register
// files, instance memory, CRTC and DAC, vblank and PTIMER (the monotonic
// step, the alarm check), the DMA pusher's position and run, the pull side
// and the lag model's registers, and the stalled fetcher's and the idle
// poll's keys (what they hold was computed from guest RAM that may have
// changed since: recomputing it after a load could answer otherwise).  Not
// saved: host links and callbacks, the PTIMER clock cache (reset by
// nv2a_after_load), statistics and diagnostics.
template<class Ar> void state(Ar& ar, Nv2aState::FifoRun& r) { ar(r.get, r.method, r.subchan, r.left, r.increasing); }
template<class Ar> void state(Ar& ar, Nv2aState& n) {
    ar(n.pmc_regs, n.pbus_regs, n.pfifo_regs, n.pvideo_regs, n.ptimer_regs, n.pfb_regs, n.pgraph_regs, n.pcrtc_regs,
       n.pramdac_regs, n.pramin, n.pramin_ram_base, n.pramin_ram_size, n.pramin_reversed, n.pramin_top,
       n.ptimer_offset, n.ptimer_last, n.alarm_prev, n.alarm_prev_valid, n.pbus_pci_mirror);
    ar(n.av_mode, n.av_format, n.av_pitch, n.crtc_index, n.crtc_cr, n.dac_palette, n.dac_write_pos, n.dac_read_pos,
       n.dac_palette_written, n.vblank_counter, n.vblank_count, n.refresh_num, n.refresh_den, n.raster_lines,
       n.vblank_len, n.vblank_rem);
    ar(n.fifo_get, n.fifo_get_valid, n.cache1_pointers_written, n.gpu_pusher, n.pgraph_trap_pending, n.pgraph_hung,
       n.pgraph_held, n.dma_state_written, n.ctx_switch1_written, n.kelvin_disabled, n.cache1_methods, n.fifo_run,
       n.lag_busy, n.lag_get, n.lag_next_due, n.notifier_ctx, n.subchan_class, n.semaphore_ctx, n.report_ctx,
       n.semaphore_offset, n.rdi_bank0, n.rdi_bank1, n.rdi_apart, n.pull0_stopped, n.ctx_switch_wait, n.ctx_time_ns);
    ar(n.idle_sync_put, n.idle_sync_get, n.stall_key_get, n.stall_key_put, n.stall_get, n.stall_dma_state);
}
// After a load: the PTIMER clock cache recomputed from the loaded fields.
inline void nv2a_after_load(Nv2aState& n) { n.ptimer_cc = {}; }

// ========================== MMIO Handlers ==================================

// XERMU_NV2A_MMIO=1: every guest access to the NV2A's registers, logged (xlog trace),
// "NV W <offset> <value>" and "NV R <offset> <value>" (a read repeated with
// the same value is counted, "NV   (xN)", not printed again), to diff the
// GPU set-up of two boots (HLE against a kernel of its own, say).
inline bool nv2a_mmio_trace() {
    static const bool on = getenv("XERMU_NV2A_MMIO") != nullptr;
    return on;
}
inline void nv2a_mmio_trace_read(uint32_t off, uint32_t v) {
    static uint32_t last_off = ~0u, last_v = 0, repeats = 0;
    if (off == last_off && v == last_v) { ++repeats; return; }
    if (repeats) xlog::print(xlog::Level::trace, "NV   (x%u)\n", repeats);
    repeats = 0;
    last_off = off;
    last_v = v;
    xlog::print(xlog::Level::trace, "NV R %06X %08X\n", off, v);
}

inline uint32_t nv2a_read_impl(uint32_t pa, unsigned size, void* user);
inline uint32_t nv2a_read(uint32_t pa, unsigned size, void* user) {
    const uint32_t v = nv2a_read_impl(pa, size, user);
    if (nv2a_mmio_trace()) nv2a_mmio_trace_read(pa - NV2A_BASE, v);
    return v;
}
inline uint32_t nv2a_read_impl(uint32_t pa, unsigned size, void* user) {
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
        // DMA_STATE: the pusher's method state (apply_pusher_effects), or the
        // stalled fetcher's behind a stopped puller, with the error code
        // [31:29].  No busy bit: idle, bit 0 is METHOD_TYPE (Emusyne hardware
        // research, raddad772: mk_pfifo_shadow, 1D91h after a non-increasing
        // header).
        if (r == pfifo::CACHE1_DMA_STATE) {
            const uint32_t error = nv->pfifo_regs[r / 4] & pfifo::DMA_STATE_ERROR;
            if (nv->pull0_stopped && !error) { nv->stalled_get(); return nv->stall_dma_state; }
            return nv->pfifo_regs[r / 4];
        }
        // Emulator extension (not on hardware; PFIFO 0x1F00-0x1F0C is unused):
        // DMA pusher statistics for tests.
        if (r == 0x1F00) return nv->diag_methods;
        if (r == 0x1F04) return nv->diag_dwords;
        if (r == 0x1F08) return nv->diag_jumps;
        if (r == 0x1F0C) return nv->diag_calls;
        if (r == pfifo::CACHE1_DMA_GET) return nv->get_for_cpu(false);
        // CACHE0 holds one entry (PUT and GET are one bit): full with PUT off GET.
        if (r == pfifo::CACHE0_STATUS)
            return nv->pfifo_regs[pfifo::CACHE0_PUT / 4] != nv->pfifo_regs[pfifo::CACHE0_GET / 4] ? pfifo::CACHE0_STATUS_FULL
                                                                                                 : pfifo::CACHE0_STATUS_EMPTY;
        if (r == pfifo::CACHE1_DMA_PUSH && nv->lag_busy) return nv->pfifo_regs[r / 4] | 0x10u;
        if (r == pfifo::CACHE1_STATUS || r == pfifo::CACHE1_PUT) {
            if (nv->pull0_stopped) nv->stalled_get();
            // CACHE1 holds entries only while the puller is stopped or the guest moved PUT / GET.
            if (nv->pull0_stopped || ((nv->pfifo_regs[pfifo::CACHE1_PUT / 4] ^ nv->pfifo_regs[pfifo::CACHE1_GET / 4]) & 0x3FCu))
                return r == pfifo::CACHE1_PUT ? nv->pfifo_regs[r / 4] : nv->cache1_status_from_put_get();
        }
        if (r == pfifo::CACHE1_STATUS || r == pfifo::RUNOUT_STATUS || r == pfifo::CACHE1_DMA_PUSH)
            nv->sync_for_idle_poll(r == pfifo::CACHE1_STATUS   ? Nv2aS0Stats::POLL_CACHE1_STATUS
                                   : r == pfifo::RUNOUT_STATUS ? Nv2aS0Stats::POLL_RUNOUT_STATUS
                                                               : Nv2aS0Stats::POLL_DMA_PUSH);
        if (r / 4 < Nv2aState::PFIFO_COUNT) return nv->pfifo_regs[r / 4];
        return 0;
    }
    // --- PVIDEO (0x008000) ---
    if (off >= 0x008000 && off < 0x009000) {
        uint32_t r = off - 0x008000;
        if (r == pvideo::STOP) return 0;
        if (r / 4 < Nv2aState::PVIDEO_COUNT) return nv->pvideo_regs[r / 4];
        return 0;
    }
    // --- PTIMER (0x009000) ---
    if (off >= 0x009000 && off < 0x00A000) {
        uint32_t r = off - 0x009000;
        if (r == ptimer::TIME_0 || r == ptimer::TIME_1) {
            const uint64_t ns = nv->ptimer_read_ns();
            if (nv->alarm_check(ns)) nv->update_irq();
            return r == ptimer::TIME_0 ? uint32_t(ns) & 0xFFFFFFE0u : uint32_t(ns >> 32) & 0x1FFFFFFFu;
        }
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
        if (r == pgraph_ctl::STATUS) nv->sync_for_idle_poll(Nv2aS0Stats::POLL_PGRAPH_STATUS);
        if (r == pgraph_ctl::RDI_DATA) return nv->rdi_read_data();
        if (r == pgraph_ctl::STATUS && (nv->lag_busy || nv->pgraph_trap_pending || nv->pgraph_held)) return nv->pgraph_regs[r / 4] | 1u;
        if (r == pgraph_ctl::CTX_SWITCH1 && !nv->kelvin_disabled && (nv->pgraph_regs[r / 4] & 0xFFu) == 0)
            return nv->pgraph_regs[r / 4] | 0x97u;
        if (r == pgraph_ctl::CTX_CONTROL) return nv->ctx_control_read();
        if (r / 4 < Nv2aState::PGRAPH_COUNT) return nv->pgraph_regs[r / 4];
        return 0;
    }
    // 0x410000-0x5FFFFF: a console reads 0x00000010 at +0x0000 and +0x1D90
    // of each 64 KB block there, and writes do nothing
    // (nxdk_low_level_nv2a_tests PR #26).
    if (off >= 0x410000 && off < 0x600000) return 0x10;
    // --- PCRTC (0x600000) ---
    if (off >= 0x600000 && off < 0x601000) {
        uint32_t r = off - 0x600000;
        // RASTER: the current scanline, from vblank_counter over the
        // frame's lines (raster_total).
        if (r == pcrtc::RASTER) {
            uint32_t line = uint32_t(uint64_t(nv->vblank_counter) * nv->raster_total() / nv->vblank_period());
            return line;
        }
        if (r / 4 < Nv2aState::PCRTC_COUNT) return nv->pcrtc_regs[r / 4];
        return 0;
    }
    // --- PRMCIO (0x601000): byte lanes; the CRTC index/data pair ---
    if (off >= 0x601000 && off < 0x602000) {
        uint32_t v = 0;
        for (unsigned i = 0; i < size && i < 4; ++i) {
            const uint32_t r = off - 0x601000 + i;
            uint8_t b = 0;
            if (r == prmcio::CRX) b = nv->crtc_index;
            else if (r == prmcio::CR) b = nv->crtc_cr[nv->crtc_index];
            else if (r == prmcio::INPUT_STATUS_1) b = nv->input_status_1();
            v |= uint32_t(b) << (8 * i);
        }
        return v;
    }
    // --- PRMDIO (0x681000): byte lanes; the DAC palette ports ---
    if (off >= 0x681000 && off < 0x682000) {
        uint32_t v = 0;
        for (unsigned i = 0; i < size && i < 4; ++i) {
            const uint32_t r = off - 0x681000 + i;
            uint8_t b = 0;
            if (r == prmdio::WRITE_MODE_ADDRESS) b = uint8_t(nv->dac_write_pos / 3);
            else if (r == prmdio::PALETTE_DATA) {
                b = nv->dac_palette[nv->dac_read_pos];
                nv->dac_read_pos = uint16_t((nv->dac_read_pos + 1) % (256 * 3));
            }
            v |= uint32_t(b) << (8 * i);
        }
        return v;
    }
    // --- PRAMDAC (0x680000) ---
    if (off >= 0x680000 && off < 0x681000) {
        uint32_t r = off - 0x680000;
        if (r / 4 < Nv2aState::PRAMDAC_COUNT) return nv->pramdac_regs[r / 4];
        return 0;
    }
    // --- PRAMIN (0x700000) ---
    if (off >= 0x700000 && off < 0x800000) {
        uint32_t r = off - 0x700000;
        // If guest RAM backing is set, redirect to GPU instance memory in RAM.
        if (const uint8_t* p = nv->pramin_ptr(r)) {
            uint32_t v;
            memcpy(&v, p, 4);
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
            // The DMA pusher's position.
            return nv->get_for_cpu(true);
        }
        if (chan_off == 0x40)
            return nv->pfifo_regs[pfifo::CACHE1_DMA_PUT / 4];
        if (chan_off == 0x48)
            return nv->pfifo_regs[pfifo::CACHE1_REF / 4];
        static int user_diag = 0;
        if (user_diag < 5) { user_diag++; xlog::print(xlog::Level::debug, "[diag] USER read: chan_off=0x%X\n", chan_off); }
        return 0;
    }

    return 0;
}

inline void nv2a_write_impl(uint32_t pa, uint32_t val, unsigned size, void* user);
inline void nv2a_write(uint32_t pa, uint32_t val, unsigned size, void* user) {
    if (nv2a_mmio_trace()) xlog::print(xlog::Level::trace, "NV W %06X %08X\n", pa - NV2A_BASE, val);
    nv2a_write_impl(pa, val, size, user);
}
inline void nv2a_write_impl(uint32_t pa, uint32_t val, unsigned size, void* user) {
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
        if (off == pmc::ENABLE) {
            val &= pmc::ENABLE_MASK;
            // PGRAPH held in reset: FIFO access back on, no error source
            // (Emusyne hardware research, raddad772: pmc_clear's fresh starts
            // read FIFO 1 and NSOURCE 0 after one; the trapped method stays).
            if (!(val & pmc::ENABLE_PGRAPH)) {
                nv->pgraph_regs[pgraph_ctl::FIFO / 4]    = 1;
                nv->pgraph_regs[pgraph_ctl::NSOURCE / 4] = 0;
            }
            if ((nv->pmc_regs[pmc::ENABLE / 4] & pmc::ENABLE_PFIFO) && !(val & pmc::ENABLE_PFIFO)) nv->reset_pfifo();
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
        // The lag model: a write of the pusher's own state commits what is
        // pending first.  DMA_PUSH and DMA_SUBROUTINE writes do not wait for
        // the GPU then (Nv2aLagModelT::barrier: what the guest reads after
        // the barrier is final without it); titles write them at a high rate
        // (Half-Life 2 pauses the pusher, DMA_PUSH, about 90 times a second;
        // Turok - Evolution's interrupt handler writes DMA_SUBROUTINE at each
        // of its push buffer's traps, about 100 times a frame).
        if (nv->pusher_barrier && (r == pfifo::CACHE1_DMA_GET || r == pfifo::CACHE1_PUSH0 || r == pfifo::CACHE1_PUSH1 ||
                                   r == pfifo::CACHE1_DMA_PUSH || r == pfifo::CACHE1_DMA_SUBROUTINE ||
                                   r == pfifo::CACHE1_DMA_STATE || r == pfifo::CACHE1_PULL0))
            nv->pusher_barrier(nv->lag_user, r != pfifo::CACHE1_DMA_PUSH && r != pfifo::CACHE1_DMA_SUBROUTINE);
        // (The lag model: bit 4 of DMA_PUSH, busy, is status the read adds;
        // a read-modify-write, as pbkit's `&= STATUS_RUNNING`, must not
        // store it, or the register reads busy for good.)
        if (r == pfifo::CACHE1_DMA_PUSH && nv->pusher_input) val &= ~0x10u;
        if (r == pfifo::CACHE1_DMA_SUBROUTINE) val &= NV_PFIFO_CACHE1_DMA_SUBROUTINE_WRITABLE;
        val &= pfifo::cache0_writable(r);
        const uint32_t old_chid = nv->pfifo_regs[pfifo::CACHE1_PUSH1 / 4] & pfifo::PUSH1_CHID;
        // Store register first
        if (r / 4 < Nv2aState::PFIFO_COUNT) nv->pfifo_regs[r / 4] = val;
        if (r == pfifo::INTR_EN) nv->update_irq();
        if (r == pfifo::CACHE1_DMA_STATE) nv->dma_state_written = true;

        // DMA_GET is the pusher's position: a write moves it.
        if (r == pfifo::CACHE1_DMA_GET) {
            nv->fifo_get = val;
            nv->fifo_get_valid = true;
            // GET moved onto PUT with nothing in flight (CACHE1 empty, as
            // after pbkit's recovery from a pusher error): the pusher will
            // not run to say it is idle.
            if (val == nv->pfifo_regs[pfifo::CACHE1_DMA_PUT / 4] && !nv->lag_busy && !nv->pgraph_trap_pending)
                nv->pfifo_regs[pfifo::CACHE1_STATUS / 4] = pfifo::STATUS_IDLE;
        }
        // Diagnostic: DMA_GET writes
        if (r == pfifo::CACHE1_DMA_GET) {
            static int get_diag = 0;
            if (get_diag < 10) { get_diag++; xlog::print(xlog::Level::debug, "[diag] PFIFO DMA_GET write: val=0x%X (count=%d)\n", val, get_diag); }
        }

        // A direct DMA_PUT write (Xbox D3D writes PFIFO CACHE1_DMA_PUT at
        // 0xFD003240, not the USER channel's PUT at 0xFD800040) is a kick.  It
        // does not enable the pusher: D3D's device set-up writes PUT = 0 with
        // PUSH0 off, while GET still holds the old buffer's end, and enables
        // the pusher only after GET = 0 (a kick that ran there replayed the
        // old buffer under the lag model, Fuzion Frenzy).  Do NOT seed GET —
        // the kernel sets GET via RAMFC context.
        if (r == pfifo::CACHE1_DMA_PUT) {
            static int put_diag_count = 0;
            if (put_diag_count < 10) { put_diag_count++; xlog::print(xlog::Level::debug, "[diag] PFIFO DMA_PUT write: val=0x%X (count=%d)\n", val, put_diag_count); }
            nv->kicked_since_flush = true;
            nv->s0_kick(val);
            if (nv->on_kick) nv->on_kick(nv->on_kick_user);
            if (nv->pusher_input && !nv->pull0_stopped) nv->pusher_input(nv->lag_user, Nv2aState::INPUT_KICK);
        }

        // When CACHE1_PUSH1 selects another channel, load DMA_PUT/DMA_GET
        // from the channel's RAMFC context in PRAMIN.  Rewriting the current
        // channel keeps live pointers (RAMFC holds a stale copy: a restore
        // of PUSH1 brought back PUT = 0, and the pusher ran through old push
        // buffer memory towards it).  PUSH1 of the same channel and enabling
        // PUSH0 load it only while CACHE1 holds no pointers: hardware does not
        // reload the context there, and pointers written directly to
        // CACHE1_DMA_PUT/GET must survive, zero ones included.  Halo's
        // second device set-up was seen to write GET = PUT = 0 after the
        // channel select, then PUT; a load at PUSH0 brought back the GET of
        // the first device's push buffer from RAMFC, and the GPU pusher
        // looped through that buffer, never meeting the new PUT (the CPU
        // pusher, which follows its own fifo_get, went on from 0).
        if (r == pfifo::CACHE1_PULL0) nv->pull0_written(val);
        if (r == pfifo::CACHE1_DMA_PUT || r == pfifo::CACHE1_DMA_GET) nv->cache1_pointers_written = true;
        const bool cache1_empty = nv->pfifo_regs[pfifo::CACHE1_DMA_PUT / 4] == 0 &&
                                  nv->pfifo_regs[pfifo::CACHE1_DMA_GET / 4] == 0 &&
                                  !nv->cache1_pointers_written;
        const bool chid_changed = r == pfifo::CACHE1_PUSH1 && (val & pfifo::PUSH1_CHID) != old_chid;
        if (r == pfifo::CACHE1_PUSH1) nv->cache1_pointers_written = false;
        if (chid_changed || (cache1_empty && (r == pfifo::CACHE1_PUSH1 || (r == pfifo::CACHE1_PUSH0 && (val & 1))))) {
            uint32_t ramfc_reg = nv->pfifo_regs[pfifo::RAMFC / 4];
            uint32_t ramfc_base = nv->ramfc_base();
            uint32_t channel = nv->pfifo_regs[pfifo::CACHE1_PUSH1 / 4] & 0x1F;
            // NV2A: 64 bytes per channel context in RAMFC
            uint32_t ctx_off = ramfc_base + channel * 64;
            // Try reading from pramin_ram first, then internal pramin[].
            uint32_t put = 0, get = 0;
            if (nv->pramin_ram) {
                if (const uint8_t* p = nv->pramin_ptr(ctx_off)) memcpy(&put, p, 4);
                if (const uint8_t* p = nv->pramin_ptr(ctx_off + 4)) memcpy(&get, p, 4);
                xlog::print(xlog::Level::debug, "[diag] RAMFC load: base=0x%X ctx_off=0x%X -> PUT=0x%X GET=0x%X\n",
                    nv->pramin_ram_base, ctx_off, put, get);
            } else {
                xlog::print(xlog::Level::debug, "[diag] RAMFC load: pramin_ram=NULL, using internal pramin[]\n");
            }
            if (put == 0 && get == 0 && ctx_off + 64 <= Nv2aState::PRAMIN_SIZE) {
                memcpy(&put, nv->pramin + ctx_off + 0, 4);
                memcpy(&get, nv->pramin + ctx_off + 4, 4);
                xlog::print(xlog::Level::debug, "[diag] RAMFC fallback: pramin[0x%X] -> PUT=0x%X GET=0x%X\n", ctx_off, put, get);
            }

            if (put != 0 || get != 0) {
                nv->pfifo_regs[pfifo::CACHE1_DMA_PUT / 4] = put;
                nv->pfifo_regs[pfifo::CACHE1_DMA_GET / 4] = get;
                nv->fifo_get = get;   // the pusher's position follows the loaded GET
                nv->fifo_get_valid = true;
                // RAMFC context loaded — push is active.
                nv->pfifo_regs[pfifo::CACHE1_DMA_PUSH / 4] |= pfifo::DMA_PUSH_ENABLE;
                nv->pfifo_regs[pfifo::CACHE1_PUSH0 / 4] |= 1;
                xlog::print(xlog::Level::debug, "[diag] RAMFC loaded: ch=%u PUT=0x%X GET=0x%X (ramfc_reg=0x%X ramfc_base=0x%X)\n",
                    channel, put, get, ramfc_reg, ramfc_base);
            }
        }

        // The lag model: such a write (after the barrier above) can start
        // the pusher, as the sync model's next idle poll or step would.
        // (Not while the puller is stopped: the kick waits for CACHE1_PULL0, stalled_get.)
        if (nv->pusher_input && !nv->pull0_stopped &&
            (r == pfifo::CACHE1_DMA_GET || r == pfifo::CACHE1_PUSH0 || r == pfifo::CACHE1_PUSH1 ||
             r == pfifo::CACHE1_DMA_PUSH || r == pfifo::CACHE1_DMA_SUBROUTINE || r == pfifo::CACHE1_DMA_STATE ||
             r == pfifo::CACHE1_PULL0))
            nv->pusher_input(nv->lag_user, Nv2aState::INPUT_REG);

        bool notify = (r == pfifo::CACHE1_DMA_PUT  ||
                       r == pfifo::CACHE1_PUSH0     ||
                       r == pfifo::CACHE1_DMA_PUSH  ||
                       r == pfifo::CACHE1_DMA_GET   ||
                       r == pfifo::CACHE1_DMA_STATE);


        if (notify && nv->fifo_notify)
            nv->fifo_notify(nv->fifo_notify_user);
        return;
    }
    // --- PVIDEO (0x008000) ---
    if (off >= 0x008000 && off < 0x009000) {
        uint32_t r = off - 0x008000;
        if (r == pvideo::INTR) { nv->pvideo_regs[r / 4] &= ~val; nv->update_irq(); return; }
        // STOP bit 0 tears the overlay down: BUFFER reads 0 again (titles
        // poll it after stopping, Gauntlet Dark Legacy among them).
        if (r == pvideo::STOP) { if (val & 1) nv->pvideo_regs[pvideo::BUFFER / 4] = 0; return; }
        if (r / 4 < Nv2aState::PVIDEO_COUNT) nv->pvideo_regs[r / 4] = val;
        if (r == pvideo::BUFFER && val) ++nv->diag_overlay_frames;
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
        if (r == ptimer::NUM || r == ptimer::DEN) { nv->ptimer_set_ratio(r, val); return; }
        if (r == ptimer::ALARM_0) {
            nv->ptimer_regs[r / 4] = val & ptimer::ALARM_MASK;
            nv->alarm_rebase();   // an alarm behind TIME_0 waits for the wrap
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
        if (r == pgraph_ctl::INTR) {
            nv->pgraph_regs[r / 4] &= ~val;
            // The error's source clears with its acknowledgement (Emusyne
            // hardware research, raddad772: NSOURCE reads 0 once pbkit's
            // handler has taken the error).
            if (val & pgraph_ctl::INTR_ERROR) nv->pgraph_regs[pgraph_ctl::NSOURCE / 4] = 0;
            nv->update_irq();
            if (nv->pgraph_trap_pending || nv->ctx_switch_wait) nv->resume_fifo(Nv2aS0Stats::REL_INTR_ACK);
            return;
        }
        if (r == pgraph_ctl::RDI_DATA) { nv->rdi_write_data(val); return; }
        // CTX_TRIGGER: load or save the context (pgraph_context_read_in).
        if (r == pgraph_ctl::CTX_TRIGGER) {
            nv->pgraph_regs[r / 4] = val;
            if (NV_TEST(val, NV_PGRAPH_CHANNEL_CTX_TRIGGER_WRITE_OUT)) nv->pgraph_context_write_out();
            if (NV_TEST(val, NV_PGRAPH_CHANNEL_CTX_TRIGGER_READ_IN)) nv->pgraph_context_read_in();
            return;
        }
        if (r == pgraph_ctl::CTX_CONTROL) { nv->ctx_control_write(val); return; }
        // REF_CNT (0xB10) is read-only — only written via NV097_SET_REFERENCE method
        if (r == 0xB10) return;
        // INCREMENT: the vblank handler advances the flip read counter.
        if (r == pgraph_ctl::INCREMENT) {
            if (val & pgraph_ctl::INCREMENT_READ_3D) {
                uint32_t& s = nv->pgraph_regs[pgraph_ctl::SURFACE / 4];
                const uint32_t modulo = NV_GET(s, NV_PGRAPH_SURFACE_MODULO_3D);
                s = NV_SET(s, NV_PGRAPH_SURFACE_READ_3D, modulo ? (NV_GET(s, NV_PGRAPH_SURFACE_READ_3D) + 1u) % modulo : 0u);
                nv->s0.flips.add();
                nv->resume_fifo(Nv2aS0Stats::REL_INCREMENT);
            }
            return;
        }
        if ((r == pgraph_ctl::SURFACE || r == pgraph_ctl::CTX_SWITCH1 || r == pgraph_ctl::DEBUG_7) && nv->pusher_barrier) nv->pusher_barrier(nv->lag_user, true);
        if (r == pgraph_ctl::CTX_SWITCH1) nv->ctx_switch1_written = true;
        if (r / 4 < Nv2aState::PGRAPH_COUNT) nv->pgraph_regs[r / 4] = val;
        if (r == pgraph_ctl::INTR_EN) nv->update_irq();
        if (r == pgraph_ctl::FIFO && (val & 1) && (nv->pgraph_trap_pending || nv->ctx_switch_wait))
            nv->resume_fifo(Nv2aS0Stats::REL_FIFO_ENABLE);
        return;
    }
    // --- PCRTC (0x600000) ---
    if (off >= 0x600000 && off < 0x601000) {
        uint32_t r = off - 0x600000;
        if (r == pcrtc::INTR) { nv->pcrtc_regs[r / 4] &= ~val; nv->update_irq(); return; }
        if (r / 4 < Nv2aState::PCRTC_COUNT) nv->pcrtc_regs[r / 4] = val;
        if (r == pcrtc::START) {
            ++nv->diag_scanouts;
            static int pcrtc_diag = 0;
            if (pcrtc_diag++ < 3)
                xlog::print(xlog::Level::debug, "[diag] PCRTC_START write: 0x%X\n", val);
        }
        if (r == pcrtc::INTR_EN) nv->update_irq();
        return;
    }
    // --- PRMCIO (0x601000): byte lanes; the CRTC index/data pair ---
    if (off >= 0x601000 && off < 0x602000) {
        for (unsigned i = 0; i < size && i < 4; ++i) {
            const uint32_t r = off - 0x601000 + i;
            const uint8_t b = uint8_t(val >> (8 * i));
            if (r == prmcio::CRX) nv->crtc_index = b;
            else if (r == prmcio::CR) nv->crtc_cr[nv->crtc_index] = b;
        }
        return;
    }
    // --- PRMDIO (0x681000): byte lanes; the DAC palette ports ---
    if (off >= 0x681000 && off < 0x682000) {
        for (unsigned i = 0; i < size && i < 4; ++i) {
            const uint32_t r = off - 0x681000 + i;
            const uint8_t b = uint8_t(val >> (8 * i));
            if (r == prmdio::WRITE_MODE_ADDRESS) nv->dac_write_pos = uint16_t(b * 3);
            else if (r == prmdio::READ_MODE_ADDRESS) nv->dac_read_pos = uint16_t(b * 3);
            else if (r == prmdio::PALETTE_DATA) {
                nv->dac_palette[nv->dac_write_pos] = b;
                nv->dac_write_pos = uint16_t((nv->dac_write_pos + 1) % (256 * 3));
                nv->dac_palette_written = true;
            }
        }
        return;
    }
    // --- PRAMDAC (0x680000) ---
    if (off >= 0x680000 && off < 0x681000) {
        uint32_t r = off - 0x680000;
        if (r == pramdac::MODE_HANDSHAKE)
            val = (val & ~pramdac::MODE_HANDSHAKE_ACK) | (val & pramdac::MODE_HANDSHAKE_REQ ? pramdac::MODE_HANDSHAKE_ACK : 0);
        if (r / 4 < Nv2aState::PRAMDAC_COUNT) nv->pramdac_regs[r / 4] = val;
        return;
    }
    // --- PRAMIN (0x700000) ---
    if (off >= 0x700000 && off < 0x800000) {
        uint32_t r = off - 0x700000;
        nv->pramin_write32(r, val);
        return;
    }
    // --- USER (0x800000): GPU channel control area ---
    if (off >= 0x800000) {
        uint32_t chan_off = off & 0xFFFF;
        if (chan_off == 0x40) {
            static int user_put_count = 0;
            if (user_put_count < 10) { user_put_count++; xlog::print(xlog::Level::debug, "[diag] USER PUT write: val=0x%X (count=%d)\n", val, user_put_count); }
            // DMA_PUT: update PFIFO registers and ensure push is enabled.
            // Do NOT seed GET here — in nboxkrnl mode, the kernel initializes
            // GET=0 (via RAMFC) and fills the push buffer from 0..PUT.
            // Seeding GET=PUT would skip all initial commands.
            nv->pfifo_regs[pfifo::CACHE1_DMA_PUT / 4] = val;
            nv->pfifo_regs[pfifo::CACHE1_DMA_PUSH / 4] |= pfifo::DMA_PUSH_ENABLE;
            nv->pfifo_regs[pfifo::CACHE1_PUSH0 / 4] |= 1;
            nv->kicked_since_flush = true;
            nv->s0_kick(val);
            if (nv->on_kick) nv->on_kick(nv->on_kick_user);
            if (nv->pusher_input && !nv->pull0_stopped) nv->pusher_input(nv->lag_user, Nv2aState::INPUT_KICK);
            if (nv->fifo_notify)
                nv->fifo_notify(nv->fifo_notify_user);
        }
        return;
    }
}

} // namespace systems::xbox
