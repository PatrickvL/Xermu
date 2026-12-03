#pragma once
// ---------------------------------------------------------------------------
// ac97.hpp — MCPX AC'97 audio controller interface (ACI).
//
// The ACI's MMIO window is PA 0xFEC00000 (4 KB):
//   0x000-0x07F  native audio mixer (NAM): the codec's 16-bit registers
//   0x100-0x17F  native audio bus master (NABM): 0x10-byte channel blocks for
//                PCM in (0x100), PCM out (0x110), mic (0x120) and S/PDIF out
//                (0x170, an nForce addition), and the global control, status
//                and codec access semaphore registers (0x12C-0x137)
// DirectSound cold-resets the link through Global Control, waits for
// "primary codec ready" in Global Status, sets up the codec and resets the
// output channels before it creates its device.
//
// Output channels (PCM out, S/PDIF out) are bus masters as in the ICH: a
// buffer descriptor list (BDBAR, 32 entries of {address, samples | IOC |
// BUP}) is walked from CIV while RPBM is set, one 16-bit sample per channel
// at a time at the codec's rate (48 kHz) in device time.  A buffer done
// sets BCIS (if its IOC bit asks); the last valid one (LVI) done sets LVBCI
// and CELV and the walk goes on from descriptor 0 (the MCPX, unlike an ICH,
// does not halt there: see buffer_done).  CIV and PICB are writable, as
// DirectSound uses them.  Status bits and their enables (CR: IOCE, LVBIE,
// FEIE)
// raise the ACI interrupt (PCI INTA#, PIC IRQ 6), reflected in Global
// Status (PCM out bit 6, S/PDIF bit 4).  The PCM-out samples
// go to the host audio sink (audio_sink.hpp), never back into guest timing.
// S/PDIF out carries PCM or, as IEC 61937 bursts, the EP's AC3 encoding of
// the same mix: an AC3 stream is recognised by its burst preambles and not
// played (the analog PCM out has the mix; no AC3 decoder); S/PDIF PCM goes
// to the host while PCM out is not running.  The input channels (PCM
// in, stereo; mic, mono) run as from a codec with nothing connected: the
// same descriptor walk, status and interrupts, writing silence into the
// guest's buffers (no host capture).  All of this runs on the CPU thread.
// ---------------------------------------------------------------------------
#include "address_map.hpp"
#include "audio_sink.hpp"
#include "surround_tap.hpp"
#include "device_events.hpp"
#include "cpu/log.hpp"
#include <cmath>
#include <cstdint>
#include <cstring>

namespace xbox {

namespace ac97 {
static constexpr uint32_t NAM          = 0x000;  // codec mixer registers
static constexpr uint32_t NAM_SIZE     = 0x080;
static constexpr uint32_t NABM         = 0x100;  // bus master block
static constexpr uint32_t CH_SIZE      = 0x10;   // block stride
static constexpr uint32_t CH_REGS      = 0x0C;   // registers in a block (mic's last 4 bytes are GLOB_CNT)
// Channel blocks: PCM in, PCM out, mic, S/PDIF out
static constexpr uint32_t CHANNEL_BASES[] = { 0x100, 0x110, 0x120, 0x170 };
static constexpr uint32_t CHANNELS     = 4;
static constexpr uint32_t CH_PI = 0, CH_PO = 1, CH_MC = 2, CH_SP = 3;
// Channel registers (offsets in a channel block)
static constexpr uint32_t CH_BDBAR     = 0x00;   // buffer descriptor list base (8-byte aligned)
static constexpr uint32_t CH_CIV       = 0x04;   // current index value (read-only)
static constexpr uint32_t CH_LVI       = 0x05;   // last valid index
static constexpr uint32_t CH_SR        = 0x06;   // status (16-bit)
static constexpr uint32_t CH_PICB      = 0x08;   // samples left in the current buffer (read-only)
static constexpr uint32_t CH_PIV       = 0x0A;   // prefetched index value (read-only)
static constexpr uint32_t CH_CR        = 0x0B;   // control
// Status bits
static constexpr uint16_t SR_DCH       = 0x0001; // DMA controller halted
static constexpr uint16_t SR_CELV      = 0x0002; // current equals last valid
static constexpr uint16_t SR_LVBCI     = 0x0004; // last valid buffer completed (W1C)
static constexpr uint16_t SR_BCIS      = 0x0008; // buffer completed (W1C)
static constexpr uint16_t SR_FIFOE     = 0x0010; // FIFO error (W1C)
static constexpr uint16_t SR_W1C       = SR_LVBCI | SR_BCIS | SR_FIFOE;
// Control bits
static constexpr uint8_t  CR_RPBM      = 0x01;   // run / pause bus master
static constexpr uint8_t  CR_RR        = 0x02;   // reset registers (self-clearing)
static constexpr uint8_t  CR_LVBIE     = 0x04;   // last valid buffer interrupt enable
static constexpr uint8_t  CR_FEIE      = 0x08;   // FIFO error interrupt enable
static constexpr uint8_t  CR_IOCE      = 0x10;   // interrupt on completion enable
static constexpr uint8_t  CR_MASK      = 0x1F;
// Buffer descriptor control (second dword, above the 16-bit sample count)
static constexpr uint32_t BD_IOC       = 1u << 31;
static constexpr uint32_t BD_BUP       = 1u << 30;
static constexpr uint32_t BD_ENTRIES   = 32;

static constexpr uint32_t GLOB_CNT     = 0x12C;  // global control
static constexpr uint32_t GLOB_STA     = 0x130;  // global status
static constexpr uint32_t CAS          = 0x134;  // codec access semaphore
static constexpr uint32_t STA_PRI_READY = 1u << 8;
// Global Status channel interrupt bits (read-only, follow the channels):
// PCM in 5, PCM out 6, mic 7 as in the ICH; S/PDIF out is bit 4 on the
// MCPX (DirectSound's ACI ISR tests GLOB_STA & 0x51 with per-channel masks
// 0x40 for PCM out and 0x10 for S/PDIF).
static constexpr uint32_t STA_CH_INT[CHANNELS] = { 1u << 5, 1u << 6, 1u << 7, 1u << 4 };
// Global Control: PCM out channel mode (bits 21:20: 2, 4 or 6 channels)
static constexpr uint32_t CNT_PCM_SHIFT = 20;

// Codec registers (offsets in the NAM)
static constexpr uint32_t CODEC_RESET      = 0x00;
static constexpr uint32_t CODEC_MASTER_VOL = 0x02;
static constexpr uint32_t CODEC_PCM_VOL    = 0x18;
static constexpr uint32_t CODEC_POWERDOWN  = 0x26;
static constexpr uint32_t CODEC_EXT_AUDIO_STATUS = 0x2A;   // bit 0: variable rate audio on
static constexpr uint32_t CODEC_FRONT_DAC_RATE   = 0x2C;
static constexpr uint32_t CODEC_VENDOR_ID1 = 0x7C;
static constexpr uint32_t CODEC_VENDOR_ID2 = 0x7E;

static constexpr uint32_t RATE = 48000;          // the link's fixed sample rate
static constexpr uint32_t SINK_BLOCK_FRAMES = 256;
} // namespace ac97

// A bus master channel's state beyond its registers.
struct Ac97Channel {
    bool     bd_valid = false;   // the current descriptor is fetched
    uint32_t bd_addr = 0;        // where the next sample is read
    uint32_t bd_ctl = 0;         // IOC / BUP / sample count of the current descriptor
    uint64_t samples = 0;        // 16-bit samples fetched (statistics)
    uint32_t buffers = 0;        // buffers completed (statistics)
};

struct Ac97State {
    uint8_t regs[ACI_SIZE] = {};

    // Guest RAM (the DMA's address space), the interrupt line, and the host
    // sink for PCM out (null: audio_sink_default() at each push).
    uint8_t*    ram = nullptr;
    uint32_t    ram_size = 0;
    using IrqCallback = void(*)(void* user, bool level);
    IrqCallback irq_callback = nullptr;
    void*       irq_user = nullptr;
    bool        irq_level = false;
    AudioSink*  sink = nullptr;
    // The GP's six rings (surround_tap.hpp): while the tap is in use, the
    // stream's frames go to the host as its six channels.  Null: none.
    SurroundTap* surround = nullptr;
    int16_t     out6[ac97::SINK_BLOCK_FRAMES * 6] = {};

    Ac97Channel ch[ac97::CHANNELS];
    uint32_t    sample_accum = 0;     // device ticks -> sample frames at RATE
    // PCM out frames waiting for the sink (interleaved, up to 6 channels).
    int16_t     out[ac97::SINK_BLOCK_FRAMES * 6] = {};
    uint32_t    out_frames = 0, out_channels = 2, out_rate = ac97::RATE;
    bool        out_from_po = true;   // `out` holds PCM out's frames (else S/PDIF's)
    // `out` holds silent frames clocked here for the tap (neither PCM out
    // nor S/PDIF PCM reaches the host, and the tap is in use).
    bool        out_from_tap = false;
    bool        out_heard = false;    // `out` has a guest sample above the noise floor
    bool        out_made = false;     // this sample period put a frame in `out`
    bool        logged_start[ac97::CHANNELS] = {};
    // S/PDIF: IEC 61937 burst preambles seen (AC3), and when the last one was.
    uint64_t    spdif_bursts = 0, spdif_frames = 0, spdif_last_burst = 0;
    bool        spdif_logged_ac3 = false, spdif_logged_pcm = false;

    Ac97State() { reset_codec(); reset_channels(); }

    uint16_t nam16(uint32_t off) const { uint16_t v; memcpy(&v, regs + off, 2); return v; }
    void set_nam16(uint32_t off, uint16_t v) { memcpy(regs + off, &v, 2); }
    uint32_t glob32(uint32_t off) const { uint32_t v; memcpy(&v, regs + off, 4); return v; }

    uint32_t base(uint32_t c) const { return ac97::CHANNEL_BASES[c]; }
    uint32_t bdbar(uint32_t c) const { uint32_t v; memcpy(&v, regs + base(c) + ac97::CH_BDBAR, 4); return v; }
    uint8_t& civ(uint32_t c) { return regs[base(c) + ac97::CH_CIV]; }
    uint8_t& lvi(uint32_t c) { return regs[base(c) + ac97::CH_LVI]; }
    uint8_t& piv(uint32_t c) { return regs[base(c) + ac97::CH_PIV]; }
    uint8_t& cr(uint32_t c)  { return regs[base(c) + ac97::CH_CR]; }
    uint16_t sr(uint32_t c) const { uint16_t v; memcpy(&v, regs + base(c) + ac97::CH_SR, 2); return v; }
    void set_sr(uint32_t c, uint16_t v) { memcpy(regs + base(c) + ac97::CH_SR, &v, 2); }
    uint16_t picb(uint32_t c) const { uint16_t v; memcpy(&v, regs + base(c) + ac97::CH_PICB, 2); return v; }
    void set_picb(uint32_t c, uint16_t v) { memcpy(regs + base(c) + ac97::CH_PICB, &v, 2); }

    // Codec register defaults after a reset (an AC'97 2.x codec; the
    // vendor ID is a Realtek ALC650, as xemu reports).
    void reset_codec() {
        memset(regs + ac97::NAM, 0, ac97::NAM_SIZE);
        set_nam16(ac97::CODEC_MASTER_VOL, 0x8000);   // muted
        set_nam16(ac97::CODEC_PCM_VOL, 0x8808);      // muted, 0 dB
        set_nam16(ac97::CODEC_POWERDOWN, 0x000F);    // ADC/DAC/analog/Vref ready
        set_nam16(ac97::CODEC_FRONT_DAC_RATE, (uint16_t)ac97::RATE);
        set_nam16(ac97::CODEC_VENDOR_ID1, 0x414C);
        set_nam16(ac97::CODEC_VENDOR_ID2, 0x4720);
    }
    // Powerdown control/status (0x26, AC'97 2.3 5.8.11): the low nibble is
    // read-only status (bit 0 ADC, 1 DAC, 2 analog mixer, 3 Vref ready);
    // PR0-PR3 (bits 8-11) power the ADC, the DAC, the mixer and Vref down,
    // PR2 and PR3 taking the mixer and Vref down together.  Bits 4-7 read 0.
    void update_powerdown() {
        const uint16_t ctl = nam16(ac97::CODEC_POWERDOWN) & 0xFF00;
        uint16_t ready = 0;
        if (!(ctl & 0x0100)) ready |= 0x1;
        if (!(ctl & 0x0200)) ready |= 0x2;
        if (!(ctl & 0x0C00)) ready |= 0x4;
        if (!(ctl & 0x0800)) ready |= 0x8;
        set_nam16(ac97::CODEC_POWERDOWN, uint16_t(ctl | ready));
    }
    void reset_channel(uint32_t c) {
        memset(regs + base(c), 0, ac97::CH_REGS);
        set_sr(c, ac97::SR_DCH);
        ch[c] = Ac97Channel{};
    }
    void reset_channels() { for (uint32_t c = 0; c < ac97::CHANNELS; ++c) reset_channel(c); }

    // Whether channel `c` interrupts (its status bits against its enables).
    bool channel_irq(uint32_t c) {
        const uint16_t s = sr(c);
        const uint8_t e = cr(c);
        return ((s & ac97::SR_BCIS) && (e & ac97::CR_IOCE)) || ((s & ac97::SR_LVBCI) && (e & ac97::CR_LVBIE)) ||
               ((s & ac97::SR_FIFOE) && (e & ac97::CR_FEIE));
    }
    void update_irq() {
        bool level = false;
        for (uint32_t c = 0; c < ac97::CHANNELS; ++c) level |= channel_irq(c);
        if (level != irq_level) {
            irq_level = level;
                    if (irq_callback) irq_callback(irq_user, level);
        }
    }
    bool irq_pending() const { return irq_level; }
    uint32_t glob_sta() {
        uint32_t v = ac97::STA_PRI_READY;   // codec up
        for (uint32_t c = 0; c < ac97::CHANNELS; ++c)
            if (channel_irq(c)) v |= ac97::STA_CH_INT[c];
        return v;
    }

    // Fetch the descriptor at CIV; the next one is prefetched (PIV).
    void fetch_bd(uint32_t c) {
        const uint32_t pa = (bdbar(c) & ~7u) + civ(c) * 8u;
        uint32_t d[2] = {0, 0};
        if (ram && pa < ram_size && ram_size - pa >= 8) memcpy(d, ram + pa, 8);
        ch[c].bd_addr = d[0] & ~1u;           // sample (16-bit) aligned
        ch[c].bd_ctl = d[1];
        ch[c].bd_valid = true;
        piv(c) = (uint8_t)((civ(c) + 1) % ac97::BD_ENTRIES);
        set_picb(c, (uint16_t)(d[1] & 0xFFFF));
    }
    // Move on to the next descriptor: after the last valid one (LVI) the
    // MCPX goes back to the first (see next_index) and fetch it.
    void advance_bd(uint32_t c) {
        civ(c) = civ(c) == lvi(c) ? 0 : piv(c);
        fetch_bd(c);
    }
    // The channel (re)starts where it is: the current descriptor if it was
    // fetched (a pause, or CIV / PICB written), else the one at CIV.
    void start(uint32_t c) {
        set_sr(c, sr(c) & ~(ac97::SR_DCH | ac97::SR_CELV));
        if (!ch[c].bd_valid) fetch_bd(c);
        if (!logged_start[c]) {
            logged_start[c] = true;
            xlog::print(xlog::Level::info, "[ACI] %s DMA started: BDL %08X, CIV %u, LVI %u, CR %02X "
                        "(codec master %04X, PCM out %04X)\n",
                        c == ac97::CH_PO ? "PCM out" : c == ac97::CH_SP ? "S/PDIF out" :
                        c == ac97::CH_PI ? "PCM in (silent)" : "mic in (silent)",
                        bdbar(c), civ(c), lvi(c), cr(c), nam16(ac97::CODEC_MASTER_VOL),
                        nam16(ac97::CODEC_PCM_VOL));
        }
    }
    // CIV written (the MCPX allows it; DirectSound sets the start index).
    void write_civ(uint32_t c, uint8_t v) {
        civ(c) = v & (ac97::BD_ENTRIES - 1);
        ch[c].bd_valid = false;
        piv(c) = (uint8_t)((civ(c) + 1) % ac97::BD_ENTRIES);
    }
    // PICB written (DirectSound starts a channel mid-buffer by writing the
    // samples left): the current descriptor's address follows.
    void write_picb(uint32_t c, uint16_t v) {
        fetch_bd(c);
        const uint32_t len = ch[c].bd_ctl & 0xFFFF;
        if (v > len) v = (uint16_t)len;
        ch[c].bd_addr += (len - v) * 2u;
        set_picb(c, v);
    }

    // Host side of PCM out: the codec's rate (variable-rate audio) and the
    // channel count Global Control selects.
    uint32_t po_rate() const {
        if (nam16(ac97::CODEC_EXT_AUDIO_STATUS) & 1) {
            const uint32_t r = nam16(ac97::CODEC_FRONT_DAC_RATE);
            if (r >= 8000) return r;
        }
        return ac97::RATE;
    }
    uint32_t po_channels() const {
        const uint32_t mode = (glob32(ac97::GLOB_CNT) >> ac97::CNT_PCM_SHIFT) & 3;
        return mode == 1 ? 4 : mode == 2 ? 6 : 2;
    }
    void flush_out() {
        if (out_frames == 0) return;
        AudioSink* to = sink ? sink : audio_sink_default();   // not kept: the default may change
        const bool heard = out_heard;
        out_heard = false;
        if (surround) {
            if (heard && !out_from_tap) surround->heard();
            const bool use = out_channels == 2 && surround->use();
            report_tap_events();
            if (use) {
                // The same frames, the tap's channels, the codec's volume.
                surround->take(out6, out_frames);
                for (uint32_t i = 0; i < out_frames * 6; ++i) out6[i] = codec_volume(out6[i], i & 1);
                to->push(out6, out_frames, out_rate, 6);
                out_frames = 0;
                return;
            }
            if (!out_from_tap) surround->skip(out_frames);
        }
        if (out_from_tap) out_from_tap = false;               // the tap is out of use: its clock stops
        else to->push(out, out_frames, out_rate, out_channels);
        out_frames = 0;
    }
    // The tap's events: logged once, and a notice for the frontend.
    void report_tap_events() {
        const uint32_t ev = surround->events;
        if (!ev) return;
        surround->events = 0;
        const uint32_t flags = surround->audio_flags();
        const char* mode = (flags & 0x10000) ? "Dolby Digital" : (flags & 0x20000) ? "DTS"
                         : (flags & 0xFFFF) == 2 ? "surround" : (flags & 0xFFFF) == 1 ? "mono" : "stereo";
        if (ev & SurroundTap::kEvSilent)
            xlog::print(xlog::Level::info, "[ACI] console audio mode %s (AudioFlags %08X): the console's output "
                        "has been silent for 1 s while the GP's six output rings carry sound (PCM out %s, "
                        "S/PDIF %s)\n", mode, flags,
                        ch[ac97::CH_PO].samples ? "running" : "never started",
                        spdif_bursts ? "AC-3 bursts" : ch[ac97::CH_SP].samples ? "PCM" : "not started");
        if (ev & SurroundTap::kEvUseMode) {
            xlog::print(xlog::Level::info, "[ACI] console audio mode %s: its EP program needs EP ROM data Xermu "
                        "does not have (XERMU_EP_YROM: a dump of it); the host plays the GP's six rings "
                        "instead\n", mode);
            audio_notice::post((flags & 0x30000) ? audio_notice::kTapDolby : audio_notice::kTapSurround);
        }
        if (ev & SurroundTap::kEvUseSilent) {
            xlog::print(xlog::Level::info, "[ACI] the console's output is silent: the host plays the GP's six "
                        "rings instead\n");
            audio_notice::post(audio_notice::kTapSilent);
        }
    }
    // The codec's volume on a PCM-out sample: master and PCM out (each 6
    // bits of attenuation in 1.5 dB steps per side, bit 15 mute; the PCM
    // register's 5 bits also have gain, ignored here: 0 dB at most).
    int16_t codec_volume(int16_t s, uint32_t side) const {
        const uint16_t mv = nam16(ac97::CODEC_MASTER_VOL), pv = nam16(ac97::CODEC_PCM_VOL);
        if ((mv | pv) & 0x8000) return 0;
        const uint32_t shift = side ? 0 : 8;
        uint32_t att = ((mv >> shift) & 0x3F);
        const uint32_t patt = ((pv >> shift) & 0x1F);
        att = att * 3 + (patt > 8 ? (patt - 8) * 3 : 0);    // half dB steps
        if (att == 0) return s;
        if (att >= 192) return 0;
        static const struct Tab {
            int32_t g[192];
            Tab() { for (int i = 0; i < 192; ++i) g[i] = (int32_t)(65536.0 * std::pow(10.0, -i / 40.0)); }
        } t;
        return (int16_t)(((int32_t)s * t.g[att]) >> 16);
    }

    // One sample frame (all its channels) of channel `c`: read from guest
    // memory (outputs), or silence written to it (inputs).
    void transfer_frame(uint32_t c) {
        if ((sr(c) & ac97::SR_DCH) || !(cr(c) & ac97::CR_RPBM)) return;
        if (!ch[c].bd_valid) fetch_bd(c);
        const bool input = c == ac97::CH_PI || c == ac97::CH_MC;
        // S/PDIF PCM to the host while PCM out does not run (and the
        // stream is not AC3: no burst in the last two AC3 frames).
        const bool po_running = !(sr(ac97::CH_PO) & ac97::SR_DCH) && (cr(ac97::CH_PO) & ac97::CR_RPBM);
        const bool spdif_out = c == ac97::CH_SP && !po_running &&
                               (spdif_bursts == 0 || spdif_frames - spdif_last_burst > 2 * 1536);
        const uint32_t nch = c == ac97::CH_PO ? po_channels() : c == ac97::CH_MC ? 1 : 2;
        // Descriptors with no samples are skipped.
        for (uint32_t guard = 0; picb(c) == 0 && guard < ac97::BD_ENTRIES; ++guard) advance_bd(c);
        if (picb(c) == 0) return;
        if (c == ac97::CH_PO || spdif_out) {
            const uint32_t rate = c == ac97::CH_PO ? po_rate() : ac97::RATE;
            if (rate != out_rate || nch != out_channels || (c == ac97::CH_PO) != out_from_po || out_from_tap) {
                flush_out();
                out_rate = rate;
                out_channels = nch;
                out_from_po = c == ac97::CH_PO;
                out_from_tap = false;
            }
        }
        for (uint32_t k = 0; k < nch && picb(c) > 0; ++k) {
            int16_t s = 0;
            const uint32_t pa = ch[c].bd_addr;
            if (ram && pa < ram_size && ram_size - pa >= 2) {
                if (input) memcpy(ram + pa, &s, 2);
                else memcpy(&s, ram + pa, 2);
            }
            ch[c].bd_addr += 2;
            ++ch[c].samples;
            set_picb(c, (uint16_t)(picb(c) - 1));
            // Six channels: memory in the ICH's order (FL FR RL RR FC LFE),
            // to the sink in WAV/SDL's (FL FR FC LFE RL RR).
            static constexpr uint8_t kIch6[6] = {0, 1, 4, 5, 2, 3};
            if (c == ac97::CH_PO) out[out_frames * nch + (nch == 6 ? kIch6[k] : k)] = codec_volume(s, k & 1);
            else if (spdif_out) out[out_frames * nch + k] = s;          // digital: no codec volume
            if ((c == ac97::CH_PO || spdif_out) && (s > 4 || s < -4)) out_heard = true;
            if (c == ac97::CH_SP) spdif_word(k, s);
        }
        if (c == ac97::CH_SP) ++spdif_frames;
        if (spdif_out && !spdif_logged_pcm) {
            spdif_logged_pcm = true;
            xlog::print(xlog::Level::info, "[ACI] S/PDIF PCM to the host (PCM out not running)\n");
        }
        if (c == ac97::CH_PO || spdif_out) {
            out_made = true;
            if (++out_frames >= ac97::SINK_BLOCK_FRAMES) flush_out();
        }
        if (picb(c) == 0) buffer_done(c);
    }

    // An S/PDIF sample (channel k of a frame): an IEC 61937 burst starts
    // with Pa = F872 (left) and Pb = 4E1F (right) in one frame.
    int16_t spdif_left = 0;
    void spdif_word(uint32_t k, int16_t s) {
        if (k == 0) { spdif_left = s; return; }
        if ((uint16_t)spdif_left != 0xF872 || (uint16_t)s != 0x4E1F) return;
        ++spdif_bursts;
        spdif_last_burst = spdif_frames;
        if (!spdif_logged_ac3) {
            spdif_logged_ac3 = true;
            xlog::print(xlog::Level::info, "[ACI] S/PDIF carries IEC 61937 bursts (AC3): not decoded; "
                                           "the host plays PCM out, else the GP's six rings\n");
            audio_notice::post(audio_notice::kSpdifAc3);
        }
    }

    // The current buffer is done: status, interrupt, next descriptor.  The
    // last valid buffer done raises LVBCI and CELV but does not halt the
    // MCPX's channel: it goes on from descriptor 0.  DirectSound runs its
    // output channels so ("circular": one 8 KB buffer, CIV = LVI = 0, and
    // LVI never written again; its buffer-completion path only counts),
    // where an ICH would halt (DCH).  Halting is by clearing RPBM.
    void buffer_done(uint32_t c) {
        ++ch[c].buffers;
        uint16_t s = sr(c) & ~ac97::SR_CELV;
        if (ch[c].bd_ctl & ac97::BD_IOC) s |= ac97::SR_BCIS;
        if (civ(c) == lvi(c)) s |= ac97::SR_LVBCI | ac97::SR_CELV;
        set_sr(c, s);
        advance_bd(c);
        update_irq();
    }

    // Device tick: sample frames at RATE in device time.
    void device_tick() {
        sample_accum += ac97::RATE;
        while (sample_accum >= DEVICE_TICKS_PER_SECOND) {
            sample_accum -= DEVICE_TICKS_PER_SECOND;
            transfer_frame(ac97::CH_PI);
            transfer_frame(ac97::CH_PO);
            transfer_frame(ac97::CH_MC);
            transfer_frame(ac97::CH_SP);
            if (!out_made && surround) tap_clock();
            out_made = false;
        }
    }

    // No guest stream reached the host this sample period (PCM out stopped,
    // S/PDIF stopped or AC-3): while the tap is in use, a frame for it.
    void tap_clock() {
        if (!out_from_tap) {
            if (!surround->use()) return;
            flush_out();
            out_rate = ac97::RATE;
            out_channels = 2;
            out_from_po = false;
            out_from_tap = true;
        }
        out[out_frames * 2] = out[out_frames * 2 + 1] = 0;
        if (++out_frames >= ac97::SINK_BLOCK_FRAMES) flush_out();
    }

    // Host side: hand what is buffered to the sink (end of the run).
    void flush() { flush_out(); }
};

inline uint32_t ac97_read(uint32_t pa, unsigned size, void* user) {
    auto* ac = static_cast<Ac97State*>(user);
    uint32_t off = pa - ACI_BASE;
    if (off + size > ACI_SIZE) return 0;
    if (off == ac97::GLOB_STA) return ac->glob_sta();
    if (off == ac97::CAS) return 0;                         // semaphore free
    uint32_t v = 0;
    memcpy(&v, ac->regs + off, size);
    return v;
}

inline void ac97_channel_write(Ac97State* ac, uint32_t c, uint32_t reg, uint8_t b) {
    using namespace ac97;
    switch (reg) {
    case CH_BDBAR: case CH_BDBAR + 1: case CH_BDBAR + 2: case CH_BDBAR + 3:
        ac->regs[ac->base(c) + reg] = reg == CH_BDBAR ? (uint8_t)(b & ~7u) : b;
        break;
    case CH_CIV:
        ac->write_civ(c, b);
        break;
    case CH_LVI:
        ac->lvi(c) = b & (BD_ENTRIES - 1);
        break;
    case CH_PICB:
        ac->write_picb(c, (uint16_t)((ac->picb(c) & 0xFF00) | b));
        break;
    case CH_PICB + 1:
        ac->write_picb(c, (uint16_t)((ac->picb(c) & 0x00FF) | (b << 8)));
        break;
    case CH_SR:          // write 1 to clear the interrupt status bits
        ac->set_sr(c, ac->sr(c) & ~(b & SR_W1C));
        ac->update_irq();
        break;
    case CH_SR + 1:
        break;
    case CH_CR: {
        if (b & CR_RR) {                // reset the channel's registers
            if (c == CH_PO) ac->flush_out();
            ac->reset_channel(c);
            ac->update_irq();
            break;
        }
        const uint8_t old = ac->cr(c);
        ac->cr(c) = b & CR_MASK;
        if (!(old & CR_RPBM) && (b & CR_RPBM)) {
            if (ac->sr(c) & SR_DCH) ac->start(c);
        } else if ((old & CR_RPBM) && !(b & CR_RPBM)) {
            ac->set_sr(c, ac->sr(c) | SR_DCH);   // paused
            if (c == CH_PO) ac->flush_out();
        }
        ac->update_irq();
        break;
    }
    default:             // PIV: read-only
        break;
    }
}

inline void ac97_write(uint32_t pa, uint32_t val, unsigned size, void* user) {
    auto* ac = static_cast<Ac97State*>(user);
    uint32_t off = pa - ACI_BASE;
    if (off + size > ACI_SIZE) return;
    // Codec: a write to the reset register resets it; vendor IDs are read-only.
    if (off < ac97::NAM_SIZE) {
        if (off == ac97::CODEC_RESET) { ac->reset_codec(); return; }
        if (off >= ac97::CODEC_VENDOR_ID1) return;
        memcpy(ac->regs + off, &val, size);
        if (off < ac97::CODEC_POWERDOWN + 2 && off + size > ac97::CODEC_POWERDOWN) ac->update_powerdown();
        return;
    }
    // Bus master channels, a byte at a time.
    for (uint32_t c = 0; c < ac97::CHANNELS; ++c) {
        const uint32_t b = ac->base(c);
        if (off + size <= b || off >= b + ac97::CH_REGS) continue;
        for (uint32_t i = 0; i < size; ++i) {
            const uint32_t o = off + i;
            if (o >= b && o < b + ac97::CH_REGS)
                ac97_channel_write(ac, c, o - b, (uint8_t)(val >> (8 * i)));
        }
        return;
    }
    memcpy(ac->regs + off, &val, size);
}

// The I/O views (BAR0: mixer at MMIO 0x000, BAR1: bus master at MMIO 0x100),
// called with the port as if the BAR were at its canonical base.
inline uint32_t ac97_nam_io_read(uint16_t port, unsigned size, void* user) {
    return ac97_read(ACI_BASE + uint32_t(port - ACI_NAM_IO), size, user);
}
inline void ac97_nam_io_write(uint16_t port, uint32_t val, unsigned size, void* user) {
    ac97_write(ACI_BASE + uint32_t(port - ACI_NAM_IO), val, size, user);
}
inline uint32_t ac97_nabm_io_read(uint16_t port, unsigned size, void* user) {
    return ac97_read(ACI_BASE + ac97::NABM + uint32_t(port - ACI_NABM_IO), size, user);
}
inline void ac97_nabm_io_write(uint16_t port, uint32_t val, unsigned size, void* user) {
    ac97_write(ACI_BASE + ac97::NABM + uint32_t(port - ACI_NABM_IO), val, size, user);
}

} // namespace xbox
