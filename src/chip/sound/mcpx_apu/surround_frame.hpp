#pragma once
// surround_frame.hpp — the GP's six output rings of one frame, as the APU's
// frame job collects them (see surround_tap.hpp for what the host does
// with them).
#include <cstdint>
#include <cstring>

namespace chip::inline sound {

namespace surround {
static constexpr uint32_t CHANNELS = 6;
static constexpr uint32_t FRAME = 32;                 // samples per GP frame
static constexpr uint32_t MIXBUF_X = 0x1400;          // GP mix buffer, bin 0
static constexpr uint32_t ALL_BINS = (1u << CHANNELS) - 1;
} // namespace surround

// The six channels of one GP frame, as the frame job collects them (APU
// thread): which bins arrived, their 24-bit samples.
struct SurroundFrame {
    uint32_t bins = 0;
    int32_t  s[surround::CHANNELS][surround::FRAME] = {};

    // A GP DMA to guest memory (circular scratch, buf_id 0xE): one of the
    // six bins if it is a 32-word, 24-bit transfer from X:$1400 + 32 * bin.
    void dma(uint32_t buf_id, uint32_t dsp_addr, uint32_t item_size, const uint8_t* buf, uint32_t len) {
        using namespace surround;
        if (buf_id != 0xE || item_size != 4 || len != FRAME * 4) return;
        if (dsp_addr < MIXBUF_X || dsp_addr >= MIXBUF_X + CHANNELS * FRAME || (dsp_addr - MIXBUF_X) % FRAME) return;
        const uint32_t bin = (dsp_addr - MIXBUF_X) / FRAME;
        for (uint32_t i = 0; i < FRAME; ++i) {
            uint32_t u;
            memcpy(&u, buf + i * 4, 4);
            s[bin][i] = (int32_t)(u << 8) >> 8;
        }
        bins |= 1u << bin;
    }
};

// Save states: a frame job's GP rings (ApuFrameJob).
template<class Ar> void state(Ar& ar, SurroundFrame& f) { ar(f.bins, f.s); }

} // namespace chip::sound
