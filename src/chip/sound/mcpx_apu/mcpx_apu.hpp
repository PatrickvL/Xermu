#pragma once
// MCPX APU — Voice/Global/Encode Processors.
//
// Flat register file indexed by MMIO offset / 4, matching the PGRAPH
// pattern.  Named constants in the papu:: namespace mirror NV_PAPU_*
// register offsets from the hardware documentation.  The Global Processor
// DSP runs DirectSound's DSP program (chip/sound/mcpx_apu/mcpx_dsp.hpp); the GP window at
// +0x30000 maps its memories and reset control.
//
// Threads (device_events.hpp).  The register file, the voice processor's
// front end (methods, traps, the idle-voice queue) and the interrupt belong
// to the CPU thread.  Each frame's work, the setup engine's voice-list scan
// and the GP DSP run, is a job on the APU thread: the CPU thread starts it
// at the frame's device time with a copy of the registers it uses, and the
// frame's guest-visible results (XGSCNT, the voice-list and FIFO pointers,
// the idle voices and so the FE traps and the interrupt) are committed on
// the CPU thread commit_lag_ticks later, at most one frame: the CPU
// waits there if the frame is not done.  The GP's memories belong to the
// frame job while it runs: CPU accesses to the GP window wait for it.  The
// GP's and EP's DMA read guest RAM from the APU thread; what they write
// (scratch, output FIFOs) is logged and written at the commit, on the CPU
// thread, so the AC'97 controller, which reads the output FIFOs' buffers
// on the CPU thread, never races the frame, and threaded and inline runs
// see the same memory at every device tick (see ApuDmaLog).
#include "chip/chip_link.hpp"
#include "chip/sound/mcpx_apu/mcpx_dsp.hpp"
#include "chip/sound/mcpx_apu/mcpx_apu_vp.hpp"
#include "chip/sound/mcpx_apu/surround_frame.hpp"
#include "core/device_events.hpp"
#include "cpu/log.hpp"
#include "core/s0_counter.hpp"
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <deque>
#include <vector>

namespace chip::inline sound {

// ========================== NV_PAPU Register Offsets =======================
// Offsets are relative to the APU's MMIO BAR (BAR 0).

namespace papu {

static constexpr uint32_t MMIO_SIZE   = 0x400000;  // BAR 0 (4 MB): handlers decode pa & (MMIO_SIZE - 1)

// Front-end (FE) — command processor
static constexpr uint32_t ISTS        = 0x1000;  // interrupt status (W1C)
static constexpr uint32_t IEN         = 0x1004;  // interrupt enable
static constexpr uint32_t FECTL       = 0x1100;  // FE control (method mode)
static constexpr uint32_t FECV        = 0x1110;  // FE current voice
static constexpr uint32_t FEAV        = 0x1118;  // FE active voice
static constexpr uint32_t FESTATE     = 0x1108;  // FE state
static constexpr uint32_t FESTATUS    = 0x110C;  // FE status
static constexpr uint32_t FENADDR     = 0x115C;  // FE notifier base (PA)
static constexpr uint32_t FEMEMADDR   = 0x1324;  // FE memory fence: guest address
static constexpr uint32_t FEMEMDATA   = 0x1334;  //   and the value written there (on writing this)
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

// GP window (BAR offset 0x30000): DSP memories as 32-bit words holding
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
static constexpr uint32_t GP_MIXBUF_X     = 0x1400;   // X window of the mix buffer
static constexpr uint32_t GP_MIXBUF_RAM   = 0x0C00;   // the mix buffer in X RAM (0x400 words)
static constexpr uint32_t GP_YMEM_WORDS   = 0x800;
static constexpr uint32_t GP_PMEM_WORDS   = 0x1000;
static constexpr uint32_t GP_X_SPACE      = GP_XMEM_WORDS;   // X RAM (the mix buffer alias is above it)

// EP window (BAR offset 0x50000): the Encode Processor DSP's memories, as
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
static constexpr uint32_t EP_YROM_BASE  = 0x800;   // EP Y:$800-$FFF: data ROM
static constexpr uint32_t EP_YROM_WORDS = 0x800;
static constexpr uint32_t EP_STUCK_RUNS = 3;       // see McpxApu::ep_parked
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
static constexpr uint32_t FECTL_READ_ONES          = 0x70000;

static constexpr uint32_t FETFORCE1_SE2FE_IDLE_VOICE = 1u << 15;
static constexpr uint32_t SECTL_XCNTMODE = 0x18;   // 0 = sample counter off
static constexpr uint32_t FRAME_SAMPLES  = 32;     // samples per SE frame
static constexpr uint32_t FEAV_LST       = 0x30000;

} // namespace papu

// NV1BA0 voice processor methods (written at BAR offset 0x20000 + method).
namespace nv1ba0 {
// 0x104 and 0x10C: not named in any source we have.  Best guess from how
// DSOUND uses them (Ultra Bust-A-Move 0x15A7D0): with the FE and SE running
// it writes 0x10C = 0, sets global notifier 0's status to IN_PROGRESS (0x80),
// writes 0x104 = 2 and polls that status for DONE_SUCCESS (1).  So 0x104 is
// taken to be a synchronise/notify method that completes global notifier 0
// once the FE reaches it, the NV class NOTIFY slot; 0x10C is accepted and
// kept (meaning unknown).
static constexpr uint32_t FE_SYNCHRONIZE       = 0x104;
static constexpr uint32_t SET_UNKNOWN_10C      = 0x10C;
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
static constexpr uint32_t SET_VOICE_CFG_FMT    = 0x304;
static constexpr uint32_t SET_VOICE_CFG_ENV0   = 0x308;
static constexpr uint32_t SET_VOICE_CFG_ENVA   = 0x30C;
static constexpr uint32_t SET_VOICE_CFG_ENV1   = 0x310;
static constexpr uint32_t SET_VOICE_CFG_ENVF   = 0x314;
static constexpr uint32_t SET_VOICE_CFG_MISC   = 0x318;
static constexpr uint32_t SET_VOICE_TAR_HRTF   = 0x31C;
static constexpr uint32_t SET_CURRENT_HRTF_ENTRY = 0x160;  // entry SET_HRIR / SET_HRIR_X load
static constexpr uint32_t SET_VOICE_LFO_DELAY  = 0x350;   // -> voice 0x50 (LFO delays)
static constexpr uint32_t SET_VOICE_LFO_DEPTH  = 0x370;   // -> voice 0x70 (LFO depths)
static constexpr uint32_t VOICE_LOCK           = 0x2FC;   // bit 0: the current voice is being updated
static constexpr uint32_t SET_GLOBAL_2A0       = 0x2A0;   // .. 0x2B0: written once at init, 0xFFF each (unknown)
static constexpr uint32_t SET_OUTBUF_BA        = 0x1000;  // 4 outbufs, 8 bytes apart: base
static constexpr uint32_t SET_OUTBUF_LEN       = 0x1004;  //   and length
static constexpr uint32_t SET_CURRENT_OUTBUF_SGE        = 0x1800;   // outbuf SGE entry
static constexpr uint32_t SET_CURRENT_OUTBUF_SGE_OFFSET = 0x1808;   // its page (31:12)
static constexpr uint32_t SET_HRIR             = 0x400;   // .. 0x438: taps 2n, 2n+1 (L0 R0 L1 R1 bytes)
static constexpr uint32_t SET_HRIR_X           = 0x43C;   // tap 30 (L R bytes), ITD 31:16 (s6.9)
static constexpr uint32_t SET_VOICE_TAR_VOLA   = 0x360;
static constexpr uint32_t SET_VOICE_TAR_VOLB   = 0x364;
static constexpr uint32_t SET_VOICE_TAR_VOLC   = 0x368;
static constexpr uint32_t SET_VOICE_LFO_ENV    = 0x36C;
static constexpr uint32_t SET_VOICE_TAR_FCA    = 0x374;
static constexpr uint32_t SET_VOICE_TAR_FCB    = 0x378;
static constexpr uint32_t SET_VOICE_TAR_PITCH  = 0x37C;
static constexpr uint32_t SET_SUBMIX_HEADROOM  = 0x200;   // .. 32 mixbins (amount 2:0)
static constexpr uint32_t SET_HRTF_HEADROOM    = 0x280;
static constexpr uint32_t SET_HRTF_SUBMIXES    = 0x2C0;   // 4 bins, a byte each
static constexpr uint32_t SET_CURRENT_INBUF_SGE        = 0x804;   // entry of the VPSGEADDR table
static constexpr uint32_t SET_CURRENT_INBUF_SGE_OFFSET = 0x808;   // its page (31:12)
static constexpr uint32_t SE2FE_IDLE_VOICE     = 0x8000;  // internal: SE reports an idle voice
static constexpr uint32_t PAUSE_ACTION         = 1u << 18;
} // namespace nv1ba0

// =========================== APU State =====================================

// Device tick (the machine's tick callback): frames at exactly 48000 / 32 =
// 1500 per second of device time (McpxApu::tick_hz ticks).
static constexpr uint32_t APU_FRAMES_PER_SECOND = 48000 / 32;
static constexpr uint32_t APU_MAX_VOICES = 256;
// Frames a stopped front end may hold back and have run when it resumes
// (see McpxApu::frames_owed): 8 frames, one EP block (5.3 ms), the stall
// xemu's frame pacing still catches up on.
static constexpr uint32_t APU_MAX_OWED_FRAMES = 8;
static constexpr uint32_t APU_VOICE_LISTS = 3;   // 2D, 3D, multipass
static constexpr uint32_t APU_GP_FIFOS = papu::GP_OUTPUT_FIFOS + papu::GP_INPUT_FIFOS;
static constexpr uint32_t APU_EP_FIFOS = papu::EP_OUTPUT_FIFOS + papu::EP_INPUT_FIFOS;

struct McpxApu;

// What the GP's DMA uses from the register file, copied when a frame
// starts: the scatter-gather tables and the FIFOs (output 0-3, then input
// 0-1: base, end, current, FIFO_VALUE bits).  The frame advances `fifo`'s
// current pointers.
struct ApuGpDma {
    McpxApu* apu = nullptr;
    uint32_t  gpsaddr = 0, gpsmaxsge = 0, gpfaddr = 0, gpfmaxsge = 0;
    uint32_t  fifo[APU_GP_FIFOS][3] = {};
};

// The same for the EP: its scatter-gather tables and FIFOs.
struct ApuEpDma {
    McpxApu* apu = nullptr;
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
    // Envelopes: the PAR_STATE envelope nibbles and CUR_ECNT the frame read
    // (committed only if voice memory still holds them), and the new ones
    // with the levels (EALVL, EFLVL).
    uint32_t env_state_in = 0, ecnt_in = 0;
    uint32_t env_state = 0, ecnt = 0, ealvl = 0, eflvl = 0;
};

// A frame's DMA writes to guest RAM, written when the frame is committed
// (CPU thread), in order: physical writes (scratch memory, through its
// scatter-gather table when the frame ran) and output FIFO writes, which
// go where the FIFO's current pointer is at the commit and advance it.  So
// a FIFO the CPU repositioned while the frame was in flight gets the data
// at the CPU's position, not at the stale one (where the AC'97 would have
// played it and the next frames overwritten it).  The frame's own reads
// see its earlier physical writes.
struct ApuDmaLog {
    enum : uint8_t { kPhys, kGpFifo, kEpFifo };
    struct Entry {
        uint8_t  kind = kPhys, fifo = 0;
        uint32_t pa = 0, off = 0, len = 0;   // pa: kPhys only; off: into data
    };
    std::vector<Entry>   entries;
    std::vector<uint8_t> data;

    void clear() { entries.clear(); data.clear(); }
    void add(uint8_t kind, uint8_t fifo, uint32_t pa, const uint8_t* p, uint32_t len) {
        entries.push_back(Entry{kind, fifo, pa, (uint32_t)data.size(), len});
        data.insert(data.end(), p, p + len);
    }
    // The physical writes logged so far over guest bytes [pa, pa + len) in `buf`.
    void overlay(uint32_t pa, uint8_t* buf, uint32_t len) const {
        for (const Entry& e : entries) {
            if (e.kind != kPhys || e.pa >= pa + len || pa >= e.pa + e.len) continue;
            const uint32_t lo = e.pa > pa ? e.pa : pa;
            const uint32_t hi = e.pa + e.len < pa + len ? e.pa + e.len : pa + len;
            memcpy(buf + (lo - pa), data.data() + e.off + (lo - e.pa), hi - lo);
        }
    }
};

// The voice processor's settings outside voice memory (front-end methods):
// headroom per mixbin, and the HRTF submixes and their headroom (3D voices).
struct ApuVpConfig {
    uint8_t submix_headroom[apu_vp::MIXBINS] = {};
    uint8_t hrtf_headroom = 0;
    uint8_t hrtf_submix[4] = {};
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
    // The voices as the frame sees them: voice memory copied when the frame
    // starts, except voices the CPU has locked (VOICE_LOCK: in the middle of
    // an update), which keep the copy of the frame before.  The frame job
    // reads only this, never voice memory: no half-made update, and the
    // same voice parameters threaded or not.
    uint32_t   voice[APU_MAX_VOICES][32] = {};
    uint32_t   fifo_cur_in[APU_GP_FIFOS] = {};
    ApuGpDma   dma;
    uint32_t   ep_fifo_cur_in[APU_EP_FIFOS] = {};
    ApuEpDma   ep_dma;
    // Voice play positions (inputs: VPSSLADDR and the per-voice state below)
    uint32_t   vpssladdr = 0;
    uint32_t   vpsgeaddr = 0;   // buffers' scatter-gather table
    ApuVpConfig vp;
    uint32_t   hrtf_seq = 0;                                   // HRTF targets as of hrtf_seq
    apu_vp::HrtfTarget hrtf_tar[apu_vp::MAX_3D_VOICES];
    ApuDmaLog  dma_log;         // the frame's guest-RAM writes (see ApuDmaLog)
    ApuVoicePos pos_in[APU_MAX_VOICES];
    // Results: one entry per voice that played this frame
    uint32_t   played = 0;
    ApuVoicePlay play[APU_VOICE_LISTS * APU_MAX_VOICES];
    // Results
    bool       list_seen[APU_VOICE_LISTS] = {};
    uint32_t   cvl[APU_VOICE_LISTS] = {}, nvl[APU_VOICE_LISTS] = {};
    uint32_t   idle_count = 0;
    uint16_t   idle[APU_VOICE_LISTS * APU_MAX_VOICES] = {};
    SurroundFrame surround;     // the GP's six output rings this frame (surround_frame.hpp)
};

// Save states (doc/design/save-states.md): a frame job, whole (its inputs,
// the voice positions and the results), for a frame in flight when the
// state is saved; its commit event (APUF) is in the event queue.
template<class Ar> void state(Ar& ar, ApuGpDma& d) { ar(d.gpsaddr, d.gpsmaxsge, d.gpfaddr, d.gpfmaxsge, d.fifo); }
template<class Ar> void state(Ar& ar, ApuEpDma& d) { ar(d.epsaddr, d.epsmaxsge, d.epfaddr, d.epfmaxsge, d.fifo); }
template<class Ar> void state(Ar& ar, ApuVoicePos& p) { ar(p.ssl_base, p.ssl_count, p.ssl_index, p.ssl_seg, p.frac, p.gen); }
template<class Ar> void state(Ar& ar, ApuVoicePlay& p) {
    ar(p.v, p.gen, p.cbo, p.frac, p.ssl_index, p.ssl_seg, p.notify, p.off, p.env_state_in, p.ecnt_in, p.env_state,
       p.ecnt, p.ealvl, p.eflvl);
}
template<class Ar> void state(Ar& ar, ApuDmaLog::Entry& e) { ar(e.kind, e.fifo, e.pa, e.off, e.len); }
template<class Ar> void state(Ar& ar, ApuDmaLog& l) { ar(l.entries, l.data); }
template<class Ar> void state(Ar& ar, ApuVpConfig& c) { ar(c.submix_headroom, c.hrtf_headroom, c.hrtf_submix); }
template<class Ar> void state(Ar& ar, ApuFrameJob& j) {
    ar(j.due, j.scan, j.gp, j.ep, j.vpvaddr, j.top, j.voice, j.fifo_cur_in, j.dma, j.ep_fifo_cur_in, j.ep_dma,
       j.vpssladdr, j.vpsgeaddr, j.vp, j.hrtf_seq, j.hrtf_tar, j.dma_log, j.pos_in, j.played, j.play, j.list_seen,
       j.cvl, j.nvl, j.idle_count, j.idle, j.surround);
}

struct McpxApu {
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
    GuestMemory mem;
    // The machine's device ticks per second (set before frames run).
    uint32_t  tick_hz = 0;
    uint32_t  frame_accum = 0;   // frame pacing (see apu_device_tick)
    // VOICE_ON methods, all and up to the last frame start: a voice switched
    // on that no frame has played yet (diagnostics: not machine state).
    uint32_t  voice_ons = 0, voice_ons_at_frame = 0;
    // Device ticks per frame, rounded down (at 716 kHz, frames are 477 or
    // 478 ticks apart).
    uint32_t  frame_ticks() const { return tick_hz / APU_FRAMES_PER_SECOND; }
    // A frame's results become guest-visible this many device ticks after
    // the frame starts: the most the APU thread may lag the CPU.  At most
    // one frame (frame_ticks()), so that one frame at a time is in flight;
    // the default is one frame.
    uint32_t  commit_lag_ticks = ~0u;
    uint32_t  gp_starts = 0;     // GP (re)starts, for limiting the log
    // Frames due while the front end was trapped or halted (at most
    // APU_MAX_OWED_FRAMES), run late when the CPU resumes it.  A modelling
    // choice: whether the hardware SE runs such frames late or skips them
    // is not documented.  xemu's frame thread waits while the front end is
    // stopped and then runs the frames it fell behind by without pacing,
    // up to one EP block; a skipped frame here moves the EP's blocks 32
    // samples behind the free-running AC'97 (seams) and slows the sample
    // counter (XGSCNT).  The cap bounds the burst a long stall can cause.
    uint32_t  frames_owed = 0;

    // Idle voices the setup engine has reported and the front end has not
    // trapped on yet (the SE -> FE message queue); one trap at a time.
    std::deque<uint16_t> idle_queue;

    // Diagnostic, off by default: XERMU_APU_GP_DUMP=<file> records every
    // GP DMA to guest memory, tagged with the GP frame, so its output can
    // be compared with the mixbins frame by frame (lost SE frames shift
    // the AC'97 stream, not this).  XERMU_APU_GP_DUMP_RING=<bytes> keeps
    // only circular-scratch transfers into rings of that size.  Record:
    // 8 little-endian uint32 (frame, buffer, DSP address, scratch base,
    // scratch offset, ring size, item size, word count), then the words as
    // int32 (24-bit items sign-extended, 16-bit ones shifted up 8).  Read
    // by tools/apu_gp_dump.py.  APU thread while frames run.
    struct GpDump {
        FILE*    file = nullptr;
        uint32_t ring = 0;               // 0: all transfers
        GpDump() = default;
        GpDump(const GpDump&) = delete;
        GpDump& operator=(const GpDump&) = delete;
        ~GpDump() { if (file) std::fclose(file); }
    } gp_dump;
    // The GP's six rings for the host (surround_frame.hpp), when the machine
    // has a tap: the frame job collects the GP's six ring blocks, the commit
    // hands them on (`frame`, CPU thread, once per GP frame); `ep_rom` says
    // whether the EP has its data ROM.  Cold: per frame, not per access.
    struct MixOut {
        void* user = nullptr;
        void (*frame)(void* user, const SurroundFrame& f) = nullptr;
        void (*ep_rom)(void* user, bool loaded) = nullptr;
    } mix_out;

    // Voice play positions (see ApuVoicePos) and the SSL page that
    // SET_SSL_SEGMENT_OFFSET/LENGTH write to.
    ApuVoicePos voice_pos[APU_MAX_VOICES];
    ApuVpConfig vp_config;       // CPU thread (front-end methods)
    // The frame job's own voice processor state: per-voice history, the
    // mixbins and a voice's source samples (APU thread while a frame runs).
    apu_vp::VoiceHist vp_hist[APU_MAX_VOICES];
    apu_vp::Hrtf      vp_hrtf[apu_vp::MAX_3D_VOICES];   // 3D voices' HRTF filters
    float vp_mix[apu_vp::MIXBINS][apu_vp::FRAME] = {};
    // A frame's source samples: resampler history, up to 32 x 2^9 (the
    // highest pitch), look-ahead.
    static constexpr uint32_t VP_SRC_MAX = apu_vp::RES_HIST + 32 * 512 + apu_vp::RES_LOOKAHEAD + 4;
    float vp_src[2][VP_SRC_MAX] = {};
    uint32_t    ssl_base_page = 0;
    uint32_t    inbuf_sge = 0;   // the VPSGEADDR entry SET_CURRENT_INBUF_SGE_OFFSET writes
    bool        method_seen[0x2000 / 4] = {};   // methods not emulated, logged once
    uint32_t    methods_logged = 0;
    bool        voice_locked[APU_MAX_VOICES] = {};   // VOICE_LOCK per voice
    uint32_t    global_2a0[5] = {};                  // methods 0x2A0-0x2B0 (DirectSound: 0xFFF at init)
    uint32_t    traced = 0;                     // XERMU_APU_TRACE lines written
    // VP output buffers (SET_OUTBUF_BA / LEN, and their scatter-gather
    // pages through SET_CURRENT_OUTBUF_SGE(_OFFSET)): kept here, not in the
    // VPSGEADDR table (the voices' input buffers; xemu writes there, with a
    // FIXME).  What the VP writes to them is not known: nothing yet.
    static constexpr uint32_t OUTBUFS = 4, OUTBUF_SGES = 256;
    uint32_t    outbuf_ba[OUTBUFS] = {}, outbuf_len[OUTBUFS] = {};
    uint32_t    outbuf_sge = 0;
    uint32_t    outbuf_sge_page[OUTBUF_SGES] = {};
    // HRTF entries (front end: SET_CURRENT_HRTF_ENTRY, SET_HRIR(_X)) and the
    // targets SET_VOICE_TAR_HRTF takes from them for the 3D voices (CPU
    // thread; the frame job copies the targets when hrtf_seq moves).
    apu_vp::HrtfEntry  hrtf_entries[apu_vp::HRTF_ENTRIES];
    uint32_t           hrtf_entry = 0;
    apu_vp::HrtfTarget hrtf_tar[apu_vp::MAX_3D_VOICES];
    uint32_t           hrtf_seq = 0;

    // Sample generation hook, called once per frame after the voice lists
    // are processed and the GP has run, on the APU thread: it may read the
    // GP's memories but not the register file.  Null = no audio (mixing and
    // output are not emulated).
    using MixHook = void(*)(void* user, McpxApu& apu);
    MixHook mix_hook = nullptr;
    void*   mix_user = nullptr;

    // Global Processor DSP.  Runs each frame while GPRST has both GPRST and
    // GPDSPRST set, for at most gp_cycles_per_frame DSP cycles (it normally
    // idles much earlier); a frame is 32 samples at 48 kHz.  Both DSPs run
    // one single-cycle instruction each 7.50 ns, 133.3 MHz (733.33 MHz / 5.5):
    // 12.8 million NOPs in 70 418 427 TSC ticks on the GP, the same rate on
    // the EP (Emusyne hardware research, raddad772: snd_T, snd_EP).  So a
    // frame has 88 888 cycles; XODK's headroom search on a console finds
    // about 88 800 (tests/apu_effects "cycle budget").
    static constexpr uint64_t DSP_CLOCK_HZ = 400000000 / 3;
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
    // The EP's data ROM, Y:$800-$FFF (EP_YROM_WORDS): mask ROM on the
    // console, contents not in this tree.  Zeros unless a dump is given
    // at run time (apu_ep_yrom_load, XERMU_EP_YROM).
    std::vector<uint32_t> ep_yrom;
    // Without a dump, DirectSound's surround / Dolby Digital EP program
    // never idles (it runs its whole budget every EP run and writes no
    // output: measured in Halo, Ultra Bust-A-Move, Galleon).  Once its
    // program has read the missing ROM (since EPRST), after EP_STUCK_RUNS
    // runs in a row that do not idle, the EP is parked (not run) until
    // EPRST is written again; never with a dump.
    // (APU thread; reset on the CPU thread with the frame job finished.)
    uint32_t ep_stuck_runs = 0;
    bool     ep_parked = false;
    bool     ep_park_logged = false;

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
    ApuDmaLog*        dma_log = nullptr;   // set while a frame job runs: its DMA writes go there
    bool              frame_in_flight = false;
    uint64_t          frame_seq = 0;       // frames started
    S0Counter         busy_ns;             // host time of the frames' work (apu_frame_run): the overlay's APU load
    DeviceWorker      worker{"APU"};

    McpxApu();
    McpxApu(const McpxApu&) = delete;
    McpxApu& operator=(const McpxApu&) = delete;

    // Interrupt line (PCI INTA#).
    IrqLine irq;

    // GINTSTS follows the enabled interrupts (as in xemu); the line follows
    // GINTSTS.
    void update_irq() {
        uint32_t& ists = reg(papu::ISTS);
        const uint32_t ien = reg(papu::IEN);
        const bool level = (ien & papu::ISTS_GINTSTS) && (ists & ~papu::ISTS_GINTSTS & ien);
        if (level) ists |= papu::ISTS_GINTSTS;
        else       ists &= ~papu::ISTS_GINTSTS;
        irq.set(level);
    }
    bool irq_pending() const { return (reg(papu::ISTS) & papu::ISTS_GINTSTS) != 0; }
};

// Save states (doc/design/save-states.md): the APU's guest-visible state:
// the register file and voice memory, the front end's and the setup
// engine's state, the voice processor's history, both DSPs with their
// control windows, frame pacing and the frame in flight (its job, whole).
// Not saved: host links and hooks, the thread, the EP's data ROM (loaded by
// the host: apu_ep_yrom_load), settings (tick_hz, commit_lag_ticks,
// gp_cycles_per_frame), the XBE image range, the per-voice source scratch
// (vp_src: filled per voice) and logs and statistics.  After a load the
// DSPs' decode caches and JIT code are dropped (apu_after_load).
template<class Ar> void state(Ar& ar, McpxApu& a) {
    ar(a.regs, a.voices, a.frame_accum, a.frames_owed, a.idle_queue, a.voice_pos, a.vp_config, a.vp_hist,
       a.vp_hrtf, a.vp_mix, a.ssl_base_page, a.inbuf_sge, a.voice_locked, a.global_2a0, a.outbuf_ba,
       a.outbuf_len, a.outbuf_sge, a.outbuf_sge_page, a.hrtf_entries, a.hrtf_entry, a.hrtf_tar, a.hrtf_seq);
    ar(a.gp, a.gp_ctl, a.ep_ctl, a.ep, a.ep_frame_div, a.ep_stuck_runs, a.ep_parked, a.frame_seq);
    bool in_flight = a.frame_in_flight;
    ar.local(in_flight);
    if (ar.stores()) a.frame_in_flight = in_flight;
    if (in_flight) ar(a.job);
}

// ========================== NV_PAVS Voice Offsets ==========================
// Voice memory base is at BAR offset 0x20000.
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
// (xemu: hw/xbox/mcpx/apu/vp/vp.c).  The samples are made by the voice
// processor below.

namespace apu_detail {
inline constexpr uint32_t voice_list_regs[3][3] = {
    { papu::TVL2D, papu::CVL2D, papu::NVL2D },
    { papu::TVL3D, papu::CVL3D, papu::NVL3D },
    { papu::TVLMP, papu::CVLMP, papu::NVLMP },
};
} // namespace apu_detail

// Voice field at `off` of voice `v` in the voice memory at `vpvaddr`, or
// null outside guest RAM.
inline uint8_t* apu_voice_field_at(const McpxApu& apu, uint32_t vpvaddr, uint32_t v, uint32_t off) {
    const uint32_t pa = vpvaddr + v * pavs::VOICE_SIZE + off;
    if (!apu.mem.base || pa >= apu.mem.size || apu.mem.size - pa < 4) return nullptr;
    return apu.mem.base + pa;
}
inline uint8_t* apu_voice_field(McpxApu& apu, uint32_t v, uint32_t off) {
    return apu_voice_field_at(apu, apu.reg(papu::VPVADDR), v, off);
}
inline uint32_t apu_voice_get_at(const McpxApu& apu, uint32_t vpvaddr, uint32_t v, uint32_t off) {
    uint32_t val = 0;
    if (uint8_t* p = apu_voice_field_at(apu, vpvaddr, v, off)) memcpy(&val, p, 4);
    return val;
}
inline uint32_t apu_voice_get(McpxApu& apu, uint32_t v, uint32_t off) {
    return apu_voice_get_at(apu, apu.reg(papu::VPVADDR), v, off);
}
inline void apu_voice_set(McpxApu& apu, uint32_t v, uint32_t off, uint32_t mask, uint32_t val) {
    if (uint8_t* p = apu_voice_field(apu, v, off)) {
        uint32_t cur;
        memcpy(&cur, p, 4);
        cur = (cur & ~mask) | (val & mask);
        memcpy(p, &cur, 4);
    }
}

// Write a voice's notifier status (done) and raise the notifier interrupt.
inline void apu_voice_notify(McpxApu& apu, uint32_t v, uint32_t notifier = pavs::NOTIFIER_SSLA_DONE) {
    // 16-byte notifiers: 2 global, then 4 per voice; status is the last byte.
    const uint32_t pa = apu.reg(papu::FENADDR) + 16u * (2u + v * 4u + notifier) + 15u;
    if (apu.mem.base && pa < apu.mem.size) {
        apu.mem.base[pa] = 1;        // NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS
        apu.mem.base[pa - 1] = 1;    // envelope state
    }
    apu.reg(papu::ISTS) |= papu::ISTS_FEVINTSTS | papu::ISTS_FENINTSTS;
}

// VOICE_OFF: the voice stops; its notifier (a stream's: the SSL playing)
// says done.
inline void apu_voice_off(McpxApu& apu, uint32_t v) {
    if (v >= APU_MAX_VOICES) return;
    apu_voice_set(apu, v, pavs::PAR_STATE, pavs::PAR_STATE_ACTIVE, 0);
    const bool stream = apu_voice_get(apu, v, pavs::CFG_FMT) & pavs::FMT_STREAM;
    apu_voice_notify(apu, v, pavs::NOTIFIER_SSLA_DONE + (stream ? (apu.voice_pos[v].ssl_index & 1) : 0));
    ++apu.voice_pos[v].gen;
}

inline void apu_fe_method(McpxApu& apu, uint32_t method, uint32_t arg) {
    using namespace nv1ba0;
    apu.reg(papu::FEDECMETH) = method;
    apu.reg(papu::FEDECPARAM) = arg;
    const uint32_t cur = apu.reg(papu::FECV) & 0xFFFF;
    // XERMU_APU_TRACE=1: every method with the current voice (not the bulk
    // HRIR, SSL segment and buffer-page uploads), the first 200000.
    static const bool trace = [] { const char* e = std::getenv("XERMU_APU_TRACE"); return e && *e == '1'; }();
    if (trace && !(method >= SET_HRIR && method <= SET_HRIR_X) &&
        !(method >= SET_SSL_SEGMENT_OFFSET && method < SSL_SEGMENT_END) &&
        method != SET_CURRENT_INBUF_SGE && method != SET_CURRENT_INBUF_SGE_OFFSET && apu.traced < 200000) {
        ++apu.traced;
        xlog::print(xlog::Level::info, "[APU trace] v%u m%04X %08X\n", cur, method, arg);
    }
    switch (method) {
    case FE_SYNCHRONIZE: {
        // Every method before this one is done (FE methods run at once
        // here), so global notifier 0 completes now: status DONE_SUCCESS at
        // +15 (best guess, see FE_SYNCHRONIZE).  The argument (2 in DSOUND) is
        // kept but not interpreted.
        const uint32_t pa = apu.reg(papu::FENADDR) + 15u;
        if (apu.mem.base && pa < apu.mem.size) apu.mem.base[pa] = 1;
        apu.reg(papu::ISTS) |= papu::ISTS_FENINTSTS;
        break;
    }
    case SET_UNKNOWN_10C:
        break;      // kept in the method window (apu.voices) only
    case SET_ANTECEDENT_VOICE:
        apu.reg(papu::FEAV) = arg;
        break;
    case VOICE_ON: {
        ++apu.voice_ons;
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
        // Envelope counts for the start states: the delay or hold time, or
        // 0 for an attack (xemu; counts in frames, the times x 16).
        {
            using namespace apu_vp;
            auto start_count = [&](uint32_t st, uint32_t cfg_delay, uint32_t cfg_hold, uint32_t keep) -> uint32_t {
                if (st == ENV_DELAY) return ((apu_voice_get(apu, v, cfg_delay) >> 12) & 0xFFF) * 16;
                if (st == ENV_ATTACK) return 0;
                if (st == ENV_HOLD) return ((apu_voice_get(apu, v, cfg_hold) >> 12) & 0xFFF) * 16;
                return keep;
            };
            const uint32_t ecnt = apu_voice_get(apu, v, vf::CUR_ECNT);
            const uint32_t ea = start_count(arg >> 28, vf::CFG_ENV0, vf::CFG_ENVA, ecnt & 0xFFFF) & 0xFFFF;
            const uint32_t ef = start_count(arg >> 24 & 0xF, vf::CFG_ENV1, vf::CFG_ENVF, ecnt >> 16) & 0xFFFF;
            apu_voice_set(apu, v, vf::CUR_ECNT, ~0u, ea | (ef << 16));
        }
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
    case VOICE_RELEASE: {
        // Both envelopes go to release, their counts the release times
        // (EA's in TAR_LFO_ENV, EF's in CFG_MISC; x 16 frames, as xemu).
        const uint32_t v = arg & 0xFFFF;
        const uint32_t ea = (apu_voice_get(apu, v, apu_vp::vf::TAR_LFO_ENV) & 0xFFF) * 16;
        const uint32_t ef = (apu_voice_get(apu, v, apu_vp::vf::CFG_MISC) & 0xFFF) * 16;
        apu_voice_set(apu, v, apu_vp::vf::CUR_ECNT, ~0u, (ea & 0xFFFF) | ((ef & 0xFFFF) << 16));
        apu_voice_set(apu, v, pavs::PAR_STATE, pavs::PAR_STATE_EACUR | pavs::PAR_STATE_EFCUR,
                      (pavs::ENV_RELEASE << 28) | (pavs::ENV_RELEASE << 24));
        break;
    }
    case SET_CURRENT_SSL:
        apu.ssl_base_page = arg;
        break;
    case SET_CURRENT_INBUF_SGE:
        apu.inbuf_sge = arg;
        break;
    case SET_CURRENT_INBUF_SGE_OFFSET: {
        // Voice buffers' pages: entries of the table at VPSGEADDR (xemu).
        const uint64_t pa = (uint64_t)apu.reg(papu::VPSGEADDR) + (uint64_t)apu.inbuf_sge * papu::SGE_ENTRY;
        const uint32_t page = arg & 0xFFFFF000u;
        if (apu.mem.base && pa + 4 <= apu.mem.size) memcpy(apu.mem.base + pa, &page, 4);
        break;
    }
    case SET_HRTF_HEADROOM:
        apu.vp_config.hrtf_headroom = arg & 7;
        break;
    case SET_CURRENT_HRTF_ENTRY:
        apu.hrtf_entry = arg & 0xFFFF;
        break;
    case SET_CURRENT_OUTBUF_SGE:
        apu.outbuf_sge = arg;
        break;
    case SET_CURRENT_OUTBUF_SGE_OFFSET:
        if (apu.outbuf_sge < McpxApu::OUTBUF_SGES) apu.outbuf_sge_page[apu.outbuf_sge] = arg & 0xFFFFF000u;
        break;
    case SET_HRIR_X:
        if (apu.hrtf_entry < apu_vp::HRTF_ENTRIES) {
            apu_vp::HrtfEntry& e = apu.hrtf_entries[apu.hrtf_entry];
            e.hrir[0][30] = (uint8_t)(arg & 0xFF);
            e.hrir[1][30] = (uint8_t)(arg >> 8 & 0xFF);
            e.itd = (int16_t)(arg >> 16);
        }
        break;
    case SET_VOICE_TAR_HRTF: {
        // The handle goes to the voice; a 3D voice takes the entry's taps
        // and ITD as its target now (later changes to the entry do not
        // reach it until the next SET_VOICE_TAR_HRTF, as in xemu).
        const uint32_t h = arg & 0xFFFF;
        apu_voice_set(apu, cur, apu_vp::vf::CFG_HRTF_TARGET, 0xFFFF, h);
        if (cur < apu_vp::MAX_3D_VOICES && h < apu_vp::HRTF_ENTRIES) {
            apu_vp::hrtf_target_from(apu.hrtf_tar[cur], apu.hrtf_entries[h]);
            apu.hrtf_tar[cur].seq = ++apu.hrtf_seq;
        }
        break;
    }
    case SET_HRTF_SUBMIXES:
        for (uint32_t k = 0; k < 4; ++k) apu.vp_config.hrtf_submix[k] = (arg >> (8 * k)) & 0x1F;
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
    // LFO delays and depths: voice words 0x50 and 0x70, as DirectSound's
    // SetLFO lays them out (the methods map 1:1 onto the voice here).
    case SET_VOICE_LFO_DELAY: apu_voice_set(apu, cur, apu_vp::vf::LFO_DELAY, ~0u, arg); break;
    case SET_VOICE_LFO_DEPTH: apu_voice_set(apu, cur, apu_vp::vf::LFO_DEPTH, ~0u, arg); break;
    case VOICE_LOCK:
        // DirectSound brackets each voice update with a lock.  A frame that
        // starts while a voice is locked takes the voice as it was at the
        // frame before (xemu holds the VP back until the unlock instead).
        if (cur < APU_MAX_VOICES) apu.voice_locked[cur] = arg & 1;
        break;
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
        // CFG_VBIN .. CFG_MISC and TAR_HRTF map 1:1 onto the voice's first
        // dwords.
        if (method >= SET_VOICE_CFG_VBIN && method <= SET_VOICE_CFG_MISC + 4)
            apu_voice_set(apu, cur, method - SET_VOICE_CFG_VBIN, ~0u, arg);
        else if (method >= SET_SUBMIX_HEADROOM && method < SET_SUBMIX_HEADROOM + 4 * apu_vp::MIXBINS)
            apu.vp_config.submix_headroom[(method - SET_SUBMIX_HEADROOM) / 4] = arg & 7;
        else if (method >= SET_GLOBAL_2A0 && method <= SET_GLOBAL_2A0 + 0x10)
            apu.global_2a0[(method - SET_GLOBAL_2A0) / 4] = arg;   // kept; meaning unknown
        else if (method >= SET_OUTBUF_BA && method < SET_OUTBUF_BA + 8 * McpxApu::OUTBUFS) {
            const uint32_t k = (method - SET_OUTBUF_BA) / 8;
            if (method & 4) apu.outbuf_len[k] = arg & 0x007FFF00u;
            else apu.outbuf_ba[k] = arg & 0x007FFF00u;
        }
        else if (method >= SET_HRIR && method < SET_HRIR_X) {
            if (apu.hrtf_entry < apu_vp::HRTF_ENTRIES) {
                apu_vp::HrtfEntry& e = apu.hrtf_entries[apu.hrtf_entry];
                const uint32_t k = (method - SET_HRIR) / 4 * 2;
                e.hrir[0][k] = (uint8_t)(arg & 0xFF);
                e.hrir[1][k] = (uint8_t)(arg >> 8 & 0xFF);
                e.hrir[0][k + 1] = (uint8_t)(arg >> 16 & 0xFF);
                e.hrir[1][k + 1] = (uint8_t)(arg >> 24);
            }
        }
        // SSL segments: (offset, length) pairs in memory at VPSSLADDR, from
        // the page SET_CURRENT_SSL chose.
        else if (method >= SET_SSL_SEGMENT_OFFSET && method < SSL_SEGMENT_END && apu.mem.base) {
            const uint32_t pa = apu.reg(papu::VPSSLADDR) + apu.ssl_base_page * 8 +
                                (method - SET_SSL_SEGMENT_OFFSET);
            if (pa < apu.mem.size && apu.mem.size - pa >= 4) memcpy(apu.mem.base + pa, &arg, 4);
        }
        else if (method < 0x2000 && !apu.method_seen[method / 4]) {
            // Not emulated: said once per method (which ones titles use),
            // the first 32 (some titles write the whole method window).
            apu.method_seen[method / 4] = true;
            if (++apu.methods_logged <= 32)
                xlog::print(xlog::Level::info, "[APU] front-end method %04X (%08X) not emulated%s\n", method, arg,
                            apu.methods_logged == 32 ? " (further ones not logged)" : "");
        }
        break;
    }
}

inline bool apu_fe_stopped(const McpxApu& apu) {
    const uint32_t mode = apu.reg(papu::FECTL) & papu::FECTL_FEMETHMODE;
    return mode == papu::FECTL_FEMETHMODE_TRAPPED || mode == papu::FECTL_FEMETHMODE_HALTED;
}

// ===================== Global Processor glue ===============================
// GP memories and reset in the GP window, scratch memory and FIFOs through
// the scatter-gather tables, and the per-frame run (xemu: apu/dsp/gp_ep.c).

// Copy between `buf` and the scatter-gather buffer described by the table at
// physical `table` (max_sge + 1 entries), at byte offset `addr`, for the DSP
// `core` (its warnings).  Runs where the DSP runs (the APU thread for frames).
inline bool apu_sge_rw(McpxApu& apu, dsp563xx::Core& core, uint32_t table, uint32_t max_sge,
                       uint8_t* buf, uint32_t addr, uint32_t len, bool to_guest) {
    while (len > 0) {
        const uint32_t entry = addr / papu::SGE_PAGE;
        const uint32_t off = addr % papu::SGE_PAGE;
        const uint32_t chunk = len < papu::SGE_PAGE - off ? len : papu::SGE_PAGE - off;
        const uint32_t pte = table + entry * papu::SGE_ENTRY;
        uint32_t page = 0;
        if (entry > max_sge || !apu.mem.base || apu.mem.size < 4 || pte > apu.mem.size - 4) {
            if (dsp563xx::warn_ok(core))
                xlog::print(xlog::Level::warning,
                            "[APU] %s scatter-gather entry %u outside table %08X (max %u)\n",
                            core.name, entry, table, max_sge);
            if (!to_guest) memset(buf, 0, len);
            return false;
        }
        memcpy(&page, apu.mem.base + pte, 4);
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
        if (pa > apu.mem.size || apu.mem.size - pa < chunk) {
            if (dsp563xx::warn_ok(core))
                xlog::print(xlog::Level::warning, "[APU] %s scatter-gather page %08X outside RAM\n",
                            core.name, page);
            if (!to_guest) memset(buf, 0, len);
            return false;
        }
        if (to_guest) {
            if (apu.dma_log) apu.dma_log->add(ApuDmaLog::kPhys, 0, pa, buf, chunk);
            else memcpy(apu.mem.base + pa, buf, chunk);
        } else {
            memcpy(buf, apu.mem.base + pa, chunk);
            if (apu.dma_log) apu.dma_log->overlay(pa, buf, chunk);
        }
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
inline void apu_gp_dma_load(const McpxApu& apu, ApuGpDma& d) {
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
    McpxApu& apu = *d.apu;
    if (index >= (to_guest ? papu::GP_OUTPUT_FIFOS : papu::GP_INPUT_FIFOS)) {
        if (dsp563xx::warn_ok(apu.gp.core))
            xlog::print(xlog::Level::warning, "[APU] GP %s FIFO %u does not exist\n",
                        to_guest ? "output" : "input", index);
        if (!to_guest) memset(buf, 0, len);
        return;
    }
    uint32_t* f = d.fifo[to_guest ? index : papu::GP_OUTPUT_FIFOS + index];
    if (to_guest && apu.dma_log) {          // written at the commit (ApuDmaLog)
        apu.dma_log->add(ApuDmaLog::kGpFifo, (uint8_t)index, 0, buf, len);
        return;
    }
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
inline void apu_ep_dma_load(const McpxApu& apu, ApuEpDma& d) {
    d.epsaddr = apu.reg(papu::EPSADDR);
    d.epsmaxsge = apu.reg(papu::EPSMAXSGE);
    d.epfaddr = apu.reg(papu::EPFADDR);
    d.epfmaxsge = apu.reg(papu::EPFMAXSGE);
    for (uint32_t k = 0; k < APU_EP_FIFOS; ++k)
        for (uint32_t i = 0; i < 3; ++i)
            d.fifo[k][i] = apu.reg(apu_ep_fifo_reg(k) + 4 * i) & papu::FIFO_VALUE;
}

// XERMU_APU_GP_DUMP (see McpxApu::gp_dump): one record per GP DMA to guest.
inline void apu_gp_dma_trace(void* host, uint32_t buf_id, uint32_t dsp_addr, uint32_t base, uint32_t off,
                             uint32_t size, uint32_t item_size, const uint8_t* buf, uint32_t len) {
    McpxApu& apu = *static_cast<ApuGpDma*>(host)->apu;
    if (apu.mix_out.frame) apu.job.surround.dma(buf_id, dsp_addr, item_size, buf, len);
    McpxApu::GpDump& g = apu.gp_dump;
    if (!g.file || (g.ring && (buf_id != 0xE || size != g.ring))) return;
    const uint32_t n = len / item_size;
    const uint32_t head[8] = {(uint32_t)apu.gp.frames, buf_id, dsp_addr, base, off, size, item_size, n};
    std::fwrite(head, sizeof(head), 1, g.file);
    for (uint32_t i = 0; i < n; ++i) {
        int32_t v;
        if (item_size == 2) { int16_t h; memcpy(&h, buf + i * 2, 2); v = (int32_t)h * 256; }
        else { uint32_t u; memcpy(&u, buf + i * 4, 4); v = (int32_t)(u << 8) >> 8; }
        std::fwrite(&v, sizeof(v), 1, g.file);
    }
}

// The tap the GP's ring blocks go to (setup, before frames run).
inline void apu_set_mix_out(McpxApu& apu, const McpxApu::MixOut& out) {
    apu.mix_out = out;
    if (out.frame) {
        apu.gp.dma_trace = apu_gp_dma_trace;
        if (out.ep_rom) out.ep_rom(out.user, apu.ep.core.yrom != nullptr);
    }
}

inline void apu_gp_dump_open(McpxApu& apu) {
    const char* path = std::getenv("XERMU_APU_GP_DUMP");
    if (!path || !*path) return;
    if (const char* r = std::getenv("XERMU_APU_GP_DUMP_RING")) apu.gp_dump.ring = (uint32_t)std::strtoul(r, nullptr, 0);
    apu.gp_dump.file = std::fopen(path, "wb");
    if (!apu.gp_dump.file) {
        xlog::print(xlog::Level::warning, "[APU] XERMU_APU_GP_DUMP: cannot open %s\n", path);
        return;
    }
    apu.gp.dma_trace = apu_gp_dma_trace;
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
    McpxApu& apu = *d.apu;
    if (index >= (to_guest ? papu::EP_OUTPUT_FIFOS : papu::EP_INPUT_FIFOS)) {
        if (dsp563xx::warn_ok(apu.ep.core))
            xlog::print(xlog::Level::warning, "[APU] EP %s FIFO %u does not exist\n",
                        to_guest ? "output" : "input", index);
        if (!to_guest) memset(buf, 0, len);
        return;
    }
    uint32_t* f = d.fifo[to_guest ? index : papu::EP_OUTPUT_FIFOS + index];
    if (to_guest && apu.dma_log) {          // written at the commit (ApuDmaLog)
        apu.dma_log->add(ApuDmaLog::kEpFifo, (uint8_t)index, 0, buf, len);
        return;
    }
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

// Load the EP's data ROM (Y:$800-$FFF) from a dump: EP_YROM_WORDS words
// as 32-bit little-endian (the low 24 bits used), 8 KB.  Read-only for the
// EP; none of its contents ship with Xermu.  False (and the ROM left as
// it was) if the file is missing or of another size.
inline bool apu_ep_yrom_load(McpxApu& apu, const char* path) {
    FILE* f = std::fopen(path, "rb");
    std::vector<uint32_t> w(papu::EP_YROM_WORDS);
    long size = -1;
    if (f && std::fseek(f, 0, SEEK_END) == 0) size = std::ftell(f);
    const bool ok = size == (long)(papu::EP_YROM_WORDS * 4) && std::fseek(f, 0, SEEK_SET) == 0 &&
                    std::fread(w.data(), 4, w.size(), f) == w.size();
    if (f) std::fclose(f);
    if (!ok) {
        xlog::print(xlog::Level::warning, "[APU] EP data ROM %s: %s, not used\n", path,
                    f ? "not 8 KB (2048 32-bit words)" : "cannot open");
        return false;
    }
    for (uint32_t& v : w) v &= dsp563xx::kMask24;
    apu.ep_yrom = std::move(w);
    apu.ep.core.yrom = apu.ep_yrom.data();
    if (apu.mix_out.ep_rom) apu.mix_out.ep_rom(apu.mix_out.user, true);
    xlog::print(xlog::Level::info, "[APU] EP data ROM (Y:$800-$FFF) loaded from %s\n", path);
    return true;
}

inline McpxApu::McpxApu() {
    mcpx_dsp_init(gp, "GP", papu::GP_X_SPACE, papu::GP_YMEM_WORDS, papu::GP_PMEM_WORDS);
    gp.core.xalias_addr = papu::GP_MIXBUF_X;
    gp.core.xalias_base = papu::GP_MIXBUF_RAM;
    gp.core.xalias_size = papu::GP_MIXBUF_WORDS;
    job.dma.apu = this;
    gp.host = &job.dma;
    gp.scratch_rw = apu_gp_scratch_rw;
    gp.fifo_rw = apu_gp_fifo_rw;
    apu_gp_dump_open(*this);
    mcpx_dsp_init(ep, "EP", papu::EP_XMEM_WORDS, papu::EP_YMEM_WORDS, papu::EP_PMEM_WORDS);
    job.ep_dma.apu = this;
    ep.host = &job.ep_dma;
    ep.scratch_rw = apu_ep_scratch_rw;
    ep.fifo_rw = apu_ep_fifo_rw;
    ep.core.yrom_base = papu::EP_YROM_BASE;
    ep.core.yrom_size = papu::EP_YROM_WORDS;
    if (const char* path = std::getenv("XERMU_EP_YROM"); path && *path) apu_ep_yrom_load(*this, path);
}

// Wait for the frame job running on the APU thread, if any (CPU thread):
// afterwards the GP and its memories may be used.  No-op without a thread.
inline void apu_wait_frame_job(McpxApu& apu) {
    apu.worker.wait_idle();
}

inline bool apu_gp_running(const McpxApu& apu) {
    constexpr uint32_t run = papu::GPRST_GPRST | papu::GPRST_GPDSPRST;
    return (apu.gp_rst() & run) == run;
}

// A DSP released from reset runs its program at once, not at the next
// frame: for up to `budget` cycles, until it idles to wait for the frame
// signal.  On the CPU thread (no frame job runs), so its DMA goes straight
// to guest memory.  The EP's first output block depends on it: DirectSound
// starts the EP and the AC'97 together, with the EP's output FIFO 384
// samples ahead of the AC'97, and its EP program (as observed) initialises
// on its first run, arms itself on the second and writes a block from the
// third.  Started only at the first frame, each EP block landed 256
// samples later, behind the AC'97's position, and the AC'97 played the
// samples of that block before its position one ring lap stale.
inline void apu_dsp_run_from_reset(McpxDsp& d, uint64_t budget) {
    d.core.idle = false;
    d.frame_cycles = mcpx_dsp_run(d, budget);
}

// GPRST: the DSP is held in reset unless both GPRST and GPDSPRST are set;
// setting them starts it after the boot ROM copies the program image from
// scratch memory into P memory.  (CPU thread, frame job finished.)
inline void apu_gp_reset_write(McpxApu& apu, uint32_t val) {
    const bool was_running = apu_gp_running(apu);
    apu.gp_rst() = val;
    if (!apu_gp_running(apu)) {
        mcpx_dsp_reset(apu.gp);
    } else if (!was_running) {
        apu_gp_dma_load(apu, apu.job.dma);
        mcpx_dsp_bootstrap(apu.gp);
        apu_dsp_run_from_reset(apu.gp, apu.gp_cycles_per_frame);
        // Some titles restart the GP very often: log the first few only.
        if (++apu.gp_starts <= 8)
            xlog::print(xlog::Level::info, "[APU] GP started (GPRST=%X, P:0=%06X)%s\n",
                        val, apu.gp.core.pmem[0], apu.gp_starts == 8 ? " (further starts not logged)" : "");
    }
}

inline uint32_t apu_gp_read(McpxApu& apu, uint32_t off) {
    using namespace papu;
    const dsp563xx::Core& c = apu.gp.core;
    if (off < GPXMEM + GP_XMEM_WORDS * 4) return c.xmem[(off - GPXMEM) / 4];
    if (off >= GPMIXBUF && off < GPMIXBUF + GP_MIXBUF_WORDS * 4)
        return c.xmem[GP_MIXBUF_RAM + (off - GPMIXBUF) / 4];
    if (off >= GPYMEM && off < GPYMEM + GP_YMEM_WORDS * 4) return c.ymem[(off - GPYMEM) / 4];
    if (off >= GPPMEM && off < GPPMEM + GP_PMEM_WORDS * 4) return c.pmem[(off - GPPMEM) / 4];
    if (off >= DSP_CTL) return apu.gp_ctl[(off - DSP_CTL) / 4];
    return 0;
}

inline void apu_gp_write(McpxApu& apu, uint32_t off, uint32_t val) {
    using namespace papu;
    dsp563xx::Core& c = apu.gp.core;
    val &= dsp563xx::kMask24;
    if (off < GPXMEM + GP_XMEM_WORDS * 4)
        c.xmem[(off - GPXMEM) / 4] = val;
    else if (off >= GPMIXBUF && off < GPMIXBUF + GP_MIXBUF_WORDS * 4)
        c.xmem[GP_MIXBUF_RAM + (off - GPMIXBUF) / 4] = val;
    else if (off >= GPYMEM && off < GPYMEM + GP_YMEM_WORDS * 4)
        c.ymem[(off - GPYMEM) / 4] = val;
    else if (off >= GPPMEM && off < GPPMEM + GP_PMEM_WORDS * 4)
        dsp563xx::load_p(c, (off - GPPMEM) / 4, val);
}

inline void apu_gp_ctl_write(McpxApu& apu, uint32_t off, uint32_t val) {
    if (off == papu::GPRST) apu_gp_reset_write(apu, val);
    else apu.gp_ctl[(off - papu::DSP_CTL) / 4] = val;
}

inline bool apu_ep_running(const McpxApu& apu) {
    constexpr uint32_t run = papu::GPRST_GPRST | papu::GPRST_GPDSPRST;   // same bits as GPRST
    return (apu.ep_rst() & run) == run;
}

// EPRST, as GPRST: reset, or start after the boot ROM copies the program
// image from EP scratch memory into P memory.  Writing it restarts the EP's
// frame division, as in xemu.  (CPU thread, frame job finished.)
inline void apu_ep_reset_write(McpxApu& apu, uint32_t val) {
    const bool was_running = apu_ep_running(apu);
    apu.ep_rst() = val;
    apu.ep_frame_div = 0;
    apu.ep_stuck_runs = 0;
    apu.ep_parked = false;
    apu.ep.core.yrom_missed = false;
    if (!apu_ep_running(apu)) {
        mcpx_dsp_reset(apu.ep);
    } else if (!was_running) {
        apu_ep_dma_load(apu, apu.job.ep_dma);
        mcpx_dsp_bootstrap(apu.ep);
        apu_dsp_run_from_reset(apu.ep, apu.gp_cycles_per_frame * papu::EP_FRAME_DIV);
        if (++apu.ep_starts <= 8)
            xlog::print(xlog::Level::info, "[APU] EP started (EPRST=%X, P:0=%06X)%s\n",
                        val, apu.ep.core.pmem[0], apu.ep_starts == 8 ? " (further starts not logged)" : "");
    }
}

inline uint32_t apu_ep_read(McpxApu& apu, uint32_t off) {
    using namespace papu;
    const dsp563xx::Core& c = apu.ep.core;
    if (off < EPXMEM + EP_XMEM_WORDS * 4) return c.xmem[(off - EPXMEM) / 4];
    if (off >= EPYMEM && off < EPYMEM + EP_YMEM_WORDS * 4) return c.ymem[(off - EPYMEM) / 4];
    if (off >= EPPMEM && off < EPPMEM + EP_PMEM_WORDS * 4) return c.pmem[(off - EPPMEM) / 4];
    if (off >= DSP_CTL) return apu.ep_ctl[(off - DSP_CTL) / 4];
    return 0;
}

inline void apu_ep_write(McpxApu& apu, uint32_t off, uint32_t val) {
    using namespace papu;
    if (off >= DSP_CTL) {
        if (off == EPRST) apu_ep_reset_write(apu, val);
        else apu.ep_ctl[(off - DSP_CTL) / 4] = val;
        return;
    }
    dsp563xx::Core& c = apu.ep.core;
    val &= dsp563xx::kMask24;
    if (off < EPXMEM + EP_XMEM_WORDS * 4)
        c.xmem[(off - EPXMEM) / 4] = val;
    else if (off >= EPYMEM && off < EPYMEM + EP_YMEM_WORDS * 4)
        c.ymem[(off - EPYMEM) / 4] = val;
    else if (off >= EPPMEM && off < EPPMEM + EP_PMEM_WORDS * 4)
        dsp563xx::load_p(c, (off - EPPMEM) / 4, val);
}

// Whether voice `v` is, in guest memory now, inactive and still in one of
// the voice lists.
inline bool apu_voice_idle_linked(McpxApu& apu, uint32_t v) {
    if (v >= APU_MAX_VOICES || (apu_voice_get(apu, v, pavs::PAR_STATE) & pavs::PAR_STATE_ACTIVE)) return false;
    for (uint32_t l = 0; l < APU_VOICE_LISTS; ++l) {
        uint32_t w = apu.reg(apu_detail::voice_list_regs[l][0]) & 0xFFFF;
        for (uint32_t i = 0; w != pavs::NULL_HANDLE && w < APU_MAX_VOICES && i < APU_MAX_VOICES; ++i) {
            if (w == v) return true;
            w = apu_voice_get(apu, w, pavs::TAR_PITCH_LINK) & 0xFFFF;
        }
    }
    return false;
}

// Hand the next queued idle voice to a running front end.  The queue comes
// from the frame's snapshot of the voices, but the SE walks the lists in
// memory as they are when it reaches each voice, and stalls while the
// front end is trapped: a voice the CPU has unlinked or turned on again
// since (while it took an earlier voice's trap, say) is not reported.
// (Turok Evolution under the guest kernel faulted in its handler on a
// report for a voice whose DirectSound object was NULL.)
inline void apu_fe_next_idle(McpxApu& apu) {
    while (!apu_fe_stopped(apu) && !apu.idle_queue.empty()) {
        const uint16_t v = apu.idle_queue.front();
        apu.idle_queue.pop_front();
        if (!apu_voice_idle_linked(apu, v)) continue;
        apu_fe_method(apu, nv1ba0::SE2FE_IDLE_VOICE, v);
    }
    apu.update_irq();
}

// One setup-engine frame (32 samples at 48 kHz) while the sample counter
// runs: advance it, queue every voice in the lists that is no longer active
// (SE2FE_IDLE_VOICE, once per frame for as long as it stays linked, as the
// SE does), run the GP, give the frame to the mixing hook, and hand the idle
// voices to the front end one trap at a time.  The SE stalls while the FE
// is trapped or halted, as in xemu, and runs the frames it missed (up to
// APU_MAX_OWED_FRAMES) when the FE resumes (McpxApu::frames_owed).
//
// In three parts: apu_frame_start (CPU thread, at the frame's device time)
// copies the inputs, apu_frame_run (the APU thread, or inline) does the
// work, and apu_frame_commit (CPU thread, at the due time) makes the results
// guest-visible.

// ===================== Voice processor =====================================
// Each frame (frame job) every active, unpaused voice in the lists, in list
// order (2D, 3D, multipass): its envelopes step, its source samples are
// read from guest RAM at its pitch and interpolated to the frame's 32
// samples, filtered (DLS2 low-pass, if its FMODE asks), and added at its
// eight volumes into its eight mixbins (a multipass voice reads a mixbin
// instead, and may clear it).  The mixbins go to the GP's mix buffer at
// X:$1400 as 24-bit words before the GP runs.  The play position, envelope
// states and levels, notifiers and voice ends go to voice memory when the
// frame is committed (CPU thread); the frame only reads guest RAM.
//
// Positions (xemu: vp.c voice_get_samples, whose rules these follow,
// carrying a frame's remainder over segment ends instead of dropping it): a
// buffer plays samples CBO..EBO, then loops back to LBO or ends (CBO = EBO,
// the voice off); a stream plays its segment lists (SSL A, then B, and so
// on; a list played to the end says so through its notifier; a list with no
// segments ends a stream, or waits for a persistent one).  The position is
// CBO plus a 16-bit fraction; each output sample advances it by the pitch
// (2^(pitch/4096) samples, 16.16) and is interpolated linearly between the
// samples at and after the position.  (How the MCPX interpolates is not
// known; xemu uses a sinc resampler.)

// Reads a voice's source samples one at a time from its position (frame
// job).  Buffers are in the VPSGEADDR scatter-gather space at BA; stream
// segments at the physical addresses their SSL entries give.
struct ApuVoiceSource {
    const McpxApu& apu;
    const ApuVoicePos& pos;
    uint32_t vpsgeaddr = 0, vpssladdr = 0;
    bool     stream = false, loop = false, persist = false, adpcm = false;
    uint32_t channels = 1, container = 2, sample_size = apu_vp::fmt::SS_S16;
    uint32_t frame_bytes = 2, block_bytes = 36;
    uint32_t ba = 0, lbo = 0, ebo = 0;
    // Position
    uint32_t cbo = 0, ssl_index = 0, ssl_seg = 0;
    uint8_t  notify = 0;
    bool     off = false, stopped = false;
    // Caches: the stream segment, the buffer page, the ADPCM block
    bool     seg_loaded = false;
    uint32_t seg_pa = 0, seg_len = 0;
    uint32_t page = ~0u, page_pa = 0;
    bool     page_ok = false;
    uint64_t block_key = ~0ull;
    int16_t  dec[apu_vp::ADPCM_DECODED * 2] = {};

    ApuVoiceSource(const McpxApu& a, const ApuVoicePos& p) : apu(a), pos(p) {}

    // Physical address of byte `linear` of the buffer (BA included), or
    // ~0u if the table entry is outside RAM.
    uint32_t buffer_pa(uint32_t linear) {
        const uint32_t pg = linear / papu::SGE_PAGE;
        if (pg != page) {
            page = pg;
            const uint64_t pte = (uint64_t)vpsgeaddr + (uint64_t)pg * papu::SGE_ENTRY;
            page_ok = apu.mem.base && pte + 4 <= apu.mem.size;
            if (page_ok) memcpy(&page_pa, apu.mem.base + pte, 4);
        }
        return page_ok ? page_pa + linear % papu::SGE_PAGE : ~0u;
    }
    // Copy `len` bytes at `linear` (buffer: through the table; stream:
    // from the segment); outside RAM reads zeros.
    void read_bytes(uint32_t linear, uint8_t* out, uint32_t len) {
        while (len > 0) {
            uint32_t chunk = len, pa;
            if (stream) {
                pa = seg_pa + linear;
            } else {
                pa = buffer_pa(linear);
                const uint32_t left = papu::SGE_PAGE - linear % papu::SGE_PAGE;
                if (chunk > left) chunk = left;
            }
            if (apu.mem.base && pa < apu.mem.size && apu.mem.size - pa >= chunk) memcpy(out, apu.mem.base + pa, chunk);
            else memset(out, 0, chunk);
            out += chunk;
            linear += chunk;
            len -= chunk;
        }
    }
    float pcm(uint32_t linear) {
        using namespace apu_vp;
        uint8_t b[4] = {};
        read_bytes(linear, b, container);
        uint32_t raw;
        memcpy(&raw, b, 4);
        switch (sample_size) {
        case fmt::SS_U8:  return u8_to_float((uint8_t)raw);
        case fmt::SS_S16: return s16_to_float((int16_t)raw);
        case fmt::SS_S24: return s24_to_float(raw);
        default:          return s32_to_float((int32_t)raw);
        }
    }
    // The sample at the position (both channels) without moving.
    void fetch(float out[2]) {
        using namespace apu_vp;
        const uint32_t base = stream ? 0 : ba;
        if (adpcm) {
            const uint32_t block = cbo / ADPCM_BLOCK_SAMPLES;
            const uint64_t key = ((uint64_t)(stream ? seg_pa : 0) << 32) | block;
            if (key != block_key) {
                block_key = key;
                uint8_t raw[ADPCM_BLOCK_BYTES * 2];
                read_bytes(base + block * block_bytes, raw, ADPCM_BLOCK_BYTES * channels);
                adpcm_decode_block(raw, channels, dec);
            }
            const uint32_t k = cbo % ADPCM_BLOCK_SAMPLES;
            out[0] = s16_to_float(dec[k * channels]);
            out[1] = s16_to_float(dec[k * channels + channels - 1]);
            return;
        }
        const uint32_t linear = base + cbo * frame_bytes;
        out[0] = pcm(linear);
        out[1] = channels == 2 ? pcm(linear + container) : out[0];
    }
    // Load the segment playing; false if there is none to play now.
    bool load_segment() {
        for (uint32_t guard = 0; guard < 2 * 256 + 2; ++guard) {
            const uint32_t count = pos.ssl_count[ssl_index];
            if (count == 0) {                       // the stream has ended
                cbo = 0;
                ssl_seg = 0;
                if (persist) notify |= 1u << (pavs::NOTIFIER_SSLA_DONE + ssl_index);
                else { ssl_index = 0; off = true; }
                return false;
            }
            const uint32_t pa = vpssladdr + (pos.ssl_base[ssl_index] + ssl_seg) * 8;
            uint32_t e[2] = {0, 0};
            if (apu.mem.base && pa < apu.mem.size && apu.mem.size - pa >= 8) memcpy(e, apu.mem.base + pa, 8);
            seg_len = e[1] & 0xFFFF;                // samples in the segment
            seg_pa = e[0];
            if (seg_len == 0) return false;         // not set up: wait
            if (cbo < seg_len) { seg_loaded = true; return true; }
            next_segment();
        }
        return false;
    }
    void next_segment() {
        cbo = 0;
        seg_loaded = false;
        if (++ssl_seg >= pos.ssl_count[ssl_index]) {          // the SSL is done
            notify |= 1u << (pavs::NOTIFIER_SSLA_DONE + ssl_index);
            ssl_index ^= 1;
            ssl_seg = 0;
        }
    }
    // The sample at the position, then move on by one; silence once the
    // voice has stopped (ended, or a stream waiting for data).
    void next(float out[2]) {
        out[0] = out[1] = 0.0f;
        if (stopped) return;
        if (stream) {
            if (!seg_loaded && !load_segment()) { stopped = true; return; }
            fetch(out);
            if (++cbo >= seg_len) next_segment();
            return;
        }
        if (cbo > ebo && !buffer_end()) return;     // set beyond the end
        fetch(out);
        if (++cbo > ebo) buffer_end();
    }
    // Past the buffer's end: a looping buffer goes back to LBO, or to its
    // start when LBO is past the end; any other ends (CBO = EBO, the voice
    // off).  False when it ended.  (LBO past EBO is unmeasured: Deadly
    // Skies (PAL) and AirForce Delta II loop their missile alert with LBO
    // FFFFFFh, the NTSC-U release with LBO 0 for the same sound; restarting
    // at 0 plays it as that release does, as in Emusyne PR #124 and xemu
    // PR #3250.)
    bool buffer_end() {
        if (!loop) { cbo = ebo; off = stopped = true; return false; }
        cbo = lbo <= ebo ? lbo : 0;
        return true;
    }
    // `n` samples into o0 / o1, the same as `n` calls of next(): runs of
    // samples within one buffer page, stream segment or ADPCM block are
    // converted straight from RAM.
    void fill(float* o0, float* o1, uint32_t n) {
        while (n > 0) {
            const uint32_t k = run(o0, o1, n);
            if (k == 0) { float s[2]; next(s); *o0++ = s[0]; *o1++ = s[1]; n--; continue; }
            o0 += k; o1 += k; n -= k;
        }
    }

private:
    float conv(const uint8_t* p) const {
        using namespace apu_vp;
        uint32_t raw = 0;
        memcpy(&raw, p, container);
        switch (sample_size) {
        case fmt::SS_U8:  return u8_to_float((uint8_t)raw);
        case fmt::SS_S16: return s16_to_float((int16_t)raw);
        case fmt::SS_S24: return s24_to_float(raw);
        default:          return s32_to_float((int32_t)raw);
        }
    }
    // Up to `n` samples the fast way, moving on as next() does; 0 when the
    // next sample needs next() (a stopped voice, a segment to load, a frame
    // across a page boundary or outside RAM).
    uint32_t run(float* o0, float* o1, uint32_t n) {
        using namespace apu_vp;
        if (stopped) return 0;
        uint32_t k;                                   // samples to the end of the buffer / segment
        if (stream) {
            if (!seg_loaded || cbo >= seg_len) return 0;
            k = seg_len - cbo;
        } else {
            if (cbo > ebo) return 0;
            k = ebo - cbo + 1;
        }
        if (k > n) k = n;
        const uint32_t base = stream ? 0 : ba;
        if (adpcm) {
            const uint32_t block = cbo / ADPCM_BLOCK_SAMPLES, at = cbo % ADPCM_BLOCK_SAMPLES;
            if (k > ADPCM_BLOCK_SAMPLES - at) k = ADPCM_BLOCK_SAMPLES - at;
            const uint64_t key = ((uint64_t)(stream ? seg_pa : 0) << 32) | block;
            if (key != block_key) {
                block_key = key;
                uint8_t raw[ADPCM_BLOCK_BYTES * 2];
                read_bytes(base + block * block_bytes, raw, ADPCM_BLOCK_BYTES * channels);
                adpcm_decode_block(raw, channels, dec);
            }
            const int16_t* d = dec + at * channels;
            for (uint32_t i = 0; i < k; ++i, d += channels) {
                o0[i] = s16_to_float(d[0]);
                o1[i] = s16_to_float(d[channels - 1]);
            }
        } else {
            const uint32_t linear = base + cbo * frame_bytes;
            const uint32_t need = channels == 2 ? 2 * container : container;   // bytes read per frame
            uint64_t pa, avail;                       // bytes readable from pa
            if (stream) {
                pa = (uint64_t)seg_pa + linear;
                avail = ~0ull;
            } else {
                const uint32_t p = buffer_pa(linear);
                if (p == ~0u) return 0;
                pa = p;
                avail = papu::SGE_PAGE - linear % papu::SGE_PAGE;
            }
            if (!apu.mem.base || pa >= apu.mem.size) return 0;
            if (avail > apu.mem.size - pa) avail = apu.mem.size - pa;
            if (avail < need) return 0;
            const uint64_t fit = (avail - need) / frame_bytes + 1;
            if (k > fit) k = (uint32_t)fit;
            const uint8_t* s = apu.mem.base + pa;
            if (sample_size == fmt::SS_S16 && container == 2) {
                const uint32_t second = channels == 2 ? 2 : 0;
                for (uint32_t i = 0; i < k; ++i, s += frame_bytes) {
                    int16_t v0, v1;
                    memcpy(&v0, s, 2);
                    memcpy(&v1, s + second, 2);
                    o0[i] = s16_to_float(v0);
                    o1[i] = s16_to_float(v1);
                }
            } else {
                for (uint32_t i = 0; i < k; ++i, s += frame_bytes) {
                    o0[i] = conv(s);
                    o1[i] = channels == 2 ? conv(s + container) : o0[i];
                }
            }
        }
        cbo += k;
        if (stream) {
            if (cbo >= seg_len) next_segment();
        } else if (cbo > ebo) {
            buffer_end();
        }
        return k;
    }
};

// Process voice `v` for the frame: its play result in j.play, its samples
// into apu.vp_mix.
inline void apu_voice_process(McpxApu& apu, ApuFrameJob& j, uint32_t v) {
    using namespace apu_vp;
    const uint32_t* vr = j.voice[v];          // (the frame's copy of the voice)
    auto f = [&](uint32_t off) { return vr[off / 4]; };
    const uint32_t state = f(vf::PAR_STATE);
    if (!(state & pavs::PAR_STATE_ACTIVE) || (state & pavs::PAR_STATE_PAUSED)) return;

    const ApuVoicePos& in = j.pos_in[v];
    ApuVoicePlay& r = j.play[j.played++];
    r = ApuVoicePlay{};
    r.v = (uint16_t)v;
    r.gen = in.gen;
    r.frac = in.frac;
    r.ssl_index = in.ssl_index & 1;
    r.ssl_seg = in.ssl_seg;
    const uint32_t fmtw = f(vf::CFG_FMT);
    r.cbo = f(vf::PAR_OFFSET) & pavs::OFFSET_MASK;

    // Envelopes: EF (filter / pitch) and EA (amplitude), a step a frame.
    const uint32_t ecnt = f(vf::CUR_ECNT);
    const uint32_t env0 = f(vf::CFG_ENV0), enva = f(vf::CFG_ENVA), env1 = f(vf::CFG_ENV1),
                   envf = f(vf::CFG_ENVF), misc = f(vf::CFG_MISC);
    Env ef{(state >> 24) & 0xF, ecnt >> 16, f(vf::PAR_NEXT) >> 24};
    Env ea{state >> 28, ecnt & 0xFFFF, f(vf::PAR_OFFSET) >> 24};
    const EnvCfg efc{(env1 >> 12) & 0xFFF, env1 & 0xFFF, (envf >> 12) & 0xFFF, envf & 0xFFF, envf >> 24, misc & 0xFFF};
    const EnvCfg eac{(env0 >> 12) & 0xFFF, env0 & 0xFFF, (enva >> 12) & 0xFFF, enva & 0xFFF, enva >> 24,
                     f(vf::TAR_LFO_ENV) & 0xFFF};
    bool ef_off = false, ea_off = false;
    const float ef_val = env_step(ef, efc, ef_off);
    const float ea_val = env_step(ea, eac, ea_off);
    r.env_state_in = state & (pavs::PAR_STATE_EACUR | pavs::PAR_STATE_EFCUR);
    r.ecnt_in = ecnt;
    r.env_state = (ea.state << 28) | ((ef.state & 0xF) << 24);
    r.ecnt = (ea.count & 0xFFFF) | ((ef.count & 0xFFFF) << 16);
    r.ealvl = ea.level & 0xFF;
    r.eflvl = ef.level & 0xFF;
    if (ea_off) {                           // forced release: the voice ends
        r.off = true;
        return;
    }
    // A stream without PERSIST ends unless its envelope is in release (xemu).
    const bool stream = fmtw & pavs::FMT_STREAM;
    if (stream && !(fmtw & pavs::FMT_PERSIST) && (state >> 28) < pavs::ENV_RELEASE) {
        r.off = true;
        return;
    }

    VoiceHist& h = apu.vp_hist[v];
    if (!h.valid || h.gen != in.gen) {
        h = VoiceHist{};
        h.gen = in.gen;
        if (v < MAX_3D_VOICES) apu.vp_hrtf[v].clear_history();   // (its taps carry on, as xemu)
    }
    const bool stereo = fmtw & fmt::STEREO;
    const uint32_t channels = stereo ? 2 : 1;
    float out[2][FRAME];

    // LFOs (BEST GUESS, apu_vp.hpp): the multi LFO moves amplitude, pitch
    // and cutoff, the pitch LFO pitch.
    const uint32_t lfo_delay = f(vf::LFO_DELAY), lfo_env = f(vf::TAR_LFO_ENV), lfo_depth = f(vf::LFO_DEPTH);
    const float lfo_m = lfo_step(h.lfo_multi, misc & guess::CFG_MULTI_LFO, lfo_delay & 0x7FFF, (lfo_env >> 12) & 0x3FF);
    const float lfo_p = lfo_step(h.lfo_pitch, misc & guess::CFG_PITCH_LFO, (lfo_delay >> 16) & 0x7FFF, lfo_env >> 22);
    const float lfo_pitch = guess::LFO_LOG2_PER_DEPTH *
                            ((float)(int8_t)(lfo_depth >> 8) * lfo_m + (float)(int8_t)(lfo_depth >> 24) * lfo_p);
    const float lfo_cut = guess::LFO_LOG2_PER_DEPTH * (float)(int8_t)(lfo_depth >> 16) * lfo_m;
    float lfo_amp = 1.0f + guess::LFO_AMP_PER_DEPTH * (float)(int8_t)lfo_depth * lfo_m;
    if (lfo_amp < 0.0f) lfo_amp = 0.0f;

    if (fmtw & fmt::MULTIPASS) {            // source: a mixbin
        const uint32_t bin = (fmtw >> fmt::MP_BIN_SHIFT) & 0x1F;
        for (uint32_t i = 0; i < FRAME; ++i) out[0][i] = out[1][i] = apu.vp_mix[bin][i];
        if (fmtw & fmt::CLEAR_MIX) memset(apu.vp_mix[bin], 0, sizeof(apu.vp_mix[bin]));
    } else {
        // Pitch (4.12 log2), modulated by EF through the pitch scale.
        const int8_t pscale = (int8_t)(env0 >> 24);
        float pitch = (float)(int16_t)(f(vf::TAR_PITCH_LINK) >> 16) + pscale * 32.0f * ef_val + lfo_pitch;
        if (pitch > 9.0f * 4096) pitch = 9.0f * 4096;
        const uint32_t step = (uint32_t)std::lround(std::exp2(pitch / 4096.0f) * 65536.0f);
        const uint64_t total = (uint64_t)r.frac + (uint64_t)FRAME * step;
        const uint32_t consumed = (uint32_t)(total >> 16);
        // How far past the last output position the resampler reads.
        const uint32_t needed = (uint32_t)(((uint64_t)r.frac + (uint64_t)(FRAME - 1) * step) >> 16) + 1 + RES_AFTER;
        const uint32_t count = consumed > needed ? consumed : needed;

        ApuVoiceSource src(apu, in);
        src.vpsgeaddr = j.vpsgeaddr;
        src.vpssladdr = j.vpssladdr;
        src.stream = stream;
        src.loop = fmtw & pavs::FMT_LOOP;
        src.persist = fmtw & pavs::FMT_PERSIST;
        src.channels = channels;
        const uint32_t cs = fmtw >> fmt::CONTAINER_SHIFT;
        const uint32_t spb = ((fmtw >> fmt::SPB_SHIFT) & 0x1F) + 1;
        const uint32_t per_frame = spb > channels ? spb : channels;
        src.adpcm = cs == fmt::CS_ADPCM;
        src.container = cs == fmt::CS_B8 ? 1 : cs == fmt::CS_B16 ? 2 : 4;
        src.sample_size = (fmtw >> fmt::SAMPLE_SIZE_SHIFT) & 3;
        src.frame_bytes = src.container * per_frame;
        src.block_bytes = ADPCM_BLOCK_BYTES * per_frame;
        src.ba = f(vf::CUR_PSL_START) & pavs::OFFSET_MASK;
        src.lbo = f(vf::CUR_PSH_SAMPLE) & pavs::OFFSET_MASK;
        src.ebo = f(vf::PAR_NEXT) & pavs::OFFSET_MASK;
        src.cbo = r.cbo;
        src.ssl_index = r.ssl_index;
        src.ssl_seg = r.ssl_seg;

        // Source samples after the voice's history (b0/b1[RES_HIST] is the
        // sample at the position).
        float* b0 = apu.vp_src[0];
        float* b1 = apu.vp_src[1];
        memcpy(b0, h.src_hist[0], sizeof(h.src_hist[0]));
        memcpy(b1, h.src_hist[1], sizeof(h.src_hist[1]));
        float* s0 = b0 + RES_HIST;
        float* s1 = b1 + RES_HIST;
        auto save = [&] {
            r.cbo = src.cbo;
            r.ssl_index = src.ssl_index;
            r.ssl_seg = src.ssl_seg;
            r.notify = src.notify;
            r.off = src.off;
        };
        src.fill(s0, s1, consumed);
        save();
        src.fill(s0 + consumed, s1 + consumed, count - consumed);
        r.frac = (uint32_t)(total & 0xFFFF);
        // A mono voice's second channel repeats its first (ApuVoiceSource::
        // fetch), and so does its history unless the voice was stereo
        // before: then the resampler's work for it is skipped.
        const bool mono = channels == 1 && memcmp(b0, b1, RES_HIST * sizeof(float)) == 0;
        res_frame(b0, b1, mono, RES_HIST, in.frac, step, FRAME, out[0], out[1]);
        // History for the next frame: the samples before the new position.
        memcpy(h.src_hist[0], b0 + consumed, sizeof(h.src_hist[0]));
        memcpy(h.src_hist[1], b1 + consumed, sizeof(h.src_hist[1]));
    }

    // DLS2 low-pass filter: cutoff and resonance in FCA for both channels
    // (DirectSound puts nothing else there; xemu takes FCB for the right
    // channel, where DirectSound puts the ParaEQ or I3DL2 values), the
    // cutoff moved by the EF cutoff scale and the multi LFO (best guess).
    if (fmode_lowpass(v, misc, stereo)) {
        const float fc_offset = guess::EF_CUTOFF_PER_SCALE * (float)(int8_t)(env1 >> 24) * ef_val + lfo_cut;
        for (uint32_t ch = 0; ch < channels; ++ch) {
            float fc, q, qnrm;
            svf_params(f(vf::TAR_FCA), fc, q, qnrm, fc_offset);
            for (uint32_t i = 0; i < FRAME; ++i) out[ch][i] = svf_lowpass(h.svf[ch], fc, q, qnrm, out[ch][i]);
        }
        if (channels == 1) memcpy(out[1], out[0], sizeof(out[0]));
    }

    // ParaEQ (2D voices, BEST GUESS): a peaking filter from FCB and the Q
    // in CFG_MISC 20:18.
    if (fmode_paraeq(v, misc, stereo)) {
        for (uint32_t ch = 0; ch < channels; ++ch) {
            peq_params(h.peq[ch], f(vf::TAR_FCB), misc >> 18 & 7);
            for (uint32_t i = 0; i < FRAME; ++i) {
                const float y = flush_denormal(h.peq[ch].run(out[ch][i]));
                out[ch][i] = y < -1.0f ? -1.0f : y > 1.0f ? 1.0f : y;
            }
        }
        if (channels == 1) memcpy(out[1], out[0], sizeof(out[0]));
    }

    // HRTF (3D voices with an entry): after the low-pass, as xemu.
    if (v < MAX_3D_VOICES) {
        Hrtf& hf = apu.vp_hrtf[v];
        if (hf.seq != j.hrtf_tar[v].seq) hf.set_target(j.hrtf_tar[v]);
        if ((f(vf::CFG_HRTF_TARGET) & 0xFFFF) != HRTF_NULL) {
            if (channels == 1) memcpy(out[1], out[0], sizeof(out[0]));
            hf.process(out);
        }
    }

    // Eight volumes into eight mixbins (3D voices: bins 0-3 are the HRTF
    // submixes, with the HRTF headroom); even outputs take the left (or
    // only) channel, odd ones the right.  Gains ramp across the frame from
    // the last frame's.
    const uint32_t vbin = f(vf::CFG_VBIN);
    uint32_t bin[8] = {vbin & 0x1F, (vbin >> 5) & 0x1F, (vbin >> 10) & 0x1F, (vbin >> 16) & 0x1F,
                       (vbin >> 21) & 0x1F, (vbin >> 26) & 0x1F, fmtw & 0x1F, (fmtw >> 5) & 0x1F};
    const uint32_t va = f(vf::TAR_VOLA), vb = f(vf::TAR_VOLB), vc = f(vf::TAR_VOLC);
    const uint32_t vol[8] = {
        (va >> 4) & 0xFFF, va >> 20, (vb >> 4) & 0xFFF, vb >> 20, (vc >> 4) & 0xFFF, vc >> 20,
        ((vc & 0xF) << 8) | ((vb & 0xF) << 4) | (va & 0xF),
        (((vc >> 16) & 0xF) << 8) | (((vb >> 16) & 0xF) << 4) | ((va >> 16) & 0xF)};
    const bool is3d = v < MAX_3D_VOICES;
    if (is3d)
        for (uint32_t b = 0; b < 4; ++b) bin[b] = j.vp.hrtf_submix[b];
    for (uint32_t b = 0; b < 8; ++b) {
        const uint32_t hr = (is3d && b < 4) ? j.vp.hrtf_headroom : j.vp.submix_headroom[bin[b]];
        const float g = ea_val * lfo_amp * vol_gain(vol[b]) / (float)(1u << hr);
        const float g0 = h.valid ? h.gain[b] : g;
        h.gain[b] = g;
        if (g == 0.0f && g0 == 0.0f) continue;
        const float* s = out[b & 1];
        float* m = apu.vp_mix[bin[b]];
        const float dg = (g - g0) * (1.0f / FRAME);
        for (uint32_t i = 0; i < FRAME; ++i) m[i] += (g0 + dg * (float)(i + 1)) * s[i];
    }
    h.valid = true;
}

// One EP run (EP_FRAME_DIV frames' worth of cycles), unless parked: see
// McpxApu::ep_parked.
inline void apu_ep_frame(McpxApu& apu) {
    if (apu.ep_parked) return;
    dsp563xx::Core& c = apu.ep.core;
    mcpx_dsp_frame(apu.ep, apu.gp_cycles_per_frame * papu::EP_FRAME_DIV);
    if (c.yrom || c.idle || !c.yrom_missed) { apu.ep_stuck_runs = 0; return; }
    if (++apu.ep_stuck_runs < papu::EP_STUCK_RUNS) return;
    apu.ep_parked = true;
    if (!apu.ep_park_logged) {
        apu.ep_park_logged = true;
        xlog::print(xlog::Level::info, "[APU] EP parked: its program reads the EP data ROM, which Xermu "
                                       "does not have (XERMU_EP_YROM), and never idles; it runs again "
                                       "at the next EPRST write\n");
    }
}

// The frame's work: no access to the register file.
inline void apu_frame_run(McpxApu& apu) {
    const auto t0 = std::chrono::steady_clock::now();
    ApuFrameJob& j = apu.job;
    j.dma_log.clear();
    apu.dma_log = &j.dma_log;
    j.idle_count = 0;
    for (uint32_t l = 0; l < APU_VOICE_LISTS; ++l) {
        j.list_seen[l] = false;
        if (!j.scan) continue;
        uint32_t v = j.top[l] & 0xFFFF;
        for (uint32_t i = 0; v != pavs::NULL_HANDLE && i < APU_MAX_VOICES; ++i) {
            j.list_seen[l] = true;
            j.cvl[l] = v;
            const uint32_t next = v < APU_MAX_VOICES ? j.voice[v][pavs::TAR_PITCH_LINK / 4] & 0xFFFF : pavs::NULL_HANDLE;
            j.nvl[l] = next;
            if (v < APU_MAX_VOICES && !(j.voice[v][pavs::PAR_STATE / 4] & pavs::PAR_STATE_ACTIVE))
                j.idle[j.idle_count++] = (uint16_t)v;
            v = next;
        }
    }
    // The GP's mix buffer (X:$1400, 32 bins x 32 samples) takes the bins the
    // voice processor mixed in the frame before: a voice turned off, paused
    // or resumed in frame N still sounds as before in the buffer of frame
    // N + 1, whatever sample of N it was sent at (Emusyne hardware
    // research, raddad772: snd_voice_off).
    {
        uint32_t* mixbuf = apu.gp.core.xmem + papu::GP_MIXBUF_RAM;
        apu_vp::floats_to_s24(&apu.vp_mix[0][0], mixbuf, apu_vp::MIXBINS * apu_vp::FRAME);
    }
    // The voice processor: the voices in the lists into the mixbins, for
    // the next frame's GP.
    j.played = 0;
    memset(apu.vp_mix, 0, sizeof(apu.vp_mix));
    for (uint32_t l = 0; l < APU_VOICE_LISTS; ++l) {
        uint32_t v = j.top[l] & 0xFFFF;
        for (uint32_t i = 0; v != pavs::NULL_HANDLE && v < APU_MAX_VOICES && i < APU_MAX_VOICES; ++i) {
            apu_voice_process(apu, j, v);
            v = j.voice[v][pavs::TAR_PITCH_LINK / 4] & 0xFFFF;
        }
    }
    // The GP mixes the bins (effects, the final mix) and writes its output
    // through its DMA (FIFOs) to guest RAM, where the AC'97 controller's
    // DMA takes it (ac97.hpp).
    if (j.gp) mcpx_dsp_frame(apu.gp, apu.gp_cycles_per_frame);
    // The EP encodes EP_FRAME_DIV frames at a time (xemu: ep_frame_div).
    if (j.ep) apu_ep_frame(apu);
    apu.dma_log = nullptr;
    if (apu.mix_hook) apu.mix_hook(apu.mix_user, apu);
    apu.busy_ns.add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - t0).count()));
}

// Write a frame's logged DMA writes to guest RAM (CPU thread, at the
// commit).  Output FIFO data goes where the FIFO's current pointer is now,
// through the FIFO scatter-gather table now, and advances the pointer.
inline void apu_dma_log_phys(McpxApu& apu, const ApuDmaLog& log, const ApuDmaLog::Entry& e) {
    if (apu.mem.base && e.pa <= apu.mem.size && apu.mem.size - e.pa >= e.len) memcpy(apu.mem.base + e.pa, log.data.data() + e.off, e.len);
}
inline void apu_dma_log_apply(McpxApu& apu, const ApuDmaLog& log) {
    for (const ApuDmaLog::Entry& e : log.entries) {
        const uint8_t* p = log.data.data() + e.off;
        if (e.kind == ApuDmaLog::kPhys) {   // (in RAM: checked when logged)
            apu_dma_log_phys(apu, log, e);
            continue;
        }
        const bool gp = e.kind == ApuDmaLog::kGpFifo;
        const uint32_t reg = gp ? apu_gp_fifo_reg(e.fifo) : apu_ep_fifo_reg(e.fifo);
        const uint32_t base = apu.reg(reg) & papu::FIFO_VALUE, end = apu.reg(reg + 4) & papu::FIFO_VALUE;
        uint32_t& curreg = apu.reg(reg + 8);
        uint32_t cur = curreg & papu::FIFO_VALUE;
        if (end <= base) continue;
        if (gp) { if (cur < base || cur >= end) cur = base; }
        else { if (cur >= end) cur = cur % (end - base); if (cur < base) cur = base; }
        const uint32_t table = apu.reg(gp ? papu::GPFADDR : papu::EPFADDR);
        const uint32_t max_sge = apu.reg(gp ? papu::GPFMAXSGE : papu::EPFMAXSGE);
        dsp563xx::Core& core = gp ? apu.gp.core : apu.ep.core;
        for (uint32_t done = 0; done < e.len;) {
            const uint32_t chunk = e.len - done < end - cur ? e.len - done : end - cur;
            // (a write to the guest only reads the buffer)
            apu_sge_rw(apu, core, table, max_sge, const_cast<uint8_t*>(p + done), cur, chunk, true);
            done += chunk;
            cur += chunk;
            if (cur >= end) cur = base;
        }
        curreg = (curreg & ~papu::FIFO_VALUE) | cur;
    }
}

// A CPU access to the GP's or EP's window (CPU thread): the frame job is
// done first, and what its DMA wrote to scratch memory is in guest memory
// now, not at the frame's commit: a CPU that sees a DSP program done (its
// memories through the window) finds its scratch written, as on hardware
// (Emusyne hardware research, raddad772: snd_rings, rings in circular
// scratch read right after the program).  FIFO writes still wait for the
// commit (see ApuDmaLog).  The same in threaded and inline runs: both
// wait for the job here.
inline void apu_dsp_window_sync(McpxApu& apu) {
    apu_wait_frame_job(apu);
    if (!apu.frame_in_flight) return;
    for (ApuDmaLog::Entry& e : apu.job.dma_log.entries)
        if (e.kind == ApuDmaLog::kPhys && e.len) {
            apu_dma_log_phys(apu, apu.job.dma_log, e);
            e.len = 0;   // written
        }
}

// The frame's results (CPU thread).  A FIFO pointer the CPU wrote while the
// frame ran keeps the CPU's value.
inline void apu_frame_commit(McpxApu& apu) {
    ApuFrameJob& j = apu.job;
    apu.frame_in_flight = false;
    if (apu.reg(papu::SECTL) & papu::SECTL_XCNTMODE) apu.reg(papu::XGSCNT) += papu::FRAME_SAMPLES;
    for (uint32_t l = 0; l < APU_VOICE_LISTS; ++l)
        if (j.list_seen[l]) {
            apu.reg(apu_detail::voice_list_regs[l][1]) = j.cvl[l];
            apu.reg(apu_detail::voice_list_regs[l][2]) = j.nvl[l];
        }
    // DMA: the logged writes (output FIFOs advance from where they are
    // now); input FIFOs advance unless the CPU moved them meanwhile.
    apu_dma_log_apply(apu, j.dma_log);
    for (uint32_t k = papu::GP_OUTPUT_FIFOS; k < APU_GP_FIFOS; ++k) {
        uint32_t& cur = apu.reg(apu_gp_fifo_reg(k) + 8);
        if ((cur & papu::FIFO_VALUE) == j.fifo_cur_in[k])
            cur = (cur & ~papu::FIFO_VALUE) | j.dma.fifo[k][2];
    }
    if (j.ep)
        for (uint32_t k = papu::EP_OUTPUT_FIFOS; k < APU_EP_FIFOS; ++k) {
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
        // Envelopes, unless the front end changed them meanwhile
        // (VOICE_RELEASE): states, counts and levels.
        constexpr uint32_t env_mask = pavs::PAR_STATE_EACUR | pavs::PAR_STATE_EFCUR;
        if ((apu_voice_get(apu, r.v, pavs::PAR_STATE) & env_mask) == r.env_state_in &&
            apu_voice_get(apu, r.v, apu_vp::vf::CUR_ECNT) == r.ecnt_in) {
            apu_voice_set(apu, r.v, pavs::PAR_STATE, env_mask, r.env_state);
            apu_voice_set(apu, r.v, apu_vp::vf::CUR_ECNT, ~0u, r.ecnt);
            apu_voice_set(apu, r.v, pavs::PAR_OFFSET, 0xFF000000u, r.ealvl << 24);
            apu_voice_set(apu, r.v, pavs::PAR_NEXT, 0xFF000000u, r.eflvl << 24);
        }
        p.frac = r.frac;
        p.ssl_index = r.ssl_index;
        p.ssl_seg = r.ssl_seg;
        for (uint32_t k = 0; k < 4; ++k)
            if (r.notify & (1u << k)) apu_voice_notify(apu, r.v, k);
        if (r.off) apu_voice_off(apu, r.v);
    }
    for (uint32_t i = 0; i < j.idle_count; ++i) apu.idle_queue.push_back(j.idle[i]);
    apu_fe_next_idle(apu);
    if (j.gp && apu.mix_out.frame) apu.mix_out.frame(apu.mix_out.user, j.surround);
}

// The queued commit of frame `seq` (a frame committed early is not again).
inline void apu_frame_commit_event(void* user, uint64_t seq) {
    auto& apu = *static_cast<McpxApu*>(user);
    if (apu.frame_in_flight && apu.frame_seq == seq) apu_frame_commit(apu);
}

// Start a frame at device time `now` (CPU thread).  Without an event queue,
// or `synchronous`, it runs and is committed at once.
inline void apu_frame_start(McpxApu& apu, DeviceTime now, bool synchronous) {
    apu.voice_ons_at_frame = apu.voice_ons;
    if ((apu.reg(papu::SECTL) & papu::SECTL_XCNTMODE) == 0 || apu_fe_stopped(apu)) {
        // The front end trapped or halted (DirectSound halts it while it
        // takes a trap): the frame is owed (apu_frames_catch_up).
        // A stopped sample counter owes nothing.
        if (!(apu.reg(papu::SECTL) & papu::SECTL_XCNTMODE)) apu.frames_owed = 0;
        else if (apu.frames_owed < APU_MAX_OWED_FRAMES) ++apu.frames_owed;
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
    for (uint32_t v = 0; v < APU_MAX_VOICES; ++v) {            // the voices (see ApuFrameJob::voice)
        if (apu.voice_locked[v]) continue;
        const uint64_t pa = (uint64_t)j.vpvaddr + (uint64_t)v * pavs::VOICE_SIZE;
        if (apu.mem.base && pa + pavs::VOICE_SIZE <= apu.mem.size) memcpy(j.voice[v], apu.mem.base + pa, pavs::VOICE_SIZE);
        else memset(j.voice[v], 0, sizeof(j.voice[v]));
    }
    j.vpssladdr = apu.reg(papu::VPSSLADDR);
    j.vpsgeaddr = apu.reg(papu::VPSGEADDR);
    j.vp = apu.vp_config;
    if (j.hrtf_seq != apu.hrtf_seq) {
        memcpy(j.hrtf_tar, apu.hrtf_tar, sizeof(j.hrtf_tar));
        j.hrtf_seq = apu.hrtf_seq;
    }
    memcpy(j.pos_in, apu.voice_pos, sizeof(j.pos_in));
    for (uint32_t l = 0; l < APU_VOICE_LISTS; ++l) j.top[l] = apu.reg(apu_detail::voice_list_regs[l][0]);
    apu_gp_dma_load(apu, j.dma);
    for (uint32_t k = 0; k < APU_GP_FIFOS; ++k) j.fifo_cur_in[k] = j.dma.fifo[k][2];
    j.surround.bins = 0;
    j.ep = apu_ep_running(apu) && apu.ep_frame_div % papu::EP_FRAME_DIV == 0;
    ++apu.ep_frame_div;
    if (j.ep) {
        apu_ep_dma_load(apu, j.ep_dma);
        for (uint32_t k = 0; k < APU_EP_FIFOS; ++k) j.ep_fifo_cur_in[k] = j.ep_dma.fifo[k][2];
    }
    const uint32_t lag = apu.commit_lag_ticks < apu.frame_ticks() ? apu.commit_lag_ticks : apu.frame_ticks();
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
inline void apu_frame(McpxApu& apu) {
    apu_frame_start(apu, 0, /*synchronous=*/true);
}

// The frames owed while the front end was stopped (CPU thread, at the
// first device tick after the CPU resumed it): they run now, one after the
// other and synchronously, until they are done or one stops it again.
// Not within the FECTL write itself: DirectSound reads FECTL back right
// after a resume and writes it again, and an owed frame trapping in
// between would make that write-back keep the trap mode (see
// apu_write, FECTL).
inline void apu_frames_catch_up(McpxApu& apu) {
    if (!(apu.reg(papu::SECTL) & papu::SECTL_XCNTMODE)) apu.frames_owed = 0;
    while (apu.frames_owed && !apu_fe_stopped(apu)) {
        --apu.frames_owed;
        apu_frame_start(apu, 0, /*synchronous=*/true);
    }
}

// Device tick at device time `now`: frames at APU_FRAMES_PER_SECOND.
inline void apu_device_tick(McpxApu& apu, DeviceTime now) {
    if (!apu.idle_queue.empty() && !apu_fe_stopped(apu)) apu_fe_next_idle(apu);
    if (apu.frames_owed && !apu_fe_stopped(apu)) apu_frames_catch_up(apu);
    apu.frame_accum += APU_FRAMES_PER_SECOND;
    if (apu.frame_accum >= apu.tick_hz) {
        apu.frame_accum -= apu.tick_hz;
        apu_frame_start(apu, now, /*synchronous=*/false);
    }
}

// Run frames on the APU thread (threaded) or on the CPU thread, with their
// results committed through `events` either way.
inline void apu_start_thread(McpxApu& apu, DeviceEventQueue* events, bool threaded) {
    apu_wait_frame_job(apu);
    apu.events = events;
    apu.worker.start(threaded);
}

// End the APU thread; the frame in flight finishes first (its results are
// still committed when due, on the CPU thread).
inline void apu_stop_thread(McpxApu& apu) {
    apu.worker.stop();
}

// ========================== MMIO Handlers ==================================

// The sample counter counts samples at 48 kHz (Emusyne hardware research,
// raddad772: snd_voice_off waits for a sample within a frame, snd_A13
// reads it every 5 us): XGSCNT holds the frames done, and a frame in
// flight adds the samples played so far, from the frame pacing
// (frame_accum counts from 0 at the frame's start to
// tick_hz at its end).  A stopped counter (SECTL mode 0)
// stays where it is.
inline uint32_t apu_xgscnt(const McpxApu& apu) {
    uint32_t n = apu.reg(papu::XGSCNT);
    if (apu.frame_in_flight && (apu.reg(papu::SECTL) & papu::SECTL_XCNTMODE))
        n += uint32_t(uint64_t(apu.frame_accum) * papu::FRAME_SAMPLES / apu.tick_hz);
    return n;
}

inline uint32_t apu_read(uint32_t pa, unsigned /*size*/, void* user) {
    auto* apu = static_cast<McpxApu*>(user);
    uint32_t off = pa & (papu::MMIO_SIZE - 1);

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
        apu_dsp_window_sync(*apu);   // the GP's memories: as the frame left them
        return apu_gp_read(*apu, off - papu::GP_BASE);
    }
    if (off >= papu::EP_BASE && off < papu::EP_BASE + papu::GP_SIZE) {
        apu_dsp_window_sync(*apu);   // the EP's memories: as the frame left them
        return apu_ep_read(*apu, off - papu::EP_BASE);
    }

    if (off / 4 >= McpxApu::REG_COUNT) return 0;

    uint32_t val = apu->reg(off);

    if (off == papu::XGSCNT) val = apu_xgscnt(*apu);

    // FECTL bits 18:16 read as ones in every read of the Emusyne hardware
    // probe (raddad772: snd_frames, snd_A13_modes), whatever was written.
    if (off == papu::FECTL) val |= papu::FECTL_READ_ONES;

    // FETFORCE1: always report SE2FE_IDLE_VOICE (bit 7) — no actual voice
    // processing, so the voice processor is always idle.
    if (off == papu::FETFORCE1) val |= (1u << 7);

    return val;
}

inline void apu_write(uint32_t pa, uint32_t val, unsigned /*size*/, void* user) {
    auto* apu = static_cast<McpxApu*>(user);
    uint32_t off = pa & (papu::MMIO_SIZE - 1);

    // VP voice memory region
    if (off >= pavs::VP_BASE && off < pavs::VP_BASE + pavs::VP_SIZE) {
        uint32_t voff = off - pavs::VP_BASE;
        apu->voices[voff / 4] = val;
        apu_fe_method(*apu, voff, val);
        apu->update_irq();
        return;
    }

    if (off >= papu::GP_BASE && off < papu::GP_BASE + papu::GP_SIZE) {
        apu_dsp_window_sync(*apu);
        const uint32_t goff = off - papu::GP_BASE;
        if (goff >= papu::DSP_CTL) apu_gp_ctl_write(*apu, goff, val);
        else apu_gp_write(*apu, goff, val);
        return;
    }
    if (off >= papu::EP_BASE && off < papu::EP_BASE + papu::GP_SIZE) {
        apu_dsp_window_sync(*apu);
        apu_ep_write(*apu, off - papu::EP_BASE, val);
        return;
    }

    if (off / 4 >= McpxApu::REG_COUNT) return;

    switch (off) {
    // Write-1-to-clear interrupt status
    case papu::ISTS:
        apu->reg(off) &= ~val;
        apu->update_irq();
        return;
    case papu::FEMEMDATA: {
        // The front end writes the value to guest memory at FEMEMADDR once
        // the methods before it are done (xemu).  DirectSound polls that
        // address after writing a counter here (Turok: up to 100 polls with
        // KeStallExecutionProcessor(1) between them).  The front end's
        // methods run here, on the CPU thread, as they are written: they
        // are done now.
        apu->reg(off) = val;
        const uint32_t pa = apu->reg(papu::FEMEMADDR);
        if (apu->mem.base && apu->mem.size >= 4 && pa <= apu->mem.size - 4) memcpy(apu->mem.base + pa, &val, 4);
        return;
    }
    case papu::IEN:
        apu->reg(off) = val;
        apu->update_irq();
        return;
    case papu::SECTL:
        // Stopping the sample counter keeps the samples of the frame in
        // flight it counted so far (its commit then adds none).
        if (!(val & papu::SECTL_XCNTMODE)) apu->reg(papu::XGSCNT) = apu_xgscnt(*apu);
        apu->reg(off) = val;
        return;
    case papu::FECTL:
        // Resuming the front end lets it take the next queued idle voice at
        // the next device tick, not within the write: the SE has to reach
        // that voice first.  DirectSound reads FECTL back right after a
        // resume and writes it again, so a trap within the resume was
        // written back and kept the front end trapped for good (Rayman
        // Arena went silent).  The frames the SE owes also run at the next
        // device tick (apu_frames_catch_up).  Halting keeps the queue:
        // DirectSound's trap handler halts and resumes the front end after
        // each report, and the SE goes on to the next idle voice in the
        // list, so the last voice of a linked group is reached (MechAssault
        // waited for that voice's report with its stream group linked).
        apu->reg(off) = val;
        apu->update_irq();
        return;
    default:
        apu->reg(off) = val;
        return;
    }
}

} // namespace chip::sound
