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
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include "gpu/nv2a_cpu_pusher.hpp"
#include "gpu/nv2a_fetch.hpp"
#include "gpu/nv2a_vk_renderer.hpp"
#include "nv2a_pushbuf_gen.hpp"

using namespace systems::xbox;
using namespace nv2a_gen;

namespace {

int g_bad = 0;
// The stops the generated buffers reached (status 0..4), so that the test is
// known to cover them, and the traps that filled CACHE1.
uint32_t g_stops[5] = {}, g_trap_full = 0, g_trap_fills = 0, g_sem_writes = 0;
void check(bool ok, const char* what, uint32_t seed, uint32_t step) {
    if (ok) return;
    if (g_bad < 20) std::printf("FAIL seed %u step %u: %s\n", seed, step, what);
    ++g_bad;
}

struct Rig {
    std::vector<uint8_t> ram = std::vector<uint8_t>(RAM);
    std::vector<uint32_t> state = std::vector<uint32_t>(GpuBufferLayout::TOTAL_SIZE / 4);
    Nv2aCpuPusher parser;
    PfifoControlBlock* c = nullptr;
    Nv2aStallScanner scan;
    Nv2aFetchSource src;
    std::vector<Nv2aFenceWrite> fences;
    uint32_t frame = 0;
    uint32_t debug7 = 0;   // NV_PGRAPH_DEBUG_7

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
            {0x66, 0x2050, 0x9F},   // an image blit
        };
        for (const auto& o : objs) {
            const uint32_t e = 0x1000 + o.handle * 8;   // its hashed entry (nv2a_ramht.glsl: a handle below 512 hashes to itself)
            w32(PRAMIN + e, o.handle);
            w32(PRAMIN + e + 4, 0x80000000u | (o.inst >> 4));
            w32(PRAMIN + o.inst, o.cls);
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
        c->pgraph_debug7 = debug7;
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

using Writer = nv2a_gen::Writer<Rig>;

void run_seed(uint32_t seed, bool flip_fill, bool scramble, bool parser_flip_fill) {
    Rig rig;
    Rng rng{seed * 2654435761u + 1};
    Writer w{rig, rng, 0, 0, {}};
    rig.scan.flip_fill = flip_fill;
    rig.parser.flip_fill = parser_flip_fill;
    rig.parser.fetch = &rig.src;
    rig.parser.fence_log = &rig.fences;
    uint32_t get = 0, subr = 0, surface = 0x30000000;   // modulo 3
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
        // The trap the run raised, as the lag model's commit takes it from the scanner.
        if (!trap_fill && rig.c->trap_pending != 0)
            check(rig.scan.trap_new && rig.scan.trap_nsource == rig.c->trap_pending && rig.scan.trap_addr == rig.c->trap_addr &&
                  rig.scan.trap_data == rig.c->trap_data, "trap record", seed, step);
        else
            check(!rig.scan.trap_new, "no trap record", seed, step);
        if (trap_fill) check(rig.c->cache1_count <= Nv2aStallScanner::CACHE1_DEPTH, "fill bounded", seed, step);
        // A run with no other RAM writes: its fence writes are the scanner's semaphore writes.
        if (!rig.scan.uncovered) {
            bool same = rig.scan.sem_writes.size() == rig.fences.size();
            for (size_t i = 0; same && i < rig.fences.size(); ++i)
                same = rig.fences[i].kind == Nv2aFenceWrite::PLAIN && rig.fences[i].addr == rig.scan.sem_writes[i].addr &&
                       rig.fences[i].value == rig.scan.sem_writes[i].value;
            check(same, "semaphore writes", seed, step);
            g_sem_writes += uint32_t(rig.scan.sem_writes.size());
        }
        // Fence writes are logged, not made.
        for (const auto& f : rig.fences) check(f.addr >= SEM && f.addr < SEM + 0x1000 && rig.r32(f.addr) == 0,
                                               "fence write logged only", seed, step);
        // The guest's handler of a pusher error (the generator's parse
        // errors), as pbkit's: GET past the command, DMA_STATE cleared.
        if (rig.c->status == Nv2aStallScanner::FAULT) {
            get += 4;
            rig.scan.get = get;
            stall = 0;
        }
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
    // NO_OPERATION 7 on subchannel 0: a software method (NOTIFICATION), recorded as the parser's.
    check(rig.c->trap_pending == 1u && rig.c->trap_addr == NV097_NO_OPERATION && rig.c->trap_data == 7u, "fixed: the parser's trap record", 0, 0);
    check(rig.scan.trap_new && rig.scan.trap_nsource == 1u && rig.scan.trap_addr == NV097_NO_OPERATION && rig.scan.trap_data == 7u,
          "fixed: the scanner's trap record", 0, 0);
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

// Method errors (nv2a_method_error.glsl): the parser and the scanner stop at
// them as at a trap, with the error's NSOURCE, and the method has no effect.
void method_error_case() {
    Rig rig;
    rig.parser.fetch = &rig.src;
    rig.parser.fence_log = &rig.fences;
    std::vector<uint32_t> pb;
    auto m1 = [&](uint32_t sc, uint32_t m, uint32_t d) { pb.push_back((1u << 18) | (sc << 13) | m); pb.push_back(d); };
    m1(0, 0x0000, 0x11);    // Kelvin on subchannel 0
    m1(0, 0x176C, 0x42);    // diffuse: float x4
    m1(0, 0x176C, 0x10);    // UB_D3D x1: refused (DATA_ERROR)
    m1(0, 0x1D90, 1);
    m1(0, 0x028C, 0x01020700u);   // final combiner G = register 7, no alpha bit: taken
    m1(0, 0x0AC4, 0x0E200000u);   // stage 1 color A = V1+R0: refused (DATA_ERROR)
    m1(0, NV097_SET_TEXTURE_OFFSET, 0x00012080u);                 // 128-byte aligned: taken
    m1(0, NV097_TEX(NV097_SET_TEXTURE_OFFSET, 1), 0x00012240u);   // 64-byte aligned: refused (DATA_ERROR)
    m1(0, NV097_SET_TEXTURE_CONTROL1, 8u << 16);                  // pitch 8: taken (console goldens)
    m1(0, NV097_TEX(NV097_SET_TEXTURE_CONTROL1, 2), 4u << 16);    // pitch 4: refused (DATA_ERROR)
    m1(0, NV097_SET_TEXTURE_PALETTE, 0x00200041u);                // 64-byte aligned palette: taken
    m1(0, NV097_SET_TEXTURE_PALETTE, 0x00200071u);                // reserved bits 5:4 set: refused (DATA_ERROR)
    m1(0, NV097_SET_SURFACE_PITCH, 0x0A000A00u);                  // both pitches multiples of 64: taken
    m1(0, NV097_SET_SURFACE_PITCH, 0x0A100A00u);                  // zeta pitch 16-byte aligned: refused (DATA_ERROR)
    m1(0, NV097_DRAW_ARRAYS, 0x02010000u);                        // start index 0x10000: refused (DATA_ERROR)
    m1(0, NV097_SET_COMBINER_CONTROL, 1);
    m1(0, NV097_SET_COMBINER_COLOR_OCW, NV_FIELD(NV097_SET_COMBINER_COLOR_OCW_AB_DST, 0xC) | NV_PLACE(NV097_SET_COMBINER_COLOR_OCW_BLUETOALPHA_AB));
    m1(0, NV097_SET_COMBINER_ALPHA_OCW, NV_FIELD(NV097_SET_COMBINER_COLOR_OCW_AB_DST, 0xC));   // R0's alpha twice
    m1(0, NV097_SET_BEGIN_END, NV097_SET_BEGIN_END_OP_QUADS);
    m1(0, NV097_DRAW_ARRAYS, 0x03000000u);                        // refused (STATE_INVALID)
    m1(0, NV097_SET_BEGIN_END, 0);
    const uint32_t blit_at = uint32_t(4 * pb.size());
    m1(1, 0x0000, 0x33);    // NV062 on subchannel 1
    m1(1, 0x0300, 0x0A);    //   A8R8G8B8
    m1(2, 0x0000, 0x66);    // NV09F on subchannel 2
    m1(2, 0x02FC, 2);       //   BLEND_AND
    m1(2, 0x0308, 0x00010001u);   // SIZE: refused (FORMAT_EXCEPTION)
    const uint32_t clear_at = uint32_t(4 * pb.size());
    m1(0, NV097_SET_SURFACE_FORMAT, NV_FIELD(NV097_SET_SURFACE_FORMAT_TYPE, NV097_SET_SURFACE_FORMAT_TYPE_SWIZZLE) |
                                    NV_FIELD(NV097_SET_SURFACE_FORMAT_COLOR, NV097_SET_SURFACE_FORMAT_COLOR_LE_A8R8G8B8));
    m1(0, NV097_CLEAR_SURFACE, NV_PLACE(NV097_CLEAR_SURFACE_COLOR));   // swizzled colour: refused (FORMAT_EXCEPTION)
    m1(0, 0x1D90, 2);
    for (size_t i = 0; i < pb.size(); ++i) rig.w32(PB_BASE + uint32_t(4 * i), pb[i]);
    const uint32_t put = uint32_t(4 * pb.size());
    uint32_t get = 0, subr = 0, surface = 0;
    bool trapped = false;
    Nv2aStallScanner::Env env;
    env.ram = rig.ram.data(); env.ram_mask = RAM - 1; env.base = PB_BASE; env.put = put;
    env.ramht = RAMHT_REG; env.pramin_base = PRAMIN;
    auto step = [&](uint32_t nsource, uint32_t addr, uint32_t data, uint32_t at, const char* what) {
        rig.src.clear();
        const uint32_t st = rig.scan.run(env, &rig.src);
        rig.render(put, get, subr, surface, trapped);
        const bool ok = st == Nv2aStallScanner::TRAP && rig.c->status == 2 && trapped && rig.c->trap_pending == nsource &&
                        rig.c->trap_addr == addr && rig.c->trap_data == data && rig.c->cache1_count == (put - at) / 8u &&
                        rig.scan.qcount == rig.c->cache1_count && rig.scan.get == get;
        check(ok, what, 0, 0);
        check(rig.scan.trap_new && rig.scan.trap_nsource == nsource && rig.scan.trap_addr == addr && rig.scan.trap_data == data,
              "method error: the scanner records the parser's trap", 0, 0);
    };
    step(2u, 0x176C, 0x10, 8 * 3, "method error: UB_D3D x1 traps (DATA_ERROR)");
    check(rig.state[NV097_SET_VERTEX_DATA_ARRAY_FORMAT_SLOT + 3] == 0x42, "method error: the refused format is not stored", 0, 0);
    step(2u, 0x0AC4, 0x0E200000u, 8 * 6, "method error: a general combiner input V1+R0 traps (DATA_ERROR)");
    check(rig.state[NV097_SET_COMBINER_COLOR_ICW_SLOT + 1] == 0u && rig.state[NV097_SET_COMBINER_SPECULAR_FOG_CW0_SLOT + 1] == 0x01020700u,
          "method error: the refused combiner input is not stored, the valid one is", 0, 0);
    step(2u, NV097_TEX(NV097_SET_TEXTURE_OFFSET, 1), 0x00012240u, 8 * 8, "method error: a 64-byte aligned texture offset traps (DATA_ERROR)");
    step(2u, NV097_TEX(NV097_SET_TEXTURE_CONTROL1, 2), 4u << 16, 8 * 10, "method error: a texture pitch of 4 traps (DATA_ERROR)");
    check(rig.state[NV097_SET_TEXTURE_OFFSET_SLOT] == 0x00012080u && rig.state[TEX_SLOT(NV097_SET_TEXTURE_OFFSET, 1)] == 0u &&
          rig.state[NV097_SET_TEXTURE_CONTROL1_SLOT] == 8u << 16 && rig.state[TEX_SLOT(NV097_SET_TEXTURE_CONTROL1, 2)] == 0u,
          "method error: refused offsets and pitches are not stored, aligned ones are", 0, 0);
    step(2u, NV097_SET_TEXTURE_PALETTE, 0x00200071u, 8 * 12, "method error: a palette with reserved bits traps (DATA_ERROR)");
    step(2u, NV097_SET_SURFACE_PITCH, 0x0A100A00u, 8 * 14, "method error: a surface pitch that is not a multiple of 64 traps (DATA_ERROR)");
    check(rig.state[NV097_SET_TEXTURE_PALETTE_SLOT] == 0x00200041u && rig.state[NV097_SET_SURFACE_PITCH_SLOT] == 0x0A000A00u,
          "method error: the refused palette and surface pitch are not stored, the valid ones are", 0, 0);
    step(2u, NV097_DRAW_ARRAYS, 0x02010000u, 8 * 15, "method error: DRAW_ARRAYS from index 0x10000 traps (DATA_ERROR)");
    step(0x800u, NV097_DRAW_ARRAYS, 0x03000000u, 8 * 20, "method error: a draw with R0's alpha written twice traps (STATE_INVALID)");
    step(0x200u, 0x0308 | (2u << 16), 0x00010001u, blit_at + 8 * 5, "method error: BLEND_AND on A8R8G8B8 traps (FORMAT_EXCEPTION)");
    step(0x200u, NV097_CLEAR_SURFACE, NV_PLACE(NV097_CLEAR_SURFACE_COLOR), clear_at + 8 * 2,
         "method error: a clear of a swizzled colour surface traps (FORMAT_EXCEPTION)");
    rig.src.clear();
    const uint32_t st = rig.scan.run(env, &rig.src);
    rig.render(put, get, subr, surface, trapped);
    check(st == Nv2aStallScanner::IDLE && rig.c->status == 0 && get == put, "method error: idle after the release", 0, 0);
}

// A draw that writes nothing with DEBUG_7's WRITE_CHECK set
// (nv2a_method_error.glsl): the word completing an immediate-mode vertex
// traps with LIMIT_COLOR | LIMIT_ZETA in the parser and the scanner, also
// inside a run of vertex words; not with the bit clear, outside BEGIN/END,
// or with a colour channel, the depth test or the stencil test on.
void write_nothing_case() {
    constexpr uint32_t ONE = 0x3F800000u, LIMIT = 0x30u;
    const uint32_t all = NV_PLACE(NV097_SET_COLOR_MASK_BLUE_WRITE_ENABLE) | NV_PLACE(NV097_SET_COLOR_MASK_GREEN_WRITE_ENABLE) |
                         NV_PLACE(NV097_SET_COLOR_MASK_RED_WRITE_ENABLE) | NV_PLACE(NV097_SET_COLOR_MASK_ALPHA_WRITE_ENABLE);
    struct Case { const char* what; uint32_t debug7, mask, depth, stencil; bool begin, traps; };
    static const Case cases[] = {
        {"write nothing: traps", 0x0008CFFFu, 0, 0, 0, true, true},
        {"write nothing: WRITE_CHECK clear", 0x0008C7FFu, 0, 0, 0, true, false},
        {"write nothing: outside BEGIN/END", 0x0008CFFFu, 0, 0, 0, false, false},
        {"write nothing: a colour channel written", 0x0008CFFFu, NV_PLACE(NV097_SET_COLOR_MASK_ALPHA_WRITE_ENABLE), 0, 0, true, false},
        {"write nothing: depth test on", 0x0008CFFFu, 0, 1, 0, true, false},
        {"write nothing: stencil test on", 0x0008CFFFu, 0, 0, 1, true, false},
        {"write nothing: colour written (control)", 0x0008CFFFu, all, 0, 0, true, false},
    };
    for (const Case& k : cases) {
        Rig rig;
        rig.parser.fetch = &rig.src;
        rig.parser.fence_log = &rig.fences;
        rig.debug7 = k.debug7;
        std::vector<uint32_t> pb;
        auto m1 = [&](uint32_t m, uint32_t d) { pb.push_back((1u << 18) | m); pb.push_back(d); };
        m1(0x0000, 0x11);   // Kelvin on subchannel 0
        m1(NV097_SET_COLOR_MASK, k.mask);
        m1(NV097_SET_DEPTH_TEST_ENABLE, k.depth);
        m1(NV097_SET_STENCIL_TEST_ENABLE, k.stencil);
        if (k.begin) m1(NV097_SET_BEGIN_END, NV097_SET_BEGIN_END_OP_TRIANGLES);
        for (int v = 0; v < 3; ++v) {   // SET_VERTEX4F: one increasing run of 4 words each (the scanner's inert runs)
            pb.push_back((4u << 18) | NV097_SET_VERTEX4F);
            for (uint32_t x : {0x41800000u, 0x41800000u, 0u, ONE}) pb.push_back(x);
        }
        if (k.begin) m1(NV097_SET_BEGIN_END, 0);
        for (size_t i = 0; i < pb.size(); ++i) rig.w32(PB_BASE + uint32_t(4 * i), pb[i]);
        const uint32_t put = uint32_t(4 * pb.size());
        uint32_t get = 0, subr = 0, surface = 0;
        bool trapped = false;
        Nv2aStallScanner::Env env;
        env.ram = rig.ram.data(); env.ram_mask = RAM - 1; env.base = PB_BASE; env.put = put;
        env.ramht = RAMHT_REG; env.pramin_base = PRAMIN; env.debug7 = k.debug7;
        const uint32_t st = rig.scan.run(env, &rig.src);
        rig.render(put, get, subr, surface, trapped);
        const uint32_t behind = 9;   // into CACHE1: the other two vertices' words and the END
        const bool ok = k.traps ? st == Nv2aStallScanner::TRAP && rig.c->status == 2 && rig.c->trap_pending == LIMIT &&
                                      rig.c->trap_addr == NV097_SET_VERTEX4F + 12u && rig.c->trap_data == ONE &&
                                      rig.scan.trap_new && rig.scan.trap_nsource == LIMIT &&
                                      rig.scan.trap_addr == rig.c->trap_addr && rig.scan.trap_data == ONE &&
                                      rig.c->cache1_count == behind && rig.scan.qcount == behind && rig.scan.get == get
                                : st == Nv2aStallScanner::IDLE && rig.c->status == 0 && get == put && rig.scan.get == put &&
                                      !rig.scan.trap_new;
        check(ok, k.what, 0, 0);
    }
}

} // namespace

// Nv2aKickReads: the ranges noted from the methods (bindings carried over).
void kick_reads_case() {
    Nv2aKickReads k;
    std::vector<uint32_t> pg(0x2000, 0);
    pg[NV097_SET_VERTEX_DATA_ARRAY_OFFSET_SLOT + 3] = 0x00100000u;                 // attribute 3 at 1 MB
    pg[NV097_SET_VERTEX_DATA_ARRAY_FORMAT_SLOT + 3] = (16u << 8) | (4u << 4) | 2u;   // float4, stride 16
    k.init(pg.data());
    auto dma = [](uint32_t) { return 0u; };
    k.begin_walk((64u << 20) - 1);
    k.method(0x17FC, 5, dma);                       // BEGIN (bound before the walk)
    k.method(0x1810, (5u << 24) | 10u, dma);        // DRAW_ARRAYS 10..15
    k.method(0x17FC, 0, dma);
    k.end_walk();
    check(k.vertex.size() == 1 && k.vertex[0].lo == 0x00100000u + 10 * 16 && k.vertex[0].hi == 0x00100000u + 15 * 16 + 16,
          "kick reads: a live binding's draw", 0, 0);
    k.begin_walk((64u << 20) - 1);
    k.method(0x1720 + 3 * 4, 0x00200000u, dma);     // rebound in the walk
    k.method(0x17FC, 5, dma);
    k.method(0x1800, (7u << 16) | 2u, dma);         // ARRAY_ELEMENT16 2, 7
    k.method(0x1808, 4u, dma);                      // ARRAY_ELEMENT32 4
    k.method(0x17FC, 0, dma);
    k.method(0x1B00, 0x00300000u, dma);             // texture 0: offset, enabled
    k.method(0x1B04, 0x00110C00u | (6u << 8) | (2u << 4) | 0x0u, dma);
    k.method(0x1B0C, 0x40000000u, dma);
    k.method(0x1808, 4u, dma);
    k.method(0x17FC, 0, dma);
    k.method(0x17FC, 5, dma);                       // (the same texture again: once)
    k.method(0x1808, 4u, dma);
    k.method(0x17FC, 0, dma);
    k.end_walk();
    check(k.vertex.size() == 1 && k.vertex[0].lo == 0x00200000u + 2 * 16 && k.vertex[0].hi == 0x00200000u + 7 * 16 + 16,
          "kick reads: indexed draw", 0, 0);
    check(k.textures.size() == 1 && k.textures[0].off == 0x00300000u, "kick reads: texture once", 0, 0);
    // Far apart: two spans.
    k.begin_walk((64u << 20) - 1);
    k.method(0x17FC, 5, dma);
    k.method(0x1810, 0u, dma);
    k.method(0x1720 + 3 * 4, 0x01000000u, dma);
    k.method(0x1810, 0u, dma);
    k.end_walk();
    check(k.vertex.size() == 2, "kick reads: distant arrays apart", 0, 0);
    // Surfaces: a depth-tested draw notes its zeta surface once it has
    // vertices; a BEGIN / END without any draws nothing.
    k.begin_walk((64u << 20) - 1);
    k.method(NV097_SET_CONTEXT_DMA_COLOR, 1u, dma);
    k.method(NV097_SET_CONTEXT_DMA_ZETA, 1u, dma);
    k.method(NV097_SET_SURFACE_CLIP_HORIZONTAL, 64u << 16, dma);   // 64 x 64
    k.method(NV097_SET_SURFACE_CLIP_VERTICAL, 64u << 16, dma);
    k.method(NV097_SET_SURFACE_FORMAT, 0x128u, dma);   // A8R8G8B8, Z24S8, pitch
    k.method(NV097_SET_SURFACE_PITCH, (256u << 16) | 256u, dma);
    k.method(NV097_SET_SURFACE_COLOR_OFFSET, 0x00400000u, dma);
    k.method(NV097_SET_SURFACE_ZETA_OFFSET, 0x00500000u, dma);
    k.method(NV097_SET_DEPTH_TEST_ENABLE, 1u, dma);
    k.method(0x17FC, 5, dma);
    k.method(0x17FC, 0, dma);
    check(k.surfaces.empty(), "kick reads: a draw without vertices reads no surface", 0, 0);
    k.method(0x17FC, 5, dma);
    k.method(0x1810, 0u, dma);
    k.method(0x17FC, 0, dma);
    k.end_walk();
    check(std::any_of(k.surfaces.begin(), k.surfaces.end(), [](const Nv2aKickReads::Range& r) { return r.lo == 0x00500000u; }), "kick reads: a depth-tested draw reads its zeta surface", 0, 0);
}

// The inert methods (Nv2aStallScanner::inert): a step of one changes
// nothing run() or Nv2aKickReads keep but the walk's position and count,
// and a run of them (taken in one step) leaves what single steps leave.
void inert_case() {
    std::vector<uint8_t> ram(1u << 16, 0);
    auto w32 = [&](uint32_t a, uint32_t v) { std::memcpy(&ram[a], &v, 4); };
    std::vector<uint32_t> pg(0x2000, 0);
    pg[NV097_SET_VERTEX_DATA_ARRAY_FORMAT_SLOT] = (16u << 8) | (4u << 4) | 2u;
    pg[NV097_SET_TEXTURE_CONTROL0_SLOT] = NV_PLACE(NV097_SET_TEXTURE_CONTROL0_ENABLE);
    Nv2aStallScanner::Env env;
    env.ram = ram.data();
    env.ram_mask = uint32_t(ram.size() - 1);
    struct Seen {
        uint32_t get, pc, methods, data_shadow, surface, surf_fmt, zpass_en, ref_seen, fmt2d, op2d, sem_ctx, sem_offset, mirrors[6], cls[8];
        size_t sems, vtx, sfc, tex;
        uint32_t trap, uncovered, fault, in_draw, draw_open, other;
        uint32_t regs[72];
    };
    auto seen = [](const Nv2aStallScanner& sc, const Nv2aKickReads& k) {
        Seen x{sc.get, sc.pc, sc.methods, sc.data_shadow, sc.surface, sc.surf_fmt, sc.zpass_en, sc.ref_seen, sc.fmt2d, sc.op2d,
               sc.sem_ctx, sc.sem_offset, {}, {}, sc.sem_writes.size(), k.vertex.size(), k.surfaces.size(), k.textures.size(),
               sc.trap_new, sc.uncovered, sc.fault, k.in_draw, k.draw_open, k.other, {}};
        std::memcpy(x.mirrors, sc.mirrors, sizeof x.mirrors);
        std::memcpy(x.cls, sc.cls, sizeof x.cls);
        uint32_t* r = x.regs;
        for (uint32_t i = 0; i < 16; ++i) { *r++ = k.attr_off[i]; *r++ = k.attr_fmt[i]; }
        for (uint32_t t = 0; t < 4; ++t) { *r++ = k.tex_off[t]; *r++ = k.tex_fmt[t]; *r++ = k.tex_ctl0[t]; *r++ = k.tex_ctl1[t]; *r++ = k.tex_rect[t]; *r++ = k.tex_pal[t]; }
        for (uint32_t v : {k.dma_color, k.dma_zeta, k.clip_h, k.clip_v, k.surf_fmt, k.surf_pitch, k.color_off, k.zeta_off,
                           uint32_t(k.idx_any), k.idx_min, k.idx_max}) *r++ = v;
        return x;
    };
    auto same = [](const Seen& a, const Seen& b) { return std::memcmp(&a, &b, sizeof a) == 0; };
    // (Zeroed padding: the records compare with memcmp.)
    auto walk = [&](const std::vector<uint32_t>& pb, bool in_draw, Seen& out) {
        Nv2aKickReads k;
        k.init(pg.data());
        k.begin_walk(env.ram_mask);
        Nv2aStallScanner sc;
        sc.reads = &k;
        k.in_draw = in_draw;
        for (size_t i = 0; i < pb.size(); ++i) w32(uint32_t(4 * i), pb[i]);
        env.put = uint32_t(4 * pb.size());
        Nv2aFetchSource src;
        const uint32_t st = sc.run(env, &src);
        k.end_walk();
        std::memset(&out, 0, sizeof out);
        out = seen(sc, k);
        return st == Nv2aStallScanner::IDLE && src.words.size() == pb.size();
    };
    uint32_t inert = 0;
    for (uint32_t m = 0; m < 0x2000u; m += 4u) {
        if (!Nv2aStallScanner::inert(m)) continue;
        ++inert;
        for (const uint32_t d : {0u, 0x10u, 0x40u, 0xFFFFFFFFu}) {
            Seen one, none;
            const bool ok = walk({(1u << 18) | m, d}, false, one) && walk({}, false, none);
            none.get = 8; none.methods = 1; none.data_shadow = d;
            check(ok && same(one, none), "inert: a step of an inert method changes nothing", m, d);
        }
        // A run of 3 (non-increasing: one step) against 3 single steps.
        Seen run, singles;
        const bool ok = walk({0x40000000u | (3u << 18) | m, 1u, 2u, 3u}, false, run) &&
                        walk({(1u << 18) | m, 1u, (1u << 18) | m, 2u, (1u << 18) | m, 3u}, false, singles);
        singles.get = run.get;
        check(ok && same(run, singles), "inert: a run as single steps", m, 0);
    }
    check(inert > 1500, "inert: most methods are", inert, 0);
    // A run of indices: the index range of single steps.
    for (const uint32_t m : {NV097_ARRAY_ELEMENT16, NV097_ARRAY_ELEMENT32}) {
        Seen run, singles;
        const bool ok = walk({0x40000000u | (3u << 18) | m, 0x00070002u, 0x00010009u, 5u}, false, run) &&
                        walk({(1u << 18) | m, 0x00070002u, (1u << 18) | m, 0x00010009u, (1u << 18) | m, 5u}, false, singles);
        singles.get = run.get;
        check(ok && same(run, singles), "inert: a run of indices as single steps", m, 0);
    }
    // A vertex input while a draw waits for its first vertex starts its reads (not a run).
    Seen run, singles;
    const bool ok = walk({0x40000000u | (3u << 18) | NV097_INLINE_ARRAY, 1u, 2u, 3u}, true, run) &&
                    walk({(1u << 18) | NV097_INLINE_ARRAY, 1u, (1u << 18) | NV097_INLINE_ARRAY, 2u, (1u << 18) | NV097_INLINE_ARRAY, 3u}, true, singles);
    singles.get = run.get;
    check(ok && same(run, singles) && !run.in_draw && run.tex == 1, "inert: a vertex input starts the draw's reads", 0, 0);
}

// The scanner behind a flip stall: the methods it fetches into CACHE1 are
// noted once, in order; when they run, not again (a clear then would see
// the zeta offset set after it).
void queued_reads_case() {
    std::vector<uint8_t> ram(1u << 20, 0);
    constexpr uint32_t PB = 0x80000;
    uint32_t at = PB;
    auto put = [&](uint32_t method, uint32_t d) {   // one method, subchannel 0
        const uint32_t hdr = (1u << 18) | method;
        std::memcpy(&ram[at], &hdr, 4); std::memcpy(&ram[at + 4], &d, 4);
        at += 8;
    };
    put(NV097_SET_CONTEXT_DMA_ZETA, 1u);
    put(NV097_SET_SURFACE_CLIP_HORIZONTAL, 64u << 16);
    put(NV097_SET_SURFACE_CLIP_VERTICAL, 64u << 16);
    put(NV097_SET_SURFACE_FORMAT, 0x128u);           // A8R8G8B8, Z24S8, pitch
    put(NV097_SET_SURFACE_PITCH, (256u << 16) | 256u);
    put(NV097_SET_SURFACE_ZETA_OFFSET, 0x00040000u);
    put(NV097_FLIP_STALL, 0u);
    put(NV097_CLEAR_SURFACE, NV_PLACE(NV097_CLEAR_SURFACE_ZETA));
    put(NV097_SET_SURFACE_ZETA_OFFSET, 0u);          // (after the clear)
    Nv2aStallScanner sc;
    sc.flip_fill = true;
    Nv2aKickReads k;
    std::vector<uint32_t> pg(0x2000, 0);
    k.init(pg.data());
    Nv2aStallScanner::Env env;
    env.ram = ram.data();
    env.ram_mask = uint32_t(ram.size() - 1);
    env.base = PB;
    env.put = at - PB;
    sc.reads = &k;
    k.begin_walk(env.ram_mask);
    const uint32_t first = sc.run(env, nullptr);
    k.end_walk();
    bool zero = false, zeta = false;
    for (const auto& r : k.surfaces) { zero |= r.lo == 0; zeta |= r.lo == 0x00040000u; }
    check(first == Nv2aStallScanner::FLIP && zeta && !zero, "queued reads: noted behind the flip stall", 0, 0);
    sc.surface = NV_SET(NV_SET(sc.surface, NV_PGRAPH_SURFACE_MODULO_3D, 2u), NV_PGRAPH_SURFACE_WRITE_3D, 1u);   // released
    k.begin_walk(env.ram_mask);
    sc.run(env, nullptr);
    k.end_walk();
    zero = false;
    for (const auto& r : k.surfaces) zero |= r.lo == 0;
    check(!zero, "queued reads: not noted again when they run", 0, 0);
}

// The report list (Nv2aCpuPusher::ZpassList): counting draws, report clears
// and reports in a scripted order; each counting draw is given a count (as
// the GPU would count its samples), the report entries are resolved in
// order (nv2a_zpass_resolve), and every report must read the running count
// since the last clear.  `events` reports / clears, each after `draws`
// counting draws (every `skip`th draw does not count); the batch ends the
// parser made are returned by cause.
struct ZpassRun { uint32_t report_ends = 0, dispatches = 0, folds = 0, checked = 0; };
ZpassRun zpass_case(const char* what, bool list, uint32_t events, uint32_t draws, uint32_t skip, uint32_t clear_every) {
    Rig rig;
    rig.parser.fence_log = &rig.fences;
    rig.parser.zq.on = list;
    std::vector<uint32_t> pb;
    auto m1 = [&](uint32_t m, uint32_t d) { pb.push_back((1u << 18) | m); pb.push_back(d); };
    auto count = [](uint32_t q) { return (q * 2654435761u >> 20) % 97u; };   // (a draw's samples)
    m1(NV_SET_OBJECT, 0x11);
    m1(NV097_SET_CONTEXT_DMA_REPORT, 0x55);
    struct Expect { uint32_t addr, value; };
    std::vector<Expect> expect;
    uint64_t running = 0;
    uint32_t q = 0;
    bool on = false;
    for (uint32_t e = 0; e < events; ++e) {
        for (uint32_t k = 0; k < draws; ++k) {
            const bool c = skip == 0 || (k + e) % skip != 0;
            if (c != on) { m1(NV097_SET_ZPASS_PIXEL_COUNT_ENABLE, c ? 1u : 0u); on = c; }
            m1(NV097_SET_BEGIN_END, NV097_SET_BEGIN_END_OP_TRIANGLES);
            for (int v = 0; v < 3; ++v) {
                pb.push_back((3u << 18) | NV097_SET_VERTEX3F);
                const float xyz[3] = {float(v * 8), float(v == 2 ? 8 : 0), 0.5f};
                for (float f : xyz) { uint32_t u; memcpy(&u, &f, 4); pb.push_back(u); }
            }
            m1(NV097_SET_BEGIN_END, 0);
            if (c) running += count(q++);
        }
        if (clear_every && e % clear_every == clear_every - 1) {
            m1(NV097_CLEAR_REPORT_VALUE, 1);
            running = 0;
        } else {
            const uint32_t off = 16u * (e % 4096u);
            m1(NV097_GET_REPORT, (1u << 24) | off);
            expect.push_back({SEM + off + 8u, uint32_t(running)});
        }
    }
    ZpassRun out;
    if (pb.size() * 4 > SEM - PB_BASE) { check(false, "zpass: script too long", 0, 0); return out; }   // (up to the report target)
    for (size_t i = 0; i < pb.size(); ++i) rig.w32(PB_BASE + uint32_t(4 * i), pb[i]);
    const uint32_t put = uint32_t(4 * pb.size());
    rig.c->dma_put = put; rig.c->dma_get = 0; rig.c->dma_base = PB_BASE; rig.c->subroutine = 0;
    rig.c->ramht = RAMHT_REG; rig.c->pramin_base = PRAMIN; rig.c->ram_size = RAM;
    rig.c->pgraph_surface = 0; rig.c->dma_limit = 0xFFFFFFFFu;
    rig.c->clear_slots = PfifoControlBlock::CLEAR_SLOTS; rig.c->trap_pending = 0;
    rig.c->status = 1;
    for (int i = 0; rig.c->status == 1 && i < 100000; ++i) {
        rig.c->loop_budget = 0;
        rig.c->dirty_count = 0;
        rig.parser.dispatch(rig.state.data(), rig.ram.data(), RAM, ++rig.frame);
        ++out.dispatches;
        if (rig.c->status == 1 && nv2a_batch_end_of(rig.c->status, rig.c->stat_s0[7]) == NB_REPORT) ++out.report_ends;
    }
    check(rig.c->status == 0 && rig.c->dma_get == put, what, 0, 1);
    if (list) check(rig.parser.zq.seq == q, what, 0, 2);   // (every counting draw has its place)
    // The commit: the entries in order, the draws' counts summed.
    uint64_t acc = 0;
    size_t next = 0;
    for (Nv2aFenceWrite& f : rig.fences) {
        out.folds += f.kind == Nv2aFenceWrite::ZPASS_FOLD;
        const bool writes = nv2a_zpass_resolve(f, acc, [&](uint32_t q0, uint32_t q1) {
            uint64_t sum = 0;
            for (uint32_t i = q0; i != q1; ++i) sum += count(i);
            return sum;
        });
        if (!writes || next >= expect.size() || f.addr != expect[next].addr) continue;
        if (list) check(f.value == expect[next].value, what, 0, 3);
        ++next;
        ++out.checked;
    }
    check(next == expect.size(), what, 0, 4);
    return out;
}

void zpass_cases() {
    // Clears and reports interleaved across segments (a report every 3
    // counting draws, every 4th draw not counting, a clear every 5th event).
    ZpassRun r = zpass_case("zpass: interleaved clears and reports", true, 40, 3, 4, 5);
    check(r.report_ends == 0 && r.checked == 32, "zpass: interleaved, in one batch", 0, 0);
    // The same without the list: each report or clear after counting draws ends the batch.
    r = zpass_case("zpass: without the list", false, 40, 3, 4, 5);
    check(r.report_ends == 40, "zpass: without the list, a batch per report", 0, 0);
    // The list full: 150 reports, a batch ends after each MAX_EVENTS.
    r = zpass_case("zpass: the list full", true, 150, 1, 0, 0);
    check(r.report_ends == 150 / Nv2aCpuPusher::ZpassList::MAX_EVENTS, "zpass: the list full ends the batch", 0, 0);
    // FOLD_DRAWS counting draws without a report: a fold keeps the ring's span.
    r = zpass_case("zpass: a fold", true, 2, Nv2aCpuPusher::ZpassList::FOLD_DRAWS + 10, 0, 0);
    check(r.folds == 2, "zpass: a fold after FOLD_DRAWS draws (each event)", 0, 0);
}

int main() {
    zpass_cases();
    kick_reads_case();
    inert_case();
    queued_reads_case();
    method_error_case();
    write_nothing_case();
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
    std::printf("test_nv2a_fetch: semaphore writes compared %u\n", g_sem_writes);
    if (!g_stops[0] || !g_stops[2] || !g_trap_full || !g_trap_fills || !g_stops[3] || !g_sem_writes) { std::printf("FAIL coverage\n"); ++g_bad; }
    std::printf("test_nv2a_fetch: %s (%d failures)\n", g_bad ? "FAILED" : "all passed", g_bad);
    return g_bad ? 1 : 0;
}
