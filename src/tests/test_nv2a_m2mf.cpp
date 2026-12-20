// test_nv2a_m2mf — memory to memory format (class 0x39) BUFFER_NOTIFY through the
// push buffer parser's C++ build: FORMAT input / output strides and the
// notifier record (PTIMER time at +0x10 / +0x14, error +0x18, status +0x1C).
// The cases are the ones nxdk_low_level_nv2a_tests checks on hardware
// (test_m2mf_format, test_m2mf_notifier_record).
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include "gpu/nv2a_cpu_pusher.hpp"
#include "gpu/nv2a_vk_renderer.hpp"

using namespace systems::xbox;

namespace {
int g_bad = 0;
void check(bool ok, const char* what) { if (!ok) { std::printf("FAIL %s\n", what); ++g_bad; } }

constexpr uint32_t RAM = 4u << 20;
constexpr uint32_t PB_BASE = 0x100000;
constexpr uint32_t PRAMIN = 0x300000;
constexpr uint32_t RAMHT_REG = 0x10;                 // RAMHT at PRAMIN + 0x1000
constexpr uint32_t SRC = 0x200000, DST = 0x210000, NOTIFIER = 0x220000;

struct Rig {
    std::vector<uint8_t> ram = std::vector<uint8_t>(RAM);
    std::vector<uint32_t> state = std::vector<uint32_t>(GpuBufferLayout::TOTAL_SIZE / 4);
    Nv2aCpuPusher parser;
    PfifoControlBlock* c = nullptr;
    uint32_t frame = 0, put = 0, get = 0;

    void w32(uint32_t a, uint32_t v) { memcpy(ram.data() + a, &v, 4); }
    uint32_t r32(uint32_t a) const { uint32_t v; memcpy(&v, ram.data() + a, 4); return v; }
    Rig() {
        Nv2aVkRenderer::power_on_state(state.data());
        c = reinterpret_cast<PfifoControlBlock*>(reinterpret_cast<uint8_t*>(state.data()) + GpuBufferLayout::CTL_OFFSET);
        parser.state_dwords = GpuBufferLayout::TOTAL_SIZE / 4;
        parser.refresh[0] = {GpuBufferLayout::CTL_OFFSET / 4, GpuBufferLayout::CTL_SIZE / 4};
        parser.refresh_n = 1;
        const struct { uint32_t handle, inst, cls, base; } objs[] = {
            {0x39, 0x2000, 0x39, 0}, {0x51, 0x2010, 0x02, SRC}, {0x52, 0x2020, 0x02, DST}, {0x53, 0x2030, 0x02, NOTIFIER},
        };
        for (const auto& o : objs) {
            const uint32_t e = 0x1000 + o.handle * 8;   // its hashed entry (nv2a_ramht.glsl: a handle below 512 hashes to itself)
            w32(PRAMIN + e, o.handle);
            w32(PRAMIN + e + 4, 0x80000000u | (o.inst >> 4));
            w32(PRAMIN + o.inst, o.cls);
            w32(PRAMIN + o.inst + 8, o.base);
        }
    }
    std::vector<uint32_t> cmd;
    void m(uint32_t method, uint32_t d) { cmd.push_back((1u << 18) | method); cmd.push_back(d); }
    // Runs the commands queued so far (one render).
    void run(uint32_t ptimer_lo = 0, uint32_t ptimer_hi = 0) {
        for (uint32_t d : cmd) { w32(PB_BASE + put, d); put += 4; }
        cmd.clear();
        c->dma_put = put; c->dma_get = get; c->dma_base = PB_BASE; c->subroutine = 0;
        c->ramht = RAMHT_REG; c->pramin_base = PRAMIN; c->ram_size = RAM; c->dirty_count = 0;
        c->pgraph_surface = 0; c->dma_limit = 0xFFFFFFFFu; c->clear_slots = PfifoControlBlock::CLEAR_SLOTS;
        c->trap_pending = 0; c->ptimer_lo = ptimer_lo; c->ptimer_hi = ptimer_hi;
        c->status = put != get ? 1 : 0;
        for (int i = 0; c->status == 1 && i < 1000; ++i) {
            c->loop_budget = 0;
            parser.dispatch(state.data(), ram.data(), RAM, ++frame);
            c->dirty_count = 0;
        }
        get = c->dma_get;
    }
    // BUFFER_NOTIFY of `len` bytes x `count` lines.
    void copy(uint32_t format, uint32_t len, uint32_t count, uint32_t pitch_in, uint32_t pitch_out, bool notifier = false,
              uint32_t off_in = 0, uint32_t off_out = 0) {
        m(0x0000, 0x39);
        if (notifier) m(0x0180, 0x53);
        m(0x0184, 0x51); m(0x0188, 0x52);
        m(0x030C, off_in); m(0x0310, off_out);
        m(0x0314, pitch_in); m(0x0318, pitch_out);
        m(0x031C, len); m(0x0320, count);
        m(0x0324, format); m(0x0328, 0);
    }
};

// The hardware cases of test_m2mf_format: byte x of line y goes from
// src[y * pitch_in + x * stride_in] to dst[y * pitch_out + x * stride_out],
// every other destination byte keeps its canary.
void strided(uint32_t sin, uint32_t sout, uint32_t len, uint32_t lines, uint32_t pitch_in, uint32_t pitch_out) {
    Rig r;
    for (uint32_t i = 0; i < 1024; ++i) r.ram[SRC + i] = uint8_t(0x10 + i);
    memset(r.ram.data() + DST, 0xCC, 1024);
    r.copy(sin | (sout << 8), len, lines, pitch_in, pitch_out);
    r.run();
    bool ok = true;
    std::vector<bool> written(1024, false);
    for (uint32_t y = 0; y < lines; ++y)
        for (uint32_t x = 0; x < len; ++x) {
            const uint32_t d = y * pitch_out + x * sout, s = y * pitch_in + x * sin;
            written[d] = true;
            ok &= r.ram[DST + d] == r.ram[SRC + s];
        }
    for (uint32_t i = 0; i < 1024; ++i) ok &= written[i] || r.ram[DST + i] == 0xCC;
    char what[96];
    snprintf(what, sizeof what, "M2MF FORMAT 0x%04X, %u x %u bytes", sin | (sout << 8), len, lines);
    check(ok, what);
}

// Plain copies a row at a time (Nv2aCpuPusher::row_copies) leave the RAM the
// pixel loop leaves: aligned and unaligned offsets, lengths and pitches,
// lines apart, abutting and overlapping.
void rows_as_pixels() {
    uint32_t seed = 12345, bad = 0, n = 0;
    const auto rnd = [&seed](uint32_t m) { seed = seed * 1664525u + 1013904223u; return (seed >> 8) % m; };
    for (uint32_t k = 0; k < 400; ++k) {
        const uint32_t len = 1 + rnd(k % 3 ? 64 : 300), count = 1 + rnd(6);
        const uint32_t unit = k % 2 ? 4 : 1;   // (multiples of 4: the dword copy)
        const uint32_t l = k % 2 ? (len + 3) & ~3u : len;
        const uint32_t pin = (l + rnd(40)) / unit * unit, pout = k % 7 == 0 ? rnd(l + 1) / unit * unit : (l + rnd(40)) / unit * unit;
        const uint32_t oin = rnd(64) * unit, oout = k % 5 == 0 ? SRC - DST + oin + rnd(l) : rnd(64) * unit;   // (every fifth: onto the source)
        Rig a, b;
        b.parser.row_copies = false;
        for (Rig* r : { &a, &b }) {
            for (uint32_t i = 0; i < 0x20000; ++i) r->ram[SRC + i] = uint8_t(i * 7 + (i >> 8) + k);
            r->copy(0x0101, l, count, pin, pout, false, oin, oout);
            r->run();
        }
        ++n;
        if (memcmp(a.ram.data(), b.ram.data(), RAM) != 0) ++bad;
    }
    std::printf("row copies: %u random plain copies, %u differ from the pixel loop\n", n, bad);
    check(bad == 0, "row copies as the pixel loop");
}
}  // namespace

int main() {
    rows_as_pixels();
    strided(1, 1, 16, 4, 16, 24);        // 0x0101 plain
    strided(1, 2, 16, 1, 16, 32);        // 0x0201
    strided(1, 2, 8, 2, 16, 32);
    strided(2, 1, 16, 1, 32, 16);        // 0x0102
    strided(2, 2, 16, 1, 32, 32);
    strided(4, 4, 16, 1, 64, 64);
    strided(1, 4, 16, 1, 16, 64);
    strided(4, 1, 16, 1, 64, 16);
    strided(2, 4, 16, 1, 32, 64);
    strided(4, 2, 16, 1, 64, 32);
    {   // The notifier record: PTIMER time, error 0, status 0 (a non-zero status first).
        Rig r;
        for (uint32_t i = 0; i < 256; ++i) r.ram[SRC + i] = uint8_t(i);
        for (uint32_t o = 0; o < 32; o += 4) r.w32(NOTIFIER + o, 0xFFFFFFFFu);
        r.copy(0x0101, 256, 1, 256, 256, true);
        r.run(0x12345660, 0x00000007);
        check(r.r32(NOTIFIER + 0x10) == 0x12345660 && r.r32(NOTIFIER + 0x14) == 7, "notifier: PTIMER time at +0x10 / +0x14");
        check(r.r32(NOTIFIER + 0x18) == 0 && r.r32(NOTIFIER + 0x1C) == 0, "notifier: error and status 0");
        check(r.r32(NOTIFIER + 0x0C) == 0xFFFFFFFFu, "notifier: nothing before the record");
        check(!memcmp(r.ram.data() + SRC, r.ram.data() + DST, 256), "notifier case copies too");
    }
    if (g_bad) { std::printf("%d check(s) failed\n", g_bad); return 1; }
    std::printf("test_nv2a_m2mf: ok\n");
    return 0;
}
