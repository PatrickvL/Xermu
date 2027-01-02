#pragma once
// ---------------------------------------------------------------------------
// nv2a_cpu_pusher.hpp — the NV2A push buffer parser on a CPU thread.
//
// The GPU parser's source, src/gpu/shaders/pushbuf_parse.glsl (with the
// parts of nv2a_common.glsl, nv2a_vsh.glsl and nv2a_fetch.glsl it uses),
// compiled as C++ (see the .cpp): one dispatch() writes exactly the state
// buffer and RAM dwords that one vkCmdDispatch of the parser with
// PARSE_LANES = 1 writes.  Method logic changes go into that one source.
// ---------------------------------------------------------------------------

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "nv2a_vertex_arena.hpp"

namespace systems::inline microsoft::xbox {

struct Nv2aFetchSource;   // nv2a_fetch.hpp

// A guest RAM write of a fence (semaphore release, notifier, report) the
// parser logged instead of making (Nv2aCpuPusher::fence_log), with the
// modelled GPU clock there (the GPU time model: the write becomes visible
// once PTIMER reaches it) and the draws of its batch before it (whose
// counted pixels nv2a_cost_apply adds to its time at the commit, and to a
// timestamp's value).
struct Nv2aFenceWrite {
    // ZPASS_*: the report list (Nv2aCpuPusher::ZpassList), resolved at the
    // commit (nv2a_zpass_resolve): the draws [q0, q1) of the report ring
    // add their counts to the running count since the last clear; a
    // report's value is `value` (the CTL_ZPASS_COUNT it read) plus that
    // count, a clear zeroes it, a fold only adds (no RAM write for either).
    enum Kind : uint32_t { PLAIN, TIME_LO, TIME_HI, ZPASS_REPORT, ZPASS_CLEAR, ZPASS_FOLD };
    uint32_t addr, value;
    uint32_t draw = 0;
    Kind     kind = PLAIN;
    uint64_t ns = 0;
    uint32_t q0 = 0, q1 = 0;
};

// A report list entry's value, the list entries in order: `acc` the
// running count since the last clear, `sum(q0, q1)` the counts of draws
// [q0, q1) (once their GPU work is done).  Returns whether `f` writes RAM.
template <class Sum>
bool nv2a_zpass_resolve(Nv2aFenceWrite& f, uint64_t& acc, Sum&& sum) {
    if (f.kind < Nv2aFenceWrite::ZPASS_REPORT) return true;
    if (f.q1 != f.q0) acc += sum(f.q0, f.q1);
    if (f.kind == Nv2aFenceWrite::ZPASS_CLEAR) acc = 0;
    if (f.kind != Nv2aFenceWrite::ZPASS_REPORT) return false;
    f.value += uint32_t(acc);
    f.kind = Nv2aFenceWrite::PLAIN;   // (resolved)
    f.q0 = f.q1 = 0;
    return true;
}

// The GPU time model's pixel part of one batch (GPU_COST_COUNTS): its
// draws' counted pixels priced once its GPU work is done (`serial`), read
// from its state slot's extension records before the slot is reused.
struct Nv2aCostBatch {
    uint64_t serial = 0;
    uint32_t slot = 0, draws = 0;
    size_t   fence0 = 0, fence1 = 0;   // the fence writes it logged, in its run's log
    bool     done = false;
    std::vector<uint64_t> prefix;      // per draw, the batch's pixel time before it; [draws]: all of it
};

// A run's batches [b, e) (in order, priced) added to the modelled times of
// the run's fence writes `log`: each write is later by the pixel time of
// the draws before it.  Returns the run's pixel time.
template <class It> uint64_t nv2a_cost_apply(It b, It e, std::vector<Nv2aFenceWrite>& log) {
    uint64_t sum = 0;
    size_t i = 0;
    for (; b != e; ++b) {
        for (; i < b->fence0 && i < log.size(); ++i) log[i].ns += sum;
        for (; i < b->fence1 && i < log.size(); ++i) log[i].ns += sum + b->prefix[std::min(log[i].draw, b->draws)];
        sum += b->prefix[b->draws];
    }
    for (; i < log.size(); ++i) log[i].ns += sum;
    return sum;
}

struct Nv2aCpuPusher {
    // One parser dispatch, as one vkCmdDispatch of pushbuf_parse.comp with
    // PARSE_LANES = 1.  `state`: the renderer's state buffer (dword-addressed
    // as gpu.data[] in the shader, GpuBufferLayout::TOTAL_SIZE bytes); `ram`:
    // the RAM the parser reads, `ram_bytes` (a power of two) long, as
    // CTL_RAM_SIZE says; `ram_copy` (optional): a second RAM image of the
    // same size that every RAM write also goes to (the renderer's copy mode:
    // `ram` is the mirror the GPU passes read and write, `ram_copy` guest
    // RAM); `frame_id`: the push constant (the parser does not read it).
    void dispatch(uint32_t* state, uint8_t* ram, uint32_t ram_bytes, uint32_t frame_id, uint8_t* ram_copy = nullptr);

    // The shared source's nv_unorm_to_float (nv2a_common.glsl), as this
    // C++ build of it computes it (test_nv2a_unorm).
    static float unorm_to_float(uint32_t v, uint32_t n);
    // The shared source's raster modes of anti-aliased surfaces
    // (nv2a_common.glsl MSAA_*, msaa_*): the renderer's sample locations
    // and pipeline choice, test_nv2a_msaa.
    static constexpr uint32_t MSAA_CC2 = 1, MSAA_SO4 = 2, MSAA_CC2_STD = 3;
    static void msaa_position(uint32_t mode, uint32_t i, float& x, float& y);
    static uint32_t msaa_raster_mode(uint32_t surface_format, uint32_t prim, uint32_t front_polygon_mode, uint32_t modes);
    static uint32_t msaa_nv2a_mask(uint32_t mode, uint32_t vk_mask);
    static void msaa_offset(uint32_t mode, float qx, float qy, float& x, float& y);
    static void msaa_texel(uint32_t gx, uint32_t gy, uint32_t i, uint32_t ax, uint32_t ay, uint32_t scale,
                           uint32_t& tx, uint32_t& ty);
    // The shared source's mark_dirty (pushbuf_parse.glsl) on a state
    // buffer (its control block's dirty list; test_nv2a_texcache_dirty).
    static void mark_dirty(uint32_t* state, uint32_t start, uint32_t size);
    // The constant tables' buffer (nv2a_tables.glsl, binding 12): fills
    // `d` (CONST_TABLE_DWORDS dwords) with the shared source's tables.
    static constexpr uint32_t CONST_TABLE_DWORDS = 1712;
    static void fill_const_tables(uint32_t* d);

    // The parser reads only a host-memory copy of the state buffer (mapped
    // GPU memory can be uncached or write-combined for CPU reads: ~130 ns per
    // 64-byte line on Intel ANV vs ~6 ns from the heap) and writes every
    // change to both.  Before each dispatch it refreshes the copy from
    // `state` in the ranges below: the dwords the parser reads that others
    // write between dispatches (the renderer's CPU -> GPU control fields, the
    // GPU's occlusion count).  Set by the renderer before the first dispatch;
    // invalidate() after anything else writes the state buffer (power-on), so
    // that the next dispatch copies all of it.  XERMU_PUSHER_SHADOW_CHECK=1
    // compares the copy with the whole state buffer before each dispatch
    // (after the refresh) and reports dwords that differ.
    struct Range { uint32_t first, count; };
    static constexpr int MAX_REFRESH = 8;
    Range refresh[MAX_REFRESH] = {};
    int refresh_n = 0;
    uint32_t state_dwords = 0;
    void invalidate() { shadow_valid = false; }
    // The host copy (the state buffer as the last dispatch left it), or
    // null before the first dispatch.
    const uint32_t* host_state() const { return shadow_valid ? shadow.data() : nullptr; }

    static constexpr uint32_t EVAL_SCRATCH_DWORDS = 512;   // (eval_scratch, below)

    // The lag model (XERMU_GPU_MODEL=lag, nv2a_vk_frame.hpp), for the next
    // dispatches; all off (null / false) otherwise, and the parser reads and
    // writes RAM as it always did:
    //   - fetch: the push buffer dwords as the CPU thread fetched them at
    //     the input event (nv2a_fetch.hpp); a read outside them goes to RAM;
    //   - fence_log: the fence RAM writes (pushbuf_parse.glsl fence_write32:
    //     semaphore releases, notifiers, reports) are logged here, for the
    //     commit to make at its due time, instead of being made now;
    //   - flip_fill: at a flip stall, fetch on into CACHE1 as at a trap
    //     (the scanner's Nv2aStallScanner::flip_fill);
    //   - trap_fill: the pusher waits at a trap (not released): a kick only
    //     fetches on into CACHE1, up to its depth;
    //   - carry_busy: the GPU has not run idle since the last dispatch in
    //     emulated time (its effects are not committed yet), though that
    //     dispatch reached PUT: the vertex output carryover's round robin
    //     goes on (the parser's CARRY_IDLE is dropped);
    //   - carry_resolve_all: the dispatch ends at a kick, not where the
    //     batch would: the carried vertex outputs are resolved whenever a
    //     draw of it wrote them, not only when a draw reads them (or at a
    //     program upload), since the next dispatch starts afresh.
    const Nv2aFetchSource* fetch = nullptr;
    std::vector<Nv2aFenceWrite>* fence_log = nullptr;
    bool flip_fill = false;
    bool trap_fill = false;
    bool carry_busy = false;
    bool carry_resolve_all = false;
    // The report list (with fence_log; the renderer turns it on once the
    // CPU parser is chosen, with state slots): a draw counting ZPASS pixels
    // counts them in its own record (EXT_ZPASS_PASSED, its place in the
    // report ring EXT_ZPASS_SEQ = seq++); a report or a clear does not end
    // the batch after such draws (up to MAX_EVENTS a batch) but logs a
    // ZPASS_* fence entry for the draws [mark, seq), resolved at the commit
    // once their GPU work is done.  FOLD_DRAWS draws without a report or a
    // clear log a fold, so that the ring (RING entries) holds every draw not
    // yet resolved.
    struct ZpassList {
        static constexpr uint32_t RING = 1u << 16, FOLD_DRAWS = 1u << 12, MAX_EVENTS = 64;
        bool on = false;
        uint32_t seq = 0, mark = 0;
    };
    ZpassList zq;

    // 2D copies and SRCCOPY blits a row at a time where that gives the pixel
    // loop's bytes (off: the loop always; test_nv2a_m2mf compares the two).
    bool row_copies = true;
    // A draw with the record registers of the draw before it copies that
    // draw's records (off: every draw builds its own; a test compares the
    // two).
    bool record_reuse = true;
    uint32_t records_reused = 0;   // the draws that did, over all dispatches
    // A texture's RAM extent from its format (pushbuf_parse.glsl
    // tex_extent(); the renderer's XERMU_TEX_EXTENT, default on).  Off: the
    // old bound, which counts a swizzled texture's stale linear rectangle.
    bool tex_extent_by_format = true;
    // A program upload does not end the batch while it has program versions
    // left (pushbuf_parse.glsl batch_end_reason(); the renderer's
    // XERMU_PROGRAM_SAME, default on).  Off: every upload word ends it.
    bool program_same = true;

    // State slots (the renderer's XERMU_VK_STATE_SLOTS, nv2a_state_slots.hpp):
    // with track_writes(true) every state buffer dword a dispatch writes marks
    // its block of BLOCK_DWORDS in `written` (one bit per block), which the
    // renderer takes after the dispatch.  Off: `written` is empty and no
    // write marks anything.
    static constexpr uint32_t BLOCK_SHIFT = 7;
    static constexpr uint32_t BLOCK_DWORDS = 1u << BLOCK_SHIFT;   // 512 bytes
    std::vector<uint64_t> written;
    void track_writes(bool on) {
        written.assign(on ? (std::size_t(state_dwords) + BLOCK_DWORDS * 64 - 1) / (BLOCK_DWORDS * 64) : 0, 0);
    }
    // RAM hazards while GPU work queued earlier still runs (state slots):
    // while `active`, a RAM read of a page set in `pages` (one bit per 4 KB
    // page: the RAM that work writes) and a RAM write to a page set in
    // `read_pages` (the RAM it reads or writes) first call drain(user,
    // write), which waits for that work and clears `active`.  Inactive: one
    // predictable branch per RAM access.
    struct RamHazard {
        bool active = false;
        const uint8_t* pages = nullptr;
        const uint8_t* read_pages = nullptr;
        void (*drain)(void* user, bool write) = nullptr;
        void* user = nullptr;
    };
    RamHazard hazard;
    // The vertex spans of the dispatch's kick as they were at the kick, or
    // null (Nv2aLagModelT::snapshot_vertex): those spans are not watched, so
    // the parser's own vertex reads (the carryovers) take their bytes from
    // here, as the draws do, and the rest from RAM.
    const Nv2aVertexArena::Snapshot* vertex_snap = nullptr;
    // A write to the state buffer outside the parser that must also reach the
    // host copy (state slots sync blocks from it): dwords [dw, dw + n) of
    // `state` (nothing before the first dispatch, which copies all of it).
    void poke(const uint32_t* state, uint32_t dw, uint32_t n) {
        if (shadow_valid && std::size_t(dw) + n <= shadow.size())
            for (uint32_t i = 0; i < n; ++i) shadow[dw + i] = state[dw + i];
    }

    // Save states (nv2a_pgrs.hpp): the evaluator's scratch, out and in.
    void save_eval(std::vector<uint32_t>& out) const { out.assign(eval_scratch, eval_scratch + EVAL_SCRATCH_DWORDS); }
    void load_eval(const std::vector<uint32_t>& in) {
        for (uint32_t i = 0; i < EVAL_SCRATCH_DWORDS; ++i) eval_scratch[i] = i < in.size() ? in[i] : 0u;
    }

private:
    std::vector<uint32_t> shadow;
    // The evaluator's coefficients and row buffers (pushbuf_parse.glsl
    // EV_*): written and read by the CPU parser only, so kept out of the
    // state buffer (whose writes also go to mapped GPU memory).
    uint32_t eval_scratch[EVAL_SCRATCH_DWORDS] = {};
    bool shadow_valid = false;
};

} // namespace systems::xbox
