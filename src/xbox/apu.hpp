#pragma once
// MCPX APU — Voice/Global/Encode Processors.
//
// Flat register file indexed by MMIO offset / 4, matching the PGRAPH
// pattern.  Named constants in the papu:: namespace mirror NV_PAPU_*
// register offsets from the hardware documentation.  The Global Processor
// DSP runs DirectSound's DSP program (apu_dsp.hpp); the GP window at
// +0x30000 maps its memories and reset control.
//
// Threads (device_events.hpp).  The register file, the voice processor's
// front end (methods, traps, the idle-voice queue) and the interrupt belong
// to the CPU thread.  Each frame's work, the setup engine's voice-list scan
// and the GP DSP run, is a job on the APU thread: the CPU thread starts it
// at the frame's device time with a copy of the registers it uses, and the
// frame's guest-visible results (XGSCNT, the voice-list and FIFO pointers,
// the idle voices and so the FE traps and the interrupt) are committed on
// the CPU thread APU_COMMIT_LAG_TICKS later, at most one frame: the CPU
// waits there if the frame is not done.  The GP's memories belong to the
// frame job while it runs: CPU accesses to the GP window wait for it.  The
// GP's DMA reads and writes guest RAM from the APU thread.
#include "address_map.hpp"
#include "apu_dsp.hpp"
#include "device_events.hpp"
#include "cpu/log.hpp"
#include <cstdint>
#include <cstring>
#include <cmath>
#include <deque>

namespace xbox {

// ========================== NV_PAPU Register Offsets =======================
// Offsets are relative to APU_BASE (0xFE800000).

namespace papu {

// Front-end (FE) — command processor
static constexpr uint32_t ISTS        = 0x1000;  // interrupt status (W1C)
static constexpr uint32_t IEN         = 0x1004;  // interrupt enable
static constexpr uint32_t FECTL       = 0x1100;  // FE control (method mode)
static constexpr uint32_t FECV        = 0x1110;  // FE current voice
static constexpr uint32_t FEAV        = 0x1118;  // FE active voice
static constexpr uint32_t FESTATE     = 0x1108;  // FE state
static constexpr uint32_t FESTATUS    = 0x110C;  // FE status
static constexpr uint32_t FENADDR     = 0x115C;  // FE notifier base (PA)
static constexpr uint32_t FEDECMETH   = 0x1300;  // FE method being decoded (trap)
static constexpr uint32_t FEDECPARAM  = 0x1304;  // its parameter
static constexpr uint32_t FETFORCE0   = 0x1500;  // FE test force 0
static constexpr uint32_t FETFORCE1   = 0x1504;  // FE test force 1 (SE2FE_IDLE_VOICE)

// Setup engine (SE) — voice/scatter-gather configuration
static constexpr uint32_t SECTL       = 0x2000;  // SE control (XCNTMODE)
static constexpr uint32_t XGSCNT      = 0x200C;  // global sample counter
static constexpr uint32_t VPVADDR     = 0x202C;  // VP voice list base address
static constexpr uint32_t VPSGEADDR   = 0x2030;  // VP scatter-gather base
static constexpr uint32_t VPSSLADDR   = 0x2034;  // VP SSL (sample start list)
static constexpr uint32_t GPSADDR     = 0x2040;  // GP scratch address
static constexpr uint32_t GPFADDR     = 0x2044;  // GP frame address
static constexpr uint32_t EPSADDR     = 0x2048;  // EP scratch address
static constexpr uint32_t EPFADDR     = 0x204C;  // EP frame address

// Voice list descriptors (2D / 3D / multipass)
static constexpr uint32_t TVL2D       = 0x2054;  // top voice list 2D
static constexpr uint32_t CVL2D       = 0x2058;  // current voice list 2D
static constexpr uint32_t NVL2D       = 0x205C;  // num voices 2D
static constexpr uint32_t TVL3D       = 0x2060;  // top voice list 3D
static constexpr uint32_t CVL3D       = 0x2064;  // current voice list 3D
static constexpr uint32_t NVL3D       = 0x2068;  // num voices 3D
static constexpr uint32_t TVLMP       = 0x206C;  // top voice list multipass
static constexpr uint32_t CVLMP       = 0x2070;  // current voice list multipass
static constexpr uint32_t NVLMP       = 0x2074;  // num voices multipass

// SGE limits
static constexpr uint32_t GPSMAXSGE   = 0x20D4;  // GP scratch max SGE
static constexpr uint32_t GPFMAXSGE   = 0x20D8;  // GP frame max SGE
static constexpr uint32_t EPSMAXSGE   = 0x20DC;  // EP scratch max SGE
static constexpr uint32_t EPFMAXSGE   = 0x20E0;  // EP frame max SGE

// Global Processor (GP) — DSP FIFOs (base/end/current, 0x10 apart per FIFO)
static constexpr uint32_t GPOFBASE0   = 0x3024;  // GP output FIFO base ch0
static constexpr uint32_t GPOFEND0    = 0x3028;  // GP output FIFO end  ch0
static constexpr uint32_t GPOFCUR0    = 0x302C;  // GP output FIFO cur  ch0
static constexpr uint32_t GPOFBASE1   = 0x3034;  // ch1
static constexpr uint32_t GPOFEND1    = 0x3038;
static constexpr uint32_t GPOFCUR1    = 0x303C;
static constexpr uint32_t GPOFBASE2   = 0x3044;  // ch2
static constexpr uint32_t GPOFEND2    = 0x3048;
static constexpr uint32_t GPOFCUR2    = 0x304C;
static constexpr uint32_t GPOFBASE3   = 0x3054;  // ch3
static constexpr uint32_t GPOFEND3    = 0x3058;
static constexpr uint32_t GPOFCUR3    = 0x305C;
static constexpr uint32_t GPIFBASE0   = 0x3064;  // GP input FIFO base ch0
static constexpr uint32_t GPIFEND0    = 0x3068;
static constexpr uint32_t GPIFCUR0    = 0x306C;
static constexpr uint32_t GPIFBASE1   = 0x3074;  // ch1
static constexpr uint32_t GPIFEND1    = 0x3078;
static constexpr uint32_t GPIFCUR1    = 0x307C;

static constexpr uint32_t FIFO_STRIDE = 0x10;
static constexpr uint32_t FIFO_VALUE  = 0x00FFFFFF;
static constexpr uint32_t GP_OUTPUT_FIFOS = 4;
static constexpr uint32_t GP_INPUT_FIFOS  = 2;

// Encode Processor (EP) — DSP FIFOs
static constexpr uint32_t EPOFBASE0   = 0x4024;  // EP output FIFO base
static constexpr uint32_t EPOFEND0    = 0x4028;
static constexpr uint32_t EPOFCUR0    = 0x402C;
static constexpr uint32_t EPIFBASE0   = 0x4064;  // EP input FIFO base
static constexpr uint32_t EPIFEND0    = 0x4068;
static constexpr uint32_t EPIFCUR0    = 0x406C;

// GP window (APU_BASE + 0x30000): DSP memories as 32-bit words holding
// 24-bit data, and reset control.  Offsets relative to GP_BASE.
static constexpr uint32_t GP_BASE     = 0x30000;
static constexpr uint32_t GP_SIZE     = 0x10000;
static constexpr uint32_t GPXMEM      = 0x0000;  // X:$0000.. (0x1000 words)
static constexpr uint32_t GPMIXBUF    = 0x5000;  // X:$1400.. mix buffer (0x400 words)
static constexpr uint32_t GPYMEM      = 0x6000;  // Y:$0000.. (0x800 words)
static constexpr uint32_t GPPMEM      = 0xA000;  // P:$0000.. (0x1000 words)
static constexpr uint32_t DSP_CTL     = 0xFF00;  // control registers (GP and EP windows)
static constexpr uint32_t DSP_CTL_WORDS = 0x40;
static constexpr uint32_t GPRST       = 0xFFFC;  // reset / run control
static constexpr uint32_t GPRST_GPRST    = 1u << 0;
static constexpr uint32_t GPRST_GPDSPRST = 1u << 1;
static constexpr uint32_t GPRST_GPNMI    = 1u << 2;
static constexpr uint32_t GPRST_GPABORT  = 1u << 3;
static constexpr uint32_t GP_XMEM_WORDS   = 0x1000;
static constexpr uint32_t GP_MIXBUF_WORDS = 0x400;
static constexpr uint32_t GP_MIXBUF_X     = 0x1400;   // X address of the mix buffer
static constexpr uint32_t GP_YMEM_WORDS   = 0x800;
static constexpr uint32_t GP_PMEM_WORDS   = 0x1000;
static constexpr uint32_t GP_X_SPACE      = GP_MIXBUF_X + GP_MIXBUF_WORDS;   // DSP X: size

// EP window (APU_BASE + 0x50000): the Encode Processor DSP's memories, as
// in the GP window, and reset control (xemu: apu/dsp/gp_ep.c).  The EP runs
// once every EP_FRAME_DIV frames (256 samples).
static constexpr uint32_t EP_BASE     = 0x50000;
static constexpr uint32_t EPXMEM      = 0x0000;  // X:$0000.. (0xC00 words)
static constexpr uint32_t EPYMEM      = 0x6000;  // Y:$0000.. (0x100 words)
static constexpr uint32_t EPPMEM      = 0xA000;  // P:$0000.. (0x1000 words)
static constexpr uint32_t EPRST       = 0xFFFC;
static constexpr uint32_t EP_XMEM_WORDS = 0xC00;
static constexpr uint32_t EP_YMEM_WORDS = 0x100;
static constexpr uint32_t EP_PMEM_WORDS = 0x1000;
static constexpr uint32_t EP_OUTPUT_FIFOS = 4;
static constexpr uint32_t EP_INPUT_FIFOS  = 2;
static constexpr uint32_t EP_FRAME_DIV    = 8;

// Scatter-gather tables (GPSADDR, GPFADDR, ...): 8-byte entries, the first
// dword the physical address of a 4 KB page.
static constexpr uint32_t SGE_PAGE    = 0x1000;
static constexpr uint32_t SGE_ENTRY   = 8;

// ISTS / IEN bits
static constexpr uint32_t ISTS_GINTSTS  = 1u << 0;   // any enabled interrupt
static constexpr uint32_t ISTS_FETINTSTS = 1u << 4;  // FE trapped
static constexpr uint32_t ISTS_FENINTSTS = 1u << 5;  // FE notifier written
static constexpr uint32_t ISTS_FEVINTSTS = 1u << 6;  // FE voice

// FECTL
static constexpr uint32_t FECTL_FEMETHMODE         = 0xE0;
static constexpr uint32_t FECTL_FEMETHMODE_HALTED  = 0x80;
static constexpr uint32_t FECTL_FEMETHMODE_TRAPPED = 0xE0;
static constexpr uint32_t FECTL_FETRAPREASON       = 0xF00;
static constexpr uint32_t FECTL_FETRAPREASON_REQUESTED = 0xF00;

static constexpr uint32_t FETFORCE1_SE2FE_IDLE_VOICE = 1u << 15;
static constexpr uint32_t SECTL_XCNTMODE = 0x18;   // 0 = sample counter off
static constexpr uint32_t FRAME_SAMPLES  = 32;     // samples per SE frame
static constexpr uint32_t FEAV_LST       = 0x30000;

} // namespace papu

// NV1BA0 voice processor methods (written at APU_BASE + 0x20000 + method).
namespace nv1ba0 {
static constexpr uint32_t SET_ANTECEDENT_VOICE = 0x120;
static constexpr uint32_t VOICE_ON             = 0x124;
static constexpr uint32_t VOICE_OFF            = 0x128;
static constexpr uint32_t VOICE_PAUSE          = 0x140;
static constexpr uint32_t VOICE_RELEASE        = 0x12C;
static constexpr uint32_t SET_CURRENT_SSL      = 0x190;   // SSL base page (x 8 bytes, 64-entry aligned)
static constexpr uint32_t SET_VOICE_SSL_A      = 0x320;   // base (31:8), count (7:0)
static constexpr uint32_t SET_VOICE_SSL_B      = 0x35C;
static constexpr uint32_t SET_VOICE_CFG_BUF_BASE = 0x3A0; // -> CUR_PSL_START BA
static constexpr uint32_t SET_VOICE_CFG_BUF_LBO  = 0x3A4; // -> CUR_PSH_SAMPLE LBO
static constexpr uint32_t SET_VOICE_BUF_CBO      = 0x3D8; // -> PAR_OFFSET CBO
static constexpr uint32_t SET_VOICE_CFG_BUF_EBO  = 0x3DC; // -> PAR_NEXT EBO
static constexpr uint32_t SET_SSL_SEGMENT_OFFSET = 0x600; // .. 64 (offset, length) pairs
static constexpr uint32_t SSL_SEGMENT_END        = 0x600 + 8 * 64;
static constexpr uint32_t SET_CURRENT_VOICE    = 0x2F8;
static constexpr uint32_t SET_VOICE_CFG_VBIN   = 0x300;   // .. CFG_MISC 0x318
static constexpr uint32_t SET_VOICE_CFG_MISC   = 0x318;
static constexpr uint32_t SET_VOICE_TAR_VOLA   = 0x360;
static constexpr uint32_t SET_VOICE_TAR_VOLB   = 0x364;
static constexpr uint32_t SET_VOICE_TAR_VOLC   = 0x368;
static constexpr uint32_t SET_VOICE_LFO_ENV    = 0x36C;
static constexpr uint32_t SET_VOICE_TAR_FCA    = 0x374;
static constexpr uint32_t SET_VOICE_TAR_FCB    = 0x378;
static constexpr uint32_t SET_VOICE_TAR_PITCH  = 0x37C;
static constexpr uint32_t SE2FE_IDLE_VOICE     = 0x8000;  // internal: SE reports an idle voice
static constexpr uint32_t PAUSE_ACTION         = 1u << 18;
} // namespace nv1ba0

// =========================== APU State =====================================

// Device tick (hw_tick_callback): frames at exactly 48000 / 32 = 1500 per
// second of device time (DEVICE_TICKS_PER_SECOND).
static constexpr uint32_t APU_FRAMES_PER_SECOND = 48000 / 32;
// Device ticks per frame, rounded down (frames are 477 or 478 ticks apart).
static constexpr uint32_t APU_FRAME_TICKS = DEVICE_TICKS_PER_SECOND / APU_FRAMES_PER_SECOND;
// A frame's results become guest-visible this many device ticks after the
// frame starts: the most the APU thread may lag the CPU.  At most one frame
// (APU_FRAME_TICKS), so that one frame at a time is in flight.
static constexpr uint32_t APU_COMMIT_LAG_TICKS = APU_FRAME_TICKS;
static constexpr uint32_t APU_MAX_VOICES = 256;
static constexpr uint32_t APU_VOICE_LISTS = 3;   // 2D, 3D, multipass
static constexpr uint32_t APU_GP_FIFOS = papu::GP_OUTPUT_FIFOS + papu::GP_INPUT_FIFOS;
static constexpr uint32_t APU_EP_FIFOS = papu::EP_OUTPUT_FIFOS + papu::EP_INPUT_FIFOS;

struct ApuState;

// What the GP's DMA uses from the register file, copied when a frame
// starts: the scatter-gather tables and the FIFOs (output 0-3, then input
// 0-1: base, end, current, FIFO_VALUE bits).  The frame advances `fifo`'s
// current pointers.
struct ApuGpDma {
    ApuState* apu = nullptr;
    uint32_t  gpsaddr = 0, gpsmaxsge = 0, gpfaddr = 0, gpfmaxsge = 0;
    uint32_t  fifo[APU_GP_FIFOS][3] = {};
};

// The same for the EP: its scatter-gather tables and FIFOs.
struct ApuEpDma {
    ApuState* apu = nullptr;
    uint32_t  epsaddr = 0, epsmaxsge = 0, epfaddr = 0, epfmaxsge = 0;
    uint32_t  fifo[APU_EP_FIFOS][3] = {};
};

// A voice's play position beyond its voice memory: the stream segment lists
// (SSL A and B: base page, segment count; the one playing and its segment),
// the fraction of a sample played (16.16) and a generation, which the front
// end advances when it moves the position itself (a frame computed before
// that is not committed for the voice).  CPU-thread state, copied per frame.
struct ApuVoicePos {
    uint32_t ssl_base[2] = {}, ssl_count[2] = {};
    uint32_t ssl_index = 0, ssl_seg = 0;
    uint32_t frac = 0;
    uint32_t gen = 0;
};

// What a frame did to one voice's play position.
struct ApuVoicePlay {
    uint16_t v = 0;
    uint32_t gen = 0;
    uint32_t cbo = 0, frac = 0, ssl_index = 0, ssl_seg = 0;
    uint8_t  notify = 0;     // notifiers to write (bit n = notifier n)
    bool     off = false;    // the voice ended (VOICE_OFF, with its notifier)
};

// One frame's work on the APU thread: inputs copied from the register file
// when it starts, results committed at `due`.
struct ApuFrameJob {
    DeviceTime due = 0;
    // Inputs
    bool       scan = false;     // the SE scans the voice lists (no idle voice queued)
    bool       gp = false;       // the GP DSP runs
    bool       ep = false;       // the EP DSP runs (every EP_FRAME_DIV frames)
    uint32_t   vpvaddr = 0;
    uint32_t   top[APU_VOICE_LISTS] = {};
    uint32_t   fifo_cur_in[APU_GP_FIFOS] = {};
    ApuGpDma   dma;
    uint32_t   ep_fifo_cur_in[APU_EP_FIFOS] = {};
    ApuEpDma   ep_dma;
    // Voice play positions (inputs: VPSSLADDR and the per-voice state below)
    uint32_t   vpssladdr = 0;
    ApuVoicePos pos_in[APU_MAX_VOICES];
    // Results: one entry per voice that played this frame
    uint32_t   played = 0;
    ApuVoicePlay play[APU_VOICE_LISTS * APU_MAX_VOICES];
    // Results
    bool       list_seen[APU_VOICE_LISTS] = {};
    uint32_t   cvl[APU_VOICE_LISTS] = {}, nvl[APU_VOICE_LISTS] = {};
    uint32_t   idle_count = 0;
    uint16_t   idle[APU_VOICE_LISTS * APU_MAX_VOICES] = {};
};

struct ApuState {
    // Flat register file covering MMIO offsets 0x0000..0x4FFF.
    // Indexed by offset / 4.  Most registers are plain read/write;
    // W1C and FETFORCE1 idle-bit are handled as special cases.
    static constexpr uint32_t REG_SPACE = 0x5000;            // 20 KB
    static constexpr uint32_t REG_COUNT = REG_SPACE / 4;     // 5120 slots
    uint32_t regs[REG_COUNT] = {};

    // Voice Processor (VP) scratch state:
    // The VP can address up to 256 voice slots. Each voice is 128 bytes
    // (32 dwords) in the NV_PAVS voice memory region.
    // For now we just provide a flat R/W array for software to configure.
    static constexpr uint32_t MAX_VOICES       = APU_MAX_VOICES;
    static constexpr uint32_t VOICE_SIZE_DWORDS = 32;  // 128 bytes
    uint32_t voices[MAX_VOICES * VOICE_SIZE_DWORDS] = {};

    uint32_t& reg(uint32_t off)       { return regs[off / 4]; }
    uint32_t  reg(uint32_t off) const { return regs[off / 4]; }

    // Guest RAM, for the voice memory (at VPVADDR) and notifiers (FENADDR).
    uint8_t*  ram = nullptr;
    uint32_t  ram_size = 0;
    uint32_t  frame_accum = 0;   // frame pacing (see apu_device_tick)
    // Device ticks from a frame's start to its results (at most one frame).
    uint32_t  commit_lag_ticks = APU_COMMIT_LAG_TICKS;
    uint32_t  gp_starts = 0;     // GP (re)starts, for limiting the log

    // Idle voices the setup engine has reported and the front end has not
    // trapped on yet (the SE -> FE message queue); one trap at a time.
    std::deque<uint16_t> idle_queue;

    // Voice play positions (see ApuVoicePos) and the SSL page that
    // SET_SSL_SEGMENT_OFFSET/LENGTH write to.
    ApuVoicePos voice_pos[APU_MAX_VOICES];
    uint32_t    ssl_base_page = 0;

    // Sample generation hook, called once per frame after the voice lists
    // are processed and the GP has run, on the APU thread: it may read the
    // GP's memories but not the register file.  Null = no audio (mixing and
    // output are not emulated).
    using MixHook = void(*)(void* user, ApuState& apu);
    MixHook mix_hook = nullptr;
    void*   mix_user = nullptr;

    // Global Processor DSP.  Runs each frame while GPRST has both GPRST and
    // GPDSPRST set, for at most gp_cycles_per_frame DSP cycles (it normally
    // idles much earlier).  The MCPX DSPs are clocked at 160 MHz; a frame is
    // 32 samples at 48 kHz.
    static constexpr uint64_t DSP_CLOCK_HZ = 160000000;
    static constexpr uint32_t SAMPLE_RATE  = 48000;
    McpxDsp  gp;
    uint32_t gp_ctl[papu::DSP_CTL_WORDS] = {};   // GP window +0xFF00.. (GPRST last)
    uint32_t ep_ctl[papu::DSP_CTL_WORDS] = {};   // EP window +0xFF00.. (EPRST last)
    uint32_t& gp_rst() { return gp_ctl[(papu::GPRST - papu::DSP_CTL) / 4]; }
    uint32_t  gp_rst() const { return gp_ctl[(papu::GPRST - papu::DSP_CTL) / 4]; }
    uint64_t gp_cycles_per_frame = DSP_CLOCK_HZ * papu::FRAME_SAMPLES / SAMPLE_RATE;

    // Encode Processor DSP: runs every EP_FRAME_DIV frames while EPRST has
    // both reset bits set, for that many frames' worth of cycles.
    McpxDsp  ep;
    uint32_t& ep_rst() { return ep_ctl[(papu::EPRST - papu::DSP_CTL) / 4]; }
    uint32_t  ep_rst() const { return ep_ctl[(papu::EPRST - papu::DSP_CTL) / 4]; }
    uint32_t ep_frame_div = 0;   // frames since EPRST was written (CPU thread)
    uint32_t ep_starts = 0;      // EP (re)starts, for limiting the log

    // The XBE image's physical range [image_lo, image_hi), for a one-time
    // warning when a DSP scatter-gather entry points into it (or is 0): the
    // DSP then writes over the title's code, as the hardware would.
    uint32_t image_lo = 0, image_hi = 0;
    bool     sge_warned = false;

    // Frames: the queue the results go to (null: each frame runs and is
    // committed at once, on the caller's thread), the frame in flight, and
    // the APU thread (declared last: it ends before the state it uses).
    DeviceEventQueue* events = nullptr;
    ApuFrameJob       job;
    bool              frame_in_flight = false;
    uint64_t          frame_seq = 0;       // frames started
    DeviceWorker      worker{"APU"};

    ApuState();
    ApuState(const ApuState&) = delete;
    ApuState& operator=(const ApuState&) = delete;

    // Interrupt line (PCI INTA#), like Nv2aState::irq_callback.
    using IrqCallback = void(*)(void* user, bool level);
    IrqCallback irq_callback = nullptr;
    void*       irq_user = nullptr;

    // GINTSTS follows the enabled interrupts (as in xemu); the line follows
    // GINTSTS.
    void update_irq() {
        uint32_t& ists = reg(papu::ISTS);
        const uint32_t ien = reg(papu::IEN);
        const bool level = (ien & papu::ISTS_GINTSTS) && (ists & ~papu::ISTS_GINTSTS & ien);
        if (level) ists |= papu::ISTS_GINTSTS;
        else       ists &= ~papu::ISTS_GINTSTS;
        if (irq_callback) irq_callback(irq_user, level);
    }
    bool irq_pending() const { return (reg(papu::ISTS) & papu::ISTS_GINTSTS) != 0; }
};

// ========================== NV_PAVS Voice Offsets ==========================
// Voice memory base is at APU_BASE + 0x20000.
// Each voice is 128 bytes (32 dwords), 256 voices total.
// Offsets within each voice slot (per NV docs):

namespace pavs {
static constexpr uint32_t VP_BASE       = 0x20000;
static constexpr uint32_t VP_SIZE       = 0x8000;  // 256 * 128 = 32KB

// Per-voice register offsets (within 128-byte slot)
static constexpr uint32_t V_CFG         = 0x00;  // configuration (format, state)
static constexpr uint32_t V_CTL         = 0x04;  // control (pitch, etc.)
static constexpr uint32_t V_TAR_PITCH   = 0x08;  // target pitch
static constexpr uint32_t V_CUR_VOL     = 0x10;  // current volume
static constexpr uint32_t V_TAR_VOL     = 0x14;  // target volume
static constexpr uint32_t V_CUR_POS     = 0x30;  // current position (fractional)
static constexpr uint32_t V_CUR_POS_F   = 0x34;  // position fraction
static constexpr uint32_t V_EAR         = 0x40;  // envelope attack rate
static constexpr uint32_t V_EDR         = 0x44;  // envelope decay rate
static constexpr uint32_t V_ESR         = 0x48;  // envelope sustain rate
static constexpr uint32_t V_ERR         = 0x4C;  // envelope release rate

// Voice memory in guest RAM (NV_PAVS_VOICE_*, 128 bytes per voice at VPVADDR).
static constexpr uint32_t VOICE_SIZE      = 0x80;
static constexpr uint32_t PAR_STATE       = 0x54;
static constexpr uint32_t PAR_STATE_PAUSED = 1u << 18;
static constexpr uint32_t PAR_STATE_ACTIVE = 1u << 21;
static constexpr uint32_t TAR_VOLA        = 0x60;   // .. VOLC 0x68
static constexpr uint32_t TAR_LFO_ENV     = 0x6C;
static constexpr uint32_t TAR_FCA         = 0x74;
static constexpr uint32_t TAR_FCB         = 0x78;
static constexpr uint32_t TAR_PITCH_LINK  = 0x7C;   // pitch (31:16), next voice (15:0)
static constexpr uint32_t NULL_HANDLE     = 0xFFFF;
// Play position (xemu apu_regs.h NV_PAVS_VOICE_*): offsets in samples.
static constexpr uint32_t CFG_FMT         = 0x04;
static constexpr uint32_t FMT_PERSIST     = 1u << 23;
static constexpr uint32_t FMT_STREAM      = 1u << 24;   // DATA_TYPE: stream (SSLs), else buffer
static constexpr uint32_t FMT_LOOP        = 1u << 25;
static constexpr uint32_t CUR_PSL_START   = 0x20;   // BA (23:0): buffer base
static constexpr uint32_t CUR_PSH_SAMPLE  = 0x24;   // LBO (23:0): loop start
static constexpr uint32_t PAR_OFFSET      = 0x58;   // CBO (23:0): current sample
static constexpr uint32_t PAR_NEXT        = 0x5C;   // EBO (23:0): last sample
static constexpr uint32_t OFFSET_MASK     = 0x00FFFFFF;
static constexpr uint32_t PAR_STATE_EFCUR = 0xFu << 24;
static constexpr uint32_t PAR_STATE_EACUR = 0xFu << 28;
static constexpr uint32_t ENV_RELEASE     = 6;      // EACUR/EFCUR state
// Notifiers (16 bytes; 2 global, then 4 per voice): SSL A / B done.
static constexpr uint32_t NOTIFIER_SSLA_DONE = 0;
static constexpr uint32_t NOTIFIER_SSLB_DONE = 1;
} // namespace pavs

// ===================== Voice processor front end ===========================
// Enough of the NV1BA0 front end for DirectSound's voice bookkeeping: voices
// are linked into the 2D / 3D / multipass lists by VOICE_ON, VOICE_OFF makes
// them inactive (writing their notifier), and each frame the setup engine
// reports the first inactive voice still in a list (SE2FE_IDLE_VOICE), which
// traps the front end and interrupts so that DirectSound unlinks it
// (xemu: hw/xbox/mcpx/apu/vp/vp.c).  No samples are mixed.

namespace apu_detail {
inline constexpr uint32_t voice_list_regs[3][3] = {
    { papu::TVL2D, papu::CVL2D, papu::NVL2D },
    { papu::TVL3D, papu::CVL3D, papu::NVL3D },
    { papu::TVLMP, papu::CVLMP, papu::NVLMP },
};
} // namespace apu_detail

// Voice field at `off` of voice `v` in the voice memory at `vpvaddr`, or
// null outside guest RAM.
inline uint8_t* apu_voice_field_at(const ApuState& apu, uint32_t vpvaddr, uint32_t v, uint32_t off) {
    const uint32_t pa = vpvaddr + v * pavs::VOICE_SIZE + off;
    if (!apu.ram || pa >= apu.ram_size || apu.ram_size - pa < 4) return nullptr;
    return apu.ram + pa;
}
inline uint8_t* apu_voice_field(ApuState& apu, uint32_t v, uint32_t off) {
    return apu_voice_field_at(apu, apu.reg(papu::VPVADDR), v, off);
}
inline uint32_t apu_voice_get_at(const ApuState& apu, uint32_t vpvaddr, uint32_t v, uint32_t off) {
    uint32_t val = 0;
    if (uint8_t* p = apu_voice_field_at(apu, vpvaddr, v, off)) memcpy(&val, p, 4);
    return val;
}
inline uint32_t apu_voice_get(ApuState& apu, uint32_t v, uint32_t off) {
    return apu_voice_get_at(apu, apu.reg(papu::VPVADDR), v, off);
}
inline void apu_voice_set(ApuState& apu, uint32_t v, uint32_t off, uint32_t mask, uint32_t val) {
    if (uint8_t* p = apu_voice_field(apu, v, off)) {
        uint32_t cur;
        memcpy(&cur, p, 4);
        cur = (cur & ~mask) | (val & mask);
        memcpy(p, &cur, 4);
    }
}

// Write a voice's notifier status (done) and raise the notifier interrupt.
inline void apu_voice_notify(ApuState& apu, uint32_t v, uint32_t notifier = pavs::NOTIFIER_SSLA_DONE) {
    // 16-byte notifiers: 2 global, then 4 per voice; status is the last byte.
    const uint32_t pa = apu.reg(papu::FENADDR) + 16u * (2u + v * 4u + notifier) + 15u;
    if (apu.ram && pa < apu.ram_size) {
        apu.ram[pa] = 1;        // NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS
        apu.ram[pa - 1] = 1;    // envelope state
    }
    apu.reg(papu::ISTS) |= papu::ISTS_FEVINTSTS | papu::ISTS_FENINTSTS;
}

// VOICE_OFF: the voice stops; its notifier (a stream's: the SSL playing)
// says done.
inline void apu_voice_off(ApuState& apu, uint32_t v) {
    if (v >= APU_MAX_VOICES) return;
    apu_voice_set(apu, v, pavs::PAR_STATE, pavs::PAR_STATE_ACTIVE, 0);
    const bool stream = apu_voice_get(apu, v, pavs::CFG_FMT) & pavs::FMT_STREAM;
    apu_voice_notify(apu, v, pavs::NOTIFIER_SSLA_DONE + (stream ? (apu.voice_pos[v].ssl_index & 1) : 0));
    ++apu.voice_pos[v].gen;
}

inline void apu_fe_method(ApuState& apu, uint32_t method, uint32_t arg) {
    using namespace nv1ba0;
    apu.reg(papu::FEDECMETH) = method;
    apu.reg(papu::FEDECPARAM) = arg;
    const uint32_t cur = apu.reg(papu::FECV) & 0xFFFF;
    switch (method) {
    case SET_ANTECEDENT_VOICE:
        apu.reg(papu::FEAV) = arg;
        break;
    case VOICE_ON: {
        const uint32_t v = arg & 0xFFFF;
        const uint32_t list = (apu.reg(papu::FEAV) & papu::FEAV_LST) >> 16;
        if (list != 0) {        // to the top of the list
            const uint32_t top = apu_detail::voice_list_regs[list - 1][0];
            apu_voice_set(apu, v, pavs::TAR_PITCH_LINK, 0xFFFF, apu.reg(top));
            apu.reg(top) = v;
        } else {                // after the antecedent voice
            const uint32_t ante = apu.reg(papu::FEAV) & 0xFFFF;
            apu_voice_set(apu, v, pavs::TAR_PITCH_LINK, 0xFFFF,
                          apu_voice_get(apu, ante, pavs::TAR_PITCH_LINK));
            apu_voice_set(apu, ante, pavs::TAR_PITCH_LINK, 0xFFFF, v);
        }
        // The play position starts over (CBO 0, the first SSL), and the
        // envelopes start in the states the method names (xemu).
        apu_voice_set(apu, v, pavs::PAR_OFFSET, pavs::OFFSET_MASK, 0);
        apu_voice_set(apu, v, pavs::PAR_STATE, pavs::PAR_STATE_EACUR | pavs::PAR_STATE_EFCUR,
                      (arg & 0xF0000000u) | ((arg >> 24 & 0xF) << 24));
        if (v < APU_MAX_VOICES) {
            ApuVoicePos& p = apu.voice_pos[v];
            p.ssl_index = p.ssl_seg = p.frac = 0;
            ++p.gen;
        }
        apu_voice_set(apu, v, pavs::PAR_STATE, pavs::PAR_STATE_ACTIVE, pavs::PAR_STATE_ACTIVE);
        break;
    }
    case VOICE_OFF:
        apu_voice_off(apu, arg & 0xFFFF);
        break;
    case VOICE_RELEASE:
        // Both envelopes go to release (no envelope levels are computed).
        apu_voice_set(apu, arg & 0xFFFF, pavs::PAR_STATE, pavs::PAR_STATE_EACUR | pavs::PAR_STATE_EFCUR,
                      (pavs::ENV_RELEASE << 28) | (pavs::ENV_RELEASE << 24));
        break;
    case SET_CURRENT_SSL:
        apu.ssl_base_page = arg;
        break;
    case SET_VOICE_SSL_A:
    case SET_VOICE_SSL_B:
        if (cur < APU_MAX_VOICES) {
            const uint32_t k = method == SET_VOICE_SSL_B;
            apu.voice_pos[cur].ssl_base[k] = arg >> 8;
            apu.voice_pos[cur].ssl_count[k] = arg & 0xFF;
        }
        break;
    case SET_VOICE_CFG_BUF_BASE: apu_voice_set(apu, cur, pavs::CUR_PSL_START, pavs::OFFSET_MASK, arg); break;
    case SET_VOICE_CFG_BUF_LBO:  apu_voice_set(apu, cur, pavs::CUR_PSH_SAMPLE, pavs::OFFSET_MASK, arg); break;
    case SET_VOICE_CFG_BUF_EBO:  apu_voice_set(apu, cur, pavs::PAR_NEXT, pavs::OFFSET_MASK, arg); break;
    case SET_VOICE_BUF_CBO:
        apu_voice_set(apu, cur, pavs::PAR_OFFSET, pavs::OFFSET_MASK, arg);
        if (cur < APU_MAX_VOICES) { apu.voice_pos[cur].frac = 0; ++apu.voice_pos[cur].gen; }
        break;
    case VOICE_PAUSE:
        apu_voice_set(apu, arg & 0xFFFF, pavs::PAR_STATE, pavs::PAR_STATE_PAUSED,
                      (arg & PAUSE_ACTION) ? pavs::PAR_STATE_PAUSED : 0);
        break;
    case SET_CURRENT_VOICE:
        apu.reg(papu::FECV) = arg;
        break;
    case SET_VOICE_TAR_VOLA: apu_voice_set(apu, cur, pavs::TAR_VOLA,     ~0u, arg); break;
    case SET_VOICE_TAR_VOLB: apu_voice_set(apu, cur, pavs::TAR_VOLA + 4, ~0u, arg); break;
    case SET_VOICE_TAR_VOLC: apu_voice_set(apu, cur, pavs::TAR_VOLA + 8, ~0u, arg); break;
    case SET_VOICE_LFO_ENV:  apu_voice_set(apu, cur, pavs::TAR_LFO_ENV,  ~0u, arg); break;
    case SET_VOICE_TAR_FCA:  apu_voice_set(apu, cur, pavs::TAR_FCA,      ~0u, arg); break;
    case SET_VOICE_TAR_FCB:  apu_voice_set(apu, cur, pavs::TAR_FCB,      ~0u, arg); break;
    case SET_VOICE_TAR_PITCH:
        apu_voice_set(apu, cur, pavs::TAR_PITCH_LINK, 0xFFFF0000u, arg & 0xFFFF0000u);
        break;
    case SE2FE_IDLE_VOICE:
        // Trap the front end so the CPU can unlink the voice (DirectSound
        // asks for these with FETFORCE1_SE2FE_IDLE_VOICE).
        if (apu.reg(papu::FETFORCE1) & papu::FETFORCE1_SE2FE_IDLE_VOICE) {
            uint32_t& fectl = apu.reg(papu::FECTL);
            fectl = (fectl & ~(papu::FECTL_FEMETHMODE | papu::FECTL_FETRAPREASON))
                  | papu::FECTL_FEMETHMODE_TRAPPED | papu::FECTL_FETRAPREASON_REQUESTED;
            apu.reg(papu::ISTS) |= papu::ISTS_FETINTSTS;
        }
        break;
    default:
        // CFG_VBIN .. CFG_MISC map 1:1 onto the voice's first dwords.
        if (method >= SET_VOICE_CFG_VBIN && method <= SET_VOICE_CFG_MISC)
            apu_voice_set(apu, cur, method - SET_VOICE_CFG_VBIN, ~0u, arg);
        // SSL segments: (offset, length) pairs in memory at VPSSLADDR, from
        // the page SET_CURRENT_SSL chose.
        else if (method >= SET_SSL_SEGMENT_OFFSET && method < SSL_SEGMENT_END && apu.ram) {
            const uint32_t pa = apu.reg(papu::VPSSLADDR) + apu.ssl_base_page * 8 +
                                (method - SET_SSL_SEGMENT_OFFSET);
            if (pa < apu.ram_size && apu.ram_size - pa >= 4) memcpy(apu.ram + pa, &arg, 4);
        }
        break;
    }
}

inline bool apu_fe_stopped(const ApuState& apu) {
    const uint32_t mode = apu.reg(papu::FECTL) & papu::FECTL_FEMETHMODE;
    return mode == papu::FECTL_FEMETHMODE_TRAPPED || mode == papu::FECTL_FEMETHMODE_HALTED;
}

// ===================== Global Processor glue ===============================
// GP memories and reset in the GP window, scratch memory and FIFOs through
// the scatter-gather tables, and the per-frame run (xemu: apu/dsp/gp_ep.c).

// Copy between `buf` and the scatter-gather buffer described by the table at
// physical `table` (max_sge + 1 entries), at byte offset `addr`, for the DSP
// `core` (its warnings).  Runs where the DSP runs (the APU thread for frames).
inline bool apu_sge_rw(ApuState& apu, dsp56k::Core& core, uint32_t table, uint32_t max_sge,
                       uint8_t* buf, uint32_t addr, uint32_t len, bool to_guest) {
    while (len > 0) {
        const uint32_t entry = addr / papu::SGE_PAGE;
        const uint32_t off = addr % papu::SGE_PAGE;
        const uint32_t chunk = len < papu::SGE_PAGE - off ? len : papu::SGE_PAGE - off;
        const uint32_t pte = table + entry * papu::SGE_ENTRY;
        uint32_t page = 0;
        if (entry > max_sge || !apu.ram || apu.ram_size < 4 || pte > apu.ram_size - 4) {
            if (dsp56k::warn_ok(core))
                xlog::print(xlog::Level::warning,
                            "[APU] %s scatter-gather entry %u outside table %08X (max %u)\n",
                            core.name, entry, table, max_sge);
            if (!to_guest) memset(buf, 0, len);
            return false;
        }
        memcpy(&page, apu.ram + pte, 4);
        const uint32_t pa = page + off;
        // A page at 0 or inside the XBE image is most likely a table the
        // title built from a failed allocation; the DMA goes there anyway,
        // as on hardware.  Said once.
        if (!apu.sge_warned &&
            (page == 0 || (page < apu.image_hi && page + papu::SGE_PAGE > apu.image_lo))) {
            apu.sge_warned = true;
            xlog::print(xlog::Level::warning,
                        "[APU] %s scatter-gather entry %u of table %08X is page %08X (%s); "
                        "the DMA uses it as given (said once)\n",
                        core.name, entry, table, page, page == 0 ? "zero" : "inside the XBE image");
        }
        if (pa > apu.ram_size || apu.ram_size - pa < chunk) {
            if (dsp56k::warn_ok(core))
                xlog::print(xlog::Level::warning, "[APU] %s scatter-gather page %08X outside RAM\n",
                            core.name, page);
            if (!to_guest) memset(buf, 0, len);
            return false;
        }
        if (to_guest) memcpy(apu.ram + pa, buf, chunk);
        else memcpy(buf, apu.ram + pa, chunk);
        buf += chunk;
        addr += chunk;
        len -= chunk;
    }
    return true;
}

// Register of GP FIFO `k` (output 0-3, then input 0-1): base; end and
// current follow.
inline uint32_t apu_gp_fifo_reg(uint32_t k) {
    return k < papu::GP_OUTPUT_FIFOS ? papu::GPOFBASE0 + k * papu::FIFO_STRIDE
                                     : papu::GPIFBASE0 + (k - papu::GP_OUTPUT_FIFOS) * papu::FIFO_STRIDE;
}

// Copy what the GP's DMA uses from the register file (CPU thread, with the
// GP not running).
inline void apu_gp_dma_load(const ApuState& apu, ApuGpDma& d) {
    d.gpsaddr = apu.reg(papu::GPSADDR);
    d.gpsmaxsge = apu.reg(papu::GPSMAXSGE);
    d.gpfaddr = apu.reg(papu::GPFADDR);
    d.gpfmaxsge = apu.reg(papu::GPFMAXSGE);
    for (uint32_t k = 0; k < APU_GP_FIFOS; ++k)
        for (uint32_t i = 0; i < 3; ++i)
            d.fifo[k][i] = apu.reg(apu_gp_fifo_reg(k) + 4 * i) & papu::FIFO_VALUE;
}

inline void apu_gp_scratch_rw(void* host, uint8_t* buf, uint32_t addr, uint32_t len, bool to_guest) {
    auto& d = *static_cast<ApuGpDma*>(host);
    apu_sge_rw(*d.apu, d.apu->gp.core, d.gpsaddr, d.gpsmaxsge, buf, addr, len, to_guest);
}

// GP FIFOs: circular buffers [base, end) in the GPFADDR scatter-gather space;
// output FIFOs (DSP -> memory) 0-3, input FIFOs 0-1.  Advances the current
// pointer, which DirectSound reads back (once the frame is committed).
inline void apu_gp_fifo_rw(void* host, uint8_t* buf, uint32_t index, uint32_t len, bool to_guest) {
    auto& d = *static_cast<ApuGpDma*>(host);
    ApuState& apu = *d.apu;
    if (index >= (to_guest ? papu::GP_OUTPUT_FIFOS : papu::GP_INPUT_FIFOS)) {
        if (dsp56k::warn_ok(apu.gp.core))
            xlog::print(xlog::Level::warning, "[APU] GP %s FIFO %u does not exist\n",
                        to_guest ? "output" : "input", index);
        if (!to_guest) memset(buf, 0, len);
        return;
    }
    uint32_t* f = d.fifo[to_guest ? index : papu::GP_OUTPUT_FIFOS + index];
    const uint32_t base = f[0], end = f[1];
    uint32_t cur = f[2];
    if (end <= base) {
        if (!to_guest) memset(buf, 0, len);
        return;
    }
    if (cur < base || cur >= end) cur = base;
    while (len > 0) {
        const uint32_t chunk = len < end - cur ? len : end - cur;
        apu_sge_rw(apu, apu.gp.core, d.gpfaddr, d.gpfmaxsge, buf, cur, chunk, to_guest);
        buf += chunk;
        len -= chunk;
        cur += chunk;
        if (cur >= end) cur = base;
    }
    f[2] = cur;
}

// EP FIFO `k` (output 0-3, then input 0-1), as for the GP.
inline uint32_t apu_ep_fifo_reg(uint32_t k) {
    return k < papu::EP_OUTPUT_FIFOS ? papu::EPOFBASE0 + k * papu::FIFO_STRIDE
                                     : papu::EPIFBASE0 + (k - papu::EP_OUTPUT_FIFOS) * papu::FIFO_STRIDE;
}

// Copy what the EP's DMA uses from the register file (CPU thread, with the
// EP not running).
inline void apu_ep_dma_load(const ApuState& apu, ApuEpDma& d) {
    d.epsaddr = apu.reg(papu::EPSADDR);
    d.epsmaxsge = apu.reg(papu::EPSMAXSGE);
    d.epfaddr = apu.reg(papu::EPFADDR);
    d.epfmaxsge = apu.reg(papu::EPFMAXSGE);
    for (uint32_t k = 0; k < APU_EP_FIFOS; ++k)
        for (uint32_t i = 0; i < 3; ++i)
            d.fifo[k][i] = apu.reg(apu_ep_fifo_reg(k) + 4 * i) & papu::FIFO_VALUE;
}

inline void apu_ep_scratch_rw(void* host, uint8_t* buf, uint32_t addr, uint32_t len, bool to_guest) {
    auto& d = *static_cast<ApuEpDma*>(host);
    apu_sge_rw(*d.apu, d.apu->ep.core, d.epsaddr, d.epsmaxsge, buf, addr, len, to_guest);
}

// EP FIFOs, in the EPFADDR scatter-gather space: output FIFO 0 carries the
// encoded stream to the AC97 (memory here), as for the GP.  A current pointer
// at or past the end wraps into [base, end), as in xemu.
inline void apu_ep_fifo_rw(void* host, uint8_t* buf, uint32_t index, uint32_t len, bool to_guest) {
    auto& d = *static_cast<ApuEpDma*>(host);
    ApuState& apu = *d.apu;
    if (index >= (to_guest ? papu::EP_OUTPUT_FIFOS : papu::EP_INPUT_FIFOS)) {
        if (dsp56k::warn_ok(apu.ep.core))
            xlog::print(xlog::Level::warning, "[APU] EP %s FIFO %u does not exist\n",
                        to_guest ? "output" : "input", index);
        if (!to_guest) memset(buf, 0, len);
        return;
    }
    uint32_t* f = d.fifo[to_guest ? index : papu::EP_OUTPUT_FIFOS + index];
    const uint32_t base = f[0], end = f[1];
    uint32_t cur = f[2];
    if (end <= base) {
        if (!to_guest) memset(buf, 0, len);
        return;
    }
    if (cur >= end) cur = cur % (end - base);
    if (cur < base) cur = base;
    while (len > 0) {
        const uint32_t chunk = len < end - cur ? len : end - cur;
        apu_sge_rw(apu, apu.ep.core, d.epfaddr, d.epfmaxsge, buf, cur, chunk, to_guest);
        buf += chunk;
        len -= chunk;
        cur += chunk;
        if (cur >= end) cur = base;
    }
    f[2] = cur;
}

inline ApuState::ApuState() {
    mcpx_dsp_init(gp, "GP", papu::GP_X_SPACE, papu::GP_YMEM_WORDS, papu::GP_PMEM_WORDS);
    job.dma.apu = this;
    gp.host = &job.dma;
    gp.scratch_rw = apu_gp_scratch_rw;
    gp.fifo_rw = apu_gp_fifo_rw;
    mcpx_dsp_init(ep, "EP", papu::EP_XMEM_WORDS, papu::EP_YMEM_WORDS, papu::EP_PMEM_WORDS);
    job.ep_dma.apu = this;
    ep.host = &job.ep_dma;
    ep.scratch_rw = apu_ep_scratch_rw;
    ep.fifo_rw = apu_ep_fifo_rw;
}

// Wait for the frame job running on the APU thread, if any (CPU thread):
// afterwards the GP and its memories may be used.  No-op without a thread.
inline void apu_wait_frame_job(ApuState& apu) {
    apu.worker.wait_idle();
}

inline bool apu_gp_running(const ApuState& apu) {
    constexpr uint32_t run = papu::GPRST_GPRST | papu::GPRST_GPDSPRST;
    return (apu.gp_rst() & run) == run;
}

// GPRST: the DSP is held in reset unless both GPRST and GPDSPRST are set;
// setting them starts it after the boot ROM copies the program image from
// scratch memory into P memory.  (CPU thread, frame job finished.)
inline void apu_gp_reset_write(ApuState& apu, uint32_t val) {
    const bool was_running = apu_gp_running(apu);
    apu.gp_rst() = val;
    if (!apu_gp_running(apu)) {
        mcpx_dsp_reset(apu.gp);
    } else if (!was_running) {
        apu_gp_dma_load(apu, apu.job.dma);
        mcpx_dsp_bootstrap(apu.gp);
        // Some titles restart the GP very often: log the first few only.
        if (++apu.gp_starts <= 8)
            xlog::print(xlog::Level::info, "[APU] GP started (GPRST=%X, P:0=%06X)%s\n",
                        val, apu.gp.core.pmem[0], apu.gp_starts == 8 ? " (further starts not logged)" : "");
    }
}

inline uint32_t apu_gp_read(ApuState& apu, uint32_t off) {
    using namespace papu;
    const dsp56k::Core& c = apu.gp.core;
    if (off < GPXMEM + GP_XMEM_WORDS * 4) return c.xmem[(off - GPXMEM) / 4];
    if (off >= GPMIXBUF && off < GPMIXBUF + GP_MIXBUF_WORDS * 4)
        return c.xmem[GP_MIXBUF_X + (off - GPMIXBUF) / 4];
    if (off >= GPYMEM && off < GPYMEM + GP_YMEM_WORDS * 4) return c.ymem[(off - GPYMEM) / 4];
    if (off >= GPPMEM && off < GPPMEM + GP_PMEM_WORDS * 4) return c.pmem[(off - GPPMEM) / 4];
    if (off >= DSP_CTL) return apu.gp_ctl[(off - DSP_CTL) / 4];
    return 0;
}

inline void apu_gp_write(ApuState& apu, uint32_t off, uint32_t val) {
    using namespace papu;
    dsp56k::Core& c = apu.gp.core;
    val &= dsp56k::kMask24;
    if (off < GPXMEM + GP_XMEM_WORDS * 4)
        c.xmem[(off - GPXMEM) / 4] = val;
    else if (off >= GPMIXBUF && off < GPMIXBUF + GP_MIXBUF_WORDS * 4)
        c.xmem[GP_MIXBUF_X + (off - GPMIXBUF) / 4] = val;
    else if (off >= GPYMEM && off < GPYMEM + GP_YMEM_WORDS * 4)
        c.ymem[(off - GPYMEM) / 4] = val;
    else if (off >= GPPMEM && off < GPPMEM + GP_PMEM_WORDS * 4)
        dsp56k::load_p(c, (off - GPPMEM) / 4, val);
}

inline void apu_gp_ctl_write(ApuState& apu, uint32_t off, uint32_t val) {
    if (off == papu::GPRST) apu_gp_reset_write(apu, val);
    else apu.gp_ctl[(off - papu::DSP_CTL) / 4] = val;
}

inline bool apu_ep_running(const ApuState& apu) {
    constexpr uint32_t run = papu::GPRST_GPRST | papu::GPRST_GPDSPRST;   // same bits as GPRST
    return (apu.ep_rst() & run) == run;
}

// EPRST, as GPRST: reset, or start after the boot ROM copies the program
// image from EP scratch memory into P memory.  Writing it restarts the EP's
// frame division, as in xemu.  (CPU thread, frame job finished.)
inline void apu_ep_reset_write(ApuState& apu, uint32_t val) {
    const bool was_running = apu_ep_running(apu);
    apu.ep_rst() = val;
    apu.ep_frame_div = 0;
    if (!apu_ep_running(apu)) {
        mcpx_dsp_reset(apu.ep);
    } else if (!was_running) {
        apu_ep_dma_load(apu, apu.job.ep_dma);
        mcpx_dsp_bootstrap(apu.ep);
        if (++apu.ep_starts <= 8)
            xlog::print(xlog::Level::info, "[APU] EP started (EPRST=%X, P:0=%06X)%s\n",
                        val, apu.ep.core.pmem[0], apu.ep_starts == 8 ? " (further starts not logged)" : "");
    }
}

inline uint32_t apu_ep_read(ApuState& apu, uint32_t off) {
    using namespace papu;
    const dsp56k::Core& c = apu.ep.core;
    if (off < EPXMEM + EP_XMEM_WORDS * 4) return c.xmem[(off - EPXMEM) / 4];
    if (off >= EPYMEM && off < EPYMEM + EP_YMEM_WORDS * 4) return c.ymem[(off - EPYMEM) / 4];
    if (off >= EPPMEM && off < EPPMEM + EP_PMEM_WORDS * 4) return c.pmem[(off - EPPMEM) / 4];
    if (off >= DSP_CTL) return apu.ep_ctl[(off - DSP_CTL) / 4];
    return 0;
}

inline void apu_ep_write(ApuState& apu, uint32_t off, uint32_t val) {
    using namespace papu;
    if (off >= DSP_CTL) {
        if (off == EPRST) apu_ep_reset_write(apu, val);
        else apu.ep_ctl[(off - DSP_CTL) / 4] = val;
        return;
    }
    dsp56k::Core& c = apu.ep.core;
    val &= dsp56k::kMask24;
    if (off < EPXMEM + EP_XMEM_WORDS * 4)
        c.xmem[(off - EPXMEM) / 4] = val;
    else if (off >= EPYMEM && off < EPYMEM + EP_YMEM_WORDS * 4)
        c.ymem[(off - EPYMEM) / 4] = val;
    else if (off >= EPPMEM && off < EPPMEM + EP_PMEM_WORDS * 4)
        dsp56k::load_p(c, (off - EPPMEM) / 4, val);
}

// Hand the next queued idle voice to a running front end.
inline void apu_fe_next_idle(ApuState& apu) {
    while (!apu_fe_stopped(apu) && !apu.idle_queue.empty()) {
        const uint16_t v = apu.idle_queue.front();
        apu.idle_queue.pop_front();
        apu_fe_method(apu, nv1ba0::SE2FE_IDLE_VOICE, v);
    }
    apu.update_irq();
}

// One setup-engine frame (32 samples at 48 kHz) while the sample counter
// runs: advance it, queue every voice in the lists that is no longer active
// (SE2FE_IDLE_VOICE, once per frame for as long as it stays linked, as the
// SE does), run the GP, give the frame to the mixing hook, and hand the idle
// voices to the front end one trap at a time.  The SE stalls while the FE
// is trapped or halted, as in xemu.
//
// In three parts: apu_frame_start (CPU thread, at the frame's device time)
// copies the inputs, apu_frame_run (the APU thread, or inline) does the
// work, and apu_frame_commit (CPU thread, at the due time) makes the results
// guest-visible.

// One frame of a voice's play position (frame job): the source samples a
// frame takes at the voice's pitch (32 x 2^(pitch/4096)), against the end of
// a buffer (loop back to LBO, or stop at EBO and end the voice) or through a
// stream's segment lists (SSL A, then B, and so on; a list played to the end
// says so through its notifier; a list with no segments ends the stream).
// No samples are produced (xemu: vp.c voice_process / voice_get_samples,
// whose position rules these follow, carrying a frame's remainder over
// segment ends instead of dropping it).
inline uint32_t apu_voice_frame_samples(uint32_t pitch_link, uint32_t& frac) {
    const int16_t pitch = (int16_t)(pitch_link >> 16);
    const double step = 32.0 * std::exp2(pitch / 4096.0);
    const uint64_t fixed = (uint64_t)(step * 65536.0 + 0.5) + frac;
    frac = (uint32_t)(fixed & 0xFFFF);
    return (uint32_t)(fixed >> 16);
}

inline void apu_voice_play(ApuState& apu, ApuFrameJob& j, uint32_t v) {
    const uint32_t state = apu_voice_get_at(apu, j.vpvaddr, v, pavs::PAR_STATE);
    if (!(state & pavs::PAR_STATE_ACTIVE) || (state & pavs::PAR_STATE_PAUSED)) return;
    const ApuVoicePos& in = j.pos_in[v];
    ApuVoicePlay& r = j.play[j.played++];
    r = ApuVoicePlay{};
    r.v = (uint16_t)v;
    r.gen = in.gen;
    r.frac = in.frac;
    r.ssl_index = in.ssl_index & 1;
    r.ssl_seg = in.ssl_seg;
    const uint32_t fmt = apu_voice_get_at(apu, j.vpvaddr, v, pavs::CFG_FMT);
    uint32_t cbo = apu_voice_get_at(apu, j.vpvaddr, v, pavs::PAR_OFFSET) & pavs::OFFSET_MASK;
    uint32_t n = apu_voice_frame_samples(apu_voice_get_at(apu, j.vpvaddr, v, pavs::TAR_PITCH_LINK), r.frac);

    if (!(fmt & pavs::FMT_STREAM)) {                        // buffer
        const uint32_t ebo = apu_voice_get_at(apu, j.vpvaddr, v, pavs::PAR_NEXT) & pavs::OFFSET_MASK;
        const uint32_t lbo = apu_voice_get_at(apu, j.vpvaddr, v, pavs::CUR_PSH_SAMPLE) & pavs::OFFSET_MASK;
        const uint64_t end = (uint64_t)cbo + n;
        if (end <= ebo) {
            cbo = (uint32_t)end;
        } else if ((fmt & pavs::FMT_LOOP) && lbo <= ebo) {
            const uint64_t span = (uint64_t)ebo + 1 - lbo;
            cbo = lbo + (uint32_t)((end - ebo - 1) % span);
        } else {
            cbo = ebo;
            r.off = true;
        }
        r.cbo = cbo;
        return;
    }

    // Stream.  A stream without PERSIST ends unless its envelope is in
    // release (xemu; there is no envelope here, so the state VOICE_ON or
    // VOICE_RELEASE gave).
    if (!(fmt & pavs::FMT_PERSIST) &&
        ((state & pavs::PAR_STATE_EACUR) >> 28) < pavs::ENV_RELEASE) {
        r.cbo = cbo;
        r.off = true;
        return;
    }
    for (uint32_t guard = 0; guard < 2 * 256 + 2; ++guard) {
        const uint32_t count = in.ssl_count[r.ssl_index];
        if (count == 0) {                                   // the stream has ended
            cbo = 0;
            r.ssl_seg = 0;
            if (fmt & pavs::FMT_PERSIST) r.notify |= 1u << (pavs::NOTIFIER_SSLA_DONE + r.ssl_index);
            else { r.ssl_index = 0; r.off = true; }
            break;
        }
        const uint32_t pa = j.vpssladdr + (in.ssl_base[r.ssl_index] + r.ssl_seg) * 8 + 4;
        uint32_t length = 0;
        if (apu.ram && pa < apu.ram_size && apu.ram_size - pa >= 4) memcpy(&length, apu.ram + pa, 4);
        const uint32_t seg_len = length & 0xFFFF;               // samples in the segment
        if (seg_len == 0) break;                                // not set up: wait
        if ((uint64_t)cbo + n < seg_len) { cbo += n; n = 0; break; }
        n -= seg_len - cbo;
        cbo = 0;
        if (++r.ssl_seg >= count) {                             // the SSL is done
            r.notify |= 1u << (pavs::NOTIFIER_SSLA_DONE + r.ssl_index);
            r.ssl_index ^= 1;
            r.ssl_seg = 0;
        }
        if (n == 0) break;
    }
    r.cbo = cbo;
}

// The frame's work: no access to the register file.
inline void apu_frame_run(ApuState& apu) {
    ApuFrameJob& j = apu.job;
    j.idle_count = 0;
    for (uint32_t l = 0; l < APU_VOICE_LISTS; ++l) {
        j.list_seen[l] = false;
        if (!j.scan) continue;
        uint32_t v = j.top[l] & 0xFFFF;
        for (uint32_t i = 0; v != pavs::NULL_HANDLE && i < APU_MAX_VOICES; ++i) {
            j.list_seen[l] = true;
            j.cvl[l] = v;
            const uint32_t next = apu_voice_get_at(apu, j.vpvaddr, v, pavs::TAR_PITCH_LINK) & 0xFFFF;
            j.nvl[l] = next;
            if (!(apu_voice_get_at(apu, j.vpvaddr, v, pavs::PAR_STATE) & pavs::PAR_STATE_ACTIVE))
                j.idle[j.idle_count++] = (uint16_t)v;
            v = next;
        }
    }
    // Play positions of the voices in the lists.
    j.played = 0;
    for (uint32_t l = 0; l < APU_VOICE_LISTS; ++l) {
        uint32_t v = j.top[l] & 0xFFFF;
        for (uint32_t i = 0; v != pavs::NULL_HANDLE && v < APU_MAX_VOICES && i < APU_MAX_VOICES; ++i) {
            apu_voice_play(apu, j, v);
            v = apu_voice_get_at(apu, j.vpvaddr, v, pavs::TAR_PITCH_LINK) & 0xFFFF;
        }
    }
    // The voice processor's output for the frame (the mixbins) belongs in
    // the mix buffer at X:$1400 before the GP runs; there is no voice mixing
    // yet, so the GP processes whatever is there.  Its output reaches memory
    // through its DMA (scratch / FIFOs); producing host audio from it is
    // left for later.
    if (j.gp) mcpx_dsp_frame(apu.gp, apu.gp_cycles_per_frame);
    // The EP encodes EP_FRAME_DIV frames at a time (xemu: ep_frame_div).
    if (j.ep) mcpx_dsp_frame(apu.ep, apu.gp_cycles_per_frame * papu::EP_FRAME_DIV);
    if (apu.mix_hook) apu.mix_hook(apu.mix_user, apu);
}

// The frame's results (CPU thread).  A FIFO pointer the CPU wrote while the
// frame ran keeps the CPU's value.
inline void apu_frame_commit(ApuState& apu) {
    ApuFrameJob& j = apu.job;
    apu.frame_in_flight = false;
    apu.reg(papu::XGSCNT) += papu::FRAME_SAMPLES;
    for (uint32_t l = 0; l < APU_VOICE_LISTS; ++l)
        if (j.list_seen[l]) {
            apu.reg(apu_detail::voice_list_regs[l][1]) = j.cvl[l];
            apu.reg(apu_detail::voice_list_regs[l][2]) = j.nvl[l];
        }
    for (uint32_t k = 0; k < APU_GP_FIFOS; ++k) {
        uint32_t& cur = apu.reg(apu_gp_fifo_reg(k) + 8);
        if ((cur & papu::FIFO_VALUE) == j.fifo_cur_in[k])
            cur = (cur & ~papu::FIFO_VALUE) | j.dma.fifo[k][2];
    }
    if (j.ep)
        for (uint32_t k = 0; k < APU_EP_FIFOS; ++k) {
            uint32_t& cur = apu.reg(apu_ep_fifo_reg(k) + 8);
            if ((cur & papu::FIFO_VALUE) == j.ep_fifo_cur_in[k])
                cur = (cur & ~papu::FIFO_VALUE) | j.ep_dma.fifo[k][2];
        }
    // Play positions: not for a voice the front end moved meanwhile.
    for (uint32_t i = 0; i < j.played; ++i) {
        const ApuVoicePlay& r = j.play[i];
        ApuVoicePos& p = apu.voice_pos[r.v];
        if (p.gen != r.gen) continue;
        apu_voice_set(apu, r.v, pavs::PAR_OFFSET, pavs::OFFSET_MASK, r.cbo);
        p.frac = r.frac;
        p.ssl_index = r.ssl_index;
        p.ssl_seg = r.ssl_seg;
        for (uint32_t k = 0; k < 4; ++k)
            if (r.notify & (1u << k)) apu_voice_notify(apu, r.v, k);
        if (r.off) apu_voice_off(apu, r.v);
    }
    for (uint32_t i = 0; i < j.idle_count; ++i) apu.idle_queue.push_back(j.idle[i]);
    apu_fe_next_idle(apu);
}

// The queued commit of frame `seq` (a frame committed early is not again).
inline void apu_frame_commit_event(void* user, uint64_t seq) {
    auto& apu = *static_cast<ApuState*>(user);
    if (apu.frame_in_flight && apu.frame_seq == seq) apu_frame_commit(apu);
}

// Start a frame at device time `now` (CPU thread).  Without an event queue,
// or `synchronous`, it runs and is committed at once.
inline void apu_frame_start(ApuState& apu, DeviceTime now, bool synchronous) {
    if ((apu.reg(papu::SECTL) & papu::SECTL_XCNTMODE) == 0 || apu_fe_stopped(apu)) {
        apu.update_irq();
        return;
    }
    // The previous frame is committed by now (the lag is at most a frame);
    // a synchronous frame commits it early.
    if (apu.frame_in_flight) {
        if (!synchronous && apu.events) apu.events->commit(apu.job.due);
        apu_wait_frame_job(apu);
        if (apu.frame_in_flight) apu_frame_commit(apu);
    }

    ApuFrameJob& j = apu.job;
    j.scan = apu.idle_queue.empty();
    j.gp = apu_gp_running(apu);
    j.vpvaddr = apu.reg(papu::VPVADDR);
    j.vpssladdr = apu.reg(papu::VPSSLADDR);
    memcpy(j.pos_in, apu.voice_pos, sizeof(j.pos_in));
    for (uint32_t l = 0; l < APU_VOICE_LISTS; ++l) j.top[l] = apu.reg(apu_detail::voice_list_regs[l][0]);
    apu_gp_dma_load(apu, j.dma);
    for (uint32_t k = 0; k < APU_GP_FIFOS; ++k) j.fifo_cur_in[k] = j.dma.fifo[k][2];
    j.ep = apu_ep_running(apu) && apu.ep_frame_div % papu::EP_FRAME_DIV == 0;
    ++apu.ep_frame_div;
    if (j.ep) {
        apu_ep_dma_load(apu, j.ep_dma);
        for (uint32_t k = 0; k < APU_EP_FIFOS; ++k) j.ep_fifo_cur_in[k] = j.ep_dma.fifo[k][2];
    }
    const uint32_t lag = apu.commit_lag_ticks < APU_FRAME_TICKS ? apu.commit_lag_ticks : APU_FRAME_TICKS;
    j.due = now + lag;
    apu.frame_in_flight = true;
    ++apu.frame_seq;

    if (synchronous || !apu.events) {
        apu_frame_run(apu);
        apu_frame_commit(apu);
        return;
    }
    const uint64_t ticket = apu.events->reserve(j.due, apu_frame_commit_event, &apu, apu.frame_seq,
                                                DeviceWorker::help_fn, &apu.worker);
    apu.worker.submit([&apu, ticket] {
        apu_frame_run(apu);
        apu.events->publish(ticket);
    });
}

// One whole frame now, on the caller's thread.
inline void apu_frame(ApuState& apu) {
    apu_frame_start(apu, 0, /*synchronous=*/true);
}

// Device tick at device time `now`: frames at APU_FRAMES_PER_SECOND.
inline void apu_device_tick(ApuState& apu, DeviceTime now) {
    apu.frame_accum += APU_FRAMES_PER_SECOND;
    if (apu.frame_accum >= DEVICE_TICKS_PER_SECOND) {
        apu.frame_accum -= DEVICE_TICKS_PER_SECOND;
        apu_frame_start(apu, now, /*synchronous=*/false);
    }
}

// Run frames on the APU thread (threaded) or on the CPU thread, with their
// results committed through `events` either way.
inline void apu_start_thread(ApuState& apu, DeviceEventQueue* events, bool threaded) {
    apu_wait_frame_job(apu);
    apu.events = events;
    apu.worker.start(threaded);
}

// End the APU thread; the frame in flight finishes first (its results are
// still committed when due, on the CPU thread).
inline void apu_stop_thread(ApuState& apu) {
    apu.worker.stop();
}

// ========================== MMIO Handlers ==================================

inline uint32_t apu_read(uint32_t pa, unsigned /*size*/, void* user) {
    auto* apu = static_cast<ApuState*>(user);
    uint32_t off = pa - APU_BASE;

    // VP voice memory region
    if (off >= pavs::VP_BASE && off < pavs::VP_BASE + pavs::VP_SIZE) {
        uint32_t voff = off - pavs::VP_BASE;
        // NV1BA0_PIO_FREE: free space in the voice processor's method FIFO.
        // Methods are consumed at once here, so it is never full; DirectSound
        // polls it before every method batch (xemu reports 0x80 too).
        if (voff == 0x10) return 0x80;
        return apu->voices[voff / 4];
    }

    if (off >= papu::GP_BASE && off < papu::GP_BASE + papu::GP_SIZE) {
        apu_wait_frame_job(*apu);   // the GP's memories: as the frame left them
        return apu_gp_read(*apu, off - papu::GP_BASE);
    }
    if (off >= papu::EP_BASE && off < papu::EP_BASE + papu::GP_SIZE) {
        apu_wait_frame_job(*apu);   // the EP's memories: as the frame left them
        return apu_ep_read(*apu, off - papu::EP_BASE);
    }

    if (off / 4 >= ApuState::REG_COUNT) return 0;

    uint32_t val = apu->reg(off);

    // FETFORCE1: always report SE2FE_IDLE_VOICE (bit 7) — no actual voice
    // processing, so the voice processor is always idle.
    if (off == papu::FETFORCE1) val |= (1u << 7);

    return val;
}

inline void apu_write(uint32_t pa, uint32_t val, unsigned /*size*/, void* user) {
    auto* apu = static_cast<ApuState*>(user);
    uint32_t off = pa - APU_BASE;

    // VP voice memory region
    if (off >= pavs::VP_BASE && off < pavs::VP_BASE + pavs::VP_SIZE) {
        uint32_t voff = off - pavs::VP_BASE;
        apu->voices[voff / 4] = val;
        apu_fe_method(*apu, voff, val);
        apu->update_irq();
        return;
    }

    if (off >= papu::GP_BASE && off < papu::GP_BASE + papu::GP_SIZE) {
        apu_wait_frame_job(*apu);
        const uint32_t goff = off - papu::GP_BASE;
        if (goff >= papu::DSP_CTL) apu_gp_ctl_write(*apu, goff, val);
        else apu_gp_write(*apu, goff, val);
        return;
    }
    if (off >= papu::EP_BASE && off < papu::EP_BASE + papu::GP_SIZE) {
        apu_wait_frame_job(*apu);
        apu_ep_write(*apu, off - papu::EP_BASE, val);
        return;
    }

    if (off / 4 >= ApuState::REG_COUNT) return;

    switch (off) {
    // Write-1-to-clear interrupt status
    case papu::ISTS:
        apu->reg(off) &= ~val;
        apu->update_irq();
        return;
    case papu::IEN:
        apu->reg(off) = val;
        apu->update_irq();
        return;
    case papu::FECTL:
        // Resuming the front end lets it take the next queued idle voice.
        apu->reg(off) = val;
        apu_fe_next_idle(*apu);
        return;
    default:
        apu->reg(off) = val;
        return;
    }
}

} // namespace xbox
