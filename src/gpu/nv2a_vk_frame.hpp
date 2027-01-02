#pragma once
// ---------------------------------------------------------------------------
// nv2a_vk_frame.hpp — connect the emulated NV2A (Nv2aState) to the GPU
// renderer: hand the PFIFO pusher registers to the GPU pusher and take them
// back, and derive the scanout display mode.
// ---------------------------------------------------------------------------

#include "gpu/gpu_fault.hpp"
#include "gpu/nv2a_fetch.hpp"
#include "gpu/nv2a_render_worker.hpp"
#include "gpu/nv2a_vk_renderer.hpp"
#include "core/device_events.hpp"
#include "systems/microsoft/xbox/nv2a.hpp"
#include "systems/microsoft/xbox/save_state.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <iterator>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "cpu/log.hpp"

namespace systems::inline microsoft::xbox {

// The guest-visible results of one pusher run (render-thread design 1.1:
// GET, REF, PGRAPH 0xB10, a trap, the flip counters, the method mirrors,
// SUBROUTINE, CACHE1 not empty), as run_gpu_pusher applies them at once and
// the lag model a fixed lag later.
struct Nv2aPusherEffects {
    uint32_t dma_get = 0, subroutine = 0, surface = 0;
    uint32_t mirrors[std::size(pgraph_ctl::METHOD_MIRRORS)] = {};
    bool     trapped = false;
    uint32_t trap_addr = 0, trap_data = 0, trap_nsource = 0;
    bool     ref_valid = false, pgraph_ref_valid = false;
    uint32_t ref = 0, pgraph_ref = 0;
    bool     cache1_held = false;   // methods fetched into CACHE1, not executed
    uint32_t pgraph_held = 0;       // methods PGRAPH took out of CACHE1 and holds: a waiting FLIP_STALL, the one behind it
    // A run that only fetched into CACHE1 (the lag model takes its effects
    // from the stall scanner): the pusher's own registers, nothing of PGRAPH's.
    bool     fetch_only = false;
    // A run whose effects are all the scanner's (Nv2aLagModelT::scanned_effects):
    // taken from it, the commit does not wait for the job.
    bool     scanned = false;
    uint32_t dma_error = 0;         // CACHE1_DMA_STATE [31:29] the pusher stopped at
    // The pusher's method state and shadows: CACHE1_DMA_STATE [28:0], DCOUNT,
    // GET_JMP_SHADOW, DATA_SHADOW; the methods it has executed (cumulative)
    // and the ones held in CACHE1.
    uint32_t dma_state = 0, dcount = 0, jmp_shadow = 0, data_shadow = 0, methods = 0, cache1_count = 0;
    // The modelled GPU clock after the run (XERMU_GPU_MODEL=cost: PTIMER
    // nanoseconds, the control block's ptimer_lo / hi).
    uint64_t gpu_end_ns = 0;
};
// What the fetch leaves: CACHE1 and the method state, from the stop
// (PfifoControlBlock::status), CACHE1's entries, the partial method and the
// shadows; the parser's after a run, or the stall scanner's.
inline void pusher_fetch_effects(Nv2aPusherEffects& e, uint32_t status, uint32_t cache1_count, uint32_t pm, uint32_t pc,
                                 uint32_t jmp_shadow, uint32_t data_shadow) {
    // At a flip stall PGRAPH has taken FLIP_STALL and the method behind it
    // out of CACHE1, neither executed (hardware, nxdk_low_level_nv2a_tests
    // PGRAPH Flip Stall: CACHE1 reads empty with the one method sent behind
    // FLIP_STALL not run; how many more PGRAPH would take is not measured).
    e.pgraph_held = status == Nv2aStallScanner::FLIP ? std::min<uint32_t>(cache1_count, 2u) : 0u;
    e.cache1_count = cache1_count - e.pgraph_held;
    e.cache1_held = e.cache1_count != 0;
    // METHOD_TYPE [0], METHOD [12:2], SUBCHANNEL [15:13], METHOD_COUNT
    // [28:18] from the header form; DCOUNT: the header's data words taken, 4
    // a word (Emusyne hardware research, raddad772: mk_pfifo_shadow, 800h
    // after 512 words).
    e.dma_state = (pc << 18) | (pm & 0xFFFCu) | ((pm >> 30) & 1u);
    e.dcount = ((((pm >> 18) & 0x7FFu) - pc) & 0x7FFu) << 2;
    e.jmp_shadow = jmp_shadow;
    e.data_shadow = data_shadow;
}
// The mirrored methods' slots in the method register file, in METHOD_MIRRORS' order
// (and Nv2aStallScanner::mirrors').
inline constexpr uint32_t MIRROR_SLOTS[] = { NV097_SET_ZSTENCIL_CLEAR_VALUE_SLOT, NV097_SET_COLOR_CLEAR_VALUE_SLOT,
                                             NV097_SET_CLEAR_RECT_HORIZONTAL_SLOT, NV097_SET_CLEAR_RECT_VERTICAL_SLOT,
                                             TEX_SLOT(NV097_SET_TEXTURE_PALETTE, 0), NV097_SET_OCCLUDE_ZSTENCIL_EN_SLOT,
                                             NV097_SET_SMOOTHING_CONTROL_SLOT };
static_assert(std::size(MIRROR_SLOTS) == std::size(pgraph_ctl::METHOD_MIRRORS) &&
              std::size(MIRROR_SLOTS) == std::size(Nv2aStallScanner().mirrors) &&
              pgraph_ctl::METHOD_MIRRORS[0].method == NV097_SET_ZSTENCIL_CLEAR_VALUE &&
              pgraph_ctl::METHOD_MIRRORS[1].method == NV097_SET_COLOR_CLEAR_VALUE &&
              pgraph_ctl::METHOD_MIRRORS[2].method == NV097_SET_CLEAR_RECT_HORIZONTAL &&
              pgraph_ctl::METHOD_MIRRORS[3].method == NV097_SET_CLEAR_RECT_VERTICAL &&
              pgraph_ctl::METHOD_MIRRORS[4].method == NV097_SET_TEXTURE_PALETTE &&
              pgraph_ctl::METHOD_MIRRORS[5].method == NV097_SET_OCCLUDE_ZSTENCIL_EN &&
              pgraph_ctl::METHOD_MIRRORS[6].method == NV097_SET_SMOOTHING_CONTROL, "the mirrored methods' slots, in their order");
template <class R> Nv2aPusherEffects pusher_effects(R& r, const Nv2aVkRenderer::PusherRegs& p) {
    Nv2aPusherEffects e;
    e.dma_get = p.dma_get;
    e.subroutine = p.subroutine;
    e.surface = p.pgraph_surface;
    // PGRAPH registers that mirror method state, complete before a trap is
    // raised (the GPU's method register file is at the state buffer start).
    const uint32_t* pg = static_cast<const uint32_t*>(r.state_ptr);
    using pgraph_ctl::METHOD_MIRRORS;
    for (size_t i = 0; i < std::size(MIRROR_SLOTS); ++i) e.mirrors[i] = pg[MIRROR_SLOTS[i]] << METHOD_MIRRORS[i].shift;
    e.trapped = p.trapped;
    e.trap_addr = p.trap_addr;
    e.trap_data = p.trap_data;
    e.trap_nsource = p.trap_nsource;
    e.ref_valid = p.ref_valid;
    e.ref = p.ref;
    e.pgraph_ref_valid = p.pgraph_ref_valid;
    e.pgraph_ref = p.pgraph_ref;
    const PfifoControlBlock* c = r.ctl();
    e.gpu_end_ns = uint64_t(c->ptimer_hi) << 32 | c->ptimer_lo;
    e.dma_error = p.dma_error;
    pusher_fetch_effects(e, c->status, c->cache1_count, c->partial_method, c->partial_count, c->jmp_shadow, c->data_shadow);
    e.methods = c->stat_methods;
    return e;
}
// The fetch's part (pusher_fetch_effects, GET, SUBROUTINE); `methods`: the
// methods executed so far.
inline void apply_fetch_effects(Nv2aState& nv, const Nv2aPusherEffects& e, uint32_t methods) {
    auto& regs = nv.pfifo_regs;
    regs[pfifo::CACHE1_DMA_SUBROUTINE / 4] = e.subroutine;
    // The pusher's registers as the console's read them idle (Emusyne
    // hardware research, raddad772: mk_pfifo_shadow): DMA_STATE, DCOUNT, the
    // GET and data shadows (envytools dma-pusher.rst); RSVD_SHADOW reads 0.
    // CACHE1's GET takes a word per method executed or held by PGRAPH at a
    // flip stall, PUT the ones held in CACHE1 too ([9:2]).
    uint32_t& state = regs[pfifo::CACHE1_DMA_STATE / 4];
    state = (state & pfifo::DMA_STATE_ERROR) | e.dma_state;
    regs[pfifo::CACHE1_DMA_DCOUNT / 4] = e.dcount;
    regs[pfifo::CACHE1_DMA_GET_JMP_SHADOW / 4] = e.jmp_shadow;
    regs[pfifo::CACHE1_DMA_DATA_SHADOW / 4] = e.data_shadow;
    uint32_t& c1_get = regs[pfifo::CACHE1_GET / 4];
    c1_get = (c1_get + (methods - nv.cache1_methods + e.pgraph_held - nv.pgraph_held) * 4u) & 0x3FCu;
    nv.cache1_methods = methods;
    nv.pgraph_held = e.pgraph_held;
    regs[pfifo::CACHE1_PUT / 4] = (c1_get + e.cache1_count * 4u) & 0x3FCu;
    nv.set_dma_get(e.dma_get);
    // Methods fetched into CACHE1 but not executed yet (PGRAPH waits for a
    // trap's handler) keep CACHE1 from reading empty, as on hardware:
    // pbkit's pb_assign_tile waits for that before it changes the tile
    // registers the queued blits clip to (Image_blit BlitBeyondWidth).
    if (e.cache1_held) regs[pfifo::CACHE1_STATUS / 4] = 0;
}
// The mirrored methods' registers and the references.
inline void apply_mirror_effects(Nv2aState& nv, const Nv2aPusherEffects& e) {
    for (size_t i = 0; i < std::size(pgraph_ctl::METHOD_MIRRORS); ++i)
        nv.pgraph_regs[pgraph_ctl::METHOD_MIRRORS[i].reg / 4] = e.mirrors[i];
    if (e.ref_valid) nv.pfifo_regs[pfifo::CACHE1_REF / 4] = e.ref;
    if (e.pgraph_ref_valid) nv.pgraph_regs[0xB10 / 4] = e.pgraph_ref;
}
inline void apply_pusher_effects(Nv2aState& nv, const Nv2aPusherEffects& e) {
    auto& regs = nv.pfifo_regs;
    apply_mirror_effects(nv, e);
    nv.pgraph_regs[pgraph_ctl::SURFACE / 4] = e.surface;
    if (e.trapped) {
        // As xemu: TRAPPED_ADDR = method [12:2] | subchannel [18:16] |
        // channel [24:20], TRAPPED_DATA_LOW, NSOURCE (the parser's:
        // NOTIFICATION for a software method), PGRAPH_INTR ERROR.  A method
        // error also takes FIFO access away (hardware, nxdk_pgraph_tests
        // PR #410; nv2a_method_error.glsl).
        uint32_t channel = regs[pfifo::CACHE1_PUSH1 / 4] & 0x1F;
        nv.pgraph_regs[pgraph_ctl::TRAPPED_ADDR / 4] = (e.trap_addr & 0x7FFFC) | (channel << 20);
        nv.pgraph_regs[pgraph_ctl::TRAPPED_DATA_LOW / 4] = e.trap_data;
        nv.pgraph_regs[pgraph_ctl::NSOURCE / 4] = e.trap_nsource;
        if (e.trap_nsource != 1u) nv.pgraph_regs[pgraph_ctl::FIFO / 4] &= ~1u;
        if (e.trap_nsource & nv2a_merr::nv_nsource_limit_color()) nv.pgraph_hung = true;   // (a draw that wrote nothing)
        nv.pgraph_regs[pgraph_ctl::INTR / 4] |= pgraph_ctl::INTR_ERROR;
        nv.pgraph_trap_pending = true;
        nv.update_irq();
    }
    apply_fetch_effects(nv, e, e.methods);
    if (e.dma_error) nv.raise_pusher_error(e.dma_error);
}

// The pusher's inputs from the registers (GET, SUBROUTINE and the flip
// counters as the guest-visible registers hold them).
inline Nv2aVkRenderer::PusherRegs pusher_regs(const Nv2aState& nv) {
    const auto& regs = nv.pfifo_regs;
    Nv2aVkRenderer::PusherRegs p;
    p.dma_put     = regs[pfifo::CACHE1_DMA_PUT / 4];
    p.dma_get     = regs[pfifo::CACHE1_DMA_GET / 4];
    p.dma_base    = nv.resolve_dma_base();
    p.subroutine  = regs[pfifo::CACHE1_DMA_SUBROUTINE / 4];
    p.ramht       = nv.ramht_reg();   // (with the channel: nv2a_ramht.glsl)
    p.pramin_base = nv.pramin_gpu_base();
    p.pgraph_surface = nv.pgraph_regs[pgraph_ctl::SURFACE / 4];
    p.pgraph_debug7 = nv.pgraph_regs[pgraph_ctl::DEBUG_7 / 4];
    {
        const uint64_t ns = nv.ptimer_read_ns();   // as TIME_0 / TIME_1 read it
        p.ptimer_lo = uint32_t(ns & 0xFFFFFFE0u);
        p.ptimer_hi = uint32_t(ns >> 32) & 0x1FFFFFFFu;
    }
    for (int i = 0; i < 8; ++i) {   // NV_PFB_TILE(i) base / limit: 0x100240 + i * 16
        p.tiles[i * 2]     = nv.pfb_regs[(0x240 + i * 16) / 4];
        p.tiles[i * 2 + 1] = nv.pfb_regs[(0x244 + i * 16) / 4];
    }
    {
        // NV_DMA limit: instance + 4.  The pusher fetches in 8-byte units
        // and runs up to two words past the limit: it faults with GET at
        // (limit & ~7) + 16 (hardware, nxdk_low_level_nv2a_tests DMA Limit:
        // limits 0x3F, 0x40, 0x43 fault at words 18, 20, 20, the batch at
        // DMA offset 0; other batch alignments untested).  The parsers fault
        // at a GET above the last word they may fetch, kept here.
        uint32_t limit = nv.pramin_read32(((regs[pfifo::CACHE1_DMA_INSTANCE / 4] & 0xFFFF) << 4) + 4);
        p.dma_limit = limit == 0 || limit >= 0xFFFFFFF0u ? 0xFFFFFFFFu : (limit & ~7u) + 12u;
    }
    return p;
}

// What the stall scanner's run reads, from the pusher registers.
inline Nv2aStallScanner::Env scan_env(const Nv2aVkRenderer::PusherRegs& p, const uint8_t* ram, uint32_t ram_bytes) {
    Nv2aStallScanner::Env env;
    env.ram = ram;
    env.ram_mask = ram_bytes - 1;
    env.base = p.dma_base & (ram_bytes - 1);
    env.put = p.dma_put;
    env.dma_limit = p.dma_limit;
    env.ramht = p.ramht;
    env.pramin_base = p.pramin_base;
    env.debug7 = p.pgraph_debug7;
    return env;
}

// S0 counters (nv2a_s0_stats.hpp) after a pusher run: the run, and a stall
// it ended in.  In two parts, for the render thread (Nv2aLagModel): what
// the CPU thread knows at the input (whether GET moved, the stop, the CACHE1
// entries held) and what only the parser knows (dwords, batches).
inline void s0_run_stop(Nv2aState& nv, bool moved, uint32_t status, uint32_t cache1_count) {
    auto& s = nv.s0;
    s.runs.add();
    if (moved) s.runs_moved.add();
    const int32_t kind = status == 2 ? int32_t(Nv2aS0Stats::STALL_TRAP)
                       : status == 3 ? int32_t(Nv2aS0Stats::STALL_FLIP)
                       : status == 4 ? int32_t(Nv2aS0Stats::STALL_DMA_FAULT) : -1;
    const uint64_t now = nv.device_clock ? *nv.device_clock : 0;
    if (s.stall_open >= 0 && s.stall_open != Nv2aS0Stats::STALL_TRAP && (moved || kind != s.stall_open))
        s.stall_close(now);
    if (kind >= 0 && s.stall_open < 0) {
        s.stall_open = kind;
        s.stall_t0 = now;
        s.stalls[kind].add();
        s.cache1_held_sum.add(cache1_count);
        s.cache1_held_max.max(cache1_count);
    }
}
// `get0`, `methods0`, `batches0`: GET and the control block's counts before
// the run.
template <class R>
void s0_after_run(R& r, Nv2aState& nv, const Nv2aVkRenderer::PusherRegs& p, uint32_t get0,
                  uint32_t methods0, uint32_t batches0) {
    const auto* c = r.ctl();
    auto& s = nv.s0;
    s.dwords.add(uint32_t(c->stat_methods - methods0));
    s.batches.add(uint32_t(c->stat_batches - batches0));
    s0_run_stop(nv, p.dma_get != get0, c->status, c->cache1_count);
    if (Nv2aS0Stats::store_stats_on()) {
        const int32_t kind = c->status >= 2 && c->status <= 4 ? 1 : -1;
        const uint32_t held = std::min<uint32_t>(c->cache1_count, PfifoControlBlock::CACHE1_DEPTH);
        s.pb_held.store(held, std::memory_order_relaxed);
        // (An entry's address is in RAM: base + GET.)
        if (held)
            s.pb_committed.store(c->cache1[(c->cache1_head % PfifoControlBlock::CACHE1_DEPTH) * 3 + 2] - c->dma_base,
                                 std::memory_order_relaxed);
        s.pb_stalled.store(kind >= 0 ? 1u : 0u, std::memory_order_relaxed);
    }
}

// Run the GPU pusher over the pending push buffer, if any.  Makes the GPU
// the push buffer's only consumer (Nv2aState::gpu_pusher).  True when the
// run stopped at a software method trap.
// A guest write of CACHE1_DMA_STATE, into the parser's method state:
// METHOD_TYPE [0], METHOD [12:2], SUBCHANNEL [15:13], METHOD_COUNT [28:18]
// (the control block's partial method is in header form).  Only while the
// CPU thread owns the control block (no job pending).
// Also a guest write of PGRAPH CTX_SWITCH1 (Nv2aState::ctx_switch1_written).
inline void apply_dma_state_write(Nv2aState& nv, PfifoControlBlock* c) {
    if (nv.ctx_switch1_written && c) {
        nv.ctx_switch1_written = false;
        const uint32_t cls = nv.pgraph_regs[pgraph_ctl::CTX_SWITCH1 / 4] & 0xFFu;
        bool off = false;
        for (uint32_t& k : c->subchan_class) {
            if (cls == 0 && k == 0x97u) k = pgraph_ctl::CLASS_NONE;
            else if (cls != 0 && k == pgraph_ctl::CLASS_NONE) k = cls;
            off |= k == pgraph_ctl::CLASS_NONE;
        }
        nv.kelvin_disabled = off;
    }
    if (!nv.dma_state_written || !c) return;
    nv.dma_state_written = false;
    const uint32_t v = nv.pfifo_regs[pfifo::CACHE1_DMA_STATE / 4];
    const uint32_t count = (v >> 18) & 0x7FFu;
    c->partial_count = count;
    c->partial_method = ((v & 1u) << 30) | (count << 18) | (v & 0xFFFCu);
}

inline bool run_gpu_pusher(Nv2aVkRenderer& r, Nv2aState& nv) {
    nv.gpu_pusher = true;
    auto& regs = nv.pfifo_regs;
    if (nv.pull0_stopped) return false;   // the puller is stopped: nothing runs (Nv2aState::stalled_get)
    // A software method trap stalls the pusher until the CPU has handled
    // the PGRAPH interrupt and given FIFO access back.
    if (nv.pgraph_trap_pending) {
        if (nv.trap_holds()) return false;
        nv.pgraph_trap_pending = false;
        if (nv.s0.stall_open == Nv2aS0Stats::STALL_TRAP) nv.s0.stall_close(nv.device_clock ? *nv.device_clock : 0);
    }
    if (!(regs[pfifo::CACHE1_DMA_PUSH / 4] & pfifo::DMA_PUSH_ENABLE) ||
        !(regs[pfifo::CACHE1_PUSH0 / 4] & 1) || nv.pusher_error())
        return false;
    if (regs[pfifo::CACHE1_DMA_PUT / 4] == regs[pfifo::CACHE1_DMA_GET / 4] && r.ctl()->cache1_count == 0) return false;
    if (nv.ctx_switch_holds()) return false;   // PGRAPH does not hold the channel: CONTEXT_SWITCH
    apply_dma_state_write(nv, r.ctl());
    Nv2aVkRenderer::PusherRegs p = pusher_regs(nv);
    // XERMU_GPU_PUSHER_TRACE=1: one line per render (and the first dwords
    // at GET, from guest RAM).
    // =2 also dumps the main Kelvin state after each render.
    static const int trace = [] { const char* e = getenv("XERMU_GPU_PUSHER_TRACE"); return e && *e >= '1' && *e <= '9' ? *e - '0' : 0; }();
    if (trace) {
        // The line is built first and logged once.
        char word[64];
        snprintf(word, sizeof word, "[gpu-pusher] get=0x%08X put=0x%08X base=0x%08X:", p.dma_get, p.dma_put,
                 p.dma_base);
        std::string line = word;
        // =3 dumps up to 256 dwords, =4 up to 4096.
        uint32_t n = trace >= 3 ? std::min<uint32_t>((p.dma_put - p.dma_get) / 4, trace >= 4 ? 4096 : 256) : 8;
        for (uint32_t i = 0; i < n && nv.pramin_ram; ++i) {
            uint32_t v;
            memcpy(&v, nv.pramin_ram + ((p.dma_base + p.dma_get + i * 4) & (r.ram_bytes - 1)), 4);
            snprintf(word, sizeof word, " %08X", v);
            line += word;
        }
        xlog::print(xlog::Level::trace, "%s\n", line.c_str());
    }
    const uint32_t s0_get = p.dma_get, s0_methods = r.ctl()->stat_methods, s0_batches = r.ctl()->stat_batches;
    // The sync model, on the CPU thread: a guard the render's own RAM reads
    // meet must not run the pusher again inside it (Nv2aState::write_flush).
    const bool was_syncing = nv.pusher_syncing;
    if (!nv.pusher_input) nv.pusher_syncing = true;
    r.render(p);
    if (!nv.pusher_input) nv.pusher_syncing = was_syncing;
    s0_after_run(r, nv, p, s0_get, s0_methods, s0_batches);
    if (trace) {
        auto* c = r.ctl();
        xlog::print(xlog::Level::trace, "[gpu-pusher]   -> get=0x%08X status=%u methods=%u draws=%u clears=%u errors=%u"
                                        " zpass=%u\n",
                    p.dma_get, c->status, c->stat_methods, c->stat_draws, c->stat_clears, c->error, c->zpass_count);
        if (trace >= 2) {
            const uint32_t* pg = static_cast<const uint32_t*>(r.state_ptr);
            auto f = [&](uint32_t slot) { float v; memcpy(&v, &pg[slot], 4); return v; };
            xlog::print(xlog::Level::trace, "[gpu-pusher]   surf fmt=%08X pitch=%08X color=%08X zeta=%08X clip=%08X/%08X"
                                            " clear=%08X zclear=%08X\n",
                        pg[NV097_SET_SURFACE_FORMAT_SLOT], pg[NV097_SET_SURFACE_PITCH_SLOT],
                        pg[NV097_SET_SURFACE_COLOR_OFFSET_SLOT], pg[NV097_SET_SURFACE_ZETA_OFFSET_SLOT],
                        pg[NV097_SET_SURFACE_CLIP_HORIZONTAL_SLOT], pg[NV097_SET_SURFACE_CLIP_VERTICAL_SLOT],
                        pg[NV097_SET_COLOR_CLEAR_VALUE_SLOT], pg[NV097_SET_ZSTENCIL_CLEAR_VALUE_SLOT]);
            xlog::print(xlog::Level::trace, "[gpu-pusher]   depth en=%u func=%X mask=%u stencil en=%u blend en=%u %X/%X eq=%X"
                                            " alphatest en=%u func=%X ref=%u cull en=%u face=%X front=%X light=%u spec=%u"
                                            " fog en=%u xform=%X shaderstages=%08X vp scale %g %g %g off %g %g %g zclip %g..%g\n",
                        pg[NV097_SET_DEPTH_TEST_ENABLE_SLOT], pg[NV097_SET_DEPTH_FUNC_SLOT], pg[NV097_SET_DEPTH_MASK_SLOT],
                        pg[NV097_SET_STENCIL_TEST_ENABLE_SLOT], pg[NV097_SET_BLEND_ENABLE_SLOT],
                        pg[NV097_SET_BLEND_FUNC_SFACTOR_SLOT],
                        pg[NV097_SET_BLEND_FUNC_DFACTOR_SLOT], pg[NV097_SET_BLEND_EQUATION_SLOT],
                        pg[NV097_SET_ALPHA_TEST_ENABLE_SLOT], pg[NV097_SET_ALPHA_FUNC_SLOT], pg[NV097_SET_ALPHA_REF_SLOT],
                        pg[NV097_SET_CULL_FACE_ENABLE_SLOT],
                        pg[NV097_SET_CULL_FACE_SLOT], pg[NV097_SET_FRONT_FACE_SLOT], pg[NV097_SET_LIGHTING_ENABLE_SLOT],
                        pg[NV097_SET_SPECULAR_ENABLE_SLOT], pg[NV097_SET_FOG_ENABLE_SLOT],
                        pg[NV097_SET_TRANSFORM_EXECUTION_MODE_SLOT],
                        pg[NV097_SET_SHADER_STAGE_PROGRAM_SLOT], f(NV097_SET_VIEWPORT_SCALE_SLOT),
                        f(NV097_SET_VIEWPORT_SCALE_Y_SLOT), f(NV097_SET_VIEWPORT_SCALE_Z_SLOT), f(NV097_SET_VIEWPORT_OFFSET_SLOT),
                        f(NV097_SET_VIEWPORT_OFFSET_Y_SLOT), f(NV097_SET_VIEWPORT_OFFSET_Z_SLOT), f(NV097_SET_CLIP_MIN_SLOT),
                        f(NV097_SET_CLIP_MAX_SLOT));
            // Texture stages: offset, format, CONTROL0, filter (NV097_TEX()).
            for (uint32_t t = 0; t < NV097_TEXTURE_STAGES; ++t)
                xlog::print(xlog::Level::trace, "[gpu-pusher]   tex%u offset=%08X format=%08X control0=%08X filter=%08X\n", t,
                            pg[TEX_SLOT(NV097_SET_TEXTURE_OFFSET, t)],
                            pg[TEX_SLOT(NV097_SET_TEXTURE_FORMAT, t)],
                            pg[TEX_SLOT(NV097_SET_TEXTURE_CONTROL0, t)],
                            pg[TEX_SLOT(NV097_SET_TEXTURE_FILTER, t)]);
            // Vertex arrays: format and offset of each array with a non-zero size.
            std::string va = "[gpu-pusher]   arrays";
            for (uint32_t i = 0; i < NV097_VERTEX_ATTRIBUTES; ++i) {
                uint32_t fmt = pg[NV097_SET_VERTEX_DATA_ARRAY_FORMAT_SLOT + i];
                if (NV_GET(fmt, NV097_SET_VERTEX_DATA_ARRAY_FORMAT_SIZE)) {
                    char w[48];
                    snprintf(w, sizeof w, " v%u=%08X@%08X", i, fmt, pg[NV097_SET_VERTEX_DATA_ARRAY_OFFSET_SLOT + i]);
                    va += w;
                }
            }
            xlog::print(xlog::Level::trace, "%s\n", va.c_str());
        }
        if (trace >= 4) {
            // =4 also dumps the vertex program (from its start slot to the
            // final flag) and the non-zero program constants.
            const uint32_t* pg = static_cast<const uint32_t*>(r.state_ptr);
            const uint32_t* prog = pg + GpuBufferLayout::VS_PROGRAM_OFFSET / 4;
            const float* cst = reinterpret_cast<const float*>(prog + 136 * 4);
            uint32_t start = std::min<uint32_t>(pg[NV097_SET_TRANSFORM_PROGRAM_START_SLOT], 135);
            for (uint32_t s = start; s < 136; ++s) {
                const uint32_t* w = prog + s * 4;
                xlog::print(xlog::Level::trace, "[gpu-pusher]   vp[%3u] %08X %08X %08X %08X\n", s, w[0], w[1], w[2], w[3]);
                if (w[3] & 1) break;
            }
            for (uint32_t c = 0; c < 192; ++c) {
                const float* v = cst + c * 4;
                if (v[0] != 0 || v[1] != 0 || v[2] != 0 || v[3] != 0)
                    xlog::print(xlog::Level::trace, "[gpu-pusher]   c[%4d] %g %g %g %g\n", int(c) - 96, v[0], v[1], v[2], v[3]);
            }
        }
    }
    apply_pusher_effects(nv, pusher_effects(r, p));
    return p.trapped;
}

inline uint64_t steady_ns() {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

// One reading of the S0 counters (nv2a_s0_stats.hpp); the executor's RAM
// watch counters are added by s0_exec_counters (else left 0).
inline Nv2aS0Snapshot s0_snapshot(const Nv2aVkRenderer& r, const Nv2aState& nv) {
    Nv2aS0Snapshot o;
    const Nv2aS0Stats& s = nv.s0;
    for (uint32_t i = 0; i < Nv2aS0Stats::CAUSE_N; ++i) {
        o.runs_by_cause[i] = s.runs_by_cause[i].get();
        o.norun_same_pair[i] = s.norun_same_pair[i].get();
        o.norun_put_eq_get[i] = s.norun_put_eq_get[i].get();
    }
    o.kicks = s.kicks.get(); o.kicks_backwards = s.kicks_backwards.get(); o.kick_bytes = s.kick_bytes.get();
    for (uint32_t k = 0; k < Nv2aS0Stats::HIST_N; ++k) o.kick_hist[k] = s.kick_hist[k].get();
    o.runs = s.runs.get(); o.runs_moved = s.runs_moved.get(); o.dwords = s.dwords.get(); o.batches = s.batches.get();
    for (uint32_t k = 0; k < Nv2aS0Stats::STALL_N; ++k) o.stalls[k] = s.stalls[k].get();
    o.cache1_held_sum = s.cache1_held_sum.get(); o.cache1_held_max = s.cache1_held_max.get();
    o.stall_ticks_sum = s.stall_ticks_sum.get(); o.stall_ticks_max = s.stall_ticks_max.get();
    o.stalls_released = s.stalls_released.get();
    o.flips = s.flips.get();
    o.pb_arms = s.pb_arms.get();
    for (uint32_t k = 0; k < Nv2aS0Stats::STORE_N; ++k) o.pb_stores[k] = s.pb_stores[k].get();
    o.lag_inputs = s.lag_inputs.get(); o.lag_commits = s.lag_commits.get(); o.lag_commits_early = s.lag_commits_early.get();
    o.lag_barriers = s.lag_barriers.get(); o.lag_mismatch = s.lag_mismatch.get(); o.lag_fetched = s.lag_fetched.get();
    o.lag_kick_watches = s.lag_kick_watches.get(); o.lag_kick_watch_ns = s.lag_kick_watch_ns.get();
    o.lag_ticks_sum = s.lag_ticks_sum.get();
    o.rt_jobs = s.rt_jobs.get(); o.rt_fetch_jobs = s.rt_fetch_jobs.get(); o.rt_scan_jobs = s.rt_scan_jobs.get();
    o.lag_effect_mismatch = s.lag_effect_mismatch.get();
    for (uint32_t k = 0; k < Nv2aS0Stats::RT_N; ++k) { o.rt_waits[k] = s.rt_waits[k].get(); o.rt_wait_ns[k] = s.rt_wait_ns[k].get(); }
    o.rt_reports_lazy = s.rt_reports_lazy.get(); o.rt_report_guards = s.rt_report_guards.get();
    o.rt_store_copies = s.rt_store_copies.get();
    o.rt_busy_ns = s.rt_busy_ns.get();
    o.rt_alive_ns = s.rt_start_ns ? steady_ns() - s.rt_start_ns : 0;
    o.write_flushes = nv.write_flushes;
    o.renders = r.s0_renders.get(); o.renders_work = r.s0_renders_work.get(); o.submits = r.s0_submits.get();
    o.fence_waits = r.s0_fence_waits.get(); o.frames = r.s0_frames.get();
    for (uint32_t k = 0; k < NW_N; ++k) { o.waits[k] = r.s0_waits[k].get(); o.wait_ns[k] = r.s0_wait_ns[k].get(); }
    for (uint32_t k = 0; k < NS_N; ++k) {
        o.submit_kind[k] = r.s0_submit_kind[k].get();
        o.submit_gpu_ns[k] = r.s0_submit_gpu_ns[k].get();
    }
    for (uint32_t k = 0; k < NB_N; ++k) {
        o.batch_end[k] = r.s0_batch_end[k].get();
        o.batch_end_raster[k] = r.s0_batch_end_raster[k].get();
    }
    if (const PfifoControlBlock* c = r.state_ptr ? const_cast<Nv2aVkRenderer&>(r).ctl() : nullptr) {
        o.jumps = c->stat_s0[0]; o.calls = c->stat_s0[1]; o.returns = c->stat_s0[2];
        o.reports = c->stat_s0[3]; o.reports_zpass = c->stat_s0[4]; o.report_draws = c->stat_s0[5];
    }
    return o;
}
template <class Exec> void s0_exec_counters(const Exec& e, Nv2aS0Snapshot& o) {
    o.watch_fault_flush = e.watch_fault_flush.load(std::memory_order_relaxed);
    o.watch_fault_gpu_read = e.watch_fault_gpu_read.load(std::memory_order_relaxed);
    o.watch_fault_other = e.watch_fault_other.load(std::memory_order_relaxed);
    o.run_lifts = e.gpu_run_lifts.load(std::memory_order_relaxed);
    o.mprotect_calls = e.mprotect_calls.load(std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// The lag model (the default; render-thread design slice S1, with the render
// thread off).  The sync model (XERMU_GPU_MODEL=sync): the pusher runs lazily
// when a hook asks (run_gpu_pusher above) and its effects are visible at once.
//
// Here kicks (DMA_PUT writes) and stall releases (PGRAPH INTR acknowledged,
// FIFO access given back, INCREMENT READ_3D) are input events, handled in
// order on the CPU thread at their device time:
//   1. the CPU thread fetches what the hardware pusher would have fetched at
//      that time (Nv2aStallScanner, nv2a_fetch.hpp: the CACHE1 model);
//   2. the puller (the CPU parser) runs over those dwords now, inline (the
//      render thread is a later slice); its fence RAM writes are logged;
//   3. its guest-visible effects (Nv2aPusherEffects, the logged writes)
//      commit on the device event queue at due = max(now + LAG, last due)
//      (a FIFO: each input has a latency of LAG; commits stay in order).
// The pusher's own state (GET, SUBROUTINE, the flip counters, the trap)
// runs ahead of the committed registers by the pending effects.  The hooks
// that run the pusher in the sync model read committed state only
// (Nv2aState::pusher_input set).  A guest write of the pusher's registers
// and a capture are barriers: the pending effects commit at once.
//
// LAG: XERMU_RENDER_LAG_TICKS device ticks (default 72, about 0.1 ms: the
// HLE scheduler's GPU_ROUND_TICKS).  The value is open (design D2, U5).
static constexpr uint64_t XERMU_RENDER_LAG_TICKS = 72;
inline uint64_t render_lag_ticks() {
    static const uint64_t v = [] {
        const char* e = getenv("XERMU_RENDER_LAG_TICKS");
        return e && *e ? std::strtoull(e, nullptr, 10) : XERMU_RENDER_LAG_TICKS;
    }();
    return v;
}

// The render thread (default on, XERMU_VK_RENDER_THREAD=0: off; design slice S5;
// needs the lag model and device threads, XERMU_DEVICE_THREADS != 0).  Step 2
// then runs on a worker thread (Nv2aRenderWorker, nv2a_render_worker.hpp):
// the CPU thread fetches, posts a job with the fetched dwords and the
// pusher's registers of that device time, and goes on.  It no longer reads
// the parser's control block: its own pusher state (GET, SUBROUTINE, the
// flip counters, the stall, CACHE1's entries) is the stall scanner's, which
// stops where the parser stops (the job compares the two when it has
// parsed; a disagreement is counted, logged, and the next input starts with
// a barrier that reloads the scanner).  The same inputs, fetched dwords, due
// times and effects as with the thread off.  The CPU thread waits for the
// render thread only where it needs a job's results (counted by cause,
// Nv2aS0Stats::RtWait):
//   - commit: an effect batch is due and its job is not done (the registers
//     and fence writes the guest sees from then on are the parser's);
//   - barrier: a guest write of the pusher's registers, a capture: all jobs;
//   - store: a CPU-thread store into a RAM page host caches or draws read
//     (the executor's RAM watch) while jobs are pending: all jobs, since a
//     job may still read the page (inside the fault handler, without
//     leaving the trace: only a host wait);
//   - rdi: a PGRAPH RDI access (the live vertex constants are the parser's
//     state): all jobs;
//   - surface: any access to the surfaces a kick's draws and clears store,
//     from the kick until the job's own guard takes over (Executor::
//     guard_gpu_pending; Vertex_shader_rounding_tests RenderTarget copies
//     its render target with the CPU right after the draw): all jobs.
// Not covered, as design 3.3 / 4 say: RAM a job reads for the first time
// (no watch yet) or the 2D engine writes races with a guest that touches it
// before the job's effects are committed, i.e. without waiting for the GPU
// through any register or fence.
// The pages a kick's methods will read (Nv2aKickReads), watched: a CPU
// store there before the draws are parsed runs them first.  `parse_ok`:
// what the parse copies (vertex arrays into the vertex arena; textures
// while it may snapshot them, Nv2aTexCache::Snapshots; one it does not is
// watched in full then) is watched for the parse only (watch_gpu_vertex_
// reads); else everything in full.  Returns the ranges watched.
// `parse_only(lo, size, vertex)`: each range watched for the parse only
// (`vertex`: a vertex array's, else a texture's or palette's).
template <class R, class ParseOnly>
uint64_t watch_kick_reads(R* r, const Nv2aKickReads& k, bool parse_ok, ParseOnly&& parse_only) {
    uint64_t n = 0;
    if constexpr (requires { r->texcache.ram_watch; }) {
        const auto& w = r->texcache.ram_watch;
        bool snaps = false;
        if constexpr (requires { r->snapshots_on; r->ram_mirror; })
            snaps = r->vertex_arena_on && r->snapshots_on && r->texcache.enabled && !r->ram_mirror;
        auto vtx = parse_ok && r->vertex_arena_on && w.watch_vtx ? w.watch_vtx : w.watch_gpu;
        auto tex = parse_ok && snaps && w.watch_vtx ? w.watch_vtx : w.watch_gpu;
        for (const auto& v : k.vertex) {
            vtx(w.user, v.lo, v.hi - v.lo); ++n;
            if (vtx == w.watch_vtx) parse_only(v.lo, v.hi - v.lo, true);
        }
        for (const auto& v : k.surfaces) { w.watch_gpu(w.user, v.lo, v.hi - v.lo); ++n; }
        for (const auto& t : k.textures) {
            uint32_t lo, size, pal_lo;
            if (!Nv2aTexCache::texture_source(t.fmt, t.off, t.ctl1, t.pal, t.rect, r->ram_bytes, lo, size, pal_lo)) continue;
            if (size) { tex(w.user, lo, size); ++n; if (tex == w.watch_vtx) parse_only(lo, size, false); }
            if (pal_lo != ~0u) { tex(w.user, pal_lo, 1024); ++n; if (tex == w.watch_vtx) parse_only(pal_lo, 1024u, false); }
        }
    }
    return n;
}

// The frontend's renderer lock (PusherSync::lock) taken, and marked held
// on this thread (held()): a guest RAM page the render thread owns
// (Executor::GPU_OWNED) must not be touched under it, as its write-back
// needs that thread, which takes this lock for its jobs.  No-op without a
// lock.
struct RendererLock {
    std::unique_lock<std::mutex> g;
    explicit RendererLock(std::mutex* m) {
        if (!m) return;
        g = std::unique_lock<std::mutex>(*m);
        held() = true;
    }
    RendererLock(const RendererLock&) = delete;
    RendererLock& operator=(const RendererLock&) = delete;
    ~RendererLock() { unlock(); }
    void unlock() {
        if (!g.owns_lock()) return;
        held() = false;
        g.unlock();
    }
    static bool& held() { static thread_local bool h = false; return h; }
};

template <class R>
struct Nv2aLagModelT {
    R*                r = nullptr;
    Nv2aState*        nv = nullptr;
    DeviceEventQueue* events = nullptr;
    const uint64_t*   clock = nullptr;   // device time
    std::mutex*       lock = nullptr;    // the frontend's renderer lock (PusherSync::lock)
    uint64_t          lag = render_lag_ticks();
    bool              gpu_cost = false;   // the GPU time model (XERMU_GPU_MODEL=cost): commits at its end
    // The surfaces a kick's draws and clears store, guarded against every
    // access at the kick until the job's own guard takes over
    // (Executor::guard_gpu_pending; set with the deferred render end).
    void (*guard_pending)(void* exec, uint32_t pa, uint32_t size) = nullptr;
    void*             guard_pending_user = nullptr;
    // The pending guards the job's own accesses lifted, put back at its end
    // (Executor::repend_gpu_kicks; set with guard_pending).
    void (*guard_repend)(void* exec) = nullptr;
    // Whether any page of [pa, pa + size) has a GPU write guard
    // (Executor::gpu_write_guarded; set with guard_pending).
    bool (*guarded)(void* exec, uint32_t pa, uint32_t size) = nullptr;
    // The kick watch may miss pending reads (Executor::kick_watch_gap; set
    // with guard_pending).
    void (*kick_gap)(void* exec, bool on) = nullptr;
    // Whether a page's stores wait for the parse only (Executor::
    // gpu_page_vertex_only; set with guard_pending).
    bool (*vertex_only)(void* exec, uint32_t pa) = nullptr;
    // Guards a report's page until GPU work `serial` is done
    // (Executor::guard_gpu_page; set with guard_pending).
    int (*guard_report)(void* exec, uint32_t pa, uint64_t serial, uint64_t mine) = nullptr;
    uint8_t* (*report_ram)(void* exec) = nullptr;   // (Executor::phys_open)
    // A fence write into a page still under that guard (Executor::write_guarded).
    bool (*report_page_write)(void* exec, uint32_t pa, uint64_t serial, uint32_t value) = nullptr;

    // The GPU time model: a run's modelled GPU clock as the parse left it, a
    // lower bound (its pixel parts 0): PTIMER at its input, the clock at its
    // start, and its batches' pixel records [b0, b1) (the renderer's
    // cost_batches).  gpu_end: the last run committed ended there (exact).
    struct RunCost { uint64_t input_ns = 0, l_start = 0, b0 = 0, b1 = 0; };
    uint64_t gpu_end = 0;
    uint64_t cost_end() {
        if constexpr (requires { r->cost_end(); }) return r->cost_end();
        else return 0;
    }

    // The pusher's own state, ahead of the registers by `pending`.  Loaded
    // from the registers (and the scanner from the parser's control block)
    // when invalid: at the start and after a barrier.
    bool     valid = false;
    uint32_t get = 0, subr = 0, surface = 0;
    bool     trapped = false;   // stopped at a software method, not released
    uint32_t stall = 0;         // the last run's stop (Nv2aStallScanner::Status; 0 = none)
    Nv2aStallScanner scan;
    Nv2aKickReads kick_reads;   // (threaded: see watch_kicked)
    bool kick_reads_loaded = false;
    // The last fetch's reads are watched (a renderer without RAM watches: nothing to watch).  A run's
    // commit may come before its parse only then: the guest, seeing the pusher done, may store into
    // what the run's draws read.
    bool reads_watched = true;
    Nv2aFetchSource  src;
    std::vector<Nv2aFenceWrite> fence_buf;

    // One input's pusher run for the render thread.
    struct Job {
        // In (the CPU thread, at the input):
        Nv2aVkRenderer::PusherRegs p;
        Nv2aFetchSource src;
        bool     trap_fill = false, carry_busy = false;
        uint32_t predicted = 0;   // the scanner's stop, and its state there
        uint32_t s_get = 0, s_pm = 0, s_pc = 0, s_subr = 0, s_surface = 0, s_qcount = 0, s_cls[8] = {};
        Nv2aPusherEffects s_e;    // the scanner's effects (scanned_effects), compared with the parser's
        std::vector<Nv2aStallScanner::SemWrite> s_sems;   // and its semaphore writes
        Nv2aVertexArena::Snapshot snap;   // (snapshot_vertex; the fill reads it)
        std::vector<Nv2aKickReads::Range> surfaces;   // its kick's (Nv2aKickReads::surfaces; snapshot_vertex)
        // Out (the render thread; final once marked READY, Nv2aVkRenderer::ready_hook):
        Nv2aPusherEffects e;
        std::vector<Nv2aFenceWrite> fences;
        RunCost  cost;
        bool     ready = false;
    };

    struct Pending {
        uint64_t seq = 0, due = 0, input_time = 0, incr = 0;
        bool     taken = false;   // the job's results moved here (commit_due)
        // `e` is the scanner's (Nv2aPusherEffects::fetch_only, scanned): nothing is taken from the job.
        bool     fetch_only = false, scanned = false;
        Nv2aPusherEffects e;
        std::vector<Nv2aFenceWrite> fences;
        size_t   fences_done = 0;     // (the GPU time model: those made before the run's end)
        RunCost  cost;
        bool     exact = false;       // (the GPU time model: its times include the pixel parts, resolve)
        Job*     job = nullptr;   // the render thread: its results, once job_seq is done
        uint64_t job_seq = 0;
    };
    std::deque<Pending> pending;
    uint64_t seq = 0, last_due = 0;
    uint64_t incr = 0;          // the guest's INCREMENT READ_3D writes so far
    uint32_t mismatch_logged = 0;
    // The jobs posted and not done, at most (the CPU thread waits at an
    // input beyond that: host time only, the guest sees nothing of it).
    static constexpr uint64_t JOBS_MAX = 16;

    // The render thread.
    Nv2aRenderWorker worker;
    bool threaded = false;
    std::vector<Job*> free_jobs;   // (CPU thread)
    static constexpr uint64_t SNAP_CAP = 32ull << 20;   // the jobs' snapshot storage, at most
    uint64_t snap_held = 0;          // (CPU thread) the jobs' snapshot storage
    bool     snap_after_other = false;   // a kick of other classes posted, its work maybe not done
    bool     walk_gap = true;            // a kick the walk did not note in full posted, its work maybe not done
    std::deque<std::pair<uint64_t, Job*>> retired;   // committed, still running: job_seq, job (CPU thread)
    Job*     rt_job = nullptr;     // the job the render thread runs
    // The render thread's: a job disagreed with the scanner; from then on
    // the jobs go on from the parser's own state, until the CPU thread's
    // barrier (rt_mismatch) has reloaded the scanner.
    std::atomic<bool> rt_mismatch{false};
    bool     rt_diverged = false;
    uint32_t rt_get = 0, rt_subr = 0, rt_surface = 0;

    Nv2aLagModelT() = default;
    Nv2aLagModelT(const Nv2aLagModelT&) = delete;
    Nv2aLagModelT& operator=(const Nv2aLagModelT&) = delete;
    ~Nv2aLagModelT() {
        stop_thread();
        for (Pending& pe : pending) delete pe.job;
        for (Job* j : free_jobs) delete j;
        for (auto& rj : retired) delete rj.second;
    }

    uint64_t now() const { return clock ? *clock : 0; }

    // Unless XERMU_VK_RENDER_THREAD=0 (and with device threads on).
    static bool render_thread_from_env() {
        const char* e = getenv("XERMU_VK_RENDER_THREAD");
        return !(e && e[0] == '0') && device_threads_from_env();
    }

    void install(R& rr, Nv2aState& n, DeviceEventQueue& q, const uint64_t* device_time, std::mutex* l,
                 bool render_thread = render_thread_from_env()) {
        r = &rr; nv = &n; events = &q; clock = device_time; lock = l;
        n.lag_user = this;
        n.pusher_input = [](void* u, uint32_t kind) { static_cast<Nv2aLagModelT*>(u)->input(kind); };
        n.pusher_barrier = [](void* u, bool gpu) { static_cast<Nv2aLagModelT*>(u)->barrier(gpu); };
        // The GPU pusher owns the push buffer from the start (the sync model
        // sets this at its first run, every capture step): Nv2aState's CPU
        // pusher (tick_fifo) stays off.
        n.gpu_pusher = true;
        if (render_thread) {
            threaded = true;
            if constexpr (requires { rr.write_back_owned(); }) {
                worker.set_service([](void* u) {
                    auto* m = static_cast<Nv2aLagModelT*>(u);
                    RendererLock g(m->lock);
                    const bool close = m->r->close_wanted.exchange(false, std::memory_order_acq_rel);
                    if (close) m->r->submit_open_group();
                    if (!close || m->r->wb_wanted.load(std::memory_order_acquire)) m->r->write_back_owned();
                });
                rr.wb_user = this;
                rr.wb_served = [](void* u) {
                    auto* m = static_cast<Nv2aLagModelT*>(u);
                    {
                        std::lock_guard<std::mutex> g(m->wb_m);
                        m->wb_done = m->wb_req;
                    }
                    m->wb_cv.notify_all();
                };
            }
            n.s0.rt_start_ns = steady_ns();
            worker.start([](void* u, void* job) {
                             auto* m = static_cast<Nv2aLagModelT*>(u);
                             const uint64_t t0 = steady_ns();
                             m->run_job(*static_cast<Job*>(job));
                             m->nv->s0.rt_busy_ns.add(steady_ns() - t0);
                         },
                         this, [](void*) { Executor::tl_device_thread = true; });
            // (The renderer: once a job's batches are parsed and their vertex
            // arrays copied, before it waits for their GPU work.)
            rr.parsed_user = this;
            rr.parsed_hook = [](void* u, bool no_draw_open) {
                auto* m = static_cast<Nv2aLagModelT*>(u);
                if (no_draw_open) m->consumed();
                m->worker.mark_running();
            };
            // (And once its results are final: what the commit waits for.)
            rr.ready_hook = [](void* u, const Nv2aVkRenderer::PusherRegs& p) { static_cast<Nv2aLagModelT*>(u)->ready(p); };
            // (Whether another job waits behind the running one: its batches may join this one's submission.)
            if constexpr (requires { rr.more_hook; })
                rr.more_hook = [](void* u) {
                    auto* m = static_cast<Nv2aLagModelT*>(u);
                    return m->worker.on_worker_thread() && m->worker.posted() > m->worker.done() + 1;
                };
            // (A wait for the open group's serial: its submission.  The render
            // thread, or the renderer lock held (between its jobs), closes it
            // at once; else the render thread does, between jobs.)
            if constexpr (requires { rr.close_hook; })
                rr.close_hook = [](void* u) {
                    auto* m = static_cast<Nv2aLagModelT*>(u);
                    if (m->worker.on_worker_thread() || RendererLock::held()) { m->r->submit_open_group(); return; }
                    m->r->close_wanted.store(true, std::memory_order_release);
                    m->worker.wake_service();
                };
        }
    }
    // Finish the queued jobs and end the render thread (before the renderer
    // lets go of the machine's RAM).  Their effects stay pending.  (The
    // write-back after the thread: the queued jobs may own pages again.)
    void stop_thread() {
        worker.stop();
        write_back_owned();
        if (r) {
            r->parsed_hook = nullptr; r->ready_hook = nullptr; r->parsed_user = nullptr;
            if constexpr (requires { r->more_hook; }) r->more_hook = nullptr;
            if constexpr (requires { r->close_hook; }) {
                r->close_hook = nullptr;
                RendererLock g(RendererLock::held() ? nullptr : lock);
                r->submit_open_group();   // (a group left open: no thread left to close it)
            }
            r->wait_gpu_idle_mt();   // (deferred render ends: their GPU work)
            r->defer_drain = false;
        }
    }

    // (Render thread) CONSUMED at the end of a parse with no draw open: the
    // running job if the run reached PUT; else the jobs before it whose
    // methods, and the methods they left queued in CACHE1, the parser has
    // all run (a run a trap or flip stall stops).  `unconsumed`: those jobs
    // run since, as far as the parser agreed with their walks, each with
    // the parser's method count by which it is consumed.
    struct Unconsumed { uint64_t job; uint32_t methods; };
    static constexpr size_t UNCONSUMED_MAX = 1024;
    std::deque<Unconsumed> unconsumed;
    void consumed() {
        const PfifoControlBlock* c = r->ctl();
        const bool on_worker = worker.on_worker_thread();   // (the list is the render thread's)
        if (c->status == 0) {
            if (on_worker) unconsumed.clear();
            worker.mark_running(Nv2aRenderWorker::CONSUMED);
            return;
        }
        if (!on_worker) return;
        uint64_t job = 0;
        for (; !unconsumed.empty() && int32_t(c->stat_methods - unconsumed.front().methods) >= 0; unconsumed.pop_front())
            job = unconsumed.front().job;
        if (job) worker.mark(job, Nv2aRenderWorker::CONSUMED);
    }

    // CPU thread: wait until render thread job `job_seq` is done.
    void wait_job(uint64_t job_seq, Nv2aS0Stats::RtWait cause) {
        if (!threaded || worker.done(job_seq)) return;
        const auto t0 = std::chrono::steady_clock::now();
        worker.wait(job_seq);
        waited(cause, t0);
    }
    void waited(Nv2aS0Stats::RtWait cause, std::chrono::steady_clock::time_point t0) {
        nv->s0.rt_waits[cause].add();
        nv->s0.rt_wait_ns[cause].add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now() - t0).count()));
    }
    // Per RAM page, the last job whose kick noted a read of it for its parse
    // only (watch_kick_reads' parse_only ranges; vtx_reader: of a vertex
    // array): a CPU-thread store there waits until the render thread has
    // consumed that job (CONSUMED: every draw fetched so far parsed and
    // ended, its sources read; a draw a kick starts can end in a later
    // job's, and a job a trap or flip stall stops leaves the rest of its
    // methods to a later one), else for every job posted (store_parse).  A
    // page's watch outlives the parse that needed it (the renderer's own
    // watch at the parse, the re-arm at each kick), so most such stores
    // meet no reader still to consume.  (CPU thread only.)
    std::vector<uint64_t> parse_reader, vtx_reader;
    void note_parse_reader(uint32_t lo, uint32_t size, uint64_t job, bool vertex = true) {
        if (parse_reader.size() != r->ram_bytes >> 12) {
            parse_reader.assign(r->ram_bytes >> 12, 0);
            vtx_reader.assign(r->ram_bytes >> 12, 0);
        }
        if (!size || lo >= r->ram_bytes) return;
        const uint32_t last = uint32_t(std::min<uint64_t>(uint64_t(lo) + size - 1, r->ram_bytes - 1) >> 12);
        for (uint32_t p = lo >> 12; p <= last; ++p) {
            parse_reader[p] = job;
            if (vertex) vtx_reader[p] = job;
        }
    }
    // The textures the kicks of jobs not yet consumed noted (CPU thread;
    // with copies on, cow_on()).
    // (lo, size, pal_lo: Nv2aTexCache::texture_source's, kept for
    // `ram`, the RAM size they were taken for; 0: not yet.)
    struct TexRead { uint64_t job; Nv2aKickReads::Tex t; uint32_t ram = 0, lo = 0, size = 0, pal_lo = 0; };
    std::list<TexRead> tex_reads;   // (in job order)
    uint64_t tex_since = 0;   // the first job they hold (0: none yet)
    // Each texture once, at its latest read (copy_on_write treats every
    // read of a texture alike, and the latest is consumed last): an earlier
    // read of it is dropped.
    struct TexHash {
        size_t operator()(const Nv2aKickReads::Tex& t) const {
            uint64_t h = 0x9E3779B97F4A7C15ull;
            for (uint32_t v : { t.fmt, t.off, t.ctl1, t.pal, t.rect }) h = (h ^ v) * 0xBF58476D1CE4E5B9ull;
            return size_t(h ^ (h >> 31));
        }
    };
    struct TexEq {
        bool operator()(const Nv2aKickReads::Tex& a, const Nv2aKickReads::Tex& b) const {
            return a.fmt == b.fmt && a.off == b.off && a.ctl1 == b.ctl1 && a.pal == b.pal && a.rect == b.rect;
        }
    };
    std::unordered_map<Nv2aKickReads::Tex, typename std::list<TexRead>::iterator, TexHash, TexEq> tex_read_at;
    void note_tex_read(uint64_t job, const Nv2aKickReads::Tex& t) {
        tex_reads.push_back({job, t});
        auto [it, fresh] = tex_read_at.try_emplace(t, std::prev(tex_reads.end()));
        if (!fresh) {
            tex_reads.erase(it->second);
            it->second = std::prev(tex_reads.end());
        }
    }
    // The reads of consumed jobs dropped (from the front: job order).
    void drop_consumed_tex_reads() {
        while (!tex_reads.empty() && worker.marked(tex_reads.front().job, Nv2aRenderWorker::CONSUMED)) {
            if (auto it = tex_read_at.find(tex_reads.front().t); it != tex_read_at.end() && it->second == tex_reads.begin())
                tex_read_at.erase(it);
            tex_reads.pop_front();
        }
    }
    // What the copies' readers hold of the texture cache's reserves
    // (Nv2aTexCache::cow): per texture read, until the job up to which it
    // is charged has parsed.
    struct Charge { Nv2aKickReads::Tex t; uint64_t tag; uint32_t src, dws; };
    std::vector<Charge> charges;
    bool cow_on() const {
        if constexpr (requires { r->texcache.cow; })
            return guarded && vertex_only && r->texcache.cow.ok.load(std::memory_order_acquire);
        else
            return false;
    }
    // CPU thread: a store into [pa, pa + size) of pages only parses read
    // (Executor::gpu_flush_parse): waits until the jobs that read them are
    // consumed, or until every job posted has parsed (as a draw left open
    // past the last job: what the store waited for before).  While a kick
    // the walk did not note in full may be pending (walk_gap), for every
    // job.  (Pages the texture cache also watches: the same; the textures a
    // kick's draws sample are noted as its vertex arrays are, and each
    // render checks the cache's entries anew, Nv2aTexCache::begin_render.)
    // Pages only textures still read (no vertex array): copied instead
    // (copy_on_write), when it can.
    void store_parse(uint32_t pa, uint32_t size) {
        if (!threaded) return;
        const uint64_t posted = worker.posted();
        uint64_t job = posted, vjob = 0;
        auto kj = Nv2aRenderWorker::PARSED;
        const uint64_t end = std::min<uint64_t>(uint64_t(pa) + std::max(size, 1u), uint64_t(parse_reader.size()) << 12);
        if (!walk_gap) {
            job = 0;
            kj = Nv2aRenderWorker::CONSUMED;
            for (uint64_t p = pa >> 12; p << 12 < end; ++p) { job = std::max(job, parse_reader[p]); vjob = std::max(vjob, vtx_reader[p]); }
        }
        if (!job || worker.marked(job, kj) || worker.marked(posted)) return;
        if (!walk_gap && (!vjob || worker.marked(vjob, kj)) && copy_on_write(pa, end, posted)) return;
        const auto t0 = std::chrono::steady_clock::now();
        worker.wait_marked_any(job, kj, posted, Nv2aRenderWorker::PARSED);
        waited(Nv2aS0Stats::RT_STORE_VTX, t0);
    }
    // CPU thread, the store of store_parse (posted: worker.posted()): its
    // pages copied for the parses of the jobs up to `posted`
    // (Nv2aTexCache::cow), as the bytes those parses read before the store,
    // instead of the wait.  Only where every texture a job not consumed
    // noted over the pages has a snapshot by construction: within the
    // cache's sizes and reserves (charges), and no GPU work may write it
    // (as snapshot_vertex: no GPU write guard, no surface of a job that may
    // still run, no 2D engine kick).  After the copy, a page the parse has
    // meanwhile left to the GPU (no longer vertex-only: Nv2aTexCache::
    // guard_ram) takes the wait after all.  False: the wait.
    bool copy_on_write(uint32_t pa, uint64_t end, uint64_t posted) {
        if constexpr (requires { r->texcache.cow; r->guest_ram; }) {
            // (Jobs before tex_since: their textures are not known.  A kick
            // with the 2D engine's RAM writes sets walk_gap: no copies until
            // no work is left.)
            if (!cow_on() || !tex_since || !worker.marked(tex_since - 1, Nv2aRenderWorker::CONSUMED) || !r->guest_ram) return false;
            auto& tc = r->texcache;
            auto& cow = tc.cow;
            auto parsed = [&](uint64_t t) { return worker.marked(t); };
            cow.reclaim(parsed);
            std::erase_if(charges, [&](const Charge& c) { return parsed(c.tag); });
            uint32_t src = 0, dws = 0, jobs = 0;
            for (const Charge& c : charges) { src += c.src; dws += c.dws; ++jobs; }
            // (Whole pages: a copy holds its page's bytes before the first
            // store, for every texture that reads any of them.)
            const uint32_t lo = pa & ~0xFFFu, hi = uint32_t((end + 0xFFFu) & ~uint64_t(0xFFF));
            drop_consumed_tex_reads();
            for (TexRead& x : tex_reads) {
                if (worker.marked(x.job, Nv2aRenderWorker::CONSUMED)) continue;
                const auto& t = x.t;
                // (Its source range: once per texture read, not per store.)
                if (x.ram != r->ram_bytes) {
                    if (!tc.texture_source(t.fmt, t.off, t.ctl1, t.pal, t.rect, r->ram_bytes, x.lo, x.size, x.pal_lo)) return false;
                    x.ram = r->ram_bytes;
                }
                const uint32_t tlo = x.lo, tsize = x.size, pal_lo = x.pal_lo;
                uint32_t tsrc, tdws;
                const bool over = (tsize && tlo < hi && lo < tlo + tsize) || (pal_lo != ~0u && pal_lo < hi && lo < pal_lo + 1024);
                if (!over) continue;
                if (!tc.cow_sizes(t.fmt, t.off, t.ctl1, t.pal, t.rect, r->ram_bytes, tsrc, tdws) ||
                    gpu_may_write(tlo, tlo + tsize) || (pal_lo != ~0u && gpu_may_write(pal_lo, pal_lo + 1024)))
                    return false;
                auto c = std::find_if(charges.begin(), charges.end(), [&](const Charge& o) { return std::memcmp(&o.t, &t, sizeof t) == 0; });
                if (c != charges.end()) { c->tag = std::max(c->tag, posted); continue; }
                if (src + tsrc > Nv2aTexCache::RESERVE_SNAP_DW * 4 || dws + tdws > Nv2aTexCache::RESERVE_DWS ||
                    jobs + 1 > Nv2aTexCache::RESERVE_JOBS)
                    return false;
                src += tsrc; dws += tdws; ++jobs;
                charges.push_back({t, posted, tsrc, tdws});
            }
            for (uint32_t p = lo; p < hi; p += 0x1000u)
                if (parse_reader[p >> 12] && !worker.marked(parse_reader[p >> 12], Nv2aRenderWorker::CONSUMED) &&
                    !cow.take(p >> 12, posted, r->guest_ram))
                    return false;
            std::atomic_thread_fence(std::memory_order_seq_cst);
            for (uint32_t p = lo; p < hi; p += 0x1000u)
                if (!vertex_only(guard_pending_user, p)) return false;
            nv->s0.rt_store_copies.add();
            return true;
        } else {
            (void)pa; (void)end; (void)posted;
            return false;
        }
    }
    // Whether GPU work may still write [lo, hi): a GPU write guard, the
    // surfaces of the last kick, or of a job that may still run.  (CPU thread.)
    bool gpu_may_write(uint32_t lo, uint32_t hi) const {
        if (hi <= lo) return false;
        auto hits = [&](const std::vector<Nv2aKickReads::Range>& sfs) {
            for (const auto& sf : sfs)
                if (lo < sf.hi && sf.lo < hi) return true;
            return false;
        };
        if ((guarded && guarded(guard_pending_user, lo, hi - lo)) || hits(kick_reads.surfaces)) return true;
        for (const Pending& pe : pending)
            if (pe.job && !pe.taken && hits(pe.job->surfaces)) return true;
        for (const auto& rj : retired)
            if (hits(rj.second->surfaces)) return true;
        return false;
    }
    // CPU thread: until job `job_seq`'s results are final (READY, or done).
    void wait_ready(uint64_t job_seq) {
        if (!threaded || worker.marked(job_seq, Nv2aRenderWorker::READY)) return;
        const auto t0 = std::chrono::steady_clock::now();
        worker.wait_marked(job_seq, Nv2aRenderWorker::READY);
        waited(Nv2aS0Stats::RT_COMMIT, t0);
    }
    // Every job posted so far is done: the parser's state and the RAM it
    // read and wrote are those of all inputs (nothing is committed).
    void sync(Nv2aS0Stats::RtWait cause) { wait_job(worker.posted(), cause); }
    // (Any thread, the fault handler: atomics only.)
    bool jobs_pending() const { return threaded && !worker.idle(); }
    // CPU thread: the GPU work the renders left in flight is done (after
    // sync(): the jobs that left it).
    void wait_gpu(Nv2aS0Stats::RtWait cause) {
        if (!threaded || !r->gpu_pending_mt()) return;
        const auto t0 = std::chrono::steady_clock::now();
        r->wait_gpu_idle_mt();
        nv->s0.rt_waits[cause].v.fetch_add(1, std::memory_order_relaxed);
        nv->s0.rt_wait_ns[cause].v.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                 std::chrono::steady_clock::now() - t0).count()),
                                             std::memory_order_relaxed);
    }
    // CPU thread, a store after the flush (Executor::gpu_flush_timed): the
    // renders left in flight that read its pages are done, up to GPU serial
    // `serial` (~0: all of them).
    static void read_wait(void* u, uint64_t serial) {
        auto* m = static_cast<Nv2aLagModelT*>(u);
        if (serial == ~uint64_t(0)) { m->wait_gpu(Nv2aS0Stats::RT_GPU); return; }
        if (!m->threaded || m->r->gpu_done_mt.load(std::memory_order_acquire) >= serial) return;
        const auto t0 = std::chrono::steady_clock::now();
        m->r->wait_gpu_mt(serial);
        m->nv->s0.rt_waits[Nv2aS0Stats::RT_GPU].v.fetch_add(1, std::memory_order_relaxed);
        m->nv->s0.rt_wait_ns[Nv2aS0Stats::RT_GPU].v.fetch_add(
            uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()),
            std::memory_order_relaxed);
    }
    // The renderer's owned entry (Nv2aVkRenderer::owned, its pages guarded
    // Executor::GPU_OWNED) written back by the render thread: asked for
    // (wb_req) and served (wb_done, Nv2aVkRenderer::wb_served).  Any thread
    // but that one, never under the renderer lock, which the write-back
    // between jobs takes (RendererLock): either would deadlock.
    std::mutex wb_m;
    std::condition_variable wb_cv;
    uint64_t wb_req = 0, wb_done = 0;
    void write_back_owned() {
        if constexpr (requires { r->write_back_owned(); }) {
            if (!threaded || !r->owned_mt.load(std::memory_order_acquire)) return;
            if (RendererLock::held() || worker.on_worker_thread()) {
                xlog::print(xlog::Level::error, "[nv2a] a page the render thread owns accessed %s: deadlock\n",
                            RendererLock::held() ? "under the renderer lock" : "by the render thread");
                std::abort();
            }
            if (!worker.threaded()) {   // (stopped: no thread left to ask; this one writes back)
                RendererLock g(lock);
                const bool dev = Executor::tl_device_thread;
                Executor::tl_device_thread = true;
                r->write_back_owned();
                Executor::tl_device_thread = dev;
                return;
            }
            uint64_t t;
            {
                std::lock_guard<std::mutex> g(wb_m);
                t = ++wb_req;
            }
            r->wb_wanted.store(true, std::memory_order_release);
            worker.wake_service();
            std::unique_lock<std::mutex> g(wb_m);
            wb_cv.wait(g, [&] { return wb_done >= t; });
        }
    }
    // Executor::gpu_owned_writeback (any thread, the fault handler).  (An
    // owned page took a report's guard over: its count first.)
    static void owned_writeback(void* u, uint32_t) {
        auto* m = static_cast<Nv2aLagModelT*>(u);
        m->flush_reports(true);
        m->write_back_owned();
    }
    // Any thread (the fault handler): GPU serial `serial` is done, and the
    // report counts that work gives are in RAM (every lift of a guard
    // passes here first).
    static void guard_wait(void* u, uint64_t serial) {
        auto* m = static_cast<Nv2aLagModelT*>(u);
        const bool wait = m->r->gpu_done_mt.load(std::memory_order_acquire) < serial;
        const auto t0 = std::chrono::steady_clock::now();
        if (wait) m->r->wait_gpu_mt(serial);
        const bool reports = m->flush_reports(false);
        if (!wait) return;
        const auto cause = reports ? Nv2aS0Stats::RT_REPORT_PAGE : Nv2aS0Stats::RT_GUARD;
        m->nv->s0.rt_waits[cause].v.fetch_add(1, std::memory_order_relaxed);
        m->nv->s0.rt_wait_ns[cause].v.fetch_add(
            uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()),
            std::memory_order_relaxed);
    }

    // The scanner's state from the parser's control block (the CPU thread
    // owns both while the render thread is off; with it, only while no job
    // is pending).
    void sync_scanner() {
        const PfifoControlBlock* c = r->ctl();
        scan.get = get;
        scan.subr = subr;
        scan.surface = surface;
        scan.pm = c->partial_method;
        scan.pc = c->partial_count;
        scan.jmp_shadow = c->jmp_shadow;
        scan.data_shadow = c->data_shadow;
        for (int i = 0; i < 8; ++i) scan.cls[i] = c->subchan_class[i];
        scan.qhead = c->cache1_head % Nv2aStallScanner::CACHE1_DEPTH;
        scan.qcount = std::min<uint32_t>(c->cache1_count, Nv2aStallScanner::CACHE1_DEPTH);
        for (uint32_t i = 0; i < Nv2aStallScanner::CACHE1_DEPTH; ++i)
            scan.q[i] = Nv2aStallScanner::Entry{c->cache1[i * 3], c->cache1[i * 3 + 1]};
        // (The effects it follows: pusher_effects()'s sources.)
        const uint32_t* regs = static_cast<const uint32_t*>(r->state_ptr);
        for (size_t i = 0; i < std::size(MIRROR_SLOTS); ++i) scan.mirrors[i] = regs[MIRROR_SLOTS[i]];
        scan.zpass_en = regs[NV097_SET_ZPASS_PIXEL_COUNT_ENABLE_SLOT];
        scan.color_mask = regs[NV097_SET_COLOR_MASK_SLOT];
        scan.depth_test = regs[NV097_SET_DEPTH_TEST_ENABLE_SLOT];
        scan.stencil_test = regs[NV097_SET_STENCIL_TEST_ENABLE_SLOT];
        scan.begin_end = regs[NV097_SET_BEGIN_END_SLOT];
        scan.sync_combiners(regs);
        scan.ref = c->ref;
        scan.pgraph_ref = c->pgraph_ref;
        scan.ref_seen = c->ref_seen;
        scan.methods = c->stat_methods;
        scan.sem_ctx = c->semaphore_ctx;
        scan.sem_offset = c->semaphore_offset;
        // (The method registers: the parser's own copy when it has one.)
        if constexpr (requires { r->cpu_parser.host_state(); r->texcache.ram_watch; }) {
            const uint32_t* pg = r->cpu_parser.host_state() ? r->cpu_parser.host_state()
                                                             : static_cast<const uint32_t*>(r->state_ptr);
            kick_reads.init(pg + GpuBufferLayout::PGRAPH_STATE_OFFSET / 4);
            kick_reads_loaded = true;
        }
    }
    // The fetch's pages (Nv2aKickReads), watched now, on the CPU thread at
    // the kick (watch_kick_reads).
    // `snap`: the job's; the vertex spans it takes are not watched.
    void watch_kicked(Nv2aVertexArena::Snapshot* snap) {
        const auto t0 = std::chrono::steady_clock::now();
        if (snap) snapshot_vertex(*snap);
        // (The job this kick posts next: post() fetches before it posts.)
        const uint64_t job = worker.posted() + 1;
        const uint64_t n = watch_kick_reads(r, kick_reads, true, [&](uint32_t lo, uint32_t size, bool vertex) {
            note_parse_reader(lo, size, job, vertex);
        });
        // (Its textures: what a copied page's readers need, store_parse.)
        if (cow_on()) {
            if (!tex_since) tex_since = job;
            drop_consumed_tex_reads();
            for (const auto& t : kick_reads.textures) note_tex_read(job, t);
        }
        if (!n) return;
        // (A guest read there before the job's results: its GPU work first,
        // as the console's GPU would be done; Executor::guard_gpu_pending.)
        if (guard_pending)
            for (const auto& v : kick_reads.surfaces) guard_pending(guard_pending_user, v.lo, v.hi - v.lo);
        nv->s0.lag_kick_watches.add(n);
        nv->s0.lag_kick_watch_ns.add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - t0).count()));
    }
    // The kick's vertex spans (Nv2aKickReads::vertex) copied into `s`, as
    // the parse would read them: stores after the kick wait for the parse
    // when watched, so the bytes are the same.  Left watched: spans its own
    // surfaces may write, or pages with GPU write guards (earlier kicks'
    // surfaces, the 2D engine's are not noted: none after a kick with other
    // classes, until no GPU work is left), the surfaces of the kicks whose
    // jobs may still run (the render thread lifts their pending guards
    // before its own guards replace them), and what passes SNAP_CAP.
    void snapshot_vertex(Nv2aVertexArena::Snapshot& s) {
        s.clear();
        if constexpr (requires { r->arena_stats; r->ram_mirror; r->vertex_arena_on; }) {
            auto& v = kick_reads.vertex;
            if (kick_reads.other) snap_after_other = true;
            if (snap_after_other) {
                if (kick_reads.other || jobs_pending() || r->gpu_pending_mt()) return;
                snap_after_other = false;
            }
            if (!guarded || v.empty() || !r->vertex_arena_on || r->ram_mirror || !r->guest_ram) return;
            // (One span per attribute: interleaved ones overlap.  As whole
            // dwords, as the fill copies them.)
            for (auto& x : v) { x.lo &= ~3u; x.hi = uint32_t(std::min<uint64_t>((uint64_t(x.hi) + 3) & ~uint64_t(3), r->ram_bytes)); }
            std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.lo < b.lo; });
            size_t m = 0;
            for (size_t i = 1; i < v.size(); ++i) {
                if (v[i].lo <= v[m].hi) v[m].hi = std::max(v[m].hi, v[i].hi);
                else v[++m] = v[i];
            }
            v.resize(m + 1);
            auto& st = r->arena_stats;
            size_t keep = 0;
            for (const auto& x : v) {
                const uint32_t n = x.hi - x.lo;
                bool take = n && x.hi <= r->ram_bytes && !gpu_may_write(x.lo, x.hi);
                if (take && s.used + uint64_t(n) > s.data.size()) {
                    const uint64_t want = s.used + uint64_t(n), other = snap_held - s.data.size();
                    take = other + want <= SNAP_CAP;
                    if (take) {
                        const uint64_t grow = std::min(std::max(want, uint64_t(s.data.size()) * 2), SNAP_CAP - other);
                        s.data.resize(size_t(grow));
                        snap_held = other + grow;
                    }
                }
                if (!take) { v[keep++] = x; ++st.snap_left; continue; }
                std::memcpy(s.data.data() + s.used, r->guest_ram + x.lo, n);
                s.spans.push_back({x.lo, x.hi, s.used});
                s.used += n;
                st.snap_bytes += n;
            }
            v.resize(keep);
            st.snap_peak = std::max(st.snap_peak, snap_held);
        }
    }
    bool kick_watch_ready() {
        if constexpr (requires { r->texcache.ram_watch; }) return r->texcache.ram_watch.watch_gpu != nullptr;
        else return false;
    }
    void load() {
        const Nv2aState& n = *nv;
        get = n.pfifo_regs[pfifo::CACHE1_DMA_GET / 4];
        subr = n.pfifo_regs[pfifo::CACHE1_DMA_SUBROUTINE / 4];
        surface = n.pgraph_regs[pgraph_ctl::SURFACE / 4];
        trapped = n.pgraph_trap_pending;
        stall = trapped ? uint32_t(Nv2aStallScanner::TRAP) : 0u;
        if (r->state_ptr) {
            apply_dma_state_write(*nv, r->ctl());   // (after the write's barrier: no job pending)
            sync_scanner();
        }
        valid = true;
    }

    // The effects of the run the scanner just walked (stop `predicted`), as
    // far as it produces them: everything but a pusher error and the fence
    // writes other than semaphore releases (Nv2aStallScanner::sem_writes);
    // the trap the run raised included.  `scanned`: neither of those in it,
    // nor a trap it only waited behind (with the GPU time model: nor a
    // draw or a clear, Nv2aStallScanner::costed: the run then takes no GPU
    // time of its own).
    Nv2aPusherEffects scanned_effects(uint32_t predicted) const {
        Nv2aPusherEffects e;
        e.dma_get = scan.get;
        e.subroutine = scan.subr;
        e.surface = scan.surface;
        for (size_t i = 0; i < std::size(MIRROR_SLOTS); ++i) e.mirrors[i] = scan.mirrors[i] << pgraph_ctl::METHOD_MIRRORS[i].shift;
        e.ref_valid = (scan.ref_seen & 1u) != 0;
        e.ref = scan.ref;
        e.pgraph_ref_valid = (scan.ref_seen & 2u) != 0;
        e.pgraph_ref = scan.pgraph_ref;
        e.methods = scan.methods;
        pusher_fetch_effects(e, predicted, scan.qcount, scan.pm, scan.pc, scan.jmp_shadow, scan.data_shadow);
        e.trapped = scan.trap_new;
        e.trap_addr = scan.trap_addr;
        e.trap_data = scan.trap_data;
        e.trap_nsource = scan.trap_nsource;
        e.scanned = !(gpu_cost && scan.costed) && reads_watched && !scan.uncovered && (predicted != Nv2aStallScanner::TRAP || scan.trap_new) && !scan.fault;
        return e;
    }
    // The parser's effects `e` (its fence writes `fences`) are the
    // scanner's `s`?  Else the first field that differs.
    // (`sems`: the scanner's semaphore writes, which a scanned run commits;
    // `fences`: the parser's fence writes.)
    static const char* effects_differ(const Nv2aPusherEffects& s, const Nv2aPusherEffects& e,
                                      const std::vector<Nv2aStallScanner::SemWrite>& sems, const std::vector<Nv2aFenceWrite>& fences) {
        if (s.dma_get != e.dma_get) return "GET";
        if (s.subroutine != e.subroutine) return "SUBROUTINE";
        if (s.surface != e.surface) return "the flip counters";
        for (size_t i = 0; i < std::size(MIRROR_SLOTS); ++i)
            if (s.mirrors[i] != e.mirrors[i]) return "a mirrored method";
        if (s.ref_valid != e.ref_valid || (e.ref_valid && s.ref != e.ref)) return "REF";
        if (s.pgraph_ref_valid != e.pgraph_ref_valid || (e.pgraph_ref_valid && s.pgraph_ref != e.pgraph_ref)) return "the PGRAPH reference";
        if (s.methods != e.methods) return "the method count";
        if (s.cache1_count != e.cache1_count || s.cache1_held != e.cache1_held || s.pgraph_held != e.pgraph_held) return "CACHE1";
        if (s.dma_state != e.dma_state || s.dcount != e.dcount) return "the method state";
        if (s.jmp_shadow != e.jmp_shadow || s.data_shadow != e.data_shadow) return "a shadow";
        if (s.scanned && (s.trapped != e.trapped || (e.trapped && (s.trap_addr != e.trap_addr || s.trap_data != e.trap_data ||
                                                                   s.trap_nsource != e.trap_nsource)))) return "the trap";
        if (s.scanned && e.dma_error) return "a pusher error";
        if (s.scanned) {
            if (sems.size() != fences.size()) return "a fence write";
            for (size_t i = 0; i < sems.size(); ++i)
                if (fences[i].kind != Nv2aFenceWrite::PLAIN || fences[i].addr != sems[i].addr || fences[i].value != sems[i].value)
                    return "a fence write";
        }
        return nullptr;
    }
    void log_effect_mismatch(const char* what) {
        nv->s0.lag_effect_mismatch.add();
        if (mismatch_logged >= 8) return;
        ++mismatch_logged;
        xlog::print(xlog::Level::warning, "[nv2a] lag model: the stall scanner's effects differ from the parser's in %s (resynced)\n", what);
    }

    // The scanner and the parser agree on where the run stopped?
    bool agrees(uint32_t predicted) const {
        const PfifoControlBlock* c = r->ctl();
        if (predicted != c->status || scan.get != c->dma_get || scan.pc != c->partial_count ||
            scan.subr != c->subroutine || scan.surface != c->pgraph_surface || scan.qcount != c->cache1_count)
            return false;
        if (scan.pc != 0 && scan.pm != c->partial_method) return false;
        for (int i = 0; i < 8; ++i)
            if (scan.cls[i] != c->subchan_class[i]) return false;
        return true;
    }
    // The same for a job (the scanner's state as the job carries it), and
    // the trap as the CPU thread took it from the scanner's stop.
    bool job_agrees(const Job& j) const {
        const PfifoControlBlock* c = r->ctl();
        if (j.predicted != c->status || j.s_get != c->dma_get || j.s_pc != c->partial_count ||
            j.s_subr != c->subroutine || j.s_surface != c->pgraph_surface || j.s_qcount != c->cache1_count)
            return false;
        if (j.s_pc != 0 && j.s_pm != c->partial_method) return false;
        for (int i = 0; i < 8; ++i)
            if (j.s_cls[i] != c->subchan_class[i]) return false;
        return j.p.trapped == (!j.trap_fill && j.predicted == Nv2aStallScanner::TRAP);
    }

    void update_busy() {
        Nv2aState& n = *nv;
        n.lag_busy = !pending.empty();
        n.lag_get = get;
        n.lag_next_due = pending.empty() ? ~0ull : pending.front().due;
        if (n.lag_busy) n.pfifo_regs[pfifo::CACHE1_STATUS / 4] = 0;
    }

    // An input event at the current device time.
    void input(uint32_t kind) {
        Nv2aState& n = *nv;
        n.s0.lag_inputs.add();
        // (The render thread found the scanner wrong: start over from what
        // the parser committed.)
        if (threaded && rt_mismatch.load(std::memory_order_acquire)) {
            barrier();
            // (What commits took from the scanner: the parser's now.)
            Nv2aVkRenderer::PusherRegs p;
            Nv2aVkRenderer::regs_from_ctl(p, r->ctl());
            const Nv2aPusherEffects e = pusher_effects(*r, p);
            apply_mirror_effects(n, e);
            apply_fetch_effects(n, e, e.methods);
            rt_diverged = false;
            rt_mismatch.store(false, std::memory_order_release);
        }
        if (kind == Nv2aState::INPUT_INCREMENT) {
            // (The register is advanced already, Nv2aState's INCREMENT write.)
            if (valid) {
                surface = Nv2aStallScanner::increment_read(surface);
                scan.surface = Nv2aStallScanner::increment_read(scan.surface);
            }
            ++incr;
        }
        if (!valid) load();
        Nv2aS0Stats::Cause cause = Nv2aS0Stats::KICK;
        if (kind == Nv2aState::INPUT_REL_INTR || kind == Nv2aState::INPUT_REL_FIFO) {
            // A release counts once the trap is committed, its interrupt
            // acknowledged and FIFO access given back (run_gpu_pusher's gate),
            // or while the pusher waits for a context switch (asked again below).
            if (n.pgraph_trap_pending ? n.trap_holds() : !n.ctx_switch_wait) {
                update_busy();
                return;
            }
            if (n.pgraph_trap_pending) {
                n.pgraph_trap_pending = false;
                if (n.s0.stall_open == Nv2aS0Stats::STALL_TRAP) n.s0.stall_close(now());
                trapped = false;
                stall = 0;
            }
            cause = kind == Nv2aState::INPUT_REL_INTR ? Nv2aS0Stats::REL_INTR_ACK : Nv2aS0Stats::REL_FIFO_ENABLE;
        } else if (kind == Nv2aState::INPUT_INCREMENT) {
            cause = Nv2aS0Stats::REL_INCREMENT;
        }
        // Behind a trap or at a flip stall a kick only fetches on into
        // CACHE1 (until it is full: then, or with nothing new to fetch, it
        // is no run); what moves the pusher there is the release.
        const auto& regs = n.pfifo_regs;
        const uint32_t put = regs[pfifo::CACHE1_DMA_PUT / 4];
        const bool enabled = (regs[pfifo::CACHE1_DMA_PUSH / 4] & pfifo::DMA_PUSH_ENABLE) &&
                             (regs[pfifo::CACHE1_PUSH0 / 4] & 1) && !n.pusher_error() && r->state_ptr;
        const bool trap_fill = trapped && kind == Nv2aState::INPUT_KICK;
        // (CACHE1's entries: the scanner's count while the render thread
        // owns the control block; the two agree.)
        const uint32_t held = !enabled ? 0u : threaded ? scan.qcount : r->ctl()->cache1_count;
        // (A pusher error stops it until the guest clears DMA_STATE: its
        // register writes reload this state, barrier().)
        const bool fault = stall == Nv2aStallScanner::FAULT;
        const bool can_fill = put != get && held < PfifoControlBlock::CACHE1_DEPTH;
        const bool at_flip = (kind == Nv2aState::INPUT_KICK || kind == Nv2aState::INPUT_REG) && stall == Nv2aStallScanner::FLIP;
        bool can_run;
        if (trapped)
            can_run = trap_fill && enabled && !fault && can_fill;
        else
            can_run = enabled && !fault && !(at_flip && !(scan.flip_fill && can_fill)) && !(put == get && held == 0) &&
                      !n.ctx_switch_holds();   // (PGRAPH does not hold the channel: CONTEXT_SWITCH)
        if (can_run) {
            if (threaded) {
                // (A release starts draws as a kick does: the pages draws
                // read are watched again, Nv2aState::on_kick.)
                if (kind != Nv2aState::INPUT_KICK && n.on_kick) n.on_kick(n.on_kick_user);
                post(cause, trap_fill);
            } else {
                RendererLock g(lock);
                run(cause, trap_fill);
            }
        }
        update_busy();
        if (n.pfifo_regs[pfifo::CACHE1_DMA_PUT / 4] != n.pfifo_regs[pfifo::CACHE1_DMA_GET / 4])
            n.pfifo_regs[pfifo::CACHE1_STATUS / 4] = 0;   // (work queued: not idle until a commit says so)
    }

    // 1. The fetch, on the CPU thread, at this device time: the scanner's
    // walk from its state, the dwords read into `out`.  Returns the stop.
    uint32_t fetch(const Nv2aVkRenderer::PusherRegs& p, Nv2aFetchSource& out, bool trap_fill,
                   Nv2aVertexArena::Snapshot* snap = nullptr) {
        const Nv2aStallScanner::Env env = scan_env(p, r->guest_ram, r->ram_bytes);
        out.clear();
        // (The render thread parses later: the pages the fetched methods
        // read are watched now.)
        const bool note = threaded && kick_reads_loaded && env.ram && kick_watch_ready();
        if (note) {
            kick_reads.begin_walk(env.ram_mask);
            scan.reads = &kick_reads;
        }
        const uint32_t predicted = env.ram ? scan.run(env, &out, trap_fill) : uint32_t(Nv2aStallScanner::MORE);
        if (note) {
            scan.reads = nullptr;
            kick_reads.end_walk();
            watch_kicked(snap);
        }
        // Every pending job's reads watched by its own kick: then the texture
        // cache's generation watches (Executor::watch_ram_gen) need no GPU
        // flush.  Not after a kick unwatched or with methods of other
        // classes (the 2D engine's reads are not noted), until no GPU work
        // is left.
        if constexpr (requires { r->texcache.ram_watch; }) reads_watched = note;
        if (!note || kick_reads.other) walk_gap = true;
        else if (walk_gap && !jobs_pending() && !r->gpu_pending_mt()) walk_gap = false;
        if (kick_gap) kick_gap(guard_pending_user, walk_gap);
        nv->s0.lag_fetched.add(out.words.size());
        return predicted;
    }
    // 2. The puller over what was fetched; fence writes logged.  (Either
    // thread, under the renderer's lock.)
    void pull(Nv2aVkRenderer::PusherRegs& p, const Nv2aFetchSource& from, std::vector<Nv2aFenceWrite>& fences,
              bool trap_fill, bool carry_busy, RunCost& cost) {
        if (gpu_cost) {   // (the renderer starts the clock at the later of its own and the input's PTIMER)
            const PfifoControlBlock* c = r->ctl();
            cost.input_ns = uint64_t(p.ptimer_hi) << 32 | p.ptimer_lo;
            cost.l_start = std::max(cost.input_ns, uint64_t(c->ptimer_hi) << 32 | c->ptimer_lo);
            cost.b0 = cost.b1 = cost_end();
        }
        r->cpu_parser.fetch = &from;
        r->cpu_parser.fence_log = &fences;
        r->cpu_parser.flip_fill = scan.flip_fill;
        r->cpu_parser.trap_fill = trap_fill;
        // A run reaches PUT at every kick here, which the parser takes for
        // the GPU running idle (the vertex output carryover's round robin
        // starts over, fog_carryover_tests); in emulated time it is idle
        // only once the last run's effects are committed.
        r->cpu_parser.carry_busy = carry_busy;
        // (And it ends where a kick ends it, not the batch: see
        // Nv2aCpuPusher::carry_resolve_all.)
        r->cpu_parser.carry_resolve_all = true;
        fences.clear();
        // (render() stops after MAX_ITERATIONS batches: the run goes on.)
        for (int i = 0; i < 1024; ++i) {
            r->render(p);
            if (r->ctl()->status != 1 || gpu_fault::device_lost()) break;
        }
        r->cpu_parser.fetch = nullptr;
        r->cpu_parser.fence_log = nullptr;
        r->cpu_parser.flip_fill = false;
        r->cpu_parser.trap_fill = false;
        r->cpu_parser.carry_busy = false;
        r->cpu_parser.carry_resolve_all = false;
    }
    void log_mismatch(uint32_t s_get, uint32_t predicted, uint32_t s_qcount) {
        nv->s0.lag_mismatch.add();
        if (mismatch_logged >= 8) return;
        ++mismatch_logged;
        const PfifoControlBlock* c = r->ctl();
        xlog::print(xlog::Level::warning,
                    "[nv2a] lag model: the stall scanner stopped at get=0x%08X status %u cache1 %u, the parser at "
                    "get=0x%08X status %u cache1 %u (resynced)\n",
                    s_get, predicted, s_qcount, c->dma_get, c->status, c->cache1_count);
    }
    // 3. The effects, due a lag later.
    Pending& reserve() {
        Pending pe;
        pe.seq = ++seq;
        pe.input_time = now();
        pe.due = std::max(pe.input_time + lag, last_due);
        last_due = pe.due;
        pe.incr = incr;
        pending.push_back(std::move(pe));
        return pending.back();
    }

    // The render thread off: the three steps inline.
    // `trap_fill`: the pusher waits at a trap; this run only fetches on
    // into CACHE1.
    void run(Nv2aS0Stats::Cause cause, bool trap_fill) {
        Nv2aState& n = *nv;
        n.gpu_pusher = true;
        Nv2aVkRenderer::PusherRegs p = pusher_regs(n);
        p.dma_get = get;
        p.subroutine = subr;
        p.pgraph_surface = surface;
        const uint32_t predicted = fetch(p, src, trap_fill);
        const Nv2aPusherEffects s_e = scanned_effects(predicted);
        const PfifoControlBlock* c = r->ctl();
        const uint32_t get0 = p.dma_get, methods0 = c->stat_methods, batches0 = c->stat_batches;
        n.s0.runs_by_cause[cause].add();
        RunCost cost;
        pull(p, src, fence_buf, trap_fill, !pending.empty(), cost);
        cost.b1 = cost_end();
        c = r->ctl();
        s0_after_run(*r, n, p, get0, methods0, batches0);
        if (!agrees(predicted)) log_mismatch(scan.get, predicted, scan.qcount);
        else if (const char* what = effects_differ(s_e, pusher_effects(*r, p), scan.sem_writes, fence_buf)) log_effect_mismatch(what);
        get = p.dma_get;
        subr = p.subroutine;
        surface = p.pgraph_surface;
        trapped = trap_fill || p.trapped;   // (a fill raises no trap of its own)
        stall = c->status >= 2 ? c->status : 0u;
        sync_scanner();   // (the same state when they agree)
        Pending& pe = reserve();
        pe.e = pusher_effects(*r, p);
        pe.fences.swap(fence_buf);
        pe.cost = cost;
        events->post(pe.due, &Nv2aLagModelT::commit_event, this, pe.seq);
    }

    // The render thread on: step 1 here, step 2 as a job, step 3 reserved.
    void post(Nv2aS0Stats::Cause cause, bool trap_fill) {
        Nv2aState& n = *nv;
        n.gpu_pusher = true;
        reap();
        Job* j;
        if (free_jobs.empty()) {
            j = new Job;
        } else {
            j = free_jobs.back();
            free_jobs.pop_back();
        }
        j->p = pusher_regs(n);
        j->p.dma_get = get;
        j->p.subroutine = subr;
        j->p.pgraph_surface = surface;
        j->trap_fill = trap_fill;
        j->carry_busy = !pending.empty();
        j->ready = false;
        const uint32_t get0 = get;
        j->predicted = fetch(j->p, j->src, trap_fill, &j->snap);
        j->surfaces.assign(kick_reads.surfaces.begin(), kick_reads.surfaces.end());
        j->s_get = scan.get; j->s_pm = scan.pm; j->s_pc = scan.pc; j->s_subr = scan.subr;
        j->s_surface = scan.surface; j->s_qcount = scan.qcount;
        for (int i = 0; i < 8; ++i) j->s_cls[i] = scan.cls[i];
        j->s_e = scanned_effects(j->predicted);
        j->s_sems.assign(scan.sem_writes.begin(), scan.sem_writes.end());
        n.s0.runs_by_cause[cause].add();
        // The pusher's state after the run: where the scanner stopped.
        get = scan.get;
        subr = scan.subr;
        surface = scan.surface;
        trapped = trap_fill || j->predicted == Nv2aStallScanner::TRAP;
        stall = j->predicted >= 2 ? j->predicted : 0u;
        s0_run_stop(n, get != get0, j->predicted, scan.qcount);
        Pending& pe = reserve();
        pe.job = j;
        // A run that only fetched into CACHE1 (behind a trap, at a flip
        // stall): its effects are the scanner's, known now, and its commit
        // does not wait for the job.  With the GPU time model, neither
        // takes GPU time of its own: both start and end at the later of the
        // input's PTIMER and the last run's end.
        pe.cost.input_ns = pe.cost.l_start = uint64_t(j->p.ptimer_hi) << 32 | j->p.ptimer_lo;
        if (!scan.pulled && (j->predicted == Nv2aStallScanner::TRAP || j->predicted == Nv2aStallScanner::FLIP)) {
            pe.fetch_only = pe.e.fetch_only = true;
            pe.e.dma_get = scan.get;
            pe.e.subroutine = scan.subr;
            pusher_fetch_effects(pe.e, j->predicted, scan.qcount, scan.pm, scan.pc, scan.jmp_shadow, scan.data_shadow);
            pe.e.gpu_end_ns = pe.cost.input_ns;
            n.s0.rt_fetch_jobs.add();
        } else if (j->s_e.scanned) {
            // A run whose every effect the scanner produces: the same.
            pe.scanned = true;
            pe.e = j->s_e;
            pe.e.gpu_end_ns = pe.cost.input_ns;
            for (const auto& w : j->s_sems) pe.fences.push_back(Nv2aFenceWrite{w.addr, w.value, 0, Nv2aFenceWrite::PLAIN, pe.cost.input_ns});
            n.s0.rt_scan_jobs.add();
        }
        n.s0.rt_jobs.add();
        if (worker.posted() - worker.done() >= JOBS_MAX) wait_job(worker.posted() - JOBS_MAX + 1, Nv2aS0Stats::RT_QUEUE);
        pe.job_seq = worker.post(j);
        events->post(pe.due, &Nv2aLagModelT::commit_event, this, pe.seq);
    }
    // The render thread: one job.
    void run_job(Job& j) {
        RendererLock g(lock);
        if (rt_diverged) {
            j.p.dma_get = rt_get;
            j.p.subroutine = rt_subr;
            j.p.pgraph_surface = rt_surface;
        }
        const PfifoControlBlock* c = r->ctl();
        const uint32_t methods0 = c->stat_methods, batches0 = c->stat_batches;
        rt_job = &j;
        if constexpr (requires { r->arena_snap; }) r->arena_snap = &j.snap;
        // (The copies its parses read: Nv2aTexCache::cow.)
        if constexpr (requires { r->texcache.cow; }) r->texcache.cow.job = worker.done() + 1;
        pull(j.p, j.src, j.fences, j.trap_fill, j.carry_busy, j.cost);
        if constexpr (requires { r->texcache.cow; }) r->texcache.cow.job = 0;
        if constexpr (requires { r->arena_snap; }) r->arena_snap = nullptr;
        if (guard_repend) guard_repend(guard_pending_user);
        rt_job = nullptr;
        c = r->ctl();
        nv->s0.dwords.add(uint32_t(c->stat_methods - methods0));
        nv->s0.batches.add(uint32_t(c->stat_batches - batches0));
        if (!j.ready) {   // (READY: the CPU thread may read them already)
            j.e = pusher_effects(*r, j.p);
            j.cost.b1 = cost_end();
        }
        if (!rt_diverged) {
            const bool stop = job_agrees(j);
            const char* what = stop ? effects_differ(j.s_e, j.e, j.s_sems, j.fences) : nullptr;
            if (!stop) log_mismatch(j.s_get, j.predicted, j.s_qcount);
            else if (what) log_effect_mismatch(what);
            if (!stop || what) {
                rt_diverged = true;
                rt_mismatch.store(true, std::memory_order_release);
            }
        }
        // (Its walk agreed with the parse: what it noted is run once the
        // parser has run its methods and those it left queued.)
        if (rt_diverged) {
            unconsumed.clear();
        } else {
            if (unconsumed.size() >= UNCONSUMED_MAX) unconsumed.pop_front();   // (a later job's mark covers it)
            unconsumed.push_back({worker.done() + 1, j.s_e.methods + j.s_qcount});
        }
        rt_get = j.p.dma_get;
        rt_subr = j.p.subroutine;
        rt_surface = j.p.pgraph_surface;
    }
    // The render thread, inside the job's last render (ready_hook): its
    // effects and fence writes are final; the commit takes them from here on.
    void ready(const Nv2aVkRenderer::PusherRegs& p) {
        if (!rt_job || !worker.on_worker_thread()) return;
        if (guard_repend) guard_repend(guard_pending_user);
        rt_job->e = pusher_effects(*r, p);
        rt_job->cost.b1 = cost_end();
        rt_job->ready = true;
        worker.mark_running(Nv2aRenderWorker::READY);
    }
    // (CPU thread) The committed jobs done since: reused.
    void reap() {
        while (!retired.empty() && worker.done(retired.front().first)) {
            free_job(retired.front().second);
            retired.pop_front();
        }
    }
    void free_job(Job* j) {
        j->fences.clear();
        if (free_jobs.size() < 16) { free_jobs.push_back(j); return; }
        snap_held -= j->snap.data.size();
        delete j;
    }

    static void commit_event(void* u, uint64_t s) {
        auto* m = static_cast<Nv2aLagModelT*>(u);
        // (Already committed by a barrier: nothing left of it.)
        if (m->pending.empty() || m->pending.front().seq != s) return;
        if (!m->gpu_cost) { m->commit_front(false); return; }
        // The GPU time model: each run commits once the modelled GPU has
        // finished it, the runs in order (a later run's event that fired
        // meanwhile left it to this loop).
        // Its fence writes become visible one by one, each once the
        // modelled GPU has reached it; the rest of its effects at its end.
        // The times first as the parse left them, a lower bound (pixel
        // parts 0); once PTIMER has reached that, the exact ones (resolve):
        // so the counts are read at the same device time however soon the
        // host GPU returns them.
        while (!m->pending.empty() && m->pending.front().due <= m->now()) {
            Pending& pe = m->pending.front();
            m->take(pe, false);
            if (!pe.exact) {
                const uint64_t lb = (pe.fences.empty() ? pe.e.gpu_end_ns : pe.fences.front().ns) + m->start_shift(pe);
                if (lb > m->nv->ptimer_raw_ns()) {
                    pe.due = m->gpu_due(pe, lb);
                    m->update_busy();
                    m->events->post(pe.due, &Nv2aLagModelT::commit_event, m, pe.seq);
                    return;
                }
                m->resolve(pe);
            }
            m->make_fences(pe, m->nv->ptimer_raw_ns());
            const uint64_t due = m->gpu_due(pe, pe.e.gpu_end_ns);
            if (due > m->now()) {
                pe.due = pe.fences_done < pe.fences.size() ? std::min(due, m->gpu_due(pe, pe.fences[pe.fences_done].ns)) : due;
                m->update_busy();
                m->events->post(pe.due, &Nv2aLagModelT::commit_event, m, pe.seq);
                return;
            }
            m->commit_front(false);
        }
    }
    // How much later than the parse's clock run `pe` starts: at the later of
    // its input's PTIMER and the last run's end, which the pixel parts may
    // have moved past the parse's.
    uint64_t start_shift(const Pending& pe) const {
        const uint64_t start = std::max(pe.cost.input_ns, gpu_end);
        return start > pe.cost.l_start ? start - pe.cost.l_start : 0;
    }
    // Run `pe`'s exact times: its batches' pixel parts (the CPU thread
    // waits for their counts here if they are not back: host time only,
    // device time does not move) added to its fence writes and end, all
    // shifted to its start.
    void resolve(Pending& pe) {
        if (pe.exact) return;
        pe.exact = true;
        uint64_t px = 0;
        if constexpr (requires { r->cost_apply(0, 0, pe.fences); })
            if (pe.cost.b1 != pe.cost.b0) {
                const auto t0 = std::chrono::steady_clock::now();
                const bool late = !r->cost_done(pe.cost.b1);
                px = r->cost_apply(pe.cost.b0, pe.cost.b1, pe.fences);
                if (late) waited(Nv2aS0Stats::RT_COST, t0);
            }
        const uint64_t d = start_shift(pe);
        for (Nv2aFenceWrite& f : pe.fences) {
            f.ns += d;
            if (f.kind == Nv2aFenceWrite::TIME_LO) f.value = uint32_t(f.ns) & NV_PLACE(NV_PTIMER_TIME_0_NSEC);
            if (f.kind == Nv2aFenceWrite::TIME_HI) f.value = uint32_t(f.ns >> 32);
        }
        pe.e.gpu_end_ns += d + px;
    }
    // The device time the modelled GPU reaches `ns` in run `pe`: once
    // PTIMER, as the guest reads it, has reached it (its rate is the
    // guest's NUMERATOR / DENOMINATOR: the ticks to go are re-checked then).
    uint64_t gpu_due(const Pending& pe, uint64_t ns) const {
        const uint64_t pt = nv->ptimer_raw_ns();
        if (ns <= pt) return pe.due;
        return std::max(pe.due, now() + 1 + (ns - pt) * DEVICE_TICKS_PER_SECOND / 1'000'000'000u);
    }
    // Run `pe`'s fence writes up to the modelled time `ns` (all: ~0).
    // (Report list entries: their counts once their draws' GPU work is done,
    // in commit order: zpass_acc is the count since the last clear.)
    //
    // A report whose draws' GPU work is still running does not wait for it:
    // the entry is kept (lazy_reports, the entries after it too: their
    // values build on it) and its page gets a GPU write guard with that
    // work's serial, so the first access to the page, by any thread, waits
    // for the work and finds the count written (guard_wait).  Where the page
    // takes no guard, the commit waits as before.
    void make_fences(Pending& pe, uint64_t ns) {
        for (; pe.fences_done < pe.fences.size() && pe.fences[pe.fences_done].ns <= ns; ++pe.fences_done) {
            Nv2aFenceWrite& f = pe.fences[pe.fences_done];
            if constexpr (requires { r->zpass_serial(0u, 0u); })
                if (f.kind >= Nv2aFenceWrite::ZPASS_REPORT) { report_fence(f); continue; }
            if (!r->guest_ram || f.addr > r->ram_bytes - 4) continue;
            // (A report's other words, its page under the count's guard:
            // past the guard, which waits for the guest's access.)
            if (f.addr >> 12 == lazy_page && report_page_write(guard_pending_user, f.addr, lazy_page_serial, f.value)) continue;
            memcpy(r->guest_ram + f.addr, &f.value, 4);
        }
    }
    uint32_t lazy_page = ~0u;         // the page that got a report's guard last, and the guard
    uint64_t lazy_page_serial = 0;
    void report_fence(Nv2aFenceWrite& f) {
        const uint64_t own = f.q0 != f.q1 ? r->zpass_serial(f.q0, f.q1) : 0;   // (not under lazy_m: the render thread publishes it)
        std::unique_lock<std::mutex> g(lazy_m);
        flush_reports_locked();
        const uint64_t serial = std::max(own, lazy_reports.empty() ? 0 : lazy_reports.back().serial);
        const bool running = !r->gpu_done_now_mt(serial);
        const bool report = f.kind == Nv2aFenceWrite::ZPASS_REPORT;
        const bool room = lazy_reports.size() < LAZY_REPORTS_MAX;
        const int guard = running && room && report && guard_report && f.addr <= r->ram_bytes - 4
                              ? guard_report(guard_pending_user, f.addr, serial, f.addr >> 12 == lazy_page ? lazy_page_serial : 0)
                              : 0;
        if (guard) { lazy_page = f.addr >> 12; lazy_page_serial = std::max(serial, guard == 1 ? lazy_page_serial : 0); }
        if (running && room && (guard || !report)) {
            lazy_reports.push_back({f, serial});
            lazy_n.store(uint32_t(lazy_reports.size()), std::memory_order_release);
            if (report) nv->s0.rt_reports_lazy.add();
            if (guard == 2) nv->s0.rt_report_guards.add();
            return;
        }
        if (running) {
            const auto t0 = std::chrono::steady_clock::now();
            r->wait_gpu_mt(serial);
            waited(Nv2aS0Stats::RT_REPORT, t0);
        }
        flush_reports_locked();
        const bool write = resolve_report(f);
        g.unlock();   // (the write may meet a guard: guard_wait takes lazy_m)
        if (write && r->guest_ram && f.addr <= r->ram_bytes - 4) memcpy(r->guest_ram + f.addr, &f.value, 4);
    }
    // A report list entry's value, its draws' GPU work done (lazy_m held);
    // whether it writes RAM.
    bool resolve_report(Nv2aFenceWrite& f) {
        return nv2a_zpass_resolve(f, zpass_acc, [&](uint32_t q0, uint32_t q1) { return r->zpass_counts(q0, q1); });
    }
    // The kept entries whose GPU work is done, in order; whether any.
    bool flush_reports_locked() {
        const size_t n = lazy_reports.size();
        uint8_t* const ram = report_ram ? report_ram(guard_pending_user) : nullptr;   // (their pages are guarded)
        while (!lazy_reports.empty() && r->gpu_done_now_mt(lazy_reports.front().serial)) {
            Nv2aFenceWrite& f = lazy_reports.front().f;
            if (resolve_report(f) && ram && f.addr <= r->ram_bytes - 4) memcpy(ram + f.addr, &f.value, 4);
            lazy_reports.pop_front();
        }
        lazy_n.store(uint32_t(lazy_reports.size()), std::memory_order_release);
        return lazy_reports.size() != n;
    }
    // Any thread.  `all`: waits for the work of every kept entry first.
    bool flush_reports(bool all) {
        if constexpr (requires { r->zpass_serial(0u, 0u); }) {
            if (!lazy_n.load(std::memory_order_acquire)) return false;
            std::lock_guard<std::mutex> g(lazy_m);
            if (all && !lazy_reports.empty()) r->wait_gpu_mt(lazy_reports.back().serial);
            return flush_reports_locked();
        }
        return false;
    }
    struct LazyReport { Nv2aFenceWrite f; uint64_t serial; };
    static constexpr size_t LAZY_REPORTS_MAX = 1024;   // (far inside the report ring: ZpassList::RING draws)
    std::deque<LazyReport> lazy_reports;               // (lazy_m)
    std::atomic<uint32_t> lazy_n{0};
    std::mutex lazy_m;
    uint64_t zpass_acc = 0;                            // (lazy_m)
    // The job's results into `pe`, once final (a barrier: once it is done,
    // since the pusher's state is reloaded from the parser's).  The job may
    // still run on: reused once done.
    void take(Pending& pe, bool early) {
        Job* j = pe.job;
        if (!j || pe.taken) return;
        if (early) wait_job(pe.job_seq, Nv2aS0Stats::RT_BARRIER);
        else if (!pe.fetch_only && !pe.scanned) wait_ready(pe.job_seq);
        if (!pe.fetch_only && !pe.scanned) {
            pe.e = j->e;
            pe.fences.swap(j->fences);
            pe.cost = j->cost;
        }
        pe.taken = true;
        if (worker.done(pe.job_seq)) free_job(j);
        else retired.emplace_back(pe.job_seq, j);
    }
    void commit_front(bool early) {
        Nv2aState& n = *nv;
        Pending pe = std::move(pending.front());
        pending.pop_front();
        take(pe, early);
        if (gpu_cost) {
            resolve(pe);
            gpu_end = pe.e.gpu_end_ns;
        }
        // The guest's INCREMENTs since the run apply on top of the flip
        // counters it left.
        for (uint64_t k = pe.incr; k < incr; ++k) pe.e.surface = Nv2aStallScanner::increment_read(pe.e.surface);
        make_fences(pe, ~0ull);
        if (pe.fetch_only) apply_fetch_effects(n, pe.e, n.cache1_methods);
        else apply_pusher_effects(n, pe.e);
        n.s0.lag_commits.add();
        if (early) n.s0.lag_commits_early.add();
        n.s0.lag_ticks_sum.add(now() - pe.input_time);
        update_busy();
    }

    // Commit everything pending now; the pusher's state is reloaded from
    // the registers at the next input.  (The render thread: every job is
    // done first, each waited for by its commit.)  `gpu`: then the GPU
    // work the jobs left in flight too.  Without it the guest still sees
    // final results: a job is done once they are final or the RAM its GPU
    // work writes and reads is guarded (the renderer's ready_hook).  (HL2
    // pauses the pusher, DMA_PUSH, about 90 times a second; each pause
    // waited for the GPU.)  Nor is the owned render target written back
    // then: its pages stay guarded GPU_OWNED, so an access asks for the
    // write-back first (owned_writeback), and its store stays pending for
    // the next batches to continue.  (Turok - Evolution writes
    // DMA_SUBROUTINE at each of its traps, one draw apart: each write-back
    // was a render and a submission of its own, and kept the batches from
    // sharing a submission.)
    // A save's drain (PusherSync::drain_for_save), with nothing pending (a
    // save waits for that: busy): the render thread's jobs done, the owned
    // surfaces written back, the GPU idle, the occlusion reports and the GPU
    // time model's batches resolved.  Nothing commits: the guest sees what it
    // would have seen without the save.  Whether it did any work.
    bool settle_for_save() {
        if (!pending.empty()) return false;
        const bool work = (threaded && !worker.idle()) || !retired.empty() || lazy_n.load(std::memory_order_acquire) ||
                          r->gpu_pending_mt() || r->owned_mt.load(std::memory_order_acquire);
        sync(Nv2aS0Stats::RT_BARRIER);
        write_back_owned();
        reap();
        if (r->gpu_pending_mt()) r->wait_gpu_idle_mt();
        flush_reports(true);
        r->cost_harvest();
        return work;
    }
    void barrier(bool gpu = true) {
        nv->s0.lag_barriers.add();
        while (!pending.empty()) commit_front(true);
        sync(Nv2aS0Stats::RT_BARRIER);   // (committed jobs still running)
        if (gpu) write_back_owned();
        reap();
        if (gpu) wait_gpu(Nv2aS0Stats::RT_GPU);   // (deferred render ends: their GPU work too)
        valid = false;
    }
};
using Nv2aLagModel = Nv2aLagModelT<Nv2aVkRenderer>;

// Lets the emulated CPU run the GPU pusher when it reads DMA_GET
// (Nv2aState::get_for_cpu).  When the CPU runs on another thread than the
// frontend, `lock` serialises the pusher and the shared Vulkan queue: the
// frontend holds it around its own run_gpu_pusher and queue submissions.
//
// A software method trap raised by such a run (mid time slice) calls
// `end_slice`: the HLE scheduler calls device ISRs between time slices, and
// the CPU must not run on for the rest of the slice (often a whole frame of
// push buffer, written past the trapped GET) before the trap is handled, as
// the hardware's interrupt would preempt it.
struct PusherSync {
    Nv2aVkRenderer* renderer = nullptr;
    Nv2aState*      nv       = nullptr;
    std::mutex*     lock     = nullptr;
    void (*end_slice)(void* user) = nullptr;
    void*           end_slice_user = nullptr;
    // S0 counters per host-perf window, at debug level (the renderer's
    // s0_window hook): the executor's counters, and the last window's
    // reading.
    void (*exec_counters)(const void* exec, Nv2aS0Snapshot& o) = nullptr;
    const void*     exec_ptr = nullptr;
    Nv2aS0Snapshot  s0_prev;
    // The lag model (the default; XERMU_GPU_MODEL=sync: off), when installed (install_lag).
    std::unique_ptr<Nv2aLagModel> lag;

    // The lag model on the device event queue `q` of the machine whose
    // device time is `device_time`.  After install().  No-op in the sync
    // model (XERMU_GPU_MODEL=sync; no render thread then).
    void install_lag(DeviceEventQueue& q, const uint64_t* device_time) {
        if (!renderer || !nv || !Nv2aState::gpu_model_lag()) return;
        lag = std::make_unique<Nv2aLagModel>();
        // The puller is the CPU parser (step 2 above), also for Auto and
        // XERMU_PUSHER=gpu: the render thread's jobs run what the scanner
        // fetched, and the GPU parser's stops are not the scanner's in every
        // case.  (With the GPU parser, Auto's measurement included, pgraph
        // tests saved frames older than their own: Texture_render_target.)
        if (renderer->pusher_mode != Nv2aVkRenderer::PusherMode::Cpu) {
            xlog::print(xlog::Level::info, "[nv2a] lag model: push buffer parser CPU\n");
            renderer->use_cpu_pusher();
        }
        renderer->gpu_cost = Nv2aState::gpu_model_cost();
        if (renderer->gpu_cost) xlog::print(xlog::Level::info, "[nv2a] lag model: GPU time model on (XERMU_GPU_MODEL=cost)\n");
        lag->install(*renderer, *nv, q, device_time, lock, Nv2aLagModel::render_thread_from_env());
        lag->gpu_cost = renderer->gpu_cost;
        // Its commit events, in save states (a save lands where none is
        // pending, but a barrier's leave theirs queued: they find nothing).
        save_state_register_event_kind({save_section::id('N', 'V', 'L', 'G'), "NV2A lag model commit",
                                        &Nv2aLagModel::commit_event, save_state_nv2a_lag_user, nullptr, nullptr});
        if (lag->threaded) {
            // A CPU-thread store into a RAM-watched page while jobs are
            // pending waits for them, inside the fault handler (and before
            // a C helper's or the IDE's stores): Executor::gpu_flush_inline.
            // A store into a page only vertex fetches read waits for the
            // parses only (the vertex arena copies the arrays there);
            // arena off (XERMU_VK_VERTEX_ARENA=0): for the jobs, GPU work included.
            void (*flush_parse)(void*, uint32_t, uint32_t) = nullptr;
            if (renderer->vertex_arena_on)
                flush_parse = [](void* u, uint32_t pa, uint32_t size) {
                    auto* m = static_cast<Nv2aLagModel*>(u);
                    if (m->r->vertex_arena_on) m->store_parse(pa, size);
                    else m->sync(Nv2aS0Stats::RT_STORE);   // (no memory for it after all)
                };
            // Deferred render end (with the executor's RAM guard): renders
            // leave their GPU work in flight.  A store into a page it reads waits for it too (after
            // the jobs; the GPU work: the executor waits for the renders
            // that read the stored-to pages, read_wait); the pages it writes are guarded against every
            // access (Executor::guard_gpu_writes, Nv2aLagModelT::guard_wait).
            const bool defer = set_flush && set_guard;
            using Pending = bool (*)(void*);
            const Pending pending = defer ? Pending([](void* u) {
                auto* m = static_cast<Nv2aLagModel*>(u);
                return m->jobs_pending() || m->r->gpu_pending_mt();
            }) : Pending([](void* u) { return static_cast<Nv2aLagModel*>(u)->jobs_pending(); });
            if (set_flush)
                set_flush(const_cast<void*>(exec_ptr), pending,
                          [](void* u) { static_cast<Nv2aLagModel*>(u)->sync(Nv2aS0Stats::RT_STORE); },
                          flush_parse, lag.get());
            if (defer) {
                set_guard(const_cast<void*>(exec_ptr), &Nv2aLagModel::guard_wait, &Nv2aLagModel::read_wait,
                          &Nv2aLagModel::owned_writeback, lag.get());
                renderer->guard_user = const_cast<void*>(exec_ptr);
                renderer->guard_writes = guard_exec;
                renderer->note_reads = reads_exec;
                lag->guard_pending = pending_exec;
                lag->guard_pending_user = const_cast<void*>(exec_ptr);
                lag->guard_repend = repend_exec;
                lag->guarded = guarded_exec;
                lag->kick_gap = kick_gap_exec;
                lag->vertex_only = vertex_only_exec;
                lag->guard_report = report_exec;
                lag->report_ram = report_ram_exec;
                lag->report_page_write = report_write_exec;
                renderer->defer_drain = true;
            }
            xlog::print(xlog::Level::info, "[nv2a] render thread on (XERMU_VK_RENDER_THREAD=0: off)%s%s\n",
                        set_flush ? "" : "; no RAM watch: stores do not wait for it",
                        renderer->defer_drain ? "; deferred render end" : "");
        }
    }
    // A barrier (a capture): the pending effects commit now (the render
    // thread: every job is done first).
    void lag_barrier() { if (lag) lag->barrier(); }
    // The GPU model as the save-state key names it (SaveStateIdentity::
    // gpu_model): the model, its lag, the render thread.  Not the push
    // buffer parser: either one takes the state (nv2a_pgrs.hpp), and Auto
    // picks it per title and machine.
    std::string state_key() const {
        if (!renderer) return "none";
        std::string k = lag ? "lag " + std::to_string(lag->lag) + " ticks" : std::string("sync");
        if (lag && lag->threaded) k += ", render thread";
        if (renderer->gpu_cost) k += ", cost";
        return k;
    }
    // A save's drain hook (SaveDrainHook): the renderer settles without
    // committing anything early (Nv2aLagModelT::settle_for_save); whether it
    // did any work.  save_busy: why the save must wait (the capture and the
    // frontend try again at the next step while the lag model is not
    // settled), or null.
    static bool drain_for_save(void* self) {
        auto* ps = static_cast<PusherSync*>(self);
        if (!ps->renderer) return false;
        if (ps->lag) return ps->lag->settle_for_save();
        const bool work = ps->renderer->gpu_pending_mt();
        if (work) ps->renderer->wait_gpu_idle_mt();
        return work;
    }
    static constexpr const char* NOT_SETTLED = "lag model not settled";
    static const char* save_busy(void* self) {
        auto* ps = static_cast<PusherSync*>(self);
        if (!ps->renderer) return nullptr;
        if (ps->lag && !ps->lag->pending.empty()) return NOT_SETTLED;
        if (ps->lag && ps->lag->lazy_n.load(std::memory_order_acquire)) return "occlusion reports wait for the GPU";
        if (ps->renderer->gpu_pending_mt()) return "a render is in flight";
        if (ps->renderer->owned_mt.load(std::memory_order_acquire)) return "a surface is not written back to RAM";
        {
            std::lock_guard<std::mutex> g(ps->renderer->cost_m);
            if (!ps->renderer->cost_batches.empty()) return "GPU time model batches not resolved";
        }
        return nullptr;
    }
    // A save refused only because the lag model was not settled (try the
    // next step).
    static bool save_not_settled(const std::string& err) { return err.find(NOT_SETTLED) != std::string::npos; }
    // The machine's link for the PGRS section (XboxHardware::nv2a_save).
    Nv2aSaveLink save_link() {
        Nv2aSaveLink l;
        if (!renderer) return l;
        l.user = this;
        l.state_dwords = GpuBufferLayout::TOTAL_SIZE / 4;
        l.eval_dwords = Nv2aCpuPusher::EVAL_SCRATCH_DWORDS;
        l.quiesce = [](void* u) {   // (a load: the state about to be replaced; its commits do not matter)
            auto* ps = static_cast<PusherSync*>(u);
            if (ps->lag) ps->lag->barrier();
            else ps->renderer->wait_gpu_idle_mt();
        };
        l.save = [](void* u, Nv2aPgrs& p) {
            auto* ps = static_cast<PusherSync*>(u);
            ps->renderer->save_guest_state(p);
            if (Nv2aLagModel* m = ps->lag.get()) {
                p.lag_seq = m->seq;
                p.lag_last_due = m->last_due;
                p.gpu_end = m->gpu_end;
                std::lock_guard<std::mutex> g(m->lazy_m);
                p.zpass_acc = m->zpass_acc;
            }
        };
        l.load = [](void* u, const Nv2aPgrs& p) {
            auto* ps = static_cast<PusherSync*>(u);
            ps->renderer->load_guest_state(p);
            if (Nv2aLagModel* m = ps->lag.get()) {
                m->valid = false;   // (reloaded from the registers and the control block)
                m->seq = p.lag_seq;
                m->last_due = p.lag_last_due;
                m->gpu_end = p.gpu_end;
                std::lock_guard<std::mutex> g(m->lazy_m);
                m->zpass_acc = p.zpass_acc;
            }
        };
        return l;
    }
    // The render thread ends, its queued jobs done: before the renderer
    // lets go of the machine's RAM (attach_guest_ram(nullptr, 0)).
    void lag_stop() { if (lag) lag->stop_thread(); }
    // The render thread has run every input so far (no commit): before the
    // CPU thread reads or writes the parser's state.
    void lag_sync(Nv2aS0Stats::RtWait cause) { if (lag && lag->threaded) lag->sync(cause); }
    // The executor's GPU write guards (install_write_flush): the wait hook,
    // and guard_gpu_writes for the renderer.
    void (*set_guard)(void* exec, void (*wait)(void*, uint64_t), void (*read_wait)(void*, uint64_t),
                      void (*owned)(void*, uint32_t), void* user) = nullptr;
    bool (*guard_exec)(void* exec, const uint8_t* bits, uint32_t pages, uint64_t serial, uint32_t first) = nullptr;
    void (*reads_exec)(void* exec, const uint8_t* bits, uint32_t pages, uint64_t serial, uint32_t first) = nullptr;
    void (*host_read)(void* exec, uint32_t pa, uint32_t size) = nullptr;   // (Executor::prepare_host_read)
    void (*pending_exec)(void* exec, uint32_t pa, uint32_t size) = nullptr;   // (Executor::guard_gpu_pending)
    void (*repend_exec)(void* exec) = nullptr;   // (Executor::repend_gpu_kicks)
    bool (*guarded_exec)(void* exec, uint32_t pa, uint32_t size) = nullptr;   // (Executor::gpu_write_guarded, any page)
    int (*report_exec)(void* exec, uint32_t pa, uint64_t serial, uint64_t mine) = nullptr;   // (Executor::guard_gpu_page)
    bool (*report_write_exec)(void* exec, uint32_t pa, uint64_t serial, uint32_t value) = nullptr;   // (Executor::write_guarded)
    uint8_t* (*report_ram_exec)(void* exec) = nullptr;                         // (Executor::phys_open)
    void (*kick_gap_exec)(void* exec, bool on) = nullptr;                      // (Executor::kick_watch_gap)
    bool (*vertex_only_exec)(void* exec, uint32_t pa) = nullptr;               // (Executor::gpu_page_vertex_only)
    // The RAM update_display latches (the scanout's framebuffer, the
    // overlay's input), made readable before a capture latches it: guarded
    // pages wait here.
    void prepare_display() const;
    // Sets the executor's GPU flush hooks to run inline (install_write_flush).
    void (*set_flush)(void* exec, bool (*wanted)(void*), void (*flush)(void*), void (*flush_parse)(void*, uint32_t, uint32_t),
                      void* user) = nullptr;

    void install(Nv2aVkRenderer& r, Nv2aState& n, std::mutex* l = nullptr) {
        renderer = &r; nv = &n; lock = l;
        r.s0_window_user = this;
        r.s0_window = [](void* u) {
            auto* s = static_cast<PusherSync*>(u);
            if (!s->renderer || !s->nv || !xlog::enabled(xlog::Level::debug)) return;
            Nv2aS0Snapshot cur = s0_snapshot(*s->renderer, *s->nv);
            if (s->exec_counters) s->exec_counters(s->exec_ptr, cur);
            const std::string lines = cur.delta(s->s0_prev).format("[s0] window: ");
            s->s0_prev = cur;
            xlog::print(xlog::Level::debug, "%s", lines.c_str());
        };
        // PGRAPH RDI: the live vertex constants are in the renderer's state buffer.
        n.rdi_user = this;
        // (The render thread: once it has run every input so far.)
        n.rdi_const_read = [](void* u, uint32_t dw) {
            auto* s = static_cast<PusherSync*>(u);
            s->lag_sync(Nv2aS0Stats::RT_RDI);
            RendererLock g(s->lock);
            return s->renderer->vsh_const_read(dw);
        };
        n.rdi_const_write = [](void* u, uint32_t dw, uint32_t v) {
            auto* s = static_cast<PusherSync*>(u);
            s->lag_sync(Nv2aS0Stats::RT_RDI);
            RendererLock g(s->lock);
            s->renderer->vsh_const_write(dw, v);
        };
        n.pusher_sync_user = this;
        n.pusher_sync = [](void* u) {
            auto* s = static_cast<PusherSync*>(u);
            bool trapped;
            {
                RendererLock g(s->lock);
                trapped = run_gpu_pusher(*s->renderer, *s->nv);
            }
            if (trapped && s->end_slice && !s->nv->pusher_sync_in_release) s->end_slice(s->end_slice_user);
        };
    }
    // The sync model's kick watch: the pusher runs at polls and syncs, not
    // at kicks, so the CPU could rewrite a texture (or array, or surface)
    // the queued draws read before they are parsed, unwatched when no
    // earlier batch read it.  At each kick the push buffer from the last
    // walk's end (or, the pusher having moved, from GET with the parser's
    // state) to PUT is walked as the lag model's fetch walks it, through
    // traps and flip stalls (note_all), and the pages its methods read are
    // watched in full: a store there runs the pusher first (write_flush).
    Nv2aStallScanner kick_scan;
    Nv2aKickReads kick_notes;
    uint32_t kick_walk_get = ~0u;   // GET when the walk state was loaded (~0u: not loaded)
    void sync_kick_watch() {
        if constexpr (requires { renderer->texcache.ram_watch; renderer->cpu_parser.host_state(); }) {
            Nv2aVkRenderer& r = *renderer;
            if (!r.texcache.ram_watch.watch_gpu || !r.state_ptr || !r.guest_ram || !r.ram_bytes) return;
            const Nv2aVkRenderer::PusherRegs p = pusher_regs(*nv);
            if (p.dma_get != kick_walk_get) {
                const PfifoControlBlock* c = r.ctl();
                kick_scan.get = p.dma_get;
                kick_scan.subr = p.subroutine;
                kick_scan.pm = c->partial_method;
                kick_scan.pc = c->partial_count;
                for (int i = 0; i < 8; ++i) kick_scan.cls[i] = c->subchan_class[i];
                kick_scan.qcount = 0;
                kick_scan.note_all = true;
                const uint32_t* pg = r.cpu_parser.host_state() ? r.cpu_parser.host_state()
                                                                : static_cast<const uint32_t*>(r.state_ptr);
                kick_notes.init(pg + GpuBufferLayout::PGRAPH_STATE_OFFSET / 4);
                kick_walk_get = p.dma_get;
            }
            const Nv2aStallScanner::Env env = scan_env(p, r.guest_ram, r.ram_bytes);
            kick_notes.begin_walk(env.ram_mask);
            kick_scan.reads = &kick_notes;
            kick_scan.run(env, nullptr, false, uint64_t(1) << 22);
            kick_scan.reads = nullptr;
            kick_notes.end_walk();
            watch_kick_reads(&r, kick_notes, false, [](uint32_t, uint32_t, bool) {});
            if (pending_exec)   // (as Nv2aLagModelT::watch_kicked)
                for (const auto& v : kick_notes.surfaces) pending_exec(const_cast<void*>(exec_ptr), v.lo, v.hi - v.lo);
        }
    }
    // CPU stores into pages the renderer's draws read run the pending push
    // buffer first (Nv2aState::write_flush).  XERMU_GPU_WRITE_FLUSH=0: off.
    template <class Exec> void install_write_flush(Exec& e) {
        static const bool off = [] { const char* v = getenv("XERMU_GPU_WRITE_FLUSH"); return v && v[0] == '0'; }();
        if (!nv) return;
        exec_ptr = &e;
        exec_counters = [](const void* x, Nv2aS0Snapshot& o) { s0_exec_counters(*static_cast<const Exec*>(x), o); };
        set_flush = [](void* x, bool (*wanted)(void*), void (*flush)(void*), void (*flush_parse)(void*, uint32_t, uint32_t), void* user) {
            auto* ex = static_cast<Exec*>(x);
            ex->gpu_flush_wanted = wanted;
            ex->gpu_flush = flush;
            ex->gpu_flush_parse = flush_parse;
            ex->gpu_flush_user = user;
            ex->gpu_flush_inline = true;
        };
        set_guard = [](void* x, void (*wait)(void*, uint64_t), void (*read_wait)(void*, uint64_t),
                       void (*owned)(void*, uint32_t), void* user) {
            auto* ex = static_cast<Exec*>(x);
            ex->gpu_guard_user = user;
            ex->gpu_guard_wait = wait;
            ex->gpu_read_wait = read_wait;
            ex->gpu_owned_writeback = owned;
        };
        static_assert(Exec::GPU_OWNED == Nv2aVkRenderer::GUARD_OWNED);
        guard_exec = [](void* x, const uint8_t* bits, uint32_t pages, uint64_t serial, uint32_t first) {
            return static_cast<Exec*>(x)->guard_gpu_writes(bits, pages, serial, first);
        };
        reads_exec = [](void* x, const uint8_t* bits, uint32_t pages, uint64_t serial, uint32_t first) {
            static_cast<Exec*>(x)->note_gpu_reads(bits, pages, serial, first);
        };
        host_read = [](void* x, uint32_t pa, uint32_t size) { static_cast<Exec*>(x)->prepare_host_read(pa, size); };
        pending_exec = [](void* x, uint32_t pa, uint32_t size) { static_cast<Exec*>(x)->guard_gpu_pending(pa, size); };
        repend_exec = [](void* x) { static_cast<Exec*>(x)->repend_gpu_kicks(); };
        report_exec = [](void* x, uint32_t pa, uint64_t serial, uint64_t mine) { return static_cast<Exec*>(x)->guard_gpu_page(pa, serial, mine); };
        report_write_exec = [](void* x, uint32_t pa, uint64_t serial, uint32_t value) { return static_cast<Exec*>(x)->write_guarded(pa, serial, value); };
        report_ram_exec = [](void* x) { return static_cast<Exec*>(x)->phys_open; };
        kick_gap_exec = [](void* x, bool on) { static_cast<Exec*>(x)->kick_watch_gap.store(on, std::memory_order_relaxed); };
        vertex_only_exec = [](void* x, uint32_t pa) { return static_cast<const Exec*>(x)->gpu_page_vertex_only(pa); };
        guarded_exec = [](void* x, uint32_t pa, uint32_t size) {
            for (uint32_t p = pa >> 12; p <= (pa + size - 1) >> 12; ++p)
                if (static_cast<Exec*>(x)->gpu_write_guarded(p << 12)) return true;
            return false;
        };
        // XERMU_PB_STORE_STATS=1 (statistics, adds faults): the push buffer
        // store watch (Nv2aState::s0_kick, s0_pb_store).
        if (Nv2aS0Stats::store_stats_on()) {
            nv->pb_watch_user = &e;
            nv->pb_watch = [](void* u, uint32_t pa, uint32_t size) { static_cast<Exec*>(u)->watch_ram_writes(pa, size); };
            e.ram_store_probe_user = nv;
            e.ram_store_probe = Nv2aState::s0_pb_store;
        }
        if (off) return;
        e.gpu_flush_wanted = Nv2aState::write_flush_wanted;
        e.gpu_flush        = Nv2aState::write_flush;
        e.gpu_flush_user   = nv;
        nv->on_kick_user   = this;
        nv->on_kick        = [](void* u) {
            auto* s = static_cast<PusherSync*>(u);
            static_cast<Exec*>(const_cast<void*>(s->exec_ptr))->rearm_gpu_reads();
            if (!Nv2aState::gpu_model_lag()) s->sync_kick_watch();
        };
        if (renderer) renderer->watch_draw_reads = true;
    }
};

// Scanout display mode.  From the HLE AvSetDisplayMode values (D3D format
// and pitch); the height follows from the width (NTSC/HD modes).
struct DisplayMode {
    uint32_t start = 0, width = 640, height = 480, pitch = 640 * 4;
    uint32_t line_shift = 0;   // 1: field buffer, display line y shows buffer line y / 2
    bool blank = false;        // no mode programmed: no picture (black), not RAM at START
    Nv2aVkRenderer::DisplayFormat format = Nv2aVkRenderer::DisplayFormat::X8R8G8B8;
    uint32_t bpp() const { return format == Nv2aVkRenderer::DisplayFormat::X8R8G8B8 ? 4 : 2; }
};

inline DisplayMode display_mode(const Nv2aState& nv) {
    DisplayMode m;
    m.start = nv.pcrtc_regs[pcrtc::START / 4];
    switch (nv.av_format) {
    case 0x05: case 0x11:   // (LIN_)R5G6B5
        m.format = Nv2aVkRenderer::DisplayFormat::R5G6B5; break;
    case 0x03: case 0x1C:   // (LIN_)X1R5G5B5
        m.format = Nv2aVkRenderer::DisplayFormat::X1R5G5B5; break;
    default:                // (LIN_)X8R8G8B8 / A8R8G8B8
        break;
    }
    if (nv.av_pitch) {
        m.pitch = nv.av_pitch;
        m.width = nv.av_pitch / m.bpp();
        // Field rendering (D3DPRESENTFLAG_FIELD): D3D passes half the
        // field buffer's pitch (FieldRender: 1280 for 640 x 240 at 32 bits
        // in a 640 x 480 mode), so the CRTC's even lines are the buffer's
        // lines and its odd lines start half a line in (the picture shifted
        // sideways).  Interim: the field is shown with each line twice
        // (bob); the field parity is not modelled, so the two fields are
        // not woven.
        const uint32_t mode_width = av_mode_width(nv.av_mode);
        if (mode_width && uint64_t(nv.av_pitch) * 2 == uint64_t(mode_width) * m.bpp()) {
            m.pitch *= 2;
            m.width = mode_width;
            m.line_shift = 1;
        } else if (mode_width && mode_width < m.width) {
            // A pitch wider than the picture (D3D's 720-wide modes: a
            // 768-pixel pitch): the mode's width is what scans out.
            m.width = mode_width;
        }
        m.height = m.width >= 1920 ? 1080 : m.width >= 1280 ? 720 : 480;
    } else if (const uint8_t* cr = nv.crtc_cr; cr[0x28] & 3) {
        // No HLE display mode: the mode a kernel programmed into the CRTC
        // (pixel depth, pitch, display end) and the RAMDAC (16-bit format).
        if ((cr[0x28] & 3) == 2)
            m.format = nv.pramdac_regs[pramdac::GENERAL_CTRL / 4] & pramdac::GENERAL_CTRL_ALT_MODE_SEL
                           ? Nv2aVkRenderer::DisplayFormat::R5G6B5
                           : Nv2aVkRenderer::DisplayFormat::X1R5G5B5;
        const uint32_t offset = cr[0x13] | (uint32_t(cr[0x19] & 0xE0) << 3) | (uint32_t(cr[0x25] & 0x20) << 6);
        m.pitch = offset ? offset * 8 : m.width * m.bpp();
        m.width = cr[0x01] ? (cr[0x01] + 1u) * 8 : m.pitch / m.bpp();
        const uint32_t vde = cr[0x12] | (uint32_t(cr[0x07] & 0x02) << 7) | (uint32_t(cr[0x07] & 0x40) << 3) |
                             (uint32_t(cr[0x25] & 0x02) << 9);
        m.height = vde ? vde + 1 : m.width >= 1920 ? 1080 : m.width >= 1280 ? 720 : 480;
        if (offset && m.pitch < m.width * m.bpp()) {   // a field buffer (see above; interim bob)
            m.pitch *= 2;
            m.line_shift = 1;
        }
    } else {
        // Neither: nothing programmed the display yet (HLE before the title's
        // first AvSetDisplayMode, which no boot animation precedes; a guest
        // kernel before its CRTC setup), so it shows no picture.
        m.pitch = m.width * m.bpp();
        m.blank = true;
    }
    return m;
}

// The PVIDEO overlay state: the registers of the buffer in use (BUFFER
// [0] / [4]; buffer 1's registers follow buffer 0's by 4 bytes).  A
// SIZE_IN of 0xFFFFFFFF, which titles write when they set up or tear down
// the overlay, hides it (as xemu).
inline Nv2aVkRenderer::Overlay overlay_state(const Nv2aState& nv) {
    Nv2aVkRenderer::Overlay o;
    const uint32_t* p = nv.pvideo_regs;
    const uint32_t buffer = p[pvideo::BUFFER / 4];
    if (!(buffer & 0x11)) return o;
    const uint32_t b = (buffer & 1) ? 0 : 1;   // register pair index
    auto reg = [&](uint32_t r0) { return p[r0 / 4 + b]; };
    const uint32_t size_in = reg(pvideo::SIZE_IN0);
    if (size_in == 0xFFFFFFFFu) return o;
    const uint32_t fmt = reg(pvideo::FORMAT0);
    o.enabled   = true;
    o.color_key = (fmt >> 20) & 1;
    o.yuy2      = ((fmt >> 16) & 3) == 1;
    o.address   = reg(pvideo::BASE0) + reg(pvideo::OFFSET0);
    o.limit     = reg(pvideo::BASE0) + reg(pvideo::LIMIT0);
    o.pitch     = fmt & 0x1FFF;
    o.in_width  = size_in & 0x7FF;
    o.in_height = (size_in >> 16) & 0x7FF;
    o.point_in  = reg(pvideo::POINT_IN0);
    const uint32_t point_out = reg(pvideo::POINT_OUT0), size_out = reg(pvideo::SIZE_OUT0);
    o.out_x      = point_out & 0xFFF;
    o.out_y      = (point_out >> 16) & 0xFFF;
    o.out_width  = size_out & 0xFFF;
    o.out_height = (size_out >> 16) & 0xFFF;
    o.ds_dx = reg(pvideo::DS_DX0);
    o.dt_dy = reg(pvideo::DT_DY0);
    o.key   = p[pvideo::COLOR_KEY / 4];
    return o;
}

// The display state of now, latched for the next scanout
// (Nv2aVkRenderer::latch_display): with the pusher idle, once per frame.
// `copy_ram` false: the caller copies the RAM later (copy_latched_ram).
inline void update_display(Nv2aVkRenderer& r, const Nv2aState& nv, bool copy_ram = true) {
    DisplayMode m = display_mode(nv);
    r.set_display(m.start, m.width, m.height, m.pitch, m.format, m.line_shift, m.blank);
    r.set_overlay(overlay_state(nv));
    r.set_gamma(nv.dac_palette, nv.dac_palette_written);
    r.latch_display(copy_ram);   // the picture of now, whatever the pusher does next
}

inline void PusherSync::prepare_display() const {
    if (!host_read || !nv || !renderer || !renderer->ram_bytes) return;
    const uint32_t ram = renderer->ram_bytes;
    auto read = [&](uint32_t pa, uint64_t n) {   // (RAM addresses wrap, as latch_display copies)
        pa &= ram - 1;
        n = std::min<uint64_t>(n, ram);
        const uint32_t first = uint32_t(std::min<uint64_t>(n, ram - pa));
        host_read(const_cast<void*>(exec_ptr), pa, first);
        if (first < n) host_read(const_cast<void*>(exec_ptr), 0, uint32_t(n - first));
    };
    const DisplayMode m = display_mode(*nv);
    if (!m.blank) read(m.start, uint64_t(m.pitch) * ((m.height + (1u << m.line_shift) - 1) >> m.line_shift));
    const Nv2aVkRenderer::Overlay o = overlay_state(*nv);
    if (o.enabled) read(o.address, uint64_t(o.pitch) * o.in_height);
}

} // namespace systems::xbox
