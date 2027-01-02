// test_nv2a_rdi_ptimer — PGRAPH RDI (vertex constants, context read-in) and the
// PTIMER alarm / clock-ratio rules, on Nv2aState through its MMIO.
//
// The rules are the ones nxdk_low_level_nv2a_tests (abaire) checks on
// hardware (RDI index / data, ctx-switch constants, the ptimer_alarm suite);
// this test pins how Xermu models them, with no guest.
#include "systems/microsoft/xbox/nv2a.hpp"
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

using namespace systems::xbox;

static int g_bad = 0;
static void check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL %s\n", what); ++g_bad; }
}

static uint32_t rd(Nv2aState& nv, uint32_t off) { return nv2a_read(NV2A_BASE + off, 4, &nv); }
static void wr(Nv2aState& nv, uint32_t off, uint32_t v) { nv2a_write(NV2A_BASE + off, v, 4, &nv); }

static constexpr uint32_t PGRAPH = 0x400000, PTIMER = 0x009000;
static constexpr uint32_t RDI_INDEX = PGRAPH + 0x750, RDI_DATA = PGRAPH + 0x754;

// Hooks standing in for the renderer's state buffer: the live constants.
struct Live { uint32_t d[768] = {}; uint32_t reads = 0, writes = 0; };

static void test_rdi() {
    auto owner = std::make_unique<Nv2aState>();
    Nv2aState& nv = *owner;

    // Writes through the data port land at the index, which advances a dword
    // per access; components come back w, z, y, x.
    wr(nv, RDI_INDEX, 0x170000 + 5 * 16);
    const uint32_t xyzw[4] = {0x11111111, 0x22222222, 0x33333333, 0x44444444};
    for (int c = 0; c < 4; ++c) wr(nv, RDI_DATA, xyzw[3 - c]);   // w, z, y, x
    check(rd(nv, RDI_INDEX) == 0x170000 + 5 * 16 + 16, "RDI_INDEX advances one dword per data write");
    wr(nv, RDI_INDEX, 0x170000 + 5 * 16);
    uint32_t back[4];
    for (int c = 0; c < 4; ++c) back[3 - c] = rd(nv, RDI_DATA);
    check(!memcmp(back, xyzw, sizeof back), "constant 5 reads back as written (w, z, y, x order)");
    check(rd(nv, RDI_INDEX) == 0x170000 + 6 * 16, "RDI_INDEX advances per data read");
    // The first dword of a constant is its w.
    wr(nv, RDI_INDEX, 0x170000 + 5 * 16);
    check(rd(nv, RDI_DATA) == 0x44444444 && rd(nv, RDI_DATA) == 0x33333333, "first two dwords are w, z");
    // Bank 0xCC is separate from 0x17.
    wr(nv, RDI_INDEX, 0xCC0000 + 5 * 16);
    check(rd(nv, RDI_DATA) == 0, "bank 0xCC untouched by a 0x17 write");
    wr(nv, RDI_INDEX, 0xCC0000 + 5 * 16);
    wr(nv, RDI_DATA, 0xAAAA5555);
    wr(nv, RDI_INDEX, 0x170000 + 5 * 16);
    check(rd(nv, RDI_DATA) == 0x44444444, "a 0xCC write leaves bank 0x17");
    // Out of range and other selects: 0, no write.
    wr(nv, RDI_INDEX, 0x170000 + 192 * 16);
    check(rd(nv, RDI_DATA) == 0, "past the last constant reads 0");
    wr(nv, RDI_INDEX, 0x100000);
    check(rd(nv, RDI_DATA) == 0, "an unknown select reads 0");

    // With the renderer's hooks, bank 0x17 is the state buffer's constants
    // (x, y, z, w dwords), whatever the pusher left there.
    Live live;
    for (uint32_t i = 0; i < 768; ++i) live.d[i] = 0x1000 + i;
    nv.rdi_user = &live;
    nv.rdi_const_read = [](void* u, uint32_t dw) { auto* l = static_cast<Live*>(u); ++l->reads; return l->d[dw]; };
    nv.rdi_const_write = [](void* u, uint32_t dw, uint32_t v) { auto* l = static_cast<Live*>(u); ++l->writes; l->d[dw] = v; };
    wr(nv, RDI_INDEX, 0x170000 + 7 * 16);
    check(rd(nv, RDI_DATA) == 0x1000 + 7 * 4 + 3 && rd(nv, RDI_DATA) == 0x1000 + 7 * 4 + 2, "hook read: w then z of constant 7");
    wr(nv, RDI_INDEX, 0x170000 + 7 * 16 + 12);   // the x dword
    wr(nv, RDI_DATA, 0xDEAD);
    check(live.d[7 * 4] == 0xDEAD && live.writes == 1, "hook write: the x dword of constant 7");

    // Context read-in: the vertex constants of the context at CTX_POINTER, into both banks.
    constexpr uint32_t inst = 0x400, base = (inst << 4) + 0x231C;
    for (uint32_t i = 0; i < 768; ++i) { const uint32_t v = 0xC0000000u + i; memcpy(nv.pramin + base + i * 4, &v, 4); }
    wr(nv, PGRAPH + 0x784, inst);
    wr(nv, RDI_INDEX, 0x170000 + 96 * 16);
    const uint32_t before = rd(nv, RDI_DATA);
    wr(nv, PGRAPH + 0x788, 1);   // image word 0 bit 0 clear: not a 3D context, no row taken
    wr(nv, RDI_INDEX, 0x170000 + 96 * 16);
    check(rd(nv, RDI_DATA) == before, "READ_IN of a context whose word 0 bit 0 is clear takes no row");
    { const uint32_t w0 = 1; memcpy(nv.pramin + (inst << 4), &w0, 4); }
    wr(nv, PGRAPH + 0x788, 1);
    wr(nv, RDI_INDEX, 0x170000 + 96 * 16);
    bool ok = true;
    for (uint32_t k = 0; k < 4; ++k) ok &= rd(nv, RDI_DATA) == 0xC0000000u + 96 * 4 + k;
    check(ok, "READ_IN: bank 0x17 holds the context's constant 96 (dword k = RDI address k)");
    wr(nv, RDI_INDEX, 0xCC0000 + 96 * 16);
    ok = true;
    for (uint32_t k = 0; k < 4; ++k) ok &= rd(nv, RDI_DATA) == 0xC0000000u + 96 * 4 + k;
    check(ok, "READ_IN: bank 0xCC too");
    check(live.d[96 * 4 + 3] == 0xC0000000u + 96 * 4 + 0, "READ_IN wrote the state buffer (w = RDI address 0)");
    // A bank 0x17 write afterwards leaves 0xCC.
    wr(nv, RDI_INDEX, 0x170000 + 96 * 16);
    wr(nv, RDI_DATA, 0x77);
    wr(nv, RDI_INDEX, 0xCC0000 + 96 * 16);
    check(rd(nv, RDI_DATA) == 0xC0000000u + 96 * 4, "after READ_IN a 0x17 write leaves 0xCC");
}

// One device tick of the Xbox clock.
struct Clock {
    Nv2aState& nv;
    uint64_t t = 0;
    explicit Clock(Nv2aState& n) : nv(n) { nv.device_clock = &t; nv.device_clock_hz = 716000; }
    void tick(uint64_t n = 1) { for (uint64_t i = 0; i < n; ++i) { ++t; nv.tick_timer(); } }
    uint32_t time0() { return rd(nv, PTIMER + 0x400); }
    bool intr() { return rd(nv, PTIMER + 0x100) & 1; }
    void ack() { wr(nv, PTIMER + 0x100, 1); }
};
static constexpr uint32_t TICKS_PER_MS = 716;

static void test_ptimer() {
    {   // Boot alarm: reads unmasked, latches when TIME_0 crosses it.
        auto owner = std::make_unique<Nv2aState>();
        Nv2aState& nv = *owner;
        Clock c(nv);
        check(rd(nv, PTIMER + 0x420) == 0xFFFFFFFFu, "boot ALARM_0 reads 0xFFFFFFFF");
        wr(nv, PTIMER + 0x400, 0xFEFFFFE0);
        c.tick(5 * TICKS_PER_MS);
        check(!c.intr(), "the boot alarm does not fire before TIME_0 reaches it");
        c.tick(20 * TICKS_PER_MS);   // 16.7 ms to go
        check(c.intr(), "the boot alarm latches INTR_0 bit 0 when TIME_0 crosses 0xFFFFFFE0");
        const uint32_t t = c.time0();
        check(uint32_t(t - 0xFFFFFFE0u) < 20u * TICKS_PER_MS * 1000u, "(and TIME_0 has wrapped past it)");
    }
    {   // ALARM_0 bits 4:0 read 0 and do not take part in the comparison.
        auto owner = std::make_unique<Nv2aState>();
        Nv2aState& nv = *owner;
        Clock c(nv);
        wr(nv, PTIMER + 0x420, 0x1234567F);
        check(rd(nv, PTIMER + 0x420) == 0x12345660, "ALARM_0 reads back masked");
        wr(nv, PTIMER + 0x400, 0x00002000);
        wr(nv, PTIMER + 0x420, 0x0000201F);
        c.tick(50 * TICKS_PER_MS);
        check(!c.intr(), "an unaligned alarm behind TIME_0 does not fire");
    }
    {   // An alarm in the past waits for the wrap; alarm 0 fires on the wrap.
        auto owner = std::make_unique<Nv2aState>();
        Nv2aState& nv = *owner;
        Clock c(nv);
        wr(nv, PTIMER + 0x410, 1);
        wr(nv, PTIMER + 0x400, 0x20000000);
        wr(nv, PTIMER + 0x420, 0x10000000);
        c.tick(100 * TICKS_PER_MS);
        check(!c.intr(), "an alarm in the past does not fire");
        wr(nv, PTIMER + 0x420, 0);
        wr(nv, PTIMER + 0x400, 0xFF000000);
        c.tick(10 * TICKS_PER_MS);
        check(!c.intr(), "alarm 0 waits for the wrap");
        c.tick(20 * TICKS_PER_MS);
        check(c.intr(), "alarm 0 fires when TIME_0 wraps");
    }
    {   // Exactly two firings in 5 s from just before a wrap: one per 2^32 units.
        auto owner = std::make_unique<Nv2aState>();
        Nv2aState& nv = *owner;
        Clock c(nv);
        wr(nv, PTIMER + 0x410, 2);
        wr(nv, PTIMER + 0x400, 0xFE000000);
        wr(nv, PTIMER + 0x420, 0x2000);
        int fires = 0;
        for (uint64_t i = 0; i < 5000ull * TICKS_PER_MS; ++i) {
            c.tick();
            if (c.intr()) { ++fires; c.ack(); }
        }
        check(fires == 2, "two firings in 5 s");
    }
    {   // The alarm sets INTR whether or not it is enabled; the clock ratio scales TIME.
        auto owner = std::make_unique<Nv2aState>();
        Nv2aState& nv = *owner;
        Clock c(nv);
        auto rate = [&](uint32_t num, uint32_t den) {
            wr(nv, PTIMER + 0x200, num);
            wr(nv, PTIMER + 0x210, den);
            wr(nv, PTIMER + 0x410, 0);
            wr(nv, PTIMER + 0x400, 0x1000);
            const uint32_t a = c.time0();
            c.tick(100 * TICKS_PER_MS);
            return double(c.time0() - a) / 100e6;   // units per ns
        };
        const double std_rate = rate(0xDE86, 0x1DCD), r11 = rate(1000, 1000), r21 = rate(2000, 1000);
        check(std_rate > 0.99 && std_rate < 1.01, "56966 / 7629: one TIME unit per ns");
        check(r11 > 7.3 && r11 < 7.6, "1000 / 1000: 7.47 units per ns");
        check(r21 > 3.65 && r21 < 3.8, "2000 / 1000: half of that");
        wr(nv, PTIMER + 0x200, 0);
        wr(nv, PTIMER + 0x210, 0);   // zero divisors: no crash, the clock stands still
        const uint32_t a = c.time0();
        c.tick(10 * TICKS_PER_MS);
        check(c.time0() - a < 64, "zero NUMERATOR / DENOMINATOR stop the clock");
    }
}

static void test_pfifo() {
    auto owner = std::make_unique<Nv2aState>();
    Nv2aState& nv = *owner;
    constexpr uint32_t PFIFO = 0x002000;
    std::vector<uint8_t> ram(1u << 20);
    nv.pramin_ram = ram.data();
    nv.ram_bytes = uint32_t(ram.size());
    // The push buffer's DMA object (instance 0x1000, base 0).
    wr(nv, PFIFO + pfifo::CACHE1_DMA_INSTANCE, 0x100);
    const uint32_t start = 0x100, words = 1024;
    auto w32 = [&](uint32_t a, uint32_t v) { memcpy(ram.data() + a, &v, 4); };
    w32(start, (words << 18) | 0x40000000u | 0x100);   // NO_OPERATION, non-increasing
    const uint32_t put = start + 4 + words * 4;
    wr(nv, PFIFO + pfifo::CACHE1_DMA_GET, start);
    wr(nv, PFIFO + pfifo::CACHE1_PULL0, 0);
    wr(nv, PFIFO + pfifo::CACHE1_DMA_PUT, put);
    const uint32_t get = rd(nv, PFIFO + pfifo::CACHE1_DMA_GET);
    // Hardware (nxdk_low_level_nv2a_tests pfifo CACHE1 Depth): 127 entries behind an
    // 8-byte aligned header, 126 behind an unaligned one; neither empty nor full.
    auto cache1_entries = [&] {
        return ((rd(nv, PFIFO + pfifo::CACHE1_PUT) - rd(nv, PFIFO + pfifo::CACHE1_GET)) >> 2) & 0xFFu;
    };
    check(get == start + 4 + 127 * 4, "puller stopped: the pusher stalls after 127 entries (aligned header)");
    check(cache1_entries() == 127, "puller stopped: CACHE1 PUT - GET = 127 entries");
    check(((rd(nv, PFIFO + pfifo::CACHE1_DMA_STATE) >> 18) & 0x7FF) == words - 127, "puller stopped: DMA_STATE method count");
    check((rd(nv, PFIFO + pfifo::CACHE1_STATUS) & 0x110) == 0, "puller stopped: CACHE1_STATUS neither empty nor full");
    wr(nv, PFIFO + pfifo::CACHE1_PULL0, 1);
    check(rd(nv, PFIFO + pfifo::CACHE1_DMA_GET) == start, "puller enabled again: GET is the parser's");
    check(cache1_entries() == 0 && (rd(nv, PFIFO + pfifo::CACHE1_STATUS) & 0x10), "puller enabled again: CACHE1 drained");
    {
        const uint32_t s4 = start + 4;   // an unaligned header
        w32(s4, (words << 18) | 0x40000000u | 0x100);
        wr(nv, PFIFO + pfifo::CACHE1_DMA_GET, s4);
        wr(nv, PFIFO + pfifo::CACHE1_PULL0, 0);
        wr(nv, PFIFO + pfifo::CACHE1_DMA_PUT, s4 + 4 + words * 4);
        check(rd(nv, PFIFO + pfifo::CACHE1_DMA_GET) == s4 + 4 + 126 * 4 && cache1_entries() == 126,
              "puller stopped: 126 entries behind an unaligned header");
        wr(nv, PFIFO + pfifo::CACHE1_PULL0, 1);
        wr(nv, PFIFO + pfifo::CACHE1_DMA_PUT, s4);
        wr(nv, PFIFO + pfifo::CACHE1_DMA_GET, start);
        w32(start, (words << 18) | 0x40000000u | 0x100);
    }
    // CACHE1_STATUS follows CACHE1 PUT / GET (Status Flags): empty only at 0 entries, full only at 128.
    {
        const uint32_t g = rd(nv, PFIFO + pfifo::CACHE1_GET);
        bool ok = true;
        for (uint32_t i = 0; i < 256; ++i) {
            wr(nv, PFIFO + pfifo::CACHE1_PUT, (g + i * 4) & 0x3FCu);
            const uint32_t st = rd(nv, PFIFO + pfifo::CACHE1_STATUS) & 0x110;
            ok &= st == (i == 0 ? 0x10u : i == 128 ? 0x100u : 0u);
        }
        wr(nv, PFIFO + pfifo::CACHE1_PUT, g);
        check(ok, "CACHE1_STATUS: empty only at PUT == GET, full only at 128 entries");
    }
    // A short batch is fetched whole and does not read full.
    wr(nv, PFIFO + pfifo::CACHE1_PULL0, 0);
    wr(nv, PFIFO + pfifo::CACHE1_DMA_PUT, start + 4 + 16 * 4);
    check(rd(nv, PFIFO + pfifo::CACHE1_DMA_GET) == start + 4 + 16 * 4 && !(rd(nv, PFIFO + pfifo::CACHE1_STATUS) & 0x100),
          "puller stopped: a short batch is fetched whole, not full");
    wr(nv, PFIFO + pfifo::CACHE1_PULL0, 1);

    // A read of GET with unread push buffer runs the pusher (once per PUT / GET pair).
    static int runs;
    runs = 0;
    nv.gpu_pusher = true;
    nv.pusher_sync = [](void*) { ++runs; };
    wr(nv, PFIFO + pfifo::CACHE1_DMA_PUT, put);
    rd(nv, PFIFO + pfifo::CACHE1_DMA_GET);
    rd(nv, PFIFO + pfifo::CACHE1_DMA_GET);
    check(runs == 1, "a DMA_GET read runs the pusher once per (PUT, GET) pair");
}

// PTIMER from the device clock: the value stepped tick by tick (no
// divisions) equals the direct (t / hz) * 1e9 + (t % hz) * 1e9 / hz,
// across second boundaries and after jumps.
static void test_ptimer_clock_steps() {
    auto nv_owner = std::make_unique<Nv2aState>();   // ~1 MB: not on the stack (MSVC's is 1 MB)
    Nv2aState& nv = *nv_owner;
    uint64_t t = 0;
    nv.device_clock = &t;
    nv.device_clock_hz = 716000;
    const uint64_t hz = 716000, NS = 1000000000ull;
    uint64_t bad = 0;
    const uint64_t starts[] = {0, hz - 10, 123456789, 5000000000ull};
    for (uint64_t start : starts) {
        t = start;
        for (int i = 0; i < 1'000'000; ++i, ++t) {
            if (i % 1000 == 7) t += 3;   // a jump: the direct path
            if (nv.ptimer_clock_ns() != (t / hz) * NS + (t % hz) * NS / hz) ++bad;
        }
    }
    check(bad == 0, "PTIMER clock stepped per tick equals the direct value");
}

// tick_fifo() walks the push buffer to PUT and counts its method dwords
// (increasing and non-increasing commands).
// CACHE1_DMA_SUBROUTINE holds bits 31:2 of a write and bit 1 reads 0
// (hardware: nxdk_low_level_nv2a_tests); the state bit is stored as written.
static void test_dma_subroutine_mask() {
    auto owner = std::make_unique<Nv2aState>();
    Nv2aState& nv = *owner;
    const uint32_t reg = 0x2000 + pfifo::CACHE1_DMA_SUBROUTINE;
    wr(nv, reg, 0xFFFFFFFE);
    check(rd(nv, reg) == 0xFFFFFFFC, "DMA_SUBROUTINE: bits 31:2 held, bit 1 reads 0");
    wr(nv, reg, 0x00000003);
    check(rd(nv, reg) == 0x00000001, "DMA_SUBROUTINE: state bit stored");
}

// 0x410000-0x5FFFFF holds no register: reads give 0x10, writes do nothing.
static void test_unmapped_read() {
    auto owner = std::make_unique<Nv2aState>();
    Nv2aState& nv = *owner;
    for (uint32_t off : { 0x410000u, 0x411D90u, 0x5F0000u, 0x5FFFFCu }) {
        wr(nv, off, 0xFFFFFFFF);
        check(rd(nv, off) == 0x10, "0x410000-0x5FFFFF reads 0x10");
    }
}

// CACHE0: the bits each register holds, and STATUS from PUT and GET.
static void test_cache0_registers() {
    auto owner = std::make_unique<Nv2aState>();
    Nv2aState& nv = *owner;
    static constexpr struct { uint32_t reg, ones; } REGS[] = {
        { pfifo::CACHE0_PUSH0, 0x1 }, { pfifo::CACHE0_PUSH1, 0x1F }, { pfifo::CACHE0_PUT, 0x4 }, { pfifo::CACHE0_STATUS, 0x10 },
        { pfifo::CACHE0_PULL0, 0x1 }, { pfifo::CACHE0_PULL1, 0x3 }, { pfifo::CACHE0_HASH, 0x1FFFF }, { pfifo::CACHE0_GET, 0x4 },
        { pfifo::CACHE0_ENGINE, 0x33333333 }, { pfifo::CACHE0_ADDR, 0xFFFC }, { pfifo::CACHE0_DATA, 0xFFFFFFFF },
    };
    for (const auto& r : REGS) check(rd(nv, 0x2000 + r.reg) == (r.reg == pfifo::CACHE0_STATUS ? 0x10u : 0u), "CACHE0: initial value");
    for (const auto& r : REGS) wr(nv, 0x2000 + r.reg, 0xFFFFFFFF);
    for (const auto& r : REGS) check(rd(nv, 0x2000 + r.reg) == r.ones, "CACHE0: the bits held after all ones");
    wr(nv, 0x2000 + pfifo::CACHE0_GET, 0);
    check(rd(nv, 0x2000 + pfifo::CACHE0_STATUS) == 0x100, "CACHE0: STATUS full with PUT one entry past GET");
    for (const auto& r : REGS) wr(nv, 0x2000 + r.reg, 0);
    for (const auto& r : REGS) check(rd(nv, 0x2000 + r.reg) == (r.reg == pfifo::CACHE0_STATUS ? 0x10u : 0u), "CACHE0: zeros");
}

static void test_fifo_drain() {
    auto owner = std::make_unique<Nv2aState>();
    Nv2aState& nv = *owner;
    std::vector<uint8_t> ram(1u << 20);
    const uint32_t start = 0x10000;
    const uint32_t words[] = {
        (1u << 18) | NV097_SET_BLEND_ENABLE, 1,                                    // increasing, 1 dword
        (2u << 18) | NV097_SET_DEPTH_TEST_ENABLE, 1, 0x203,                        // increasing, 2 dwords
        0x40000000u | (3u << 18) | NV097_CLEAR_SURFACE, 0xF0, 0x03, 0xF3,          // non-increasing, 3 dwords
    };
    std::memcpy(ram.data() + start, words, sizeof words);
    const uint32_t put = start + uint32_t(sizeof words);
    nv.pfifo_regs[pfifo::CACHE1_DMA_PUSH / 4] = 1;
    nv.pfifo_regs[pfifo::CACHE1_PUSH0 / 4] = 1;
    nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] = start;
    nv.pfifo_regs[pfifo::CACHE1_DMA_PUT / 4] = put;
    wr(nv, 0x400000 + pgraph_ctl::FIFO, 1);
    // PGRAPH holds no channel: CONTEXT_SWITCH, channel 0 trapped, nothing taken.
    for (int i = 0; i < 10; i++) nv.tick_fifo(ram.data(), uint32_t(ram.size()));
    check(nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] == start, "tick_fifo: waits while PGRAPH holds no channel");
    check(NV_TEST(rd(nv, 0x400000 + pgraph_ctl::INTR), NV_PGRAPH_INTR_CONTEXT_SWITCH), "tick_fifo: CONTEXT_SWITCH raised");
    check(NV_GET(rd(nv, 0x400000 + pgraph_ctl::TRAPPED_ADDR), NV_PGRAPH_TRAPPED_ADDR_CHID) == 0, "CONTEXT_SWITCH: channel 0 trapped");
    check(rd(nv, 0x400000 + pgraph_ctl::STATUS) == 0, "CONTEXT_SWITCH: PGRAPH idle while it waits");
    // pbkit's handler: FIFO access off, the interrupt acknowledged, the channel made PGRAPH's, FIFO access on.
    wr(nv, 0x400000 + pgraph_ctl::FIFO, 0);
    wr(nv, 0x400000 + pgraph_ctl::INTR, NV_PLACE(NV_PGRAPH_INTR_CONTEXT_SWITCH));
    check(nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] == start && rd(nv, 0x400000 + pgraph_ctl::INTR) == 0,
          "CONTEXT_SWITCH: no run and no new interrupt while FIFO access is off");
    wr(nv, 0x400000 + pgraph_ctl::CTX_USER, 0);
    wr(nv, 0x400000 + pgraph_ctl::CTX_CONTROL, NV_PLACE(NV_PGRAPH_CTX_CONTROL_DEVICE_ENABLED) | NV_PLACE(NV_PGRAPH_CTX_CONTROL_CHID_VALID));
    check(rd(nv, 0x400000 + pgraph_ctl::CTX_CONTROL) == 0x10110000u, "CTX_CONTROL: CHANGE_AVAILABLE with the slice expired");
    wr(nv, 0x400000 + pgraph_ctl::FIFO, 1);   // (the release runs the pusher)
    check(nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] == put, "tick_fifo: DMA_GET reaches PUT");
    check(nv.diag_methods == 6, "tick_fifo: counts the method dwords");
}

// A context save writes CTX_USER into the image's word 0; a load takes CTX_USER from it.
static void test_ctx_word0() {
    auto owner = std::make_unique<Nv2aState>();
    Nv2aState& nv = *owner;
    const uint32_t inst = 0x100, word0 = 0x700000 + (inst << 4);
    wr(nv, 0x400000 + pgraph_ctl::CTX_POINTER, inst);
    wr(nv, word0, 1);
    wr(nv, 0x400000 + pgraph_ctl::CTX_USER, 0x06000000);
    wr(nv, 0x400000 + pgraph_ctl::CTX_TRIGGER, NV_PLACE(NV_PGRAPH_CHANNEL_CTX_TRIGGER_WRITE_OUT));
    check(rd(nv, word0) == 0x06000000, "context save: CTX_USER into word 0");
    wr(nv, word0, 0x05000000);
    wr(nv, 0x400000 + pgraph_ctl::CTX_TRIGGER, NV_PLACE(NV_PGRAPH_CHANNEL_CTX_TRIGGER_READ_IN));
    check(rd(nv, 0x400000 + pgraph_ctl::CTX_USER) == 0x05000000, "context load: CTX_USER from word 0");
}

// CACHE1 pointers written by the guest survive enabling PUSH0, zero ones
// included.  A second device set-up on channel 0: RAMFC still holds the
// first push buffer's GET; the guest writes DMA_PUT = DMA_GET = 0 and
// enables PUSH0.  Reloading the context there brought back the stale
// GET, and the GPU pusher looped through the old buffer, never meeting
// the new PUT.  A select of another channel (PUSH1) still loads the
// context; PUSH1 of the same channel and PUSH0 load it only with no
// pointers written since.
static void test_cache1_pointers() {
    auto nv_owner = std::make_unique<Nv2aState>();
    Nv2aState& nv = *nv_owner;
    constexpr uint32_t PFIFO = 0x002000;
    const uint32_t ramfc_reg = 0x00890110, ctx = 0x11000;   // channel 0's RAMFC entry (bits 8:2)
    const uint32_t stale_put = 0x037EC7C8, stale_get = 0x037EC000;
    std::memcpy(nv.pramin + ctx + 0, &stale_put, 4);
    std::memcpy(nv.pramin + ctx + 4, &stale_get, 4);
    auto w = [&](uint32_t off, uint32_t v) { wr(nv, PFIFO + off, v); };
    auto get = [&] { return nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4]; };
    auto put = [&] { return nv.pfifo_regs[pfifo::CACHE1_DMA_PUT / 4]; };
    w(0x0214, ramfc_reg);
    w(pfifo::CACHE1_PUSH1, 0);   // channel select: the context loads
    check(get() == stale_get && put() == stale_put, "PUSH1: CACHE1 pointers from RAMFC");
    w(pfifo::CACHE1_PUSH0, 0);
    w(pfifo::CACHE1_DMA_PUT, 0);
    w(pfifo::CACHE1_DMA_GET, 0);
    w(pfifo::CACHE1_PUSH0, 1);
    check(get() == 0 && put() == 0, "PUSH0 after DMA_PUT = DMA_GET = 0: the written pointers stay");
    check(nv.fifo_get == 0, "the pusher's position is the written GET");
    w(pfifo::CACHE1_PUSH1, 0);   // the same channel again: the written pointers stay
    check(get() == 0 && put() == 0, "PUSH1 of the same channel: the written pointers stay");
    nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] = 0;   // emptied without a guest write
    nv.pfifo_regs[pfifo::CACHE1_DMA_PUT / 4] = 0;
    w(pfifo::CACHE1_PUSH0, 1);
    check(get() == stale_get, "PUSH0 with no pointers written: the context loads");
    check(nv.fifo_get == stale_get, "the pusher's position follows the loaded GET");
    w(pfifo::CACHE1_DMA_PUT, 0x1000);
    w(pfifo::CACHE1_DMA_GET, 0x1000);
    std::memcpy(nv.pramin + ctx + 128 + 4, &stale_get, 4);   // channel 2's context
    w(pfifo::CACHE1_PUSH1, 2);   // another channel: its context loads
    check(get() == stale_get && nv.fifo_get == stale_get, "PUSH1 of another channel: its context loads");
}

// PMC_ENABLE keeps only its writable bits (pmc_clear on hardware: FFFFFFFFh
// reads back 13111113h, 11111110h as written).
static void test_pmc_enable() {
    auto owner = std::make_unique<Nv2aState>();
    Nv2aState& nv = *owner;
    wr(nv, pmc::ENABLE, 0xFFFFFFFFu);
    check(rd(nv, pmc::ENABLE) == 0x13111113u, "PMC_ENABLE: FFFFFFFF reads back 13111113");
    wr(nv, pmc::ENABLE, 0x11111110u);
    check(rd(nv, pmc::ENABLE) == 0x11111110u, "PMC_ENABLE: 11111110 reads back as written");
}

int main() {
    test_pmc_enable();
    test_pfifo();
    test_rdi();
    test_ptimer();
    test_ptimer_clock_steps();
    test_dma_subroutine_mask();
    test_unmapped_read();
    test_cache0_registers();
    test_fifo_drain();
    test_ctx_word0();
    test_cache1_pointers();
    if (g_bad) { std::printf("%d check(s) failed\n", g_bad); return 1; }
    std::printf("test_nv2a_rdi_ptimer: ok\n");
    return 0;
}
