// test_nv2a_state_slots — slot-sync conformance of the renderer's state slots
// (nv2a_state_slots.hpp, XERMU_VK_STATE_SLOTS).
//
// The CPU pusher parses the same push buffer twice: once into one state
// buffer (XERMU_VK_STATE_SLOTS=1), once into three slots, switching slot
// before every parse as the renderer does (sync the slot's stale blocks from
// the parser's host copy, copy the control fields others write from the
// previous slot), with the renderer's writes between dispatches and a GPU
// zpass count emulated on both.  After every dispatch the slot the batch's
// raster passes would read must equal the single buffer dword for dword, and
// slot 0 must equal it at the end of each render: but for the batch-local
// areas, where only the dwords the batch's own dispatch wrote must (the
// others hold a pattern here).  No GPU.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#include "gpu/nv2a_cpu_pusher.hpp"
#include "gpu/nv2a_state_slots.hpp"
#include "gpu/nv2a_vk_renderer.hpp"
#include "gpu/nv2a_texdecode_cpp.hpp"

using namespace systems::xbox;

namespace {

constexpr uint32_t RAM_BYTES = 4u << 20;
constexpr uint32_t PB_START = 0x10000;
constexpr uint32_t STATE_DWORDS = GpuBufferLayout::TOTAL_SIZE / 4;
constexpr uint32_t CTL_DW = GpuBufferLayout::CTL_OFFSET / 4;

struct Pb {
    std::vector<uint32_t> d;
    void m(uint32_t method, std::initializer_list<uint32_t> data, bool inc = true) {
        d.push_back((inc ? 0u : 0x40000000u) | (uint32_t(data.size()) << 18) | method);
        d.insert(d.end(), data);
    }
    void mv(uint32_t method, const std::vector<uint32_t>& data) {
        d.push_back((uint32_t(data.size()) << 18) | method);
        d.insert(d.end(), data.begin(), data.end());
    }
};
uint32_t fbits(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }

struct Rng {
    uint32_t s = 0x12345678u;
    uint32_t next() { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
};

// The renderer's refresh ranges (Nv2aVkRenderer::reset_state).
void set_refresh(Nv2aCpuPusher& p) {
    auto dw = [](size_t byte_offset) { return uint32_t(byte_offset / 4); };
    p.state_dwords = STATE_DWORDS;
    p.refresh_n = 0;
    auto add = [&](uint32_t first, uint32_t count) { p.refresh[p.refresh_n++] = {CTL_DW + first, count}; };
    add(0, 64);
    add(dw(offsetof(PfifoControlBlock, pgraph_surface)),
        dw(offsetof(PfifoControlBlock, dma_limit)) + 1 - dw(offsetof(PfifoControlBlock, pgraph_surface)));
    add(dw(offsetof(PfifoControlBlock, zpass_count)), 1);
    add(dw(offsetof(PfifoControlBlock, pfb_tiles)), uint32_t(sizeof(PfifoControlBlock::pfb_tiles) / 4));
    add(dw(offsetof(PfifoControlBlock, opt_off)), 1);
}

PfifoControlBlock* ctl_of(uint32_t* state) { return reinterpret_cast<PfifoControlBlock*>(state + CTL_DW); }

// A push buffer of many batches: surfaces, state, vertex program and
// constants, immediate-mode triangles, clears.
uint32_t g_mid = 0;   // a method boundary about halfway (the first kick's PUT)
std::vector<uint32_t> make_push_buffer() {
    Pb pb;
    Rng r;
    pb.m(0x0208, {0x00000128});              // SET_SURFACE_FORMAT: A8R8G8B8, Z24S8, pitch
    pb.m(0x020C, {0x0A000A00});              // SET_SURFACE_PITCH
    pb.m(0x0200, {640u << 16, 480u << 16});  // SET_SURFACE_CLIP_HORIZONTAL / VERTICAL
    pb.m(0x0214, {0x00200000});              // SET_SURFACE_ZETA_OFFSET
    for (uint32_t batch = 0; batch < 40; ++batch) {
        if (batch == 20) g_mid = uint32_t(pb.d.size());
        pb.m(0x0210, {0x00100000u + (batch % 3) * 0x40000u});   // SET_SURFACE_COLOR_OFFSET (a batch end)
        for (uint32_t i = 0; i < 6; ++i)                         // assorted render state
            pb.m(0x0300 + 4 * (r.next() % 24), {r.next() & 0xFFu});
        if (batch % 4 == 1) {                                    // vertex program upload
            pb.m(0x1E9C, {r.next() % 100});                      // SET_TRANSFORM_PROGRAM_LOAD
            std::vector<uint32_t> prog(32);
            for (uint32_t& w : prog) w = r.next();
            pb.mv(0x0B00, prog);                                 // SET_TRANSFORM_PROGRAM
        }
        pb.m(0x1EA4, {96u + r.next() % 64});                     // SET_TRANSFORM_CONSTANT_LOAD
        std::vector<uint32_t> consts(4 * (1 + r.next() % 8));
        for (uint32_t& w : consts) w = fbits(float(r.next() % 1000) * 0.01f);
        pb.mv(0x0B80, consts);                                   // SET_TRANSFORM_CONSTANT
        const uint32_t draws = 1 + r.next() % 12;
        for (uint32_t k = 0; k < draws; ++k) {
            pb.m(0x0300 + 4 * (r.next() % 24), {r.next() & 0xFFu});
            pb.m(0x17FC, {5});                                   // SET_BEGIN_END: triangles
            for (uint32_t v = 0; v < 3; ++v)
                pb.m(0x1518, {fbits(float(r.next() % 640)), fbits(float(r.next() % 480)), fbits(0.5f),
                              fbits(1.0f)});                     // SET_VERTEX4F
            pb.m(0x17FC, {0});
        }
        if (batch % 5 == 2) {
            pb.m(0x1D90, {r.next()});                            // SET_COLOR_CLEAR_VALUE
            pb.m(0x1D94, {0xF3});                                // CLEAR_SURFACE: colour, Z, stencil
        }
    }
    return pb.d;
}

struct Side {
    Nv2aCpuPusher p;
    std::vector<uint8_t> ram = std::vector<uint8_t>(RAM_BYTES);
};

// A draw with the record registers of the draw before it copies that draw's
// records (Nv2aCpuPusher::record_reuse): a push buffer of array, indexed and
// immediate draws, with and without register writes between them, must leave
// the same state buffer and the same written blocks with it and without.
int record_reuse_same() {
    Pb pb;
    Rng r;
    r.s = 0x2468ACE1u;
    pb.m(0x0208, {0x00000128});
    pb.m(0x020C, {0x0A000A00});
    pb.m(0x0200, {640u << 16, 480u << 16});
    pb.m(0x0214, {0x00200000});
    pb.m(0x1760, {0x42});                                        // SET_VERTEX_DATA_ARRAY_FORMAT[0]: 4 floats
    pb.m(0x1720, {0x00300000});                                  // SET_VERTEX_DATA_ARRAY_OFFSET[0]
    pb.m(0x1B00, {0x00340000, 0x07890629});                      // SET_TEXTURE_OFFSET / FORMAT, stage 0
    pb.m(0x1B80, {0x00380000, 0x06670C2D});                      // stage 2
    for (uint32_t batch = 0; batch < 60; ++batch) {
        pb.m(0x0210, {0x00100000u + (batch % 3) * 0x40000u});    // SET_SURFACE_COLOR_OFFSET (a batch end)
        const uint32_t draws = 1 + r.next() % 24;
        for (uint32_t k = 0; k < draws; ++k) {
            switch (r.next() % 12) {
            case 0: pb.m(0x0300 + 4 * (r.next() % 24), {r.next() & 0xFFu}); break;        // render state
            case 1: pb.m(0x1B00, {0x00340000u + (r.next() % 3) * 0x1000u}); break;        // a texture's offset (or the same)
            case 2: pb.m(0x1E70, {(r.next() & 1u) | ((r.next() % 2) * 3u << 10)}); break; // SET_SHADER_STAGE_PROGRAM
            case 3: pb.m(0x1EA4, {96u}); pb.m(0x0B80, {r.next(), r.next(), r.next(), r.next()}); break;   // a constant
            case 4: pb.m(0x0208, {0x00000128}); break;                                    // a record register, unchanged
            case 5: pb.m((r.next() & 1u) != 0u ? 0x17C4 : 0x17CC, {r.next() & 1u}); break; // SET_TWO_SIDE_LIGHT_EN / SET_ZPASS_PIXEL_COUNT_ENABLE
            case 6: pb.m(0x181C, {fbits(float(r.next() % 3))}); break;                    // SET_EYE_VECTOR
            default: break;
            }
            pb.m(0x17FC, {5u + r.next() % 2});                   // SET_BEGIN_END: triangles or a strip
            const uint32_t kind = r.next() % 10;
            if (kind == 0) {
                for (uint32_t v = 0; v < 3; ++v)
                    pb.m(0x1518, {fbits(float(r.next() % 640)), fbits(float(r.next() % 480)), fbits(0.5f), fbits(1.0f)});
            } else if (kind == 1) {
                pb.m(0x1800, {(r.next() % 16) | (r.next() % 16) << 16, (r.next() % 16) | (r.next() % 16) << 16}, false);   // ARRAY_ELEMENT16
            } else {
                pb.m(0x1810, {(2u + r.next() % 6) << 24 | r.next() % 64}, false);         // DRAW_ARRAYS
            }
            pb.m(0x17FC, {0});
        }
    }
    Side side[2];
    std::vector<uint32_t> state[2];
    for (uint32_t i = 0; i < 2; ++i) {
        state[i].resize(STATE_DWORDS);
        Nv2aVkRenderer::power_on_state(state[i].data());
        set_refresh(side[i].p);
        side[i].p.track_writes(true);
        side[i].p.record_reuse = i == 0;
        std::memcpy(side[i].ram.data() + PB_START, pb.d.data(), pb.d.size() * 4);
        PfifoControlBlock* c = ctl_of(state[i].data());
        c->dma_put = PB_START + uint32_t(pb.d.size()) * 4;
        c->dma_get = PB_START;
        c->dma_base = 0;
        c->ram_size = RAM_BYTES;
        c->dma_limit = 0xFFFFFFFFu;
        c->clear_slots = PfifoControlBlock::CLEAR_SLOTS;
        c->status = 1;
    }
    int bad = 0;
    uint32_t dispatches = 0;
    while (ctl_of(state[0].data())->status == 1 && dispatches < 10000 && !bad) {
        for (uint32_t i = 0; i < 2; ++i) {
            ctl_of(state[i].data())->loop_budget = 0;
            ctl_of(state[i].data())->dirty_count = 0;
            side[i].p.dispatch(state[i].data(), side[i].ram.data(), RAM_BYTES, 0);
        }
        ++dispatches;
        if (state[0] != state[1] || side[0].p.written != side[1].p.written) {
            uint32_t first = 0;
            while (first < STATE_DWORDS && state[0][first] == state[1][first]) ++first;
            std::printf("FAIL record reuse, dispatch %u: the state buffer or its written blocks differ (first dword %u)\n",
                        dispatches, first);
            ++bad;
        }
    }
    const PfifoControlBlock* c = ctl_of(state[0].data());
    std::printf("record reuse: %u draws in %u dispatches, %u copied the draw before, %u without it\n", c->stat_draws,
                dispatches, side[0].p.records_reused, side[1].p.records_reused);
    if (!bad && (c->dma_get != c->dma_put || c->stat_draws < 500 || side[0].p.records_reused < c->stat_draws / 4 ||
                 side[0].p.records_reused > c->stat_draws * 3 / 4 || side[1].p.records_reused != 0)) {
        std::printf("FAIL record reuse: the push buffer did not exercise it\n");
        ++bad;
    }
    return bad;
}

} // namespace

int main() {
    int bad = 0;
    const std::vector<uint32_t> pb = make_push_buffer();

    // One state buffer (slots = 1).
    Side one;
    std::vector<uint32_t> single(STATE_DWORDS);
    // Three slots.
    Side three;
    constexpr uint32_t N = 3;
    std::vector<std::vector<uint32_t>> slot(N, std::vector<uint32_t>(STATE_DWORDS));
    uint32_t* ptrs[Nv2aStateSlots::MAX] = {};
    for (uint32_t s = 0; s < N; ++s) ptrs[s] = slot[s].data();
    Nv2aStateSlots sync;
    sync.init(N, STATE_DWORDS, ptrs);
    sync.set_local(STATE_LOCAL_AREAS, int(std::size(STATE_LOCAL_AREAS)));
    const auto is_local = [&](uint32_t dword) {
        const uint32_t b = dword / Nv2aStateSlots::BLOCK_DWORDS;
        return (sync.local[b / 64] >> (b % 64) & 1u) != 0u;
    };
    uint64_t local_unwritten = 0;

    Nv2aVkRenderer::power_on_state(single.data());
    for (auto& s : slot) Nv2aVkRenderer::power_on_state(s.data());
    set_refresh(one.p);
    set_refresh(three.p);
    three.p.track_writes(true);
    for (Side* side : {&one, &three})
        std::memcpy(side->ram.data() + PB_START, pb.data(), pb.size() * 4);

    uint32_t cur = 0, dispatches = 0, switched = 0, compares = 0;
    const uint32_t end = PB_START + uint32_t(pb.size()) * 4;
    // Two renders (kicks): the push buffer's first half, then the rest.
    const uint32_t puts[2] = {PB_START + g_mid * 4, end};
    uint32_t get = PB_START;
    for (uint32_t render = 0; render < 2; ++render) {
        // render(): the CPU -> GPU control fields (slot 0, the current one).
        for (uint32_t* st : {single.data(), slot[cur].data()}) {
            PfifoControlBlock* c = ctl_of(st);
            c->dma_put = puts[render];
            c->dma_get = get;
            c->dma_base = 0;
            c->ram_size = RAM_BYTES;
            c->dirty_count = 0;
            c->dma_limit = 0xFFFFFFFFu;
            c->clear_slots = PfifoControlBlock::CLEAR_SLOTS;
            c->trap_pending = 0;
            c->status = 1;
        }
        uint32_t parses = 0;
        while (ctl_of(single.data())->status == 1 && dispatches < 10000) {
            if (parses > 0 && three.p.host_state()) {
                const uint32_t b = (cur + 1) % N;
                sync.sync(b, three.p.host_state());
                sync.copy_ranges(cur, b, three.p.refresh, three.p.refresh_n);
                cur = b;
                ++switched;
            }
            ctl_of(single.data())->loop_budget = 0;
            ctl_of(slot[cur].data())->loop_budget = 0;
            one.p.dispatch(single.data(), one.ram.data(), RAM_BYTES, 0);
            // (The batch-local areas hold whatever the slot's last batch
            // left: here a pattern no dispatch writes.)
            // (Not before the first dispatch, which takes its slot whole.)
            for (uint32_t i = 0; three.p.host_state() && i < STATE_DWORDS; ++i)
                if (is_local(i)) slot[cur][i] = 0xDEADBEEFu;
            three.p.dispatch(slot[cur].data(), three.ram.data(), RAM_BYTES, 0);
            sync.wrote(cur, three.p.written);
            ++dispatches;
            ++parses;
            if (std::memcmp(three.p.host_state(), single.data(), size_t(STATE_DWORDS) * 4) != 0) {
                std::printf("FAIL dispatch %u: the host copy differs from one state buffer\n", dispatches);
                ++bad;
                break;
            }
            // The renderer after a parse (imported RAM: the dirty list
            // restarts); the GPU's raster passes count ZPASS pixels.
            for (uint32_t* st : {single.data(), slot[cur].data()}) {
                ctl_of(st)->dirty_count = 0;
                ctl_of(st)->zpass_count += 7 + dispatches;
            }
            // What the batch's raster passes read: its slot, but for the
            // dwords of the batch-local areas its dispatch did not write
            // (the pattern).
            uint32_t diff = 0, first = 0;
            for (uint32_t i = 0; i < STATE_DWORDS; ++i) {
                if (slot[cur][i] == single[i]) continue;
                if (is_local(i) && slot[cur][i] == 0xDEADBEEFu) { ++local_unwritten; continue; }
                if (!diff++) first = i;
            }
            ++compares;
            if (diff) {
                std::printf("FAIL dispatch %u (slot %u): %u dwords differ from one state buffer, first at dword %u\n",
                            dispatches, cur, diff, first);
                ++bad;
                break;
            }
            if (one.ram != three.ram) {
                std::printf("FAIL dispatch %u: RAM differs\n", dispatches);
                ++bad;
                break;
            }
        }
        if (bad) break;
        // render()'s end: slot 0 the current one again, up to date.
        sync.sync(0, three.p.host_state());
        sync.copy_ranges(cur, 0, three.p.refresh, three.p.refresh_n);
        cur = 0;
        bool same0 = true;
        for (uint32_t i = 0; same0 && i < STATE_DWORDS; ++i) same0 = is_local(i) || slot[0][i] == single[i];
        if (!same0) {
            std::printf("FAIL render %u: slot 0 differs from one state buffer at its end\n", render);
            ++bad;
            break;
        }
        get = ctl_of(single.data())->dma_get;
    }
    const PfifoControlBlock* c = ctl_of(single.data());
    std::printf("%u dispatches (%u slot switches, %u compares), %u draws, %u batches, %u clears; GET 0x%X of 0x%X; "
                "synced %llu KB\n", dispatches, switched, compares, c->stat_draws, c->stat_batches, c->stat_clears,
                c->dma_get, end, (unsigned long long)(sync.synced_bytes >> 10));
    // The test must have exercised the slots: many batches with draws.
    if (!bad && (dispatches < 20 || switched < 18 || c->stat_draws < 100 || c->dma_get != end || !local_unwritten)) {
        std::printf("FAIL the push buffer did not exercise the slots\n");
        ++bad;
    }
    // The vertex state version a draw names (EXT_VSTATE) holds the register
    // of every versioned method at dword method / 4 of its block (the block
    // starts at method 0x0280), and the current attributes at the dwords of
    // methods 0x0B00..0x0C00 (nv2a_common.glsl vstate_base / vstate_index):
    // after a push buffer that writes every versioned method and draws, the
    // draw's version against the register file.
    if (!bad) {
        Pb q;
        std::vector<uint32_t> methods;
        const uint32_t ranges[6][2] = {{0x0280, 0x0B00}, {0x1000, 0x1400}, {0x0C00, 0x0E00}, {0x17A0, 0x17C4}, {0x1E20, 0x1E40}, {0x147C, 0x1500}};
        for (const auto& rg : ranges) for (uint32_t m = rg[0]; m < rg[1]; m += 4) methods.push_back(m);
        for (uint32_t t = 0; t < 4; ++t) methods.push_back(0x1B24 + t * 64);
        methods.push_back(0x1D78);
        methods.push_back(0x1D7C);
        for (uint32_t m : methods) q.m(m, {fbits(float(m))});
        q.m(0x1A30, {fbits(0.25f), fbits(0.5f), fbits(0.75f), fbits(1.0f)});   // SET_VERTEX_DATA4F[3] (diffuse: a current attribute)
        // (Textures for the draw's texture records, below: stage 0 a 256 x
        // 128 A8R8G8B8 with 9 levels, stage 2 a 64 x 64 DXT1 cube map with 7.)
        q.m(0x1E70, {1u | (3u << 10)});                          // SET_SHADER_STAGE_PROGRAM: 2D, none, cube, none
        q.m(0x1B00, {0x00300000, 0x07890629});                   // SET_TEXTURE_OFFSET / FORMAT, stage 0
        q.m(0x1B80, {0x00340000, 0x06670C2D});                   // stage 2
        q.m(0x17FC, {5});
        for (uint32_t v = 0; v < 3; ++v) q.m(0x1518, {fbits(float(10 + 100 * v)), fbits(float(20 + 50 * v)), fbits(0.5f), fbits(1.0f)});
        q.m(0x17FC, {0});
        const uint32_t at = 0x200000;
        std::memcpy(one.ram.data() + at, q.d.data(), q.d.size() * 4);
        PfifoControlBlock* cb = ctl_of(single.data());
        cb->dma_put = at + uint32_t(q.d.size()) * 4;
        cb->dma_get = at;
        cb->dirty_count = 0;
        cb->trap_pending = 0;
        cb->status = 1;
        for (uint32_t k = 0; k < 1000 && cb->status == 1; ++k) {
            cb->loop_budget = 0;
            one.p.dispatch(single.data(), one.ram.data(), RAM_BYTES, 0);
        }
        const uint32_t* st = single.data();
        uint32_t wrong = 0, kept = 0;
        if (cb->draw_count == 0 || cb->dma_get != cb->dma_put) {
            std::printf("FAIL vertex state: no draw left in the batch (draws %u)\n", cb->draw_count);
            ++bad;
        } else {
            const uint32_t ext = GpuBufferLayout::DRAW_EXT_OFFSET / 4 + (cb->draw_count - 1) * GpuBufferLayout::DRAW_EXT_DWORDS;
            const uint32_t ver = st[ext] & 0xFFFFu;
            const uint32_t base = GpuBufferLayout::VSTATE_OFFSET / 4 + ver * GpuBufferLayout::VSTATE_REG_DWORDS - 0x0280 / 4;
            for (uint32_t m : methods) {
                if (st[base + m / 4] != st[m / 4]) ++wrong;
                if (st[base + m / 4] == fbits(float(m))) ++kept;
            }
            for (uint32_t i = 0; i < 64; ++i) if (st[base + 0x0B00 / 4 + i] != st[2048 + i]) ++wrong;   // (CUR_ATTR_DW)
            if (st[base + 0x0B00 / 4 + 3 * 4 + 1] != fbits(0.5f)) ++wrong;                               // (diffuse.g)
            // (most registers keep the value written; a few methods store another)
            if (wrong || kept < methods.size() * 9 / 10) {
                std::printf("FAIL vertex state: %u dwords differ from the register file, %u of %zu kept\n", wrong, kept,
                            methods.size());
                ++bad;
            }
        }
        std::printf("vertex state version: %zu versioned registers, %u as written, %u wrong\n", methods.size(), kept, wrong);
        // The draw's texture records (nv2a_texlayout.glsl nv_texrec(), at
        // GpuBufferLayout::TEXREC_OFFSET): the sampled stages' layout, as
        // the shared source's C++ build works it out from the registers the
        // draw's snapshot holds; the other stages' records are not written.
        if (!bad) {
            const uint32_t draw = cb->draw_count - 1;
            const uint32_t* ds = st + GpuBufferLayout::DRAW_STATE_OFFSET / 4 + draw * 128;
            const uint32_t* ext = st + GpuBufferLayout::DRAW_EXT_OFFSET / 4 + draw * GpuBufferLayout::DRAW_EXT_DWORDS;
            glsl::TexDecode layout;
            uint32_t rec_wrong = 0, rec_words = 0;
            for (uint32_t t = 0; t < 4; ++t) {
                const uint32_t* rec = st + GpuBufferLayout::TEXREC_OFFSET / 4 + (draw * 4 + t) * GpuBufferLayout::TEXREC_DWORDS;
                if (t != 0 && t != 2) {
                    for (uint32_t i = 0; i < GpuBufferLayout::TEXREC_DWORDS; ++i) if (rec[i] != 0) ++rec_wrong;
                    continue;
                }
                // DS_TEX_OFFSET 53, DS_TEX_FORMAT 57, DS_TEX_IMAGE_RECT 69; EXT_TEX_CONTROL1 4, EXT_TEX_PALETTE 34.
                const glsl::TexDecode::NvTex tx = layout.nv_tex_setup(ds[nv2a_rec::DS_TEX_FORMAT + t], ds[nv2a_rec::DS_TEX_OFFSET + t], ext[nv2a_rec::EXT_TEX_CONTROL1 + t],
                                                                          ext[nv2a_rec::EXT_TEX_PALETTE + t], ds[nv2a_rec::DS_TEX_IMAGE_RECT + t]);
                const glsl::TexDecode::NvTexRec want = layout.nv_texrec(tx);
                if (tx.levels != (t == 0 ? 9u : 7u) || tx.cube != (t == 2)) ++rec_wrong;
                for (uint32_t i = 0; i < 5 + tx.levels; ++i, ++rec_words) if (rec[i] != want.w[i]) ++rec_wrong;
                for (uint32_t i = 5 + tx.levels; i < GpuBufferLayout::TEXREC_DWORDS; ++i) if (rec[i] != 0) ++rec_wrong;
                for (uint32_t l = 0; l < tx.levels; ++l)
                    if (rec[5 + l] + 3 * rec[4] != layout.nv_level_base(tx, 3, l)) ++rec_wrong;
            }
            if (rec_wrong || rec_words != 5 + 9 + 5 + 7) {
                std::printf("FAIL texture records: %u wrong (%u words)\n", rec_wrong, rec_words);
                ++bad;
            }
            std::printf("texture records: %u words of 2 stages, %u wrong\n", rec_words, rec_wrong);
        }
    }
    bad += record_reuse_same();
    std::printf(bad ? "nv2a_state_slots: FAILED\n" : "nv2a_state_slots: OK\n");
    return bad ? 1 : 0;
}
