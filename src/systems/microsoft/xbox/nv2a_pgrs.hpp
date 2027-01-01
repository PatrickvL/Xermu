#pragma once
// nv2a_pgrs.hpp — PGRAPH's and the pusher's guest state for save states
// (the PGRS section, doc/design/save-states.md): what the renderer keeps of
// the guest's GPU state outside Nv2aState, in a form either push buffer
// parser (the CPU one, Nv2aCpuPusher, or the GPU one) fills and takes.
//
// A save happens only with the lag model settled (no run pending: nothing
// of the pusher ahead of the registers, the stall scanner reloadable from
// them) and the GPU idle, so what is left is the parser's state buffer
// outside its batch-local areas (PGRAPH's method state, the control block's
// GPU-side fields: CACHE1, the carryovers, the 2D objects, the evaluator's
// registers; the vertex program and constants), the evaluator's coefficient
// scratch, and a few counters of the lag model's.  The renderer's host
// objects (images, pipelines, the texture cache, the surface pool, the
// vertex arena) are rebuilt from guest RAM after a load.
#include <cstdint>
#include <vector>

namespace systems::inline microsoft::xbox {

struct Nv2aPgrs {
    // The state buffer (GpuBufferLayout::TOTAL_SIZE / 4 dwords) as the last
    // run left it, its batch-local areas zero (STATE_LOCAL_AREAS: each run
    // starts them anew).
    std::vector<uint32_t> state;
    // The evaluator's coefficients and rows (Nv2aCpuPusher's eval_scratch:
    // a patch left open across runs).
    std::vector<uint32_t> eval;
    // The occlusion report list's position (Nv2aCpuPusher::ZpassList).
    uint32_t zq_seq = 0, zq_mark = 0;
    // The lag model's (zero without it): its run sequence number (the commit
    // events' argument), the GPU time model's clock at the last run's end,
    // the occlusion count since the last report clear, and the last run's
    // due time (the next run's is not earlier; after a barrier's early
    // commits it can be in the future).
    uint64_t lag_seq = 0, gpu_end = 0, zpass_acc = 0, lag_last_due = 0;
};
template<class Ar> void state(Ar& ar, Nv2aPgrs& p) {
    ar(p.state, p.eval, p.zq_seq, p.zq_mark, p.lag_seq, p.gpu_end, p.zpass_acc, p.lag_last_due);
}

// The machine's link to its renderer for the PGRS section (set where the
// renderer and PusherSync are installed; none: the machine has no renderer,
// and its section says so).  save: fills `p` (the host settled: the drain
// ran); load: takes `p` after every section is loaded (quiesce ran first)
// and rebuilds the renderer's host state; state_dwords: the
// state buffer's size, a load's check.
struct Nv2aSaveLink {
    void* user = nullptr;
    // A load, once its file passed every check, before it changes anything:
    // the renderer's work in flight for the state being replaced ends (the
    // lag model's barrier: its jobs done, surfaces written back, the GPU idle).
    void (*quiesce)(void* user) = nullptr;
    void (*save)(void* user, Nv2aPgrs& p) = nullptr;
    void (*load)(void* user, const Nv2aPgrs& p) = nullptr;
    uint32_t state_dwords = 0, eval_dwords = 0;
};

} // namespace systems::xbox
