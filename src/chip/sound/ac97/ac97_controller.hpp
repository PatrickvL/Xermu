#pragma once
// ---------------------------------------------------------------------------
// ac97_controller.hpp — MCPX AC'97 audio controller interface (ACI).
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
// BUP}) is walked from CIV while RPBM is set.  An output channel fetches
// ahead into a 64-sample FIFO in bursts of 16 samples, and the codec takes
// one sample per channel from it at its rate (48 kHz) in device time; CIV,
// PICB, PIV and the buffer-done status follow the fetch, as measured on a
// console (Emusyne hardware research, raddad772: sy_ac97 — PICB falls 32
// samples twice at the start, then 16 every 8 frames; PIV reads CIV).  A
// buffer done sets BCIS (if its IOC bit asks); the last valid one (LVI)
// done sets LVBCI and the walk goes on from descriptor 0 (the MCPX, unlike
// an ICH, does not halt there and leaves CELV clear: see buffer_done).  CIV
// and PICB are writable, as DirectSound uses them.  Status bits and their enables (CR: IOCE, LVBIE,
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
//
// Links: guest RAM is a GuestMemory, the interrupt an IrqLine; frames are
// clocked from the machine's ticks (Clock::TICK_HZ).  Host supplies the
// audio sink type (Sink, default_sink()), the optional output tap (Tap: the
// Xbox's GP rings, surround_tap.hpp) with its reports (tap_events), and
// spdif_ac3() (a notice for the frontend).  Registers are offsets in the
// MMIO window; the machine places it and the I/O views.
#include "chip/sound/ac97/ac97_codec.hpp"
#include "chip/chip_link.hpp"
#include "cpu/log.hpp"
#include <cmath>
#include <cstdint>
#include <cstring>

namespace chip {
inline namespace sound {


namespace ac97 {
static constexpr uint32_t MMIO_SIZE    = 0x1000; // the controller's MMIO window
static constexpr uint32_t NAM          = 0x000;  // codec mixer registers (ac97_codec.hpp)
static constexpr uint32_t NAM_IO_SIZE  = 0x100;  // the mixer's I/O BAR
static constexpr uint32_t NABM_IO_SIZE = 0x080;  // the bus master block's I/O BAR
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
// PCM out 4- and 6-channel capable: set on a console (sy_ac97: 00300100).
static constexpr uint32_t STA_PCM_46CH = 3u << 20;
// Global Status channel interrupt bits (read-only, follow the channels):
// PCM in 5, PCM out 6, mic 7 as in the ICH; S/PDIF out is bit 4 on the
// MCPX (DirectSound's ACI ISR tests GLOB_STA & 0x51 with per-channel masks
// 0x40 for PCM out and 0x10 for S/PDIF).
static constexpr uint32_t STA_CH_INT[CHANNELS] = { 1u << 5, 1u << 6, 1u << 7, 1u << 4 };
// Global Control: PCM out channel mode (bits 21:20: 2, 4 or 6 channels)
static constexpr uint32_t CNT_PCM_SHIFT = 20;

static constexpr uint32_t SINK_BLOCK_FRAMES = 256;
// An output channel's fetch-ahead FIFO and its burst, in 16-bit samples.
static constexpr uint32_t FIFO_SAMPLES = 64;
static constexpr uint32_t FIFO_BURST   = 16;
} // namespace ac97

// A bus master channel's state beyond its registers.
struct Ac97Channel {
    bool     bd_valid = false;   // the current descriptor is fetched
    uint32_t bd_addr = 0;        // where the next sample is read
    uint32_t bd_ctl = 0;         // IOC / BUP / sample count of the current descriptor
    uint64_t samples = 0;        // 16-bit samples fetched (statistics)
    uint32_t buffers = 0;        // buffers completed (statistics)
    int16_t  fifo[ac97::FIFO_SAMPLES] = {};   // outputs: fetched, not yet played
    uint32_t fifo_rd = 0, fifo_n = 0;
};

template<class Clock, class Host>
struct Ac97Controller {
    using Sink = typename Host::Sink;
    using Tap  = typename Host::Tap;
    static constexpr ChipInfo INFO = {"MCPX ACI", "NVIDIA", "MCPX AC'97 controller (ACI)"};
    uint8_t regs[ac97::MMIO_SIZE] = {};   // the bus master block and the rest (NAM: codec)
    Ac97Codec codec;

    // Guest RAM (the DMA's address space), the interrupt line, and the host
    // sink for PCM out (null: audio_sink_default() at each push).
    GuestMemory mem;
    IrqLine     irq;
    bool        irq_level = false;
    Sink*       sink = nullptr;
    // The GP's six rings (surround_tap.hpp): while the tap is in use, the
    // stream's frames go to the host as its six channels.  Null: none.
    Tap*        surround = nullptr;
    int16_t     out6[ac97::SINK_BLOCK_FRAMES * 6] = {};

    Ac97Channel ch[ac97::CHANNELS];
    uint32_t    sample_accum = 0;     // device ticks -> sample frames at RATE
    // PCM out frames waiting for the sink (interleaved, up to 6 channels).
    int16_t     out[ac97::SINK_BLOCK_FRAMES * 6] = {};
    uint32_t    out_frames = 0, out_channels = 2;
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

    Ac97Controller() { reset_channels(); }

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
            irq.set(level);
        }
    }
    bool irq_pending() const { return irq_level; }
    uint32_t glob_sta() {
        uint32_t v = ac97::STA_PRI_READY | ac97::STA_PCM_46CH;   // codec up
        for (uint32_t c = 0; c < ac97::CHANNELS; ++c)
            if (channel_irq(c)) v |= ac97::STA_CH_INT[c];
        return v;
    }

    // Fetch the descriptor at CIV (PIV reads the same on a console).
    void fetch_bd(uint32_t c) {
        const uint32_t pa = (bdbar(c) & ~7u) + civ(c) * 8u;
        uint32_t d[2] = {0, 0};
        if (mem.fits(pa, 8)) memcpy(d, mem.base + pa, 8);
        ch[c].bd_addr = d[0] & ~1u;           // sample (16-bit) aligned
        ch[c].bd_ctl = d[1];
        ch[c].bd_valid = true;
        piv(c) = civ(c);
        set_picb(c, (uint16_t)(d[1] & 0xFFFF));
    }
    // Move on to the next descriptor: after the last valid one (LVI) the
    // MCPX goes back to the first, and fetch it.
    void advance_bd(uint32_t c) {
        civ(c) = civ(c) == lvi(c) ? 0 : (uint8_t)((civ(c) + 1) % ac97::BD_ENTRIES);
        fetch_bd(c);
    }
    // The channel (re)starts where it is: the current descriptor if it was
    // fetched (a pause, or CIV / PICB written), else the one at CIV.
    void start(uint32_t c) {
        set_sr(c, sr(c) & ~ac97::SR_DCH);
        if (!ch[c].bd_valid) fetch_bd(c);
        if (output(c)) fill(c);
        if (!logged_start[c]) {
            logged_start[c] = true;
            xlog::print(xlog::Level::info, "[ACI] %s DMA started: BDL %08X, CIV %u, LVI %u, CR %02X\n",
                        c == ac97::CH_PO ? "PCM out" : c == ac97::CH_SP ? "S/PDIF out" :
                        c == ac97::CH_PI ? "PCM in (silent)" : "mic in (silent)",
                        bdbar(c), civ(c), lvi(c), cr(c));
        }
    }
    // CIV written (the MCPX allows it; DirectSound sets the start index).
    void write_civ(uint32_t c, uint8_t v) {
        civ(c) = v & (ac97::BD_ENTRIES - 1);
        ch[c].bd_valid = false;
        ch[c].fifo_n = 0;
        piv(c) = civ(c);
    }
    // PICB written (DirectSound starts a channel mid-buffer by writing the
    // samples left): the current descriptor's address follows.
    void write_picb(uint32_t c, uint16_t v) {
        fetch_bd(c);
        const uint32_t len = ch[c].bd_ctl & 0xFFFF;
        if (v > len) v = (uint16_t)len;
        ch[c].bd_addr += (len - v) * 2u;
        ch[c].fifo_n = 0;
        set_picb(c, v);
    }

    // Host side of PCM out: the channel count Global Control selects.
    uint32_t po_channels() const {
        const uint32_t mode = (glob32(ac97::GLOB_CNT) >> ac97::CNT_PCM_SHIFT) & 3;
        return mode == 1 ? 4 : mode == 2 ? 6 : 2;
    }
    void flush_out() {
        if (out_frames == 0) return;
        Sink* to = sink ? sink : Host::default_sink();   // not kept: the default may change
        const bool heard = out_heard;
        out_heard = false;
        if (surround) {
            if (heard && !out_from_tap) surround->heard();
            const bool use = out_channels == 2 && surround->use();
            Host::tap_events(*this);
            if (use) {
                // The same frames, the tap's channels.
                surround->take(out6, out_frames);
                to->push(out6, out_frames, ac97::RATE, 6);
                out_frames = 0;
                return;
            }
            if (!out_from_tap) surround->skip(out_frames);
        }
        if (out_from_tap) out_from_tap = false;               // the tap is out of use: its clock stops
        else to->push(out, out_frames, ac97::RATE, out_channels);
        out_frames = 0;
    }
    static bool output(uint32_t c) { return c == ac97::CH_PO || c == ac97::CH_SP; }
    // Descriptors with no samples are skipped; false: none has samples.
    bool samples_left(uint32_t c) {
        if (!ch[c].bd_valid) fetch_bd(c);
        for (uint32_t guard = 0; picb(c) == 0 && guard < ac97::BD_ENTRIES; ++guard) advance_bd(c);
        return picb(c) != 0;
    }
    // One 16-bit sample of the current buffer: read from guest memory, or
    // (`input`) silence written to it.
    int16_t dma_sample(uint32_t c, bool input) {
        int16_t s = 0;
        const uint32_t pa = ch[c].bd_addr;
        if (mem.fits(pa, 2)) {
            if (input) memcpy(mem.base + pa, &s, 2);
            else memcpy(&s, mem.base + pa, 2);
        }
        ch[c].bd_addr += 2;
        ++ch[c].samples;
        set_picb(c, (uint16_t)(picb(c) - 1));
        return s;
    }
    // An output channel's FIFO topped up, a burst (at most the buffer's
    // rest) at a time while one fits.
    void fill(uint32_t c) {
        Ac97Channel& h = ch[c];
        while (h.fifo_n + ac97::FIFO_BURST <= ac97::FIFO_SAMPLES && samples_left(c)) {
            for (uint32_t k = 0; k < ac97::FIFO_BURST && picb(c) > 0; ++k)
                h.fifo[(h.fifo_rd + h.fifo_n++) % ac97::FIFO_SAMPLES] = dma_sample(c, false);
            if (picb(c) == 0) buffer_done(c);
        }
    }
    int16_t fifo_pop(Ac97Channel& h) {
        const int16_t s = h.fifo[h.fifo_rd];
        h.fifo_rd = (h.fifo_rd + 1) % ac97::FIFO_SAMPLES;
        --h.fifo_n;
        return s;
    }
    // One sample frame of an input channel: silence written to the buffer.
    void transfer_in(uint32_t c, uint32_t nch) {
        if (!samples_left(c)) return;
        for (uint32_t k = 0; k < nch && picb(c) > 0; ++k) dma_sample(c, true);
        if (picb(c) == 0) buffer_done(c);
    }
    // One sample frame (all its channels) of channel `c`: from the FIFO
    // (outputs, topped up after), or silence written (inputs).
    void transfer_frame(uint32_t c) {
        if ((sr(c) & ac97::SR_DCH) || !(cr(c) & ac97::CR_RPBM)) return;
        const uint32_t nch = c == ac97::CH_PO ? po_channels() : c == ac97::CH_MC ? 1 : 2;
        if (!output(c)) { transfer_in(c, nch); return; }
        Ac97Channel& h = ch[c];
        fill(c);
        if (h.fifo_n < nch) return;
        // S/PDIF PCM to the host while PCM out does not run (and the
        // stream is not AC3: no burst in the last two AC3 frames).
        const bool po_running = !(sr(ac97::CH_PO) & ac97::SR_DCH) && (cr(ac97::CH_PO) & ac97::CR_RPBM);
        const bool spdif_out = c == ac97::CH_SP && !po_running &&
                               (spdif_bursts == 0 || spdif_frames - spdif_last_burst > 2 * 1536);
        const bool to_host = c == ac97::CH_PO || spdif_out;
        if (to_host && (nch != out_channels || (c == ac97::CH_PO) != out_from_po || out_from_tap)) {
            flush_out();
            out_channels = nch;
            out_from_po = c == ac97::CH_PO;
            out_from_tap = false;
        }
        for (uint32_t k = 0; k < nch; ++k) {
            const int16_t s = fifo_pop(h);
            // Six channels: memory in the ICH's order (FL FR RL RR FC LFE),
            // to the sink in WAV/SDL's (FL FR FC LFE RL RR).
            static constexpr uint8_t kIch6[6] = {0, 1, 4, 5, 2, 3};
            if (to_host) {
                out[out_frames * nch + (nch == 6 ? kIch6[k] : k)] = s;
                if (s > 4 || s < -4) out_heard = true;
            }
            if (c == ac97::CH_SP) spdif_word(k, s);
        }
        if (c == ac97::CH_SP) ++spdif_frames;
        if (spdif_out && !spdif_logged_pcm) {
            spdif_logged_pcm = true;
            xlog::print(xlog::Level::info, "[ACI] S/PDIF PCM to the host (PCM out not running)\n");
        }
        if (to_host) {
            out_made = true;
            if (++out_frames >= ac97::SINK_BLOCK_FRAMES) flush_out();
        }
        fill(c);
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
            Host::spdif_ac3();
        }
    }

    // The current buffer is done: status, interrupt, next descriptor.  The
    // last valid buffer done raises LVBCI but does not halt the MCPX's
    // channel: it goes on from descriptor 0, CELV clear (sy_ac97: SR 0004).  DirectSound runs its
    // output channels so ("circular": one 8 KB buffer, CIV = LVI = 0, and
    // LVI never written again; its buffer-completion path only counts),
    // where an ICH would halt (DCH).  Halting is by clearing RPBM.
    void buffer_done(uint32_t c) {
        ++ch[c].buffers;
        uint16_t s = sr(c);
        if (ch[c].bd_ctl & ac97::BD_IOC) s |= ac97::SR_BCIS;
        if (civ(c) == lvi(c)) s |= ac97::SR_LVBCI;
        set_sr(c, s);
        advance_bd(c);
        update_irq();
    }

    // Device tick: sample frames at RATE in device time.
    void device_tick() {
        sample_accum += ac97::RATE;
        while (sample_accum >= Clock::TICK_HZ) {
            sample_accum -= Clock::TICK_HZ;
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
            out_channels = 2;
            out_from_po = false;
            out_from_tap = true;
        }
        out[out_frames * 2] = out[out_frames * 2 + 1] = 0;
        if (++out_frames >= ac97::SINK_BLOCK_FRAMES) flush_out();
    }

    // Host side: hand what is buffered to the sink (end of the run).
    void flush() { flush_out(); }

    // ---- register access (offsets in the MMIO window) -----------------
    uint32_t read(uint32_t off, unsigned size) {
        if (off + size > ac97::MMIO_SIZE) return 0;
        if (off == ac97::GLOB_STA) return glob_sta();
        if (off == ac97::CAS) return 0;                         // semaphore free
        if (off < ac97::NAM_SIZE && off + size > ac97::NAM_SIZE) return read_straddle(off, size);
        uint32_t v = 0;
        memcpy(&v, (off < ac97::NAM_SIZE ? codec.regs : regs) + off, size);  // codec / controller
        return v;
    }
    // A read across the codec's last register: its bytes, then the controller's.
#if defined(_MSC_VER)
    __declspec(noinline)
#else
    [[gnu::noinline, gnu::cold]]
#endif
    uint32_t read_straddle(uint32_t off, unsigned size) {
        const uint32_t n = ac97::NAM_SIZE - off;
        uint32_t v = 0;
        memcpy(&v, codec.regs + off, n);
        memcpy(reinterpret_cast<uint8_t*>(&v) + n, regs + ac97::NAM_SIZE, size - n);
        return v;
    }

    void channel_write(uint32_t c, uint32_t reg, uint8_t b) {
        using namespace ac97;
        switch (reg) {
        case CH_BDBAR: case CH_BDBAR + 1: case CH_BDBAR + 2: case CH_BDBAR + 3:
            regs[base(c) + reg] = reg == CH_BDBAR ? (uint8_t)(b & ~7u) : b;
            break;
        case CH_CIV:
            write_civ(c, b);
            break;
        case CH_LVI:
            lvi(c) = b & (BD_ENTRIES - 1);
            break;
        case CH_PICB:
            write_picb(c, (uint16_t)((picb(c) & 0xFF00) | b));
            break;
        case CH_PICB + 1:
            write_picb(c, (uint16_t)((picb(c) & 0x00FF) | (b << 8)));
            break;
        case CH_SR:          // write 1 to clear the interrupt status bits
            set_sr(c, sr(c) & ~(b & SR_W1C));
            update_irq();
            break;
        case CH_SR + 1:
            break;
        case CH_CR: {
            if (b & CR_RR) {                // reset the channel's registers
                if (c == CH_PO) flush_out();
                reset_channel(c);
                update_irq();
                break;
            }
            const uint8_t old = cr(c);
            cr(c) = b & CR_MASK;
            if (!(old & CR_RPBM) && (b & CR_RPBM)) {
                if (sr(c) & SR_DCH) start(c);
            } else if ((old & CR_RPBM) && !(b & CR_RPBM)) {
                set_sr(c, sr(c) | SR_DCH);   // paused
                if (c == CH_PO) flush_out();
            }
            update_irq();
            break;
        }
        default:             // PIV: read-only
            break;
        }
    }

    void write(uint32_t off, uint32_t val, unsigned size) {
        if (off + size > ac97::MMIO_SIZE) return;
        if (off < ac97::NAM_SIZE) { codec.write(off, val, size); return; }
        // Bus master channels, a byte at a time.
        for (uint32_t c = 0; c < ac97::CHANNELS; ++c) {
            const uint32_t b = base(c);
            if (off + size <= b || off >= b + ac97::CH_REGS) continue;
            for (uint32_t i = 0; i < size; ++i) {
                const uint32_t o = off + i;
                if (o >= b && o < b + ac97::CH_REGS) channel_write(c, o - b, (uint8_t)(val >> (8 * i)));
            }
            return;
        }
        memcpy(regs + off, &val, size);
    }

    // Handlers: the MMIO window, and the I/O views (BAR0: the mixer at
    // MMIO 0x000, BAR1: the bus master block at MMIO 0x100).
    static uint32_t mmio_read(uint32_t pa, unsigned size, void* user) {
        return static_cast<Ac97Controller*>(user)->read(pa & (ac97::MMIO_SIZE - 1), size);
    }
    static void mmio_write(uint32_t pa, uint32_t val, unsigned size, void* user) {
        static_cast<Ac97Controller*>(user)->write(pa & (ac97::MMIO_SIZE - 1), val, size);
    }
    static uint32_t nam_io_read(uint16_t port, unsigned size, void* user) {
        return static_cast<Ac97Controller*>(user)->read(port & (ac97::NAM_IO_SIZE - 1), size);
    }
    static void nam_io_write(uint16_t port, uint32_t val, unsigned size, void* user) {
        static_cast<Ac97Controller*>(user)->write(port & (ac97::NAM_IO_SIZE - 1), val, size);
    }
    static uint32_t nabm_io_read(uint16_t port, unsigned size, void* user) {
        return static_cast<Ac97Controller*>(user)->read(ac97::NABM + (port & (ac97::NABM_IO_SIZE - 1)), size);
    }
    static void nabm_io_write(uint16_t port, uint32_t val, unsigned size, void* user) {
        static_cast<Ac97Controller*>(user)->write(ac97::NABM + (port & (ac97::NABM_IO_SIZE - 1)), val, size);
    }
};

// Save states (doc/design/save-states.md): the ACI's registers, the codec's,
// the channels' descriptors and FIFOs, the interrupt level, sample pacing and
// the S/PDIF burst counts.  Not saved: host links (sink, tap, RAM), the host
// output block being filled (out, out6 and their flags: host audio only) and
// logs.
template<class Ar> void state(Ar& ar, Ac97Channel& c) {
    ar(c.bd_valid, c.bd_addr, c.bd_ctl, c.samples, c.buffers, c.fifo, c.fifo_rd, c.fifo_n);
}
template<class Ar, class Clock, class Host> void state(Ar& ar, Ac97Controller<Clock, Host>& a) {
    ar(a.regs, a.codec.regs, a.irq_level, a.ch, a.sample_accum, a.spdif_bursts, a.spdif_frames, a.spdif_last_burst);
}

} // namespace sound
} // namespace chip
