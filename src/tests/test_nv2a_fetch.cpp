// test_nv2a_fetch — the lag model's CPU-thread fetch (nv2a_fetch.hpp)
// against the push buffer parser (pushbuf_parse.glsl, its C++ build).
//
// The stall scanner must stop where the parser stops (render-thread design
// 3.3, change 2): at the end of the kicked push buffer, behind a software
// method trap once CACHE1 holds 128 entries or GET reaches PUT, in front of
// FLIP_STALL, at a DMA fault, with the same GET, partial method, SUBROUTINE,
// flip counters, subchannel classes and CACHE1 count.  Push buffers are
// generated from a seed (classes bound through RAMHT, flip counters, traps
// with more than 128 entries behind them, flip stalls, JUMP / CALL / RETURN,
// non-increasing runs, parse errors) and played as a guest would: kicks at
// command boundaries, sometimes several while the pusher is stalled, then
// the release (trap acknowledged; INCREMENT READ_3D).  After each run the two
// are compared.
//
// The parser reads the push buffer from the scanner's fetch source
// (Nv2aCpuPusher::fetch): in some runs the fetched RAM is overwritten
// before the parser runs, which must change nothing.  Its fence writes are
// logged, not made (Nv2aCpuPusher::fence_log).  No GPU: the CPU parser only.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include "gpu/nv2a_cpu_pusher.hpp"
#include "gpu/nv2a_fetch.hpp"
#include "gpu/nv2a_vk_renderer.hpp"

using namespace xbox;

namespace {

int g_bad = 0;
// The stops the generated buffers reached (status 0..4), so that the test is
// known to cover them, and the traps that filled CACHE1.
uint32_t g_stops[5] = {}, g_trap_full = 0, g_trap_fills = 0;
void check(bool ok, const char* what, uint32_t seed, uint32_t step) {
    if (ok) return;
    if (g_bad < 20) std::printf("FAIL seed %u step %u: %s\n", seed, step, what);
    ++g_bad;
}

constexpr uint32_t RAM = 4u << 20;
constexpr uint32_t PB_BASE = 0x100000, PB_BYTES = 0x40000;   // the push buffer (a ring)
constexpr uint32_t PRAMIN = 0x300000;                         // instance memory
constexpr uint32_t RAMHT_REG = 0x10;                          // RAMHT at PRAMIN + 0x1000, 4 KB
constexpr uint32_t SEM = 0x200000;                            // semaphore / notifier target

struct Rng {
    uint32_t s;
    uint32_t next() { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
    uint32_t below(uint32_t n) { return next() % n; }
};

struct Rig {
    std::vector<uint8_t> ram = std::vector<uint8_t>(RAM);
    std::vector<uint32_t> state = std::vector<uint32_t>(GpuBufferLayout::TOTAL_SIZE / 4);
    Nv2aCpuPusher parser;
    PfifoControlBlock* c = nullptr;
    Nv2aStallScanner scan;
    Nv2aFetchSource src;
    std::vector<Nv2aFenceWrite> fences;
    uint32_t frame = 0;

    void w32(uint32_t a, uint32_t v) { memcpy(ram.data() + a, &v, 4); }
    uint32_t r32(uint32_t a) const { uint32_t v; memcpy(&v, ram.data() + a, 4); return v; }

    Rig() {
        Nv2aVkRenderer::power_on_state(state.data());
        c = reinterpret_cast<PfifoControlBlock*>(reinterpret_cast<uint8_t*>(state.data()) + GpuBufferLayout::CTL_OFFSET);
        parser.state_dwords = GpuBufferLayout::TOTAL_SIZE / 4;
        parser.refresh[0] = {GpuBufferLayout::CTL_OFFSET / 4, GpuBufferLayout::CTL_SIZE / 4};
        parser.refresh_n = 1;
        // RAMHT: handle → instance (class in its first dword).
        const struct { uint32_t handle, inst, cls; } objs[] = {
            {0x11, 0x2000, 0x97}, {0x22, 0x2010, 0x44}, {0x33, 0x2020, 0x62}, {0x44, 0x2030, 0x97},
            {0x55, 0x2040, 0x02},   // a DMA object (class 2), for the semaphore / notifiers
        };
        uint32_t e = 0x1000;
        for (const auto& o : objs) {
            w32(PRAMIN + e, o.handle);
            w32(PRAMIN + e + 4, 0x80000000u | (o.inst >> 4));
            w32(PRAMIN + o.inst, o.cls);
            e += 8;
        }
        // The DMA object 0x55: base SEM (frame [31:12], flags [31:20] = 0).
        w32(PRAMIN + 0x2040 + 8, SEM);
    }

    // One render() of the CPU parser, as Nv2aVkRenderer::render sets it up
    // (the raster passes left out: the generated push buffers draw nothing).
    void render(uint32_t put, uint32_t& get, uint32_t& subr, uint32_t& surface, bool& trapped, bool trap_fill = false) {
        parser.trap_fill = trap_fill;
        c->dma_put = put;
        c->dma_get = get;
        c->dma_base = PB_BASE;
        c->subroutine = subr;
        c->ramht = RAMHT_REG;
        c->pramin_base = PRAMIN;
        c->ram_size = RAM;
        c->dirty_count = 0;
        c->pgraph_surface = surface;
        c->dma_limit = 0xFFFFFFFFu;
        c->clear_slots = PfifoControlBlock::CLEAR_SLOTS;
        c->trap_pending = 0;
        c->status = put != get || c->cache1_count != 0 ? 1 : 0;
        for (int i = 0; c->status == 1 && i < 100000; ++i) {
            c->loop_budget = 0;
            parser.dispatch(state.data(), ram.data(), RAM, ++frame);
            c->dirty_count = 0;
        }
        get = c->dma_get;
        subr = c->subroutine;
        surface = c->pgraph_surface;
        trapped = trap_fill || c->trap_pending != 0;
    }
};

// The push buffer, written as a guest writes it: commands at a write
// position, the ring wrapped with a JUMP to its start.
struct Writer {
    Rig& rig;
    Rng& rng;
    uint32_t pos = 0;      // GET offset of the next command
    uint32_t kelvin_subch = 0;
    std::vector<uint32_t> cmd;

    void header(uint32_t subch, uint32_t method, uint32_t count, bool nonincreasing = false) {
        cmd.push_back((nonincreasing ? 0x40000000u : 0u) | (count << 18) | (subch << 13) | method);
    }
    void method1(uint32_t subch, uint32_t method, uint32_t d) { header(subch, method, 1); cmd.push_back(d); }

    // One generated command (or a few).
    void gen(bool flips) {
        const uint32_t k = rng.below(100);
        const uint32_t sc = rng.below(4);
        if (k < 8) {   // SET_OBJECT
            static const uint32_t handles[] = {0x11, 0x22, 0x33, 0x44, 0x99 /* not in RAMHT */};
            method1(sc, 0x0000, handles[rng.below(5)]);
        } else if (k < 16) {   // a trap (also on a non-Kelvin subchannel: then none)
            method1(sc, 0x0100, 1 + rng.below(5));
        } else if (k < 22) {   // NO_OPERATION without a parameter
            method1(sc, 0x0100, 0);
        } else if (k < 30 && flips) {   // flip counters
            const uint32_t m = 0x0120 + 4 * rng.below(4);
            method1(sc, m, rng.below(4));
        } else if (k < 36 && flips) {   // FLIP_STALL (with the modulo set up, sometimes)
            if (rng.below(2)) { method1(sc, 0x0128, 2 + rng.below(2)); method1(sc, 0x012C, 0); }
            method1(sc, 0x0130, 0);
        } else if (k < 44) {   // a long increasing run of Kelvin state
            const uint32_t n = 1 + rng.below(300);
            header(sc, 0x1A00, n > 64 ? 64 : n);   // (fog / misc registers)
            for (uint32_t i = 0; i < (n > 64 ? 64 : n); ++i) cmd.push_back(rng.next());
        } else if (k < 52) {   // a non-increasing run (SET_COLOR_CLEAR_VALUE)
            const uint32_t n = 1 + rng.below(200);
            header(sc, 0x1D90, n, true);
            for (uint32_t i = 0; i < n; ++i) cmd.push_back(rng.next());
        } else if (k < 56) {   // a run with a trap inside (increasing: NO_OPERATION, then flips...)
            header(sc, 0x00FC, 3);   // 0x00FC, 0x0100 (trap if Kelvin), 0x0104 (NOTIFY)
            cmd.push_back(rng.next());
            cmd.push_back(1);
            cmd.push_back(0);
        } else if (k < 60) {   // SET_REFERENCE, semaphore release
            method1(sc, 0x0050, rng.next());
            method1(sc, 0x01A4, 0x55);   // SET_CONTEXT_DMA_SEMAPHORE
            method1(sc, 0x1D6C, 4 * rng.below(16));
            method1(sc, 0x1D70, rng.next());
        } else if (k < 62) {   // NOP headers, a parse error
            cmd.push_back(0);
            if (rng.below(4) == 0) cmd.push_back(0x00000003u);
        } else if (k < 64) {   // CALL a subroutine (written right here, jumped over)
            // [JUMP over] [sub: run, RETURN] [CALL sub]
            const uint32_t sub = pos + 4 * uint32_t(cmd.size()) + 4;
            std::vector<uint32_t> body;
            body.push_back((2u << 18) | (sc << 13) | 0x1A00);
            body.push_back(rng.next());
            body.push_back(rng.next());
            body.push_back(0x00020000u);   // RETURN
            cmd.push_back(((sub + 4 * uint32_t(body.size())) & ~3u) | 1u);   // JUMP over the body
            for (uint32_t v : body) cmd.push_back(v);
            cmd.push_back(sub | 2u);   // CALL
        } else {   // pattern-class work on a subchannel (NV044 colour: PGRAPH 0xB10)
            method1(sc, 0x0310, rng.next());
        }
    }
    // Where the next batch of commands (at most BATCH bytes) goes: on at
    // pos, or (a JUMP to the start written there) at 0.
    static constexpr uint32_t BATCH = 0x4000;
    uint32_t next_start() const { return pos + BATCH > PB_BYTES ? 0 : pos; }
    // Room for a batch without overwriting [get, put), the commands not
    // fetched yet.
    bool room(uint32_t get, uint32_t put) const {
        const uint32_t start = next_start();
        if (get <= put) return start != 0 || BATCH <= get || get == put;
        return start == put && put + BATCH <= get;
    }
    void begin() {
        if (next_start() == 0 && pos != 0) {
            rig.w32(PB_BASE + pos, 0x00000001u);   // JUMP 0
            pos = 0;
        }
    }
    // Write the commands at pos; returns the new write position (a command
    // boundary).
    uint32_t flush() {
        for (uint32_t v : cmd) { rig.w32(PB_BASE + pos, v); pos += 4; }
        cmd.clear();
        return pos;
    }
};

void run_seed(uint32_t seed, bool flip_fill, bool scramble, bool parser_flip_fill) {
    Rig rig;
    Rng rng{seed * 2654435761u + 1};
    Writer w{rig, rng, 0, 0, {}};
    rig.scan.flip_fill = flip_fill;
    rig.parser.flip_fill = parser_flip_fill;
    rig.parser.fetch = &rig.src;
    rig.parser.fence_log = &rig.fences;
    uint32_t get = 0, subr = 0, surface = 0x300;   // modulo 3
    rig.scan.surface = surface;
    bool trapped = false;
    uint32_t stall = 0;
    uint32_t put = 0;
    for (uint32_t step = 0; step < 400; ++step) {
        // The guest: more commands and a kick, or a release.
        const bool stalled = trapped || stall == Nv2aStallScanner::FLIP;
        const bool release = stalled && (rng.below(3) != 0 || !w.room(get, put));
        if (!stalled && !w.room(get, put)) { check(false, "generator: no room while idle", seed, step); break; }
        if (release) {
            if (trapped) trapped = false;
            else {
                surface = Nv2aStallScanner::increment_read(surface);   // INCREMENT READ_3D
                rig.scan.surface = surface;
            }
        } else {
            const uint32_t n = 1 + rng.below(12);
            w.begin();
            for (uint32_t i = 0; i < n; ++i) w.gen(true);
            put = w.flush();
            // (As the lag model: behind a trap a kick only fills CACHE1, up
            // to its depth; at a flip stall it does nothing, unless the flag
            // fills there.)
            if (trapped && (put == get || rig.c->cache1_count >= Nv2aStallScanner::CACHE1_DEPTH)) continue;
            if (!trapped && stall == Nv2aStallScanner::FLIP && !flip_fill) continue;
        }
        const bool trap_fill = trapped && !release;
        if (!trap_fill && put == get && rig.c->cache1_count == 0) continue;
        // The fetch, then the puller over what was fetched.
        Nv2aStallScanner::Env env;
        env.ram = rig.ram.data();
        env.ram_mask = RAM - 1;
        env.base = PB_BASE;
        env.put = put;
        env.ramht = RAMHT_REG;
        env.pramin_base = PRAMIN;
        rig.src.clear();
        const uint32_t predicted = rig.scan.run(env, &rig.src, trap_fill);
        if (trap_fill) ++g_trap_fills;
        std::vector<uint8_t> saved;
        if (scramble && rng.below(2)) {   // the guest overwrites what was fetched
            saved = rig.ram;
            for (const auto& sg : rig.src.segs)
                for (uint32_t i = 0; i < sg.n; ++i) rig.w32(PB_BASE + sg.start + 4 * i, rng.next());
        }
        rig.fences.clear();
        rig.render(put, get, subr, surface, trapped, trap_fill);
        if (!saved.empty()) rig.ram = saved;
        stall = rig.c->status >= 2 ? rig.c->status : 0;
        if (rig.c->status < 5) ++g_stops[rig.c->status];
        if (rig.c->status == 2 && rig.c->cache1_count == Nv2aStallScanner::CACHE1_DEPTH) ++g_trap_full;
        char what[256];
        std::snprintf(what, sizeof what, "status scanner %u parser %u", predicted, rig.c->status);
        check(predicted == rig.c->status, what, seed, step);
        std::snprintf(what, sizeof what, "GET scanner 0x%X parser 0x%X", rig.scan.get, get);
        check(rig.scan.get == get, what, seed, step);
        std::snprintf(what, sizeof what, "CACHE1 scanner %u parser %u", rig.scan.qcount, rig.c->cache1_count);
        check(rig.scan.qcount == rig.c->cache1_count, what, seed, step);
        check(rig.scan.pc == rig.c->partial_count && (rig.scan.pc == 0 || rig.scan.pm == rig.c->partial_method),
              "partial method", seed, step);
        check(rig.scan.subr == subr, "SUBROUTINE", seed, step);
        std::snprintf(what, sizeof what, "flip counters scanner 0x%X parser 0x%X", rig.scan.surface, surface);
        check(rig.scan.surface == surface, what, seed, step);
        for (int i = 0; i < 8; ++i) check(rig.scan.cls[i] == rig.c->subchan_class[i], "subchannel class", seed, step);
        check(trapped == (predicted == Nv2aStallScanner::TRAP), "trap", seed, step);
        if (trap_fill) check(rig.c->cache1_count <= Nv2aStallScanner::CACHE1_DEPTH, "fill bounded", seed, step);
        // Fence writes are logged, not made.
        for (const auto& f : rig.fences) check(f.addr >= SEM && f.addr < SEM + 0x1000 && rig.r32(f.addr) == 0,
                                               "fence write logged only", seed, step);
    }
}


// A fixed case: a trap with more than 128 entries behind it, then a flip
// stall: the stop points by hand, and fill at the flip stall (flag).
void fixed_case(bool flip_fill) {
    Rig rig;
    rig.scan.flip_fill = rig.parser.flip_fill = flip_fill;
    rig.parser.fetch = &rig.src;
    rig.parser.fence_log = &rig.fences;
    std::vector<uint32_t> pb;
    auto m1 = [&](uint32_t m, uint32_t d) { pb.push_back((1u << 18) | m); pb.push_back(d); };
    m1(0x0000, 0x11);                                  // Kelvin on subchannel 0
    m1(0x0128, 2);                                     // modulo 2, read 0, write 0: FLIP_STALL stalls
    m1(0x0100, 7);                                     // a trap
    pb.push_back((200u << 18) | 0x40000000u | 0x1D90); // 200 entries behind it
    for (int i = 0; i < 200; ++i) pb.push_back(uint32_t(i));
    m1(0x0130, 0);                                     // FLIP_STALL
    m1(0x1D90, 0xAA);
    for (size_t i = 0; i < pb.size(); ++i) rig.w32(PB_BASE + uint32_t(4 * i), pb[i]);
    const uint32_t put = uint32_t(4 * pb.size());
    uint32_t get = 0, subr = 0, surface = 0;
    bool trapped = false;
    Nv2aStallScanner::Env env;
    env.ram = rig.ram.data(); env.ram_mask = RAM - 1; env.base = PB_BASE; env.put = put;
    env.ramht = RAMHT_REG; env.pramin_base = PRAMIN;
    rig.src.clear();
    uint32_t st = rig.scan.run(env, &rig.src);
    rig.render(put, get, subr, surface, trapped);
    check(st == Nv2aStallScanner::TRAP && rig.c->status == 2 && trapped, "fixed: trap", 0, 0);
    check(rig.c->cache1_count == 128 && rig.scan.qcount == 128, "fixed: CACHE1 full at the trap", 0, 0);
    check(get == 6 * 4 + 4 + 128 * 4 && rig.scan.get == get, "fixed: GET is the fetch position (128 entries on)", 0, 0);
    // Release: drain, then on to FLIP_STALL.
    rig.src.clear();
    st = rig.scan.run(env, &rig.src);
    rig.render(put, get, subr, surface, trapped);
    check(st == Nv2aStallScanner::FLIP && rig.c->status == 3, "fixed: flip stall after the release", 0, 0);
    if (!flip_fill) {
        // (Its header read: GET at its data dword.)
        check(get == 6 * 4 + 4 + 200 * 4 + 4 && rig.scan.get == get && rig.c->cache1_count == 0,
              "fixed: GET stays in front of FLIP_STALL", 0, 0);
    } else {
        check(get == put && rig.scan.get == get && rig.c->cache1_count == 2 && rig.scan.qcount == 2,
              "fixed: with the flag, FLIP_STALL and what follows in CACHE1", 0, 0);
    }
    // INCREMENT READ_3D: on to the end.
    surface = Nv2aStallScanner::increment_read(surface);
    rig.scan.surface = surface;
    rig.src.clear();
    st = rig.scan.run(env, &rig.src);
    rig.render(put, get, subr, surface, trapped);
    check(st == Nv2aStallScanner::IDLE && rig.c->status == 0 && get == put && rig.scan.get == put,
          "fixed: idle after INCREMENT", 0, 0);
}

} // namespace

int main() {
    fixed_case(false);
    fixed_case(true);
    for (uint32_t seed = 1; seed <= 40; ++seed) run_seed(seed, false, seed % 2 == 0, false);
    for (uint32_t seed = 41; seed <= 50; ++seed) run_seed(seed, true, true, true);
    // The comparison catches a disagreement: a scanner that fills at flip
    // stalls against a parser that does not.
    {
        const int bad = g_bad;
        g_bad = 100;   // (quiet: failures print only below 20)
        run_seed(51, true, false, false);
        const bool caught = g_bad > 100;
        g_bad = bad;
        if (!caught) { std::printf("FAIL a disagreement went unnoticed\n"); ++g_bad; }
    }
    std::printf("test_nv2a_fetch: stops idle %u trap %u (CACHE1 full %u; kicks filling behind a trap %u) flip %u "
                "fault %u\n", g_stops[0], g_stops[2], g_trap_full, g_trap_fills, g_stops[3], g_stops[4]);
    if (!g_stops[0] || !g_stops[2] || !g_trap_full || !g_trap_fills || !g_stops[3]) { std::printf("FAIL coverage\n"); ++g_bad; }
    std::printf("test_nv2a_fetch: %s (%d failures)\n", g_bad ? "FAILED" : "all passed", g_bad);
    return g_bad ? 1 : 0;
}
