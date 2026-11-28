#pragma once
// MCPX APU register stubs — Voice/Global/Encode Processors.
//
// Flat register file indexed by MMIO offset / 4, matching the PGRAPH
// pattern.  Named constants in the papu:: namespace mirror NV_PAPU_*
// register offsets from the hardware documentation.
#include "address_map.hpp"
#include <cstdint>
#include <cstring>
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

// Global Processor (GP) — DSP
static constexpr uint32_t GPRST       = 0x3000;  // GP reset
static constexpr uint32_t GPISTS      = 0x3004;  // GP interrupt status (W1C)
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

// Encode Processor (EP) — DSP
static constexpr uint32_t EPRST       = 0x4000;  // EP reset
static constexpr uint32_t EPISTS      = 0x4004;  // EP interrupt status (W1C)
static constexpr uint32_t EPOFBASE0   = 0x4024;  // EP output FIFO base
static constexpr uint32_t EPOFEND0    = 0x4028;
static constexpr uint32_t EPOFCUR0    = 0x402C;
static constexpr uint32_t EPIFBASE0   = 0x4064;  // EP input FIFO base
static constexpr uint32_t EPIFEND0    = 0x4068;
static constexpr uint32_t EPIFCUR0    = 0x406C;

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
static constexpr uint32_t FEAV_LST       = 0x30000;

} // namespace papu

// NV1BA0 voice processor methods (written at APU_BASE + 0x20000 + method).
namespace nv1ba0 {
static constexpr uint32_t SET_ANTECEDENT_VOICE = 0x120;
static constexpr uint32_t VOICE_ON             = 0x124;
static constexpr uint32_t VOICE_OFF            = 0x128;
static constexpr uint32_t VOICE_PAUSE          = 0x140;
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
    static constexpr uint32_t MAX_VOICES       = 256;
    static constexpr uint32_t VOICE_SIZE_DWORDS = 32;  // 128 bytes
    uint32_t voices[MAX_VOICES * VOICE_SIZE_DWORDS] = {};

    uint32_t& reg(uint32_t off)       { return regs[off / 4]; }
    uint32_t  reg(uint32_t off) const { return regs[off / 4]; }

    // Guest RAM, for the voice memory (at VPVADDR) and notifiers (FENADDR).
    uint8_t*  ram = nullptr;
    uint32_t  ram_size = 0;
    uint32_t  frame_accum = 0;   // frame pacing (see apu_device_tick)

    // Idle voices the setup engine has reported and the front end has not
    // trapped on yet (the SE -> FE message queue); one trap at a time.
    std::deque<uint16_t> idle_queue;

    // Sample generation hook, called once per frame after the voice lists
    // are processed; null = no audio (mixing and output are not emulated).
    using MixHook = void(*)(void* user, ApuState& apu);
    MixHook mix_hook = nullptr;
    void*   mix_user = nullptr;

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

// Voice field at `off` of voice `v`, or null outside guest RAM.
inline uint8_t* apu_voice_field(ApuState& apu, uint32_t v, uint32_t off) {
    const uint32_t pa = apu.reg(papu::VPVADDR) + v * pavs::VOICE_SIZE + off;
    if (!apu.ram || pa >= apu.ram_size || apu.ram_size - pa < 4) return nullptr;
    return apu.ram + pa;
}
inline uint32_t apu_voice_get(ApuState& apu, uint32_t v, uint32_t off) {
    uint32_t val = 0;
    if (uint8_t* p = apu_voice_field(apu, v, off)) memcpy(&val, p, 4);
    return val;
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
inline void apu_voice_notify(ApuState& apu, uint32_t v) {
    // 16-byte notifiers: 2 global, then 4 per voice; status is the last byte.
    const uint32_t pa = apu.reg(papu::FENADDR) + 16u * (2u + v * 4u) + 15u;
    if (apu.ram && pa < apu.ram_size) {
        apu.ram[pa] = 1;        // NV1BA0_NOTIFICATION_STATUS_DONE_SUCCESS
        apu.ram[pa - 1] = 1;    // envelope state
    }
    apu.reg(papu::ISTS) |= papu::ISTS_FEVINTSTS | papu::ISTS_FENINTSTS;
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
        apu_voice_set(apu, v, pavs::PAR_STATE, pavs::PAR_STATE_ACTIVE, pavs::PAR_STATE_ACTIVE);
        break;
    }
    case VOICE_OFF:
        apu_voice_set(apu, arg & 0xFFFF, pavs::PAR_STATE, pavs::PAR_STATE_ACTIVE, 0);
        apu_voice_notify(apu, arg & 0xFFFF);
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
        break;
    }
}

inline bool apu_fe_stopped(const ApuState& apu) {
    const uint32_t mode = apu.reg(papu::FECTL) & papu::FECTL_FEMETHMODE;
    return mode == papu::FECTL_FEMETHMODE_TRAPPED || mode == papu::FECTL_FEMETHMODE_HALTED;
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
// SE does), hand them to the front end one trap at a time, and give the
// frame to the mixing hook.  The SE stalls while the FE is trapped or
// halted, as in xemu.
inline void apu_frame(ApuState& apu) {
    if ((apu.reg(papu::SECTL) & papu::SECTL_XCNTMODE) == 0 || apu_fe_stopped(apu)) {
        apu.update_irq();
        return;
    }
    apu.reg(papu::XGSCNT) += 32;
    if (apu.idle_queue.empty()) {
        for (const auto& l : apu_detail::voice_list_regs) {
            uint32_t v = apu.reg(l[0]) & 0xFFFF;
            for (uint32_t i = 0; v != pavs::NULL_HANDLE && i < ApuState::MAX_VOICES; ++i) {
                apu.reg(l[1]) = v;
                const uint32_t next = apu_voice_get(apu, v, pavs::TAR_PITCH_LINK) & 0xFFFF;
                apu.reg(l[2]) = next;
                if (!(apu_voice_get(apu, v, pavs::PAR_STATE) & pavs::PAR_STATE_ACTIVE))
                    apu.idle_queue.push_back((uint16_t)v);
                v = next;
            }
        }
    }
    if (apu.mix_hook) apu.mix_hook(apu.mix_user, apu);
    apu_fe_next_idle(apu);
}

// Device tick (hw_tick_callback): frames at exactly 48000 / 32 = 1500 per
// second of device time, which runs at DEVICE_TICKS_PER_SECOND (the clock
// KeTickCount follows: 716 ticks per ms).
static constexpr uint32_t APU_FRAMES_PER_SECOND   = 48000 / 32;
static constexpr uint32_t DEVICE_TICKS_PER_SECOND = 716'000;
inline void apu_device_tick(ApuState& apu) {
    apu.frame_accum += APU_FRAMES_PER_SECOND;
    if (apu.frame_accum >= DEVICE_TICKS_PER_SECOND) {
        apu.frame_accum -= DEVICE_TICKS_PER_SECOND;
        apu_frame(apu);
    }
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

    if (off / 4 >= ApuState::REG_COUNT) return;

    switch (off) {
    // Write-1-to-clear interrupt status registers
    case papu::ISTS:
    case papu::GPISTS:
    case papu::EPISTS:
        apu->reg(off) &= ~val;
        if (off == papu::ISTS) apu->update_irq();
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
