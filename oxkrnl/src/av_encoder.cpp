// SPDX-License-Identifier: GPL-2.0-or-later
//
// The video encoders on the SMBus: Conexant CX25871 (0x45) and Focus
// FS454 (0x6A).  The register sets follow Cromwell's drivers/video/conexant.c
// (Oliver Schwartz) and focus.c (David Pye), https://github.com/XboxDev/cromwell @ 86f5473:
// the default register tables, the register layout of each field, the HDTV
// register values, the write sequence and the formulas below.  Those files
// name the GNU GPL without a version, so any version applies (GPL-2.0 s. 9);
// see oxkrnl/NOTICE.  Written here: integer arithmetic instead of floating
// point (the kernel leaves the FPU to titles), and the input timing taken
// from the NV2A raster av.cpp programs instead of Cromwell's search for one.
//
// Conexant SD modes: the NV2A sends progressive frames at the field rate
// (two input lines per output line: V_SCALE = 1.0 over a 2:1 ratio), so
// H_CLKI is the raster's total, V_LINESI its line count, and H_CLKO twice
// H_CLKI (1716 / 1728 clocks of 27 MHz per output line).  The input
// blanking (H_BLANKI, V_BLANKI) is the raster's sync plus back porch; the
// output position (H_BLANKO, V_BLANKO), the PLL, the burst, the subcarrier
// and the WSS clock follow Cromwell's formulas for the TV standard.
#include "av.h"

extern "C" NTSTATUS XBOXAPI HalReadSMBusValue(UCHAR address, UCHAR command, BOOLEAN read_word, ULONG* value);
extern "C" NTSTATUS XBOXAPI HalWriteSMBusValue(UCHAR address, UCHAR command, BOOLEAN write_word, ULONG value);

namespace {

typedef unsigned long long U64;

void enc_write(UCHAR address, UCHAR reg, UCHAR value) { HalWriteSMBusValue(address, reg, false, value); }
UCHAR enc_read(UCHAR address, UCHAR reg) {
    ULONG v = 0;
    HalReadSMBusValue((UCHAR)(address | 1), reg, false, &v);
    return (UCHAR)v;
}

// ---- Conexant CX25871 ------------------------------------------------------------
// Registers 0x2E-0xFE, even addresses: index (reg - 0x2E) / 2.
constexpr ULONG CX_REGS = 0x69;
constexpr ULONG cx(ULONG reg) { return reg / 2 - 0x17; }

// Cromwell's default_mode (conexant.c).
const UCHAR cx_default[CX_REGS] = {
    0x00,
    0x00, 0x28, 0x80, 0xE4, 0x00, 0x00, 0x80, 0x80,
    0x80, 0x13, 0xDA, 0x4B, 0x28, 0xA3, 0x9F, 0x25,
    0xA3, 0x9F, 0x25, 0x00, 0x00, 0x00, 0x00, 0x44,
    0xC7, 0x00, 0x00, 0x41, 0x35, 0x03, 0x46, 0x00,
    0x02, 0x00, 0x01, 0x60, 0x88, 0x8a, 0xa6, 0x68,
    0xc1, 0x2e, 0xf2, 0x27, 0x00, 0xb0, 0x0a, 0x0b,
    0x71, 0x5a, 0xe0, 0x36, 0x00, 0x50, 0x72, 0x1c,
    0x0d, 0x24, 0xf0, 0x58, 0x81, 0x49, 0x8c, 0x0c,
    0x8c, 0x79, 0x26, 0x52, 0x00, 0x24, 0x00, 0x00,
    0x00, 0x00, 0x01, 0x9C, 0x9B, 0xC0, 0xC0, 0x19,
    0x00, 0x00, 0x00, 0x00, 0x40, 0x05, 0x57, 0x20,
    0x40, 0x6E, 0x7E, 0xF4, 0x51, 0x0F, 0xF1, 0x05,
    0xD3, 0x78, 0xA2, 0x25, 0x54, 0xA5, 0x00, 0x00};

// The timing of each TV standard (Cromwell's vidstda), in integer units:
// subcarrier in 1/100 Hz, times in picoseconds; total lines per field
// doubled (525 = 2 x 262.5).  The 525-line period is 63.5556 us, 1716
// clocks of 27 MHz (vidstda rounds it to 63.555), so the PLL is 12.0.
struct TvTiming {
    ULONG fsc_chz, burst_start_ps, burst_end_ps, hsync_width_ps, line_ps, image_centre_ps, lines2;
    bool lines525;   // 525-line timing (V_ACTIVEO + 1, V_BLANKO from line 140)
    bool pal_wss;    // WSS clock of the PAL standards
    UCHAR mode;      // register 0xA2: SETUP, VSYNC_DUR, PAL_MD, 625LINE
};
const TvTiming& tv_timing(AvTv tv) {
    static const TvTiming t[] = {
        {357954500, 5300000, 7820000, 4700000, 63555556, 35667000, 525, true, false, 0x0A},    // NTSC-M: SETUP + VSYNC_DUR
        {357954500, 5300000, 7820000, 4700000, 63555556, 35667000, 525, true, false, 0x08},    // NTSC-J: no set-up
        {443361875, 5600000, 7850000, 4700000, 64000000, 36407000, 625, false, true, 0x24},    // PAL-B/D/G/H/I
        {357561188, 5800000, 8320000, 4700000, 63555556, 35667000, 525, true, true, 0x2A},     // PAL-M
        {443361949, 5300000, 7550000, 4700000, 63555556, 36407000, 525, true, true, 0x28},     // PAL-60
    };
    return t[(int)tv];
}

void cx_load(const UCHAR* regs) {
    // Cromwell's sequence: every register with the timing reset (0x6C bit
    // 7) and the outputs (0xC4 bit 0) held off, auto-configuration (0xB8)
    // left alone; then the timing reset, the outputs on, and the output
    // levels.
    for (ULONG reg = 0x2E; reg < 0x100; reg += 2) {
        UCHAR v = regs[cx(reg)];
        if (reg == 0xB8) continue;
        if (reg == 0x6C) v &= 0x7F;
        if (reg == 0xC4) v &= 0xFE;
        enc_write(AV_CONEXANT_ADDRESS, (UCHAR)reg, v);
    }
    enc_write(AV_CONEXANT_ADDRESS, 0x6C, (UCHAR)(0x80 | (enc_read(AV_CONEXANT_ADDRESS, 0x6C) & 0x7F)));
    enc_write(AV_CONEXANT_ADDRESS, 0xC4, (UCHAR)(0x01 | (enc_read(AV_CONEXANT_ADDRESS, 0xC4) & 0xFE)));
    enc_write(AV_CONEXANT_ADDRESS, 0xA8, 0x81);
    enc_write(AV_CONEXANT_ADDRESS, 0xAA, 0x49);
    enc_write(AV_CONEXANT_ADDRESS, 0xAC, 0x8C);
}

void cx_set(UCHAR* regs, ULONG reg, ULONG value) { regs[cx(reg)] = (UCHAR)value; }
void cx_bits(UCHAR* regs, ULONG reg, UCHAR mask, ULONG value) {
    regs[cx(reg)] = (UCHAR)((regs[cx(reg)] & ~mask) | (value & mask));
}

void conexant_sd(const AvMode& m) {
    const TvTiming& t = tv_timing(m.tv);
    const AvRaster& r = m.r;
    const ULONG xres = r.hactive, yres = r.vactive;
    const ULONG h_clki = r.htotal(), v_linesi = r.vtotal();
    const ULONG h_clko = (2 * v_linesi * h_clki + t.lines2 / 2) / t.lines2;
    const ULONG v_activeo = (yres * t.lines2 + 2 * (v_linesi - 1)) / (2 * v_linesi);
    const ULONG h_blanki = r.hsync + r.hback, v_blanki = r.vsync + r.vback;
    const ULONG h_blanko = 2 * (ULONG)(((U64)t.image_centre_ps * h_clko + t.line_ps) / (2ull * t.line_ps)) - xres + 15;
    const ULONG v_blanko = t.lines525 ? (281 - v_activeo) / 2 : (335 - v_activeo) / 2;
    const ULONG vscale = (2 * v_linesi * 4096 + t.lines2 / 2) / t.lines2 - 4096;

    UCHAR regs[CX_REGS];
    memcpy(regs, cx_default, sizeof regs);
    cx_set(regs, 0x32, 0x28);                                       // DRVS = 1, IN_MODE[3] = 1
    cx_bits(regs, 0x8E, 0x07, h_clki >> 8); cx_set(regs, 0x8A, h_clki);              // H_CLKI
    cx_bits(regs, 0x86, 0x0F, h_clko >> 8); cx_set(regs, 0x76, h_clko);              // H_CLKO
    cx_bits(regs, 0x38, 0x02, v_linesi >> 9); cx_bits(regs, 0x96, 0x03, v_linesi >> 8);
    cx_set(regs, 0x90, v_linesi);                                                    // V_LINESI
    const ULONG activeo = v_activeo + (t.lines525 ? 1 : 2);
    cx_bits(regs, 0x86, 0x80, activeo >> 1); cx_set(regs, 0x84, activeo);            // V_ACTIVEO
    cx_bits(regs, 0x86, 0x70, (xres + 5) >> 4); cx_set(regs, 0x78, xres + 5);        // H_ACTIVE
    cx_bits(regs, 0x96, 0x0C, yres >> 6); cx_set(regs, 0x94, yres);                  // V_ACTIVEI
    cx_bits(regs, 0x38, 0x01, h_blanki >> 9); cx_bits(regs, 0x8E, 0x08, h_blanki >> 5);
    cx_set(regs, 0x8C, h_blanki);                                                    // H_BLANKI
    cx_bits(regs, 0x9A, 0xC0, h_blanko >> 2); cx_set(regs, 0x80, h_blanko);          // H_BLANKO
    cx_bits(regs, 0x9A, 0x3F, vscale >> 8); cx_set(regs, 0x98, vscale);              // V_SCALE
    cx_set(regs, 0x82, v_blanko);                                                    // V_BLANKO
    cx_set(regs, 0x92, v_blanki);                                                    // V_BLANKI

    // PLL: 6 x H_CLKO per line time over the 13.5 MHz crystal, 16.16
    // fixed point; then the frequency it gives.
    const U64 num = 12ull * h_clko * 65536ull * 1000000ull, den = (U64)t.line_ps * 27;
    const ULONG ratio = (ULONG)((num + den / 2) / den);
    cx_bits(regs, 0xA0, 0x3F, ratio >> 16);
    cx_set(regs, 0x9E, ratio >> 8);
    cx_set(regs, 0x9C, ratio);
    const U64 f = ((U64)ratio * 2250000ull + 32768) / 65536;        // Hz
    cx_bits(regs, 0x38, 0x20, 0);                                   // 1:1 clocking (no 3:2)
    ULONG v = (ULONG)((t.burst_start_ps * f + 500000000000ull) / 1000000000000ull);
    cx_bits(regs, 0x38, 0x04, v >> 6); cx_set(regs, 0x7C, v);                        // burst start
    v = (ULONG)((t.burst_end_ps * f + 500000000000ull) / 1000000000000ull);
    if (v < 128) v = 128;
    cx_bits(regs, 0x38, 0x08, (v - 128) >> 5); cx_set(regs, 0x7E, v - 128);          // burst end (+128 in hardware)
    cx_set(regs, 0x7A, (ULONG)((t.hsync_width_ps * f + 500000000000ull) / 1000000000000ull));   // HSYNC width

    // Subcarrier increment: 2^32 x Fsc x line time / H_CLKO.  2^32 / 10^14
    // (1/100 Hz times ps) = 2^18 / 5^14.
    const U64 q = (U64)t.fsc_chz * t.line_ps / h_clko;
    const ULONG inc = (ULONG)((q * 262144ull + 3051757812ull) / 6103515625ull);
    cx_set(regs, 0xAE, inc); cx_set(regs, 0xB0, inc >> 8); cx_set(regs, 0xB2, inc >> 16); cx_set(regs, 0xB4, inc >> 24);
    // WSS clock increment.
    const ULONG wss = (ULONG)((1048576ull * 1000000000000ull + (t.pal_wss ? 200000ull : 2234000ull) * f / 2) /
                              ((t.pal_wss ? 200000ull : 2234000ull) * f));
    cx_set(regs, 0x66, wss); cx_set(regs, 0x68, wss >> 8); cx_set(regs, 0x6A, (wss >> 16) & 0x0F);
    cx_set(regs, 0xA2, (regs[cx(0xA2)] & 0x41) | t.mode);
    cx_set(regs, 0xC6, 0x98);                                       // IN_MODE = 24-bit RGB multiplexed
    switch (m.pack) {
    case AV_PACK_SCART:
        cx_set(regs, 0x6C, 0x4E);   // FLD_MODE = 10, EACTIVE, EN_SCART, EN_REG_RD
        cx_set(regs, 0x5A, 0xFF);   // Y_OFF
        cx_set(regs, 0xA4, 0xE7);   // SYNC_AMP
        cx_set(regs, 0xA6, 0x77);   // BST_AMP
        cx_set(regs, 0xBA, 0x20);   // SLAVER, all DACs on
        cx_set(regs, 0xCE, 0xE1);   // OUT_MUXA-D
        cx_set(regs, 0xD6, 0x0C);   // OUT_MODE = RGB / SCART / HDTV
        break;
    case AV_PACK_HDTV:              // 480i on component (ours: the SCART outputs as Y/Pr/Pb)
        cx_bits(regs, 0x2E, 0x40, 0x40);   // RGB2YPRPB
        cx_set(regs, 0x6C, 0x46);
        cx_set(regs, 0xA4, 0xE7);
        cx_set(regs, 0xA6, 0x77);
        cx_set(regs, 0xBA, 0x20);
        cx_set(regs, 0xCE, 0xE1);
        cx_set(regs, 0xD6, 0x0C);
        break;
    default:                        // composite, S-video, RF
        cx_bits(regs, 0x2E, 0x40, 0x40);   // RGB2YPRPB
        cx_set(regs, 0x6C, 0x46);   // FLD_MODE = 10, EACTIVE, EN_REG_RD
        cx_set(regs, 0x5A, 0x00);   // Y_OFF
        cx_set(regs, 0xA4, 0xE5);   // SYNC_AMP
        cx_set(regs, 0xA6, 0x74);   // BST_AMP
        cx_set(regs, 0xBA, 0x24);   // SLAVER, DACDISC
        cx_set(regs, 0xCE, 0x19);   // OUT_MUXA-D
        cx_set(regs, 0xD6, 0x00);   // OUT_MODE = CVBS
        break;
    }
    cx_load(regs);
}

// HDTV (480p, 720p, 1080i) and VGA: the NV2A's raster passes through;
// the PLL makes its pixel clock (PLL_INT = clock x 6 / 13.5 MHz).
void conexant_hd(const AvMode& m) {
    UCHAR regs[CX_REGS] = {};
    ULONG pll_int = (m.r.clock_khz * 6 + 6750) / 13500;
    if (pll_int > 36) pll_int = 36;   // 81 MHz, just above the limit
    if (pll_int == 0) pll_int = 1;
    if (m.pack == AV_PACK_VGA) {
        cx_set(regs, 0x2E, 0xAD);     // HDTV_EN, sync on green, RASTER_SEL = 01
        cx_set(regs, 0x32, 0x48);     // DRVS = 2, IN_MODE[3]
        cx_set(regs, 0x3C, 0x80); cx_set(regs, 0x3E, 0x80); cx_set(regs, 0x40, 0x80);   // MCOMPY/U/V
    } else {
        switch (m.kind) {
        case AvKind::P720:
            cx_set(regs, 0x2E, 0xEA); cx_set(regs, 0x32, 0x49); cx_set(regs, 0x3E, 0x45); cx_set(regs, 0x40, 0x51);
            break;
        case AvKind::I1080:
            cx_set(regs, 0x2E, 0xEB); cx_set(regs, 0x32, 0x49); cx_set(regs, 0x3E, 0x48); cx_set(regs, 0x40, 0x5B);
            break;
        default:   // 480p
            cx_set(regs, 0x2E, 0xED); cx_set(regs, 0x32, 0x48); cx_set(regs, 0x3E, 0x45); cx_set(regs, 0x40, 0x51);
            break;
        }
        cx_set(regs, 0x3C, 0x80);     // MCOMPY
    }
    cx_set(regs, 0xA0, pll_int);      // PLL_INT
    cx_set(regs, 0xC6, 0x98);         // IN_MODE = 24-bit RGB multiplexed
    cx_set(regs, 0x6C, 0x46);         // FLD_MODE = 10, EACTIVE, EN_REG_RD
    cx_set(regs, 0x9C, 0x00); cx_set(regs, 0x9E, 0x00);   // PLL_FRACT
    cx_set(regs, 0xBA, 0x28);         // SLAVER, DACDISD
    cx_set(regs, 0xCE, 0xE1);         // OUT_MUXA-D
    cx_set(regs, 0xD6, 0x0C);         // OUT_MODE = RGB / SCART / HDTV
    cx_load(regs);
}

// ---- Focus FS454 -------------------------------------------------------------------
constexpr ULONG FOCUS_REGS = 0xC4;

// Cromwell's focus_defaults (focus.c).
const UCHAR focus_default[FOCUS_REGS] = {
    0x00, 0x00, 0x00, 0x00, 0x80, 0x02, 0xaa, 0x0a, 0x00, 0x10, 0x00, 0x00, 0x03, 0x21, 0x15, 0x04,
    0x00, 0xe9, 0x07, 0x00, 0x80, 0xf5, 0x20, 0x00, 0xef, 0x21, 0x1f, 0x00, 0x03, 0x03, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x0c, 0x01, 0x00, 0x00, 0x00, 0x00, 0x08, 0x11,
    0x00, 0x0f, 0x05, 0xfe, 0x0b, 0x80, 0x00, 0x00, 0xa4, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x2a, 0x09, 0x8a, 0xcb, 0x00, 0x00, 0x8d, 0x00, 0x7c, 0x3c, 0x9a, 0x2f, 0x21, 0x01, 0x3f, 0x00,
    0x3e, 0x03, 0x17, 0x21, 0x1b, 0x1b, 0x24, 0x9c, 0x01, 0x3e, 0x0f, 0x0f, 0x60, 0x05, 0xc8, 0x00,
    0x9d, 0x04, 0x9d, 0x01, 0x02, 0x00, 0x0a, 0x05, 0x00, 0x1a, 0xff, 0x03, 0x1e, 0x0f, 0x78, 0x00,
    0x00, 0xb1, 0x04, 0x15, 0x49, 0x10, 0x00, 0xa3, 0xc8, 0x15, 0x05, 0x15, 0x3e, 0x03, 0x00, 0x20,
    0x57, 0x2f, 0x07, 0x00, 0x00, 0x08, 0x00, 0x00, 0x08, 0x16, 0x16, 0x9c, 0x03, 0x00, 0x00, 0x00,
    0x00, 0x00, 0xc4, 0x48, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0xe4, 0x00,
    0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0xFF, 0x00, 0x00, 0x00,
    0x00, 0x00, 0xd7, 0x05, 0x00, 0x00, 0xf0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0xee, 0x00};

void focus_load(const UCHAR* regs) {
    for (ULONG reg = 0; reg < FOCUS_REGS; ++reg) enc_write(AV_FOCUS_ADDRESS, (UCHAR)reg, regs[reg]);
    // The output on.
    enc_write(AV_FOCUS_ADDRESS, 0x0C, (UCHAR)(enc_read(AV_FOCUS_ADDRESS, 0x0C) & ~0x01));
    enc_write(AV_FOCUS_ADDRESS, 0x0D, enc_read(AV_FOCUS_ADDRESS, 0x0D));
}

void put32(UCHAR* p, ULONG v) { p[0] = (UCHAR)v; p[1] = (UCHAR)(v >> 8); p[2] = (UCHAR)(v >> 16); p[3] = (UCHAR)(v >> 24); }

// The NCO and PLL that make `dotclock` from the 27 MHz reference: NCO =
// 27 MHz x ncon / ncod, PLL input = NCO / N (100 kHz - 1 MHz), PLL output
// = input x M (100 - 300 MHz), pixel clock = output / P.  Cromwell
// searches M too; here M follows from N.
bool focus_pll(UCHAR* regs, ULONG vga_htotal, ULONG vga_vtotal, ULONG tv_htotal, ULONG tv_vtotal, ULONG dotclock) {
    const ULONG ncon = vga_htotal * vga_vtotal;
    for (ULONG p = 4; p < 6; ++p) {
        const ULONG ncod = tv_htotal * tv_vtotal * p;
        const ULONG nco = (ULONG)(27000000ull * ncon / ncod);
        for (ULONG n = 2; n < 270; ++n) {
            const ULONG in = nco / n;
            if (in < 100000 || in > 1000000) continue;
            const ULONG mm = (ULONG)(((U64)dotclock * p + in / 2) / in);
            for (ULONG m = mm ? mm - 1 : 0; m <= mm + 1; ++m) {
                const U64 out = (U64)in * m;
                if (m < 2 || m >= 3000 || out < 100000000ull || out > 300000000ull) continue;
                const ULONG clk = (ULONG)(out / p);
                if (clk == dotclock || clk + 1 == dotclock || clk - 1 == dotclock) {
                    put32(regs + 0x10, ncon);
                    put32(regs + 0x14, ncod);
                    regs[0x18] = (UCHAR)(m - 17); regs[0x19] = (UCHAR)((m - 17) >> 8);
                    regs[0x1A] = (UCHAR)(n - 1); regs[0x1B] = (UCHAR)((n - 1) >> 8);
                    regs[0x1C] = regs[0x1D] = (UCHAR)(p - 1);
                    return true;
                }
            }
        }
    }
    return false;
}

void focus_sd(const AvMode& m) {
    UCHAR regs[FOCUS_REGS];
    memcpy(regs, focus_default, sizeof regs);
    const AvRaster& r = m.r;
    const bool lines525 = m.tv != AvTv::PAL_I;   // the 525-line standards take Cromwell's NTSC set
    ULONG tv_vtotal = 625, tv_hactive = 702, tv_htotal = 864;
    if (lines525) {
        tv_vtotal = 525; tv_hactive = 710; tv_htotal = 858;
        regs[0x0D] &= ~0x01;
        static const UCHAR ntsc[][2] = {{0x40, 0x21}, {0x41, 0xF0}, {0x42, 0x7C}, {0x43, 0x1F}, {0x49, 0x44},
                                        {0x4A, 0x76}, {0x4B, 0x3B}, {0x4C, 0x00}, {0x60, 0x89}, {0x62, 0x89},
                                        {0x69, 0x16}, {0x6C, 0x20}, {0x74, 0x04}, {0x75, 0x10}, {0x80, 0x67},
                                        {0x81, 0x21}, {0x82, 0x0C}, {0x83, 0x18}, {0x86, 0x18}, {0x89, 0x13},
                                        {0x8A, 0x13}};
        for (const auto& e : ntsc) regs[e[0]] = e[1];
    }
    regs[0x92] = (UCHAR)((regs[0x92] & ~0x04) | 0x01);   // RGB input
    regs[0x93] &= ~0x40;
    regs[0xA2] = 0x4D; regs[0xA4] = 0x96; regs[0xA6] = 0x1D;   // colour scaling
    regs[0xA8] = 0xA0; regs[0xAA] = 0xDB; regs[0xAC] = 0x7E;
    if (m.pack == AV_PACK_SVIDEO) {
        regs[0x47] |= 0x04;   // COMP_YUV
        regs[0x92] &= ~0x01;  // VID_MODE = S-video
    }
    // The input is the raster av.cpp programs: as many lines as the TV's,
    // so no vertical scaling (Cromwell's upscaling branch with a factor of
    // one); the width scales to the TV's active pixels.
    const ULONG xres = r.hactive, vga_htotal = r.htotal(), vga_vtotal = r.vtotal();
    regs[0x04] = (UCHAR)(xres + 64);
    regs[0x05] = (UCHAR)((xres + 64) >> 8);
    ULONG vsc = 0;
    if (tv_vtotal >= vga_vtotal) {
        vsc = (ULONG)(((U64)tv_vtotal << 16) / vga_vtotal - 65536);
        regs[0x38] = 0x82;   // FIFO latency for upscaling
    } else {
        vsc = (ULONG)(((U64)tv_vtotal << 16) / vga_vtotal);
    }
    regs[0x06] = (UCHAR)vsc;
    regs[0x07] = (UCHAR)(vsc >> 8);
    const LONG hsc = (LONG)(128 * ((LONG)tv_hactive - (LONG)xres)) / (LONG)xres;
    if ((LONG)tv_hactive > (LONG)xres) {
        regs[0x08] = 0;
        regs[0x09] = (UCHAR)hsc;
    } else {
        regs[0x08] = (UCHAR)(256 + hsc);
        regs[0x09] = 0;
    }
    // Pixel clock: the raster at 59.94 (60000/1001) or 50 frames a second.
    const ULONG dotclock = lines525 ? (ULONG)((U64)vga_htotal * vga_vtotal * 60000 / 1001) : vga_htotal * vga_vtotal * 50;
    focus_pll(regs, vga_htotal, vga_vtotal, tv_htotal, tv_vtotal, dotclock);
    focus_load(regs);
}

void focus_hd(const AvMode& m) {
    UCHAR regs[FOCUS_REGS];
    memcpy(regs, focus_default, sizeof regs);
    regs[0x0A] |= 0x10;   // bridge bypass
    regs[0xA1] = 0x04;    // HDTV clock on, SDTV clock off
    regs[0xB8] = 0xBE;    // HDTV horizontal start
    regs[0x92] = 0x1A;    // HDTV, progressive, YUV matrix on
    regs[0x93] &= ~0x40;
    for (ULONG i = 0x10; i < 0x18; ++i) regs[i] = 0;   // PLL: NCO off
    static const UCHAR p480[] = {0xD7, 0x03, 0x7C, 0x00, 0x07, 0x07,        // 0x18-0x1D PLL
                                 0x3F, 0x2D, 0x3B, 0x00, 0x1B, 0x03,        // 0x94-0x99 porches, sync, luma
                                 0x4D, 0x96, 0x1D, 0x58, 0x8A, 0x4A};       // 0xA2-0xAC colour scaling
    static const UCHAR p720[] = {0x3B, 0x04, 0xC7, 0x00, 0x01, 0x01,
                                 0x28, 0x46, 0xDC, 0x00, 0x2C, 0x06,
                                 0x36, 0xB7, 0x13, 0x58, 0x8A, 0x4A};
    static const UCHAR i1080[] = {0x3B, 0x04, 0xC7, 0x00, 0x01, 0x01,
                                  0x2C, 0x2C, 0x58, 0x00, 0x6C, 0x08,
                                  0x36, 0xB7, 0x13, 0x58, 0x8A, 0x4A};
    const UCHAR* v = m.kind == AvKind::P720 ? p720 : m.kind == AvKind::I1080 ? i1080 : p480;
    for (ULONG i = 0; i < 6; ++i) regs[0x18 + i] = v[i];
    for (ULONG i = 0; i < 6; ++i) regs[0x94 + i] = v[6 + i];
    for (ULONG i = 0; i < 6; ++i) regs[0xA2 + 2 * i] = v[12 + i];
    if (m.kind == AvKind::P720) regs[0x93] |= 0x01;    // HSYNC inverted: centres the picture
    if (m.kind == AvKind::I1080) regs[0x92] |= 0x80;   // interlaced
    focus_load(regs);
}

}  // namespace

// ---- Widescreen signalling --------------------------------------------------------
// The Conexant inserts WSS data (CX25870/871 datasheet, Conexant 100381B,
// section 1.3.35 and the register map): WSDAT[20:1] in registers 0x60
// bits 3:0, 0x62 and 0x64; EWSSF1 (0x60 bit 6) enables it on line 20
// (525 lines) or 23 (625), EWSSF2 (bit 7) on line 283 (525 only).  The
// WSS clock (WSSINC, 0x66-0x6A) is set with the mode.  The payload:
//  - 625 lines (ETS 300 294 / ITU-R BT.1119): 14 bits, b0 first; the aspect
//    group b0-b3 with its odd parity bit is 0001 for 4:3 full format and
//    1110 for 16:9 anamorphic; the other groups 0.  The chip ignores
//    WSDAT[20:15] there.
//  - 525 lines (EIAJ CPR-1204 / IEC 61880): 20 bits, bit 1 first; bit 1 is
//    the aspect (1 = 16:9 anamorphic), bit 2 letterbox (0), bits 3-14 0, and
//    bits 15-20 a CRC the chip leaves to the caller: G(x) = x^6 + x + 1,
//    preset to all ones, over bits 1-14.
// WSDAT[n] holds payload bit n (b(n-1) for 625 lines), the first sent in
// WSDAT[1].
//
// The Focus has the same 20-bit payload in WSS_DATAF1 (0x83-0x85) and
// WSS_DATAF0 (0x86-0x88): the FS453/4 hardware reference (Focus
// Enhancements, version 3.0, January 2005, table 5) lists WSS_CONFIG,
// WSS_CLK, the two data fields, the line numbers and the level at
// 0x80-0x8B, the offsets of the FS450's registers whose bits its datasheet
// describes (FS450/FS451 preliminary product description, version 1.2,
// June 2000, sections 6.2.37-39): data bits 19-12 in the first register,
// 11-4 in the second, 3-0 in the low nibble of the third; WSS_CONFIG bit 6
// enables field 1, bit 5 field 0, bit 4 selects ITU-R BT.1119 (625 lines)
// over CPR-1204.  Cromwell's sets (focus.c) already enable it with clock,
// lines and level for the standard, and their data are this payload for
// 4:3 (0x00008 for 625 lines, 0x18000 for 525), which confirms the bit
// order; only the data change with the aspect.  The Xcalibur gets no WSS
// (no published register set).

namespace {

bool g_wss_lines525 = true;   // the current SD mode's lines (WSS is SD only)
bool g_wss_sd = false;
bool g_wss_wide = false;

ULONG wss_payload(bool lines525, bool wide) {
    if (!lines525) return wide ? 0x7 : 0x8;   // b0..b2 or b3
    ULONG bits = wide ? 0x1 : 0x0;            // bit 1 (LSB) = 16:9
    ULONG crc = 0x3F;
    for (ULONG i = 0; i < 14; ++i) {
        const ULONG feedback = ((crc >> 5) ^ (bits >> i)) & 1;
        crc = (crc << 1) & 0x3F;
        if (feedback) crc ^= 0x03;            // x + 1
    }
    for (ULONG i = 0; i < 6; ++i)             // the CRC, its high bit first, in bits 15-20
        if (crc & (0x20 >> i)) bits |= 1u << (14 + i);
    return bits;
}

void focus_wss() {
    if (!g_wss_sd) return;
    const ULONG data = wss_payload(g_wss_lines525, g_wss_wide);
    for (UCHAR reg = 0x83; reg <= 0x86; reg += 3) {   // fields 1 and 0
        enc_write(AV_FOCUS_ADDRESS, reg, (UCHAR)(data >> 12));
        enc_write(AV_FOCUS_ADDRESS, (UCHAR)(reg + 1), (UCHAR)(data >> 4));
        enc_write(AV_FOCUS_ADDRESS, (UCHAR)(reg + 2), (UCHAR)(data & 0x0F));
    }
}

void conexant_wss() {
    const bool on = g_wss_sd && g_wss_wide;
    const ULONG data = on ? wss_payload(g_wss_lines525, true) : 0;
    UCHAR r60 = (UCHAR)(enc_read(AV_CONEXANT_ADDRESS, 0x60) & 0x30);   // keep the reserved bits
    if (on) r60 |= (UCHAR)(0x40 | (g_wss_lines525 ? 0x80 : 0));      // EWSSF1, EWSSF2 for 525 lines
    r60 |= (UCHAR)(data & 0x0F);
    enc_write(AV_CONEXANT_ADDRESS, 0x62, (UCHAR)(data >> 4));
    enc_write(AV_CONEXANT_ADDRESS, 0x64, (UCHAR)(data >> 12));
    enc_write(AV_CONEXANT_ADDRESS, 0x60, r60);
}

}  // namespace

void xk_av_encoder_set_widescreen(AvEncoder encoder, bool wide) {
    g_wss_wide = wide;
    if (encoder == AvEncoder::Conexant) conexant_wss();
    else if (encoder == AvEncoder::Focus) focus_wss();
}

void xk_av_encoder_set_mode(AvEncoder encoder, const AvMode& mode) {
    const bool sd = mode.kind == AvKind::I480 || mode.kind == AvKind::I576;
    g_wss_sd = sd && mode.pack != AV_PACK_VGA;
    g_wss_lines525 = mode.tv != AvTv::PAL_I;
    switch (encoder) {
    case AvEncoder::Conexant:
        if (sd && mode.pack != AV_PACK_VGA) conexant_sd(mode);
        else conexant_hd(mode);
        conexant_wss();   // the mode set cleared it
        break;
    case AvEncoder::Focus:
        if (mode.pack == AV_PACK_VGA) break;   // no VGA set-up for the Focus (none in Cromwell either)
        if (sd) focus_sd(mode);
        else focus_hd(mode);
        focus_wss();
        break;
    default:
        break;   // Xcalibur: not programmed (no reference set-up)
    }
}
