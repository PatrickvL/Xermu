// test_nv2a_texdecode — conformance of the NV2A texel decode
// (src/gpu/shaders/nv2a_texdecode.glsl), the one source of the draw fragment
// shader's texel(), the texture cache's decode pass and the cache's host
// layout.  The GLSL is compiled here as C++, the same text the shaders
// compile (nv2a_texdecode_cpp.hpp, on the GLSL prelude nv2a_glsl_cpp.hpp),
// and its results are checked bit for bit against reference values computed
// here independently (double precision, rounded once):
//   - every colour format over every 8 / 16-bit word and a sample of 32-bit
//     ones, P8 through a palette: each channel some byte / 255, IEEE;
//   - DXT1 / DXT3 / DXT5: every texel of corner-case and random blocks, the
//     interpolants rounded to 8 bits;
//   - 4:2:2 YUV: random and extreme pixel pairs, read raw (Y, Cb, Cr).
// And the layout: swizzle, level sizes, borders, cube face strides on
// hand-computed cases.  The conversions are integer-only (nv_u8), so the
// shader computes the same bits; shader-side add, multiply and uint -> float
// are correctly rounded in Vulkan.
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <random>
#include <vector>

#include "gpu/nv2a_texdecode_cpp.hpp"

using namespace systems::xbox::glsl;
using NvTex = TexDecode::NvTex;

static std::vector<uint> g_ram(1u << 16);   // 256 KB of test RAM (dwords)
static uint ram_read32(uint a) { return g_ram[(a >> 2) & (uint(g_ram.size()) - 1u)]; }
static TexDecode g_d;                        // the decode under test, over g_ram

static long g_bad = 0, g_tests = 0;
static void check_bits(const char* what, uint a, uint b, uint x, uint y) {
    ++g_tests;
    if (x != y) {
        if (g_bad < 30) std::printf("FAIL %s (%08X, %08X): %08X vs %08X\n", what, a, b, x, y);
        ++g_bad;
    }
}
static void check4(const char* what, uint a, uint b, vec4 x, vec4 y) {
    check_bits(what, a, b, floatBitsToUint(x.x), floatBitsToUint(y.x));
    check_bits(what, a, b, floatBitsToUint(x.y), floatBitsToUint(y.y));
    check_bits(what, a, b, floatBitsToUint(x.z), floatBitsToUint(y.z));
    check_bits(what, a, b, floatBitsToUint(x.w), floatBitsToUint(y.w));
}
static float ref_u8(uint v) { return float(double(v) / 255.0); }
static vec4 ref_rgba(uint r, uint g, uint b, uint a) { return vec4(ref_u8(r), ref_u8(g), ref_u8(b), ref_u8(a)); }

// The DXT texels, independently: bit-replicated 8-bit endpoints, the
// interpolants and DXT5 alphas rounded to 8 bits.
static vec4 ref_dxt(uint cf, uint addr, uint x, uint y) {
    auto r16 = [](uint a) { return (ram_read32(a) >> ((a & 2u) * 8u)) & 0xFFFFu; };
    auto r8 = [](uint a) { return (ram_read32(a) >> ((a & 3u) * 8u)) & 0xFFu; };
    uint ca = cf == 0x0Cu ? addr : addr + 8u;
    uint c0 = r16(ca), c1 = r16(ca + 2u), idx = (ram_read32(ca + 4u) >> (2u * (y * 4u + x))) & 3u;
    auto e5 = [](uint v) { return (v << 3) | (v >> 2); };
    auto e6 = [](uint v) { return (v << 2) | (v >> 4); };
    uint a[3] = {e5(c0 >> 11), e6((c0 >> 5) & 63u), e5(c0 & 31u)};
    uint b[3] = {e5(c1 >> 11), e6((c1 >> 5) & 63u), e5(c1 & 31u)};
    uint c[4] = {0, 0, 0, 255};
    const bool four = cf != 0x0Cu || c0 > c1;
    for (int i = 0; i < 3; ++i) {
        double v = idx == 0 ? a[i] : idx == 1 ? b[i] : four ? (idx == 2 ? (2.0 * a[i] + b[i]) / 3 : (a[i] + 2.0 * b[i]) / 3)
                                                            : idx == 2 ? (a[i] + b[i]) / 2.0 : 0.0;
        c[i] = uint(std::floor(v + 0.5));          // round half up
        if (cf == 0x0Cu && (four || idx != 3u)) {    // DXT1: dithered by a 4x4 texel pattern
            static const int pat[2][16] = {{3, 7, 4, 0, 5, 1, 6, 2, 0, 4, 7, 3, 2, 6, 1, 5},
                                           {0, 2, 3, 1, 3, 1, 2, 0, 2, 0, 1, 3, 1, 3, 0, 2}};
            const int s = i == 1 ? 4 : 8, p = pat[i == 1][(i == 2 ? 3u - y : y) * 4u + x];
            int m = int(std::floor(v + s / 2.0 - 0.5));
            m -= ((m - p) % s + s) % s;
            c[i] = m < (i == 1 ? 5 : 11) ? 0u : m > (i == 1 ? 252 : 250) ? 255u : uint(m);
        }
    }
    if (!four && idx == 3) c[3] = 0;
    if (cf == 0x0Eu) {
        uint i = y * 4u + x;
        c[3] = ((ram_read32(addr + (i / 8u) * 4u) >> ((i % 8u) * 4u)) & 0xFu) * 17u;
    } else if (cf == 0x0Fu) {
        uint a0 = r8(addr), a1 = r8(addr + 1u);
        uint64_t bits = uint64_t(ram_read32(addr)) | (uint64_t(ram_read32(addr + 4u)) << 32);
        uint sel = uint(bits >> (16u + 3u * (y * 4u + x))) & 7u;
        double av = sel == 0 ? a0 : sel == 1 ? a1 : a0 > a1 ? ((8.0 - sel) * a0 + (sel - 1.0) * a1) / 7
                  : sel == 6 ? 0 : sel == 7 ? 255 : ((6.0 - sel) * a0 + (sel - 1.0) * a1) / 5;
        c[3] = uint(std::floor(av + 0.5));
    }
    return ref_rgba(c[0], c[1], c[2], c[3]);
}

// The format classes, independently: the plain compare chains.
static uint ref_fmt_bpp(uint cf) {
    switch (cf) {
    case 0x00: case 0x01: case 0x0B: case 0x13: case 0x19: case 0x1B: case 0x1F: return 1u;
    case 0x02: case 0x03: case 0x04: case 0x05: case 0x10: case 0x11: case 0x17: case 0x1A: case 0x1C: case 0x1D:
    case 0x20: case 0x24: case 0x25: case 0x27: case 0x28: case 0x29: case 0x2C: case 0x2D: case 0x30: case 0x31:
    case 0x32: case 0x35: return 2u;
    default: return 4u;
    }
}
static bool ref_fmt_dxt(uint cf) { return cf == 0x0Cu || cf == 0x0Eu || cf == 0x0Fu; }
static bool ref_fmt_yuv(uint cf) { return cf == 0x24u || cf == 0x25u; }
static uint ref_fmt_depth(uint cf) {
    if (cf == 0x2Au || cf == 0x2Bu || cf == 0x2Eu || cf == 0x2Fu) return 1u;
    if (cf == 0x2Cu || cf == 0x2Du || cf == 0x30u || cf == 0x31u) return 2u;
    return 0u;
}

// The colour formats' bytes, independently: the format compare chain (a
// field per channel, n-bit fields expanded by bit replication).
static uvec4 ref_texel_bytes(uint cf, uint palette, uint v) {
    auto e5 = [](uint x) { return (x << 3) | (x >> 2); };
    auto e6 = [](uint x) { return (x << 2) | (x >> 4); };
    auto e4 = [](uint x) { return (x << 4) | x; };
    if (cf == 0x02u || cf == 0x10u)                                       // A1R5G5B5
        return uvec4(e5((v >> 10) & 0x1Fu), e5((v >> 5) & 0x1Fu), e5(v & 0x1Fu), (v & 0x8000u) != 0u ? 255u : 0u);
    if (cf == 0x03u || cf == 0x1Cu)                                       // X1R5G5B5
        return uvec4(e5((v >> 10) & 0x1Fu), e5((v >> 5) & 0x1Fu), e5(v & 0x1Fu), 255u);
    if (cf == 0x04u || cf == 0x1Du)                                       // A4R4G4B4
        return uvec4(e4((v >> 8) & 0xFu), e4((v >> 4) & 0xFu), e4(v & 0xFu), e4((v >> 12) & 0xFu));
    if (cf == 0x05u || cf == 0x11u)                                       // R5G6B5
        return uvec4(e5((v >> 11) & 0x1Fu), e6((v >> 5) & 0x3Fu), e5(v & 0x1Fu), 255u);
    if (cf == 0x07u || cf == 0x1Eu) return uvec4((v >> 16) & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu, 255u);   // X8R8G8B8
    if (cf == 0x00u || cf == 0x13u) return uvec4(v & 0xFFu, v & 0xFFu, v & 0xFFu, 255u);                  // Y8
    if (cf == 0x01u || cf == 0x1Bu) return uvec4(v & 0xFFu, v & 0xFFu, v & 0xFFu, v & 0xFFu);             // AY8
    if (cf == 0x19u || cf == 0x1Fu) return uvec4(255u, 255u, 255u, v & 0xFFu);                            // A8
    if (cf == 0x1Au || cf == 0x20u) return uvec4(v & 0xFFu, v & 0xFFu, v & 0xFFu, (v >> 8) & 0xFFu);      // A8Y8
    if (cf == 0x3Au || cf == 0x3Fu) return uvec4(v & 0xFFu, (v >> 8) & 0xFFu, (v >> 16) & 0xFFu, v >> 24);   // A8B8G8R8
    if (cf == 0x3Bu || cf == 0x40u) return uvec4((v >> 8) & 0xFFu, (v >> 16) & 0xFFu, v >> 24, v & 0xFFu);   // B8G8R8A8
    if (cf == 0x3Cu || cf == 0x41u) return uvec4(v >> 24, (v >> 16) & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu);   // R8G8B8A8
    if (cf == 0x27u) return uvec4(e6((v >> 10) & 0x3Fu), e5((v >> 5) & 0x1Fu), e5(v & 0x1Fu), 255u);      // R6G5B5
    if (cf == 0x17u || cf == 0x28u) return uvec4(v & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu, (v >> 8) & 0xFFu);   // G8B8
    if (cf == 0x29u) return uvec4((v >> 8) & 0xFFu, v & 0xFFu, v & 0xFFu, (v >> 8) & 0xFFu);              // R8B8
    if (cf == 0x32u || cf == 0x35u) return uvec4(255u, (v >> 8) & 0xFFu, v & 0xFFu, 255u);                // Y16
    if (cf == 0x0Bu) v = ram_read32(palette + (v & 0xFFu) * 4u);                                          // P8
    return uvec4((v >> 16) & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu, v >> 24);   // A8R8G8B8 and the rest
}

// The swizzle, independently: the bit-by-bit interleave.
// (64-bit, so the bits past 31 drop by truncation, as the shader's do.)
static uint ref_swizzle(uint x, uint y, uint z, uint lw, uint lh, uint ld) {
    uint64_t off = 0u;
    uint bit = 0u;
    for (uint i = 0u; i < 12u; i++) {
        if (i < lw) { off |= uint64_t((x >> i) & 1u) << bit; bit++; }
        if (i < lh) { off |= uint64_t((y >> i) & 1u) << bit; bit++; }
        if (i < ld) { off |= uint64_t((z >> i) & 1u) << bit; bit++; }
    }
    return uint(off);
}

// ---- The format records (NV_FMT_RECORD), independently ----
// A colour format's channels (R, G, B, A: a byte each, R lowest) in its raw
// texel word: [4:0] the field's shift, [7:5] its width - 1 (1, 4, 5, 6 or 8
// bits), or 1: no field, the channel reads 255.  Formats 0x00..0x41; [66],
// and every format without a layout of its own: A8R8G8B8.  The table's
// source: --fmt-records prints NV_FMT_RECORD from it.
static const uint k_fmt_channels[67] = {
    0x20E0E0E0u, 0xE0E0E0E0u, 0x0F80858Au, 0x2080858Au, 0x6C606468u, 0x2080A58Bu, 0xF8E0E8F0u, 0x20E0E8F0u,
    0xF8E0E8F0u, 0xF8E0E8F0u, 0xF8E0E8F0u, 0xF8E0E8F0u, 0xF8E0E8F0u, 0xF8E0E8F0u, 0xF8E0E8F0u, 0xF8E0E8F0u,
    0x0F80858Au, 0x2080A58Bu, 0xF8E0E8F0u, 0x20E0E0E0u, 0xF8E0E8F0u, 0xF8E0E8F0u, 0xF8E0E8F0u, 0xE8E0E8E0u,
    0xF8E0E8F0u, 0xE0202020u, 0xE8E0E0E0u, 0xE0E0E0E0u, 0x2080858Au, 0x6C606468u, 0x20E0E8F0u, 0xE0202020u,
    0xE8E0E0E0u, 0xF8E0E8F0u, 0xF8E0E8F0u, 0xF8E0E8F0u, 0xF8E0E8F0u, 0xF8E0E8F0u, 0xF8E0E8F0u, 0x208085AAu,
    0xE8E0E8E0u, 0xE8E0E0E8u, 0xF8E0E8F0u, 0xF8E0E8F0u, 0xF8E0E8F0u, 0xF8E0E8F0u, 0xF8E0E8F0u, 0xF8E0E8F0u,
    0xF8E0E8F0u, 0xF8E0E8F0u, 0x20E0E820u, 0xF8E0E8F0u, 0xF8E0E8F0u, 0x20E0E820u, 0xF8E0E8F0u, 0xF8E0E8F0u,
    0xF8E0E8F0u, 0xF8E0E8F0u, 0xF8F0E8E0u, 0xE0F8F0E8u, 0xE0E8F0F8u, 0xF8E0E8F0u, 0xF8E0E8F0u, 0xF8F0E8E0u,
    0xE0F8F0E8u, 0xE0E8F0F8u, 0xF8E0E8F0u,
};
// The channel layouts from first principles: a format's name lists its
// fields from the texel word's top bit down (letter, width), and each
// decoded channel (R, G, B, A) reads one named field, or '1': no field, 255.
// (What the decode's format comments state; not derived from the table.)
struct FmtDef { const char* fields; const char* rgba; uint cf[2]; };
static const FmtDef k_fmt_defs[] = {
    {"Y8", "YYY1", {0x00, 0x13}},              // luminance
    {"Y8", "YYYY", {0x01, 0x1B}},              // AY8: alpha = luminance
    {"A1R5G5B5", "RGBA", {0x02, 0x10}},
    {"X1R5G5B5", "RGB1", {0x03, 0x1C}},
    {"A4R4G4B4", "RGBA", {0x04, 0x1D}},
    {"R5G6B5", "RGB1", {0x05, 0x11}},
    {"X8R8G8B8", "RGB1", {0x07, 0x1E}},
    {"A8", "111A", {0x19, 0x1F}},              // (1, 1, 1, A)
    {"A8Y8", "YYYA", {0x1A, 0x20}},
    {"A8B8G8R8", "RGBA", {0x3A, 0x3F}},
    {"B8G8R8A8", "RGBA", {0x3B, 0x40}},
    {"R8G8B8A8", "RGBA", {0x3C, 0x41}},
    {"R6G5B5", "RGB1", {0x27, 0x27}},
    {"G8B8", "BGBG", {0x17, 0x28}},            // G high, B low: (B, G, B, G)
    {"R8B8", "RBBR", {0x29, 0x29}},            // R high, B low: (R, B, B, R)
    {"H8L8", "1HL1", {0x32, 0x35}},            // Y16: (1, high byte, low byte, 1)
};
static const FmtDef k_fmt_default = {"A8R8G8B8", "RGBA", {0, 0}};   // and P8's palette entry, YB16YA16, the rest
// A definition's channel bytes, as k_fmt_channels packs them.
static uint fmt_def_channels(const FmtDef& d) {
    // (A field is a letter and one width digit, 1..8.)
    uint shift[128] = {}, width[128] = {}, bits = 0;
    for (const char* p = d.fields; *p; p += 2) {                              // total width first
        if (p[1] < '1' || p[1] > '8') { std::printf("FAIL format definition %s\n", d.fields); ++g_bad; return 0u; }
        bits += uint(p[1] - '0');
    }
    for (const char* p = d.fields; *p; p += 2) {                              // fields from the top bit down
        const uint letter = uint(p[0]), w = uint(p[1] - '0');
        bits -= w; shift[letter] = bits; width[letter] = w;
    }
    uint r = 0;
    for (uint c = 0; c < 4u; ++c) {
        const uint letter = uint(d.rgba[c]);
        r |= (letter == '1' ? 0x20u : shift[letter] | ((width[letter] - 1u) << 5)) << (8u * c);
    }
    return r;
}

// Bytes per texel of a format code: the table generator's formula (it was
// the shader's nv_fmt_bpp() until nv_tex_setup() took the record's field;
// checked against ref_fmt_bpp() for every code below).
static uint gen_fmt_bpp(uint cf) {
    // Two disjoint bit planes: "one" = Y8 AY8 A8 I8 (P8), LU_ Y8 AY8 A8;
    // "two" = the 16-bit and 4:2:2 formats.  Neither set: 4 bytes.
    uint i   = cf & 31u;
    uint one = cf < 32u ? (0x8A080803u >> i) & 1u : 0u;
    uint two = ((cf < 32u ? 0x3483003Cu : cf < 64u ? 0x002733B1u : 0u) >> i) & 1u;
    return 4u >> (one * 2u + two);                // 4 >> 2 = 1, 4 >> 1 = 2, 4 >> 0 = 4
}

// The setup's fields from the format code by formula (the code the table
// replaced): the channel fields of nv_texel_bytes().
struct RefFmt { uint bpp; bool lin, dxt; uvec4 sh, mask, mul, rsh, fill; };
static RefFmt ref_fmt(uint cf) {
    RefFmt r;
    r.bpp = gen_fmt_bpp(cf);
    r.lin = g_d.nv_fmt_in(cf, 0xF9FF0000u, 0x80E3C031u, 0x00000003u);
    r.dxt = ref_fmt_dxt(cf);
    const uint d = k_fmt_channels[cf < 66u ? cf : 66u];
    for (uint c = 0; c < 4u; ++c) {
        const uint f = (d >> (8u * c)) & 0xFFu, k = f >> 5, n = k + 1u;
        r.sh[c] = f & 31u;
        r.mask[c] = (1u << n) - 1u;
        r.mul[c] = k == 0u ? 255u : (1u << n) + 1u;
        r.rsh[c] = (2u * n > 8u ? 2u * n : 8u) - 8u;
        r.fill[c] = k == 1u ? 255u : 0u;
    }
    return r;
}
static uvec4 gen_fmt_record(uint cf) {
    const RefFmt f = ref_fmt(cf);
    uvec4 r;
    for (uint c = 0; c < 4u; ++c)
        r[c] = f.sh[c] | (f.rsh[c] << 5) | (f.mask[c] << 9) | (f.mul[c] << 17) | (f.fill[c] != 0u ? 1u << 26 : 0u);
    r.x |= (f.dxt ? 1u << 27 : 0u) | (f.lin ? 1u << 28 : 0u) | (f.bpp << 29);
    return r;
}
// nv_tex_setup() by formula: every field.
static NvTex ref_tex_setup(uint fmt, uint offset, uint ctl1, uint palette, uint rect) {
    NvTex t;
    t.cf = (fmt >> 8) & 0xFFu;
    const RefFmt f = ref_fmt(t.cf);
    t.bpp = f.bpp; t.lin = f.lin; t.dxt = f.dxt;
    t.ch_sh = f.sh; t.ch_mask = f.mask; t.ch_mul = f.mul; t.ch_rsh = f.rsh; t.ch_fill = f.fill;
    t.base = offset;
    t.dims = (fmt >> 4) & 0xFu;
    t.cube = (fmt & 4u) != 0u;
    t.levels = t.lin ? 1u : ((fmt >> 16) & 0xFu) > 1u ? (fmt >> 16) & 0xFu : 1u;
    t.pitch = ctl1 >> 16;
    t.palette = palette & ~63u;
    t.border = (fmt & 8u) == 0u && !t.lin;
    if (t.lin) {
        t.sx = (rect >> 16) > 1u ? rect >> 16 : 1u;
        t.sy = (rect & 0xFFFFu) > 1u ? rect & 0xFFFFu : 1u;
        t.sz = 1u;
    } else {
        t.sx = 1u << ((fmt >> 20) & 0xFu);
        t.sy = 1u << ((fmt >> 24) & 0xFu);
        t.sz = t.dims == 3u ? 1u << (fmt >> 28) : 1u;
    }
    return t;
}

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--fmt-records") == 0) {
        for (uint cf = 0; cf < 67u; ++cf) {
            const uvec4 r = gen_fmt_record(cf < 66u ? cf : 0xFFu);
            if (cf < 66u) std::printf("    uvec4(0x%08Xu, 0x%08Xu, 0x%08Xu, 0x%08Xu),   // 0x%02X\n", r.x, r.y, r.z, r.w, cf);
            else std::printf("    uvec4(0x%08Xu, 0x%08Xu, 0x%08Xu, 0x%08Xu)    // the rest: A8R8G8B8\n", r.x, r.y, r.z, r.w);
        }
        return 0;
    }
    g_d = TexDecode(g_ram.data(), uint(g_ram.size() * 4u));
    // ---- the format records and nv_tex_setup(): every field ----
    // The table against its generator, and the setup against the formulas
    // for every format code with every dimensionality / cube / border /
    // DMA byte, level counts and sizes, and offsets, pitches, palettes and
    // rectangles at their extremes and random.
    // The channel layout table against the format definitions: every entry,
    // the tail ([66]: every other code) included.
    for (uint cf = 0; cf < 67u; ++cf) {
        const FmtDef* d = &k_fmt_default;
        for (const FmtDef& e : k_fmt_defs)
            if (cf < 66u && (e.cf[0] == cf || e.cf[1] == cf)) d = &e;
        check_bits("k_fmt_channels", cf, 0, k_fmt_channels[cf], fmt_def_channels(*d));
    }
    for (uint cf = 0; cf < 67u; ++cf) {
        const uvec4 a = TexDecode::NV_FMT_RECORD[cf], b = gen_fmt_record(cf < 66u ? cf : 0xFFu);
        for (uint c = 0; c < 4u; ++c) check_bits("NV_FMT_RECORD", cf, c, a[c], b[c]);
    }
    {
        std::mt19937 r2(777);
        auto same = [](uint fmt, uint offset, uint ctl1, uint palette, uint rect) {
            const NvTex a = g_d.nv_tex_setup(fmt, offset, ctl1, palette, rect), b = ref_tex_setup(fmt, offset, ctl1, palette, rect);
            const uint fa[] = {a.cf, a.bpp, a.base, a.levels, a.dims, a.pitch, a.palette, a.sx, a.sy, a.sz, uint(a.lin), uint(a.dxt),
                               uint(a.cube), uint(a.border)};
            const uint fb[] = {b.cf, b.bpp, b.base, b.levels, b.dims, b.pitch, b.palette, b.sx, b.sy, b.sz, uint(b.lin), uint(b.dxt),
                               uint(b.cube), uint(b.border)};
            for (uint i = 0; i < 14u; ++i) check_bits("nv_tex_setup field", fmt, i, fa[i], fb[i]);
            for (uint c = 0; c < 4u; ++c) {
                check_bits("nv_tex_setup ch_sh", fmt, c, a.ch_sh[c], b.ch_sh[c]);
                check_bits("nv_tex_setup ch_mask", fmt, c, a.ch_mask[c], b.ch_mask[c]);
                check_bits("nv_tex_setup ch_mul", fmt, c, a.ch_mul[c], b.ch_mul[c]);
                check_bits("nv_tex_setup ch_rsh", fmt, c, a.ch_rsh[c], b.ch_rsh[c]);
                check_bits("nv_tex_setup ch_fill", fmt, c, a.ch_fill[c], b.ch_fill[c]);
            }
            // The draw's texture record (nv_texrec(), written by the parser)
            // gives the fragment shader the same texture: nv_texrec_tex() of
            // its words is nv_tex_setup()'s NvTex, field for field; its
            // class bits are the format classes; and [5 + level] + face *
            // [4] is nv_level_base() (every level of face 0; the first and
            // last level of faces 1 and 5).
            const TexDecode::NvTexRec r = g_d.nv_texrec(a);
            const NvTex u = g_d.nv_texrec_tex(r.w[0], r.w[1], r.w[2], r.w[3], r.w[5u]);
            const uint fu[] = {u.cf, u.bpp, u.base, u.levels, u.dims, u.pitch, u.palette, u.sx, u.sy, u.sz, uint(u.lin), uint(u.dxt),
                               uint(u.cube), uint(u.border)};
            for (uint i = 0; i < 14u; ++i) check_bits("nv_texrec_tex field", fmt, i, fu[i], fa[i]);
            for (uint c = 0; c < 4u; ++c) {
                check_bits("nv_texrec_tex ch_sh", fmt, c, u.ch_sh[c], a.ch_sh[c]);
                check_bits("nv_texrec_tex ch_mask", fmt, c, u.ch_mask[c], a.ch_mask[c]);
                check_bits("nv_texrec_tex ch_mul", fmt, c, u.ch_mul[c], a.ch_mul[c]);
                check_bits("nv_texrec_tex ch_rsh", fmt, c, u.ch_rsh[c], a.ch_rsh[c]);
                check_bits("nv_texrec_tex ch_fill", fmt, c, u.ch_fill[c], a.ch_fill[c]);
            }
            check_bits("texrec wide16", fmt, 0, (r.w[0] >> 18) & 1u, uint(g_d.nv_fmt_wide16(a.cf)));
            check_bits("texrec no_alpha", fmt, 0, (r.w[0] >> 19) & 1u, uint(g_d.nv_fmt_no_alpha(a.cf)));
            check_bits("texrec depth", fmt, 0, (r.w[0] >> 20) & 3u, g_d.nv_fmt_depth(a.cf));
            check_bits("texrec depth_float", fmt, 0, (r.w[0] >> 22) & 1u, uint(g_d.nv_fmt_depth_float(a.cf)));
            check_bits("texrec spare bits", fmt, 0, r.w[0] >> 23, 0u);
            check_bits("texrec levels", fmt, 0, uint(a.levels >= 1u && a.levels <= 15u), 1u);
            auto rec_base = [&](uint face, uint level) {
                return r.w[5u + level] + face * r.w[4u];
            };
            for (uint l = 0; l < a.levels; ++l) check_bits("texrec level base", fmt, l, rec_base(0u, l), g_d.nv_level_base(a, 0u, l));
            for (uint face : {1u, 5u})
                for (uint l : {0u, a.levels - 1u})
                    check_bits("texrec face base", fmt, face * 16u + l, rec_base(face, l), g_d.nv_level_base(a, face, l));
        };
        for (uint cf = 0; cf < 256u; ++cf) {
            for (uint low = 0; low < 256u; ++low)                       // dims, border, cube, DMA
                for (uint hi : {0x00000000u, 0x00010000u, 0x12340000u, 0xFFFF0000u, 0x9A7F0000u})
                    same(hi | (cf << 8) | low, 0x12345678u, 0x02800000u, 0x00ABCDC0u, (640u << 16) | 480u);
            for (int k = 0; k < 4000; ++k) {
                uint fmt = (uint(r2()) & 0xFFFF00FFu) | (cf << 8), offset = uint(r2()), ctl1 = uint(r2()), pal = uint(r2()), rect = uint(r2());
                if (k < 8) { offset = k & 1 ? 0xFFFFFFFFu : 0u; ctl1 = k & 2 ? 0xFFFFFFFFu : 0u; pal = k & 4 ? 0xFFFFFFFFu : 0u; rect = k & 1 ? 0u : 0x00010001u; }
                same(fmt, offset, ctl1, pal, rect);
            }
        }
    }
    // ---- format classes: every 16-bit code and words around the wraps ----
    {
        auto fmt = [](uint cf) {
            check_bits("nv_fmt_wide16", cf, 0, uint(g_d.nv_fmt_wide16(cf)),
                       uint(cf == 0x32u || cf == 0x35u || cf == 0x33u || cf == 0x36u));
            check_bits("nv_fmt_no_alpha", cf, 0, uint(g_d.nv_fmt_no_alpha(cf)),
                       uint(cf == 0x03u || cf == 0x07u || cf == 0x1Cu || cf == 0x1Eu));
            check_bits("nv_fmt_depth_float", cf, 0, uint(g_d.nv_fmt_depth_float(cf)),
                       uint(cf == 0x2Bu || cf == 0x2Fu || cf == 0x2Du || cf == 0x31u));
            check_bits("nv_fmt_bytes4", cf, 0, uint(g_d.nv_fmt_bytes4(cf)),
                       uint(cf == 0x06u || cf == 0x07u || cf == 0x12u || cf == 0x1Eu || (cf >= 0x3Au && cf <= 0x3Cu) ||
                            (cf >= 0x3Fu && cf <= 0x41u)));
            check_bits("gen_fmt_bpp", cf, 0, gen_fmt_bpp(cf), ref_fmt_bpp(cf));
            check_bits("nv_fmt_dxt", cf, 0, uint(g_d.nv_fmt_dxt(cf)), uint(ref_fmt_dxt(cf)));
            check_bits("nv_fmt_yuv", cf, 0, uint(g_d.nv_fmt_yuv(cf)), uint(ref_fmt_yuv(cf)));
            check_bits("nv_fmt_depth", cf, 0, g_d.nv_fmt_depth(cf), ref_fmt_depth(cf));
        };
        for (uint cf = 0; cf < 65536u; ++cf) fmt(cf);
        for (uint cf : {0xFFFFFFFFu, 0x80000000u, 0x8000000Cu, 0x80000025u, 0x8000002Au, 0xFFFFFF24u, 0x00010024u,
                        0x7FFFFFFFu, 0x0001002Au, 0xFFFFFFD6u, 0x80000032u, 0x80000003u, 0x8000002Bu, 0x80000006u,
                        0x00010033u, 0xFFFFFF07u, 0x0001002Du, 0x0001003Au})
            fmt(cf);
    }
    std::mt19937 rng(12345);
    // ---- colour formats ----
    const uint colour[] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x0B, 0x10, 0x11, 0x12, 0x13, 0x17,
                           0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F, 0x20, 0x27, 0x28, 0x29, 0x32, 0x33, 0x35,
                           0x36, 0x3A, 0x3B, 0x3C, 0x3F, 0x40, 0x41};
    for (uint i = 0; i < 256; ++i) g_ram[i] = uint(rng());                // the P8 palette at 0
    g_ram[0] = 0x00000000u; g_ram[255] = 0xFFFFFFFFu;
    for (uint cf : colour) {
        NvTex t = g_d.nv_tex_setup(cf << 8, 0, 0, 0, 0);
        uint bpp = t.bpp;
        uint n = bpp == 1 ? 256u : bpp == 2 ? 65536u : 1u << 20;
        for (uint k = 0; k < n; ++k) {
            uint v = bpp == 4 ? (k < 16 ? (k & 1 ? 0xFFFFFFFFu : 0u) ^ (k << 28) : uint(rng())) : k;
            vec4 c = g_d.nv_texel_value(t, v);
            // Every channel is some byte / 255, IEEE.
            const float ch[4] = {c.x, c.y, c.z, c.w};
            for (float f : ch) {
                uint b = uint(std::lround(double(f) * 255.0));
                check_bits("format n/255", cf, v, floatBitsToUint(f), floatBitsToUint(ref_u8(b < 256u ? b : 255u)));
            }
        }
    }
    // nv_texel_bytes against the compare chain: every format code, every
    // 16-bit word (also in the high half), walking bits and random words.
    for (uint cf = 0; cf < 256u; ++cf) {
        NvTex t = g_d.nv_tex_setup(cf << 8, 0, 0, 0, 0);
        auto one = [&](uint v) {
            uvec4 a = g_d.nv_texel_bytes(t, v), b = ref_texel_bytes(cf, 0, v);
            check_bits("nv_texel_bytes", cf, v, a.x, b.x);
            check_bits("nv_texel_bytes", cf, v, a.y, b.y);
            check_bits("nv_texel_bytes", cf, v, a.z, b.z);
            check_bits("nv_texel_bytes", cf, v, a.w, b.w);
            // The decoded-texture cache's RGBA8 kinds store the bytes of the
            // texel's value, round(value * 255) (texdecode.comp.glsl), and a
            // read takes nv_rgba8() of them: the stored bytes are the texel's
            // bytes, so the read has the value's bits (any colour format may
            // be stored that way: XERMU_TEXCACHE_RGBA).
            const vec4 f = g_d.nv_rgba8(a.x, a.y, a.z, a.w);
            const uint st[4] = { uint(std::round(f.x * 255.0f)), uint(std::round(f.y * 255.0f)),
                                 uint(std::round(f.z * 255.0f)), uint(std::round(f.w * 255.0f)) };
            check_bits("stored bytes", cf, v, st[0] | (st[1] << 8) | (st[2] << 16) | (st[3] << 24),
                       a.x | (a.y << 8) | (a.z << 16) | (a.w << 24));
        };
        for (uint k = 0; k < 65536u; ++k) { one(k); one(k << 16); one(k * 0x00010001u); one(~k); }
        for (uint k = 0; k < 32u; ++k) { one(1u << k); one(~(1u << k)); }
        for (uint k = 0; k < 65536u; ++k) one(uint(rng()));
    }
    // nv_u8 itself, every byte.
    for (uint v = 0; v < 256u; ++v) check_bits("nv_u8", v, 0, floatBitsToUint(g_d.nv_u8(v)), floatBitsToUint(ref_u8(v)));
    // The integer filter's bytes (nv2a_draw.frag.glsl fetch(), want_bytes):
    // a decoded byte's value gives the byte back as the colour key takes it,
    // uint(v * 255 + 0.5) (contracted or not), and as the filter does, round(v * 255); and so do
    // the floats around it (a device's division for the border colour,
    // b / 255 within 2.5 ulp; 8 ulp either side here).
    for (uint b = 0; b < 256u; ++b) {
        const uint bits = floatBitsToUint(g_d.nv_u8(b));
        for (int k = b == 0u ? 0 : -8; k <= 8; ++k) {
            const float v = uintBitsToFloat(uint(int(bits) + k));
            check_bits("byte key", b, uint(k), uint(v * 255.0f + 0.5f), b);
            check_bits("byte round", b, uint(k), uint(std::round(v * 255.0f)), b);
            // (a device may contract the key's multiply-add)
            check_bits("byte key fma", b, uint(k), uint(std::fma(v, 255.0f, 0.5f)), b);
        }
        check_bits("byte / 255", b, 0, uint(std::round(float(b) / 255.0f * 255.0f)), b);
    }
    // Spot checks against hand-decoded texels.
    auto val = [](uint cf, uint v) { return g_d.nv_texel_value(g_d.nv_tex_setup(cf << 8, 0, 0, 0, 0), v); };
    check4("A1R5G5B5 7C1F", 0x02, 0x7C1F, val(0x02, 0x7C1F), ref_rgba(255, 0, 255, 0));
    check4("R5G6B5 07E0", 0x05, 0x07E0, val(0x05, 0x07E0), ref_rgba(0, 255, 0, 255));
    check4("R5G6B5 8410", 0x05, 0x8410, val(0x05, 0x8410), ref_rgba(132, 130, 132, 255));
    check4("A4R4G4B4 F05A", 0x04, 0xF05A, val(0x04, 0xF05A), ref_rgba(0, 85, 170, 255));
    check4("A8R8G8B8", 0x06, 0x80402010u, val(0x06, 0x80402010u), ref_rgba(0x40, 0x20, 0x10, 0x80));
    check4("B8G8R8A8", 0x3B, 0x80402010u, val(0x3B, 0x80402010u), ref_rgba(0x20, 0x40, 0x80, 0x10));
    check4("R8G8B8A8", 0x3C, 0x80402010u, val(0x3C, 0x80402010u), ref_rgba(0x80, 0x40, 0x20, 0x10));
    check4("A8", 0x19, 0x42, val(0x19, 0x42), ref_rgba(255, 255, 255, 0x42));
    check4("G8B8", 0x28, 0x1234, val(0x28, 0x1234), ref_rgba(0x34, 0x12, 0x34, 0x12));
    check4("Y16", 0x32, 0x1234, val(0x32, 0x1234), ref_rgba(255, 0x12, 0x34, 255));
    {
        uint e = g_ram[0x42];
        check4("P8", 0x0B, 0x42, val(0x0B, 0x42), ref_rgba((e >> 16) & 255, (e >> 8) & 255, e & 255, e >> 24));
    }

    // ---- DXT ----
    const uint dxt[] = {0x0C, 0x0E, 0x0F};
    for (int blk = 0; blk < 20000; ++blk) {
        uint w[4] = {uint(rng()), uint(rng()), uint(rng()), uint(rng())};
        switch (blk) {                                            // corner cases
        case 0: w[0] = w[2] = 0x0000FFFFu; break;                 // c0 > c1 (white, black)
        case 1: w[0] = w[2] = 0xFFFF0000u; break;                 // c0 < c1: 3-colour + transparent
        case 2: w[0] = w[2] = 0x12341234u; break;                 // c0 == c1: 3-colour
        case 3: w[0] = w[2] = 0xF81F07E0u; break;
        case 4: w[0] = 0x000000FFu; break;                        // DXT5 a0 > a1 (255, 0)
        case 5: w[0] = 0x0000FF00u; break;                        // DXT5 a0 < a1: 0 / 255 selectors
        case 6: w[0] = 0x00008080u; break;                        // a0 == a1
        default: break;
        }
        for (int i = 0; i < 4; ++i) g_ram[0x1000 + i] = w[i];
        for (uint cf : dxt)
            for (uint y = 0; y < 4; ++y)
                for (uint x = 0; x < 4; ++x) {
                    check4("dxt reference", cf, w[0], g_d.nv_dxt_texel(cf, 0x4000, x, y), ref_dxt(cf, 0x4000, x, y));
                }
    }

    // DXT1 as read on the console (Emusyne hardware research, raddad772:
    // tx_dxt_dither, four colours, index 2, blocks 1 and 3): RGB by texel.
    {
        static const uint blocks[2][2] = {{0x00000000u | 0x14A1u, 0xAAAAAAAAu}, {0x00200000u | 0x1DE3u, 0xAAAAAAAAu}};
        static const uint hw[2][16] = {
            {0x0B6400, 0x006200, 0x0C6300, 0x006500, 0x0D6300, 0x006500, 0x0E6200, 0x006400,
             0x006200, 0x0C6400, 0x006500, 0x0B6300, 0x006500, 0x0E6300, 0x006400, 0x0D6200},
            {0x138012, 0x0F7E0E, 0x0C7F11, 0x10810D, 0x0D7F10, 0x11810C, 0x0E7E0F, 0x128013,
             0x107E0D, 0x0C8011, 0x0F810E, 0x137F12, 0x128113, 0x0E7F0F, 0x11800C, 0x0D7E10}};
        for (int k = 0; k < 2; ++k) {
            g_ram[0x1000] = blocks[k][0];
            g_ram[0x1001] = blocks[k][1];
            for (uint t = 0; t < 16; ++t) {
                const uint v = hw[k][t];
                check4("dxt1 console", 0x0C, t, g_d.nv_dxt_texel(0x0C, 0x4000, t % 4u, t / 4u),
                       ref_rgba(v >> 16, (v >> 8) & 255u, v & 255u, 255));
            }
        }
    }

    // DXT volumes: the memory block of each block (x, y) of each slice, as
    // read on the console (Emusyne hardware research, raddad772: tx_volume,
    // DXT1 8x8x8 and 8x8x2, by slice, row, column).  Block n's colour holds
    // green 2n (6 bits): 8n - 2 to 8n + 4 after the dither, so n = (g + 3) / 8.
    {
        static const uint order8[32] = {0, 4, 8, 12, 1, 5, 9, 13, 2, 6, 10, 14, 3, 7, 11, 15,
                                        16, 20, 24, 28, 17, 21, 25, 29, 18, 22, 26, 30, 19, 23, 27, 31};
        static const uint order2[8] = {0, 2, 4, 6, 1, 3, 5, 7};
        for (uint n = 0; n < 32u; ++n) { g_ram[0x8000 / 4 + n * 2] = ((2u * n) << 5) * 0x10001u; g_ram[0x8000 / 4 + n * 2 + 1] = 0u; }
        NvTex t = g_d.nv_tex_format(0x0Cu);
        for (uint depth : {8u, 2u})
            for (uint k = 0; k < depth * 4u; ++k) {
                uint z = k / 4u, y = (k / 2u) & 1u, x = k & 1u;
                uvec4 c = g_d.nv_texel_packed_bytes(t, 0x8000, x * 4u, y * 4u, z, uvec4(8u, 8u, depth, 0u));
                check_bits("dxt volume block", depth, k, (c.y + 3u) / 8u, depth == 8u ? order8[k] : order2[k]);
            }
    }

    // ---- YUV ----
    for (int i = 0; i < 1000000; ++i) {
        uint w = i < 4 ? (i == 0 ? 0u : i == 1 ? 0xFFFFFFFFu : i == 2 ? 0x80108010u : 0x10EB10EBu) : uint(rng());
        g_ram[0x2000] = w;
        for (uint cf : {0x24u, 0x25u})
            for (uint x = 0; x < 2; ++x) {
                NvTex t = g_d.nv_tex_setup(cf << 8, 0x8000, 64u << 16, 0, (2u << 16) | 1u);
                vec4 g = g_d.nv_yuv_texel(t, 0x8000, x, 0);
                uint b[4] = {w & 255u, (w >> 8) & 255u, (w >> 16) & 255u, w >> 24};
                bool yuy2 = cf == 0x24u;
                uint Y = yuy2 ? b[x ? 2 : 0] : b[x ? 3 : 1], Cb = yuy2 ? b[1] : b[0], Cr = yuy2 ? b[3] : b[2];
                check4("yuv reference", cf, w, g, ref_rgba(Y, Cb, Cr, 255));   // raw: R = Y, G = Cb, B = Cr
            }
    }

    // ---- layout ----
    TexDecode& d = g_d;
    // The swizzle against the bit-by-bit interleave: every size pair (also
    // beyond the 12 bits it takes), small coordinates exhaustively, random
    // in-range and arbitrary 32-bit ones; 3D sizes too.
    for (uint lw = 0; lw < 16u; ++lw)
        for (uint lh = 0; lh < 16u; ++lh) {
            for (uint y = 0; y < 64u; ++y)
                for (uint x = 0; x < 64u; ++x)
                    check_bits("swizzle 2d", (lw << 8) | lh, (x << 16) | y, d.nv_swizzle_offset(x, y, 0, lw, lh, 0),
                               ref_swizzle(x, y, 0, lw, lh, 0));
            for (int k = 0; k < 20000; ++k) {
                uint x = uint(rng()), y = uint(rng()), z = uint(rng());
                if (k & 1) { x &= (1u << lw) - 1u; y &= (1u << lh) - 1u; }
                if (k < 64) { x = k & 1 ? 0xFFFFFFFFu : (1u << (k >> 1)); y = k & 2 ? ~x : x; }
                check_bits("swizzle 2d", (lw << 8) | lh, x ^ y, d.nv_swizzle_offset(x, y, z, lw, lh, 0),
                           ref_swizzle(x, y, z, lw, lh, 0));
                uint ld = uint(k) % 13u;
                check_bits("swizzle 3d", (lw << 8) | lh, ld, d.nv_swizzle_offset(x, y, z, lw, lh, ld),
                           ref_swizzle(x, y, z, lw, lh, ld));
            }
        }
    check_bits("swizzle x1", 0, 0, d.nv_swizzle_offset(1, 0, 0, 2, 2, 0), 1);
    check_bits("swizzle y1", 0, 0, d.nv_swizzle_offset(0, 1, 0, 2, 2, 0), 2);
    check_bits("swizzle 3,3", 0, 0, d.nv_swizzle_offset(3, 3, 0, 2, 2, 0), 15);
    check_bits("swizzle wide", 0, 0, d.nv_swizzle_offset(4, 1, 0, 3, 1, 0), 0x0A);   // x0 y0 x1 x2: 1 << 3 | 1 << 1
    check_bits("swizzle 3d", 0, 0, d.nv_swizzle_offset(0, 0, 1, 1, 1, 1), 4);
    // 64 x 32 A8R8G8B8, 7 levels: level bytes 8192, 2048, 512, 128, 32, 8 (2x1), 4 (1x1).
    uint fmt = (7u << 16) | (6u << 20) | (5u << 24) | (2u << 4) | (0x06u << 8) | 8u;
    NvTex t = d.nv_tex_setup(fmt, 0x10000, 0, 0, 0);
    check_bits("levels", 0, 0, t.levels, 7);
    check_bits("level 1 base", 0, 0, d.nv_level_base(t, 0, 1), 0x10000 + 8192);
    check_bits("level 6 base", 0, 0, d.nv_level_base(t, 0, 6), 0x10000 + 8192 + 2048 + 512 + 128 + 32 + 8);
    check_bits("chain", 0, 0, d.nv_chain_bytes(t), 10924);
    // Cube (DXT1 16 x 16, 1 level, 128 B a face): face stride 128-aligned.
    NvTex cube = d.nv_tex_setup((1u << 16) | (4u << 20) | (4u << 24) | (2u << 4) | (0x0Cu << 8) | 8u | 4u, 0, 0, 0, 0);
    check_bits("cube face 1", 0, 0, d.nv_level_base(cube, 1, 0), 128);
    check_bits("cube face 5", 0, 0, d.nv_level_base(cube, 5, 0), 640);
    // Bordered 4 x 4: stored as 16 x 16 (next power of two of 4 + 8).
    NvTex bt = d.nv_tex_setup((1u << 16) | (2u << 20) | (2u << 24) | (2u << 4) | (0x06u << 8), 0, 0, 0, 0);
    check_bits("border size", 0, 0, d.nv_level_size(bt, 0).x, 16);
    check_bits("border bytes", 0, 0, d.nv_level_bytes(bt, 0), 16 * 16 * 4);
    // Linear: size from IMAGE_RECT, pitch from CONTROL1.
    NvTex lt = d.nv_tex_setup((0x12u << 8) | (2u << 4), 0x100, 256u << 16, 0, (40u << 16) | 30u);
    check_bits("linear size", 0, 0, lt.sx * 1000 + lt.sy, 40030);
    g_ram[(0x100 + 3 * 256 + 5 * 4) >> 2] = 0xCAFEF00Du;
    check_bits("linear texel", 0, 0, d.nv_texel_raw(lt, 0x100, 5, 3, 0, d.nv_level_size(lt, 0)), 0xCAFEF00Du);

    std::printf("%ld checks, %ld failures\n", g_tests, g_bad);
    return g_bad == 0 ? 0 : 1;
}
