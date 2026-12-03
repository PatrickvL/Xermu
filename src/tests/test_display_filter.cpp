// test_display_filter.cpp — the guest's flicker / soft display filter from
// the video encoder's registers (gpu/guest_display_filter.hpp): D3D's
// SetFlickerFilter / SetSoftDisplayFilter levels, sent as
// AvSendTVEncoderOption options 11 / 14 through the HLE kernel
// (hle_av_encoder_option), decode back to the levels set; register values as
// nboxkrnl writes them.
#include "xbox/xbox.hpp"
#include "xbox/hle/hle_kernel.hpp"
#include "gpu/guest_display_filter.hpp"

#include <cstdio>

using namespace xbe;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

int main() {
    xbox::SmbusState s;
    s.video_encoder = xbox::VideoEncoder::Conexant;

    // Power-on registers (0): standard filter on at F_SEL 0, no adaptive filter.
    xbox::GuestDisplayFilter f = xbox::decode_conexant_display_filter(s.encoder_regs);
    CHECK(f.valid && f.flicker_level == 4 && f.chip_level == 5 && !f.adaptive && !f.luma_lpf);

    // Each D3D level round-trips; level 5 alone sets ADPT_FF.
    const uint8_t sely[6] = {0, 1, 2, 3, 0, 0};
    for (uint32_t level = 0; level <= 5; ++level) {
        hle_av_encoder_option(&s, 11, level);
        f = xbox::decode_conexant_display_filter(s.encoder_regs);
        CHECK(f.flicker_level == level);
        CHECK(f.adaptive == (level == 5) || level == 0);
        if (level != 0) {
            CHECK(f.f_sely == sely[level] && f.f_selc == sely[level]);
            CHECK(s.encoder_regs[0xC8] == uint8_t(sely[level] | (sely[level] << 3)));
        }
    }
    // Level 0 sets DIS_FFILT and keeps the other fields (nboxkrnl: | 0x40).
    hle_av_encoder_option(&s, 11, 2);
    hle_av_encoder_option(&s, 11, 0);
    CHECK(s.encoder_regs[0xC8] == (0x40 | 2 | (2 << 3)));
    CHECK(xbox::decode_conexant_display_filter(s.encoder_regs).flicker_level == 0);
    // DIS_YLPF (0xC8 bit 7) survives a level change.
    s.encoder_regs[0xC8] = 0x80;
    hle_av_encoder_option(&s, 11, 3);
    CHECK(s.encoder_regs[0xC8] == (0x80 | 3 | (3 << 3)));

    // Soft display filter: YLPF = LPF1 on, bypass off; the low nibble stays, CLPF clears.
    s.encoder_regs[0x96] = 0xC5;
    hle_av_encoder_option(&s, 14, 1);
    CHECK(s.encoder_regs[0x96] == 0x15);
    CHECK(xbox::decode_conexant_display_filter(s.encoder_regs).luma_lpf);
    hle_av_encoder_option(&s, 14, 0);
    CHECK(s.encoder_regs[0x96] == 0x05);
    CHECK(!xbox::decode_conexant_display_filter(s.encoder_regs).luma_lpf);

    // F_SELY values no kernel writes are reported as unknown.
    s.encoder_regs[0xC8] = 0x06;
    f = xbox::decode_conexant_display_filter(s.encoder_regs);
    CHECK(f.unknown_sel && f.flicker_level == 0);

    // Other encoders: the HLE writes nothing.
    xbox::SmbusState focus;
    focus.video_encoder = xbox::VideoEncoder::Focus;
    hle_av_encoder_option(&focus, 11, 3);
    CHECK(focus.encoder_regs[0xC8] == 0);

    if (g_failures) { printf("display_filter: %d failure(s)\n", g_failures); return 1; }
    printf("display_filter: all checks passed\n");
    return 0;
}
