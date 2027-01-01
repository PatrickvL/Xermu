// S0 counters of the NV2A render-thread design (perf record
// render-thread-design-2026-12-09, section 5.1): why and how often the GPU
// pusher runs, what a kick carries, how the pusher stalls, and what the
// renderer does per guest frame.  Counters only: nothing here is read back
// to decide anything, so they change no behaviour.  Printed with the
// capture tool's summary and, at debug level, per host-perf window.
//
// The push buffer store watch (XERMU_PB_STORE_STATS=1, off by default) is
// the one part that acts: it write-protects the pages of the kicked push
// buffer at each kick (Executor::watch_ram_writes), so it adds faults (and
// a store there may run a GPU write flush first, as a store into a page
// draws read does).  Never on in timing runs.
#pragma once

#include "core/s0_counter.hpp"
#include "gpu/nv2a_wait_stats.hpp"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace systems::inline microsoft::xbox {

struct Nv2aS0Stats {
    // Pusher runs, by the hook that asked for them.
    enum Cause : uint32_t {
        GET_WRAP,            // DMA_GET read while PUT < GET (get_for_cpu)
        POLL_CACHE1_STATUS,  // idle polls (sync_for_idle_poll), per register
        POLL_RUNOUT_STATUS,
        POLL_DMA_PUSH,
        POLL_PGRAPH_STATUS,
        HALT,                // a guest kernel's HLT (sync_for_halt)
        REL_INTR_ACK,        // stall releases (resume_fifo): PGRAPH INTR acknowledged,
        REL_FIFO_ENABLE,     //   PGRAPH FIFO access enabled,
        REL_INCREMENT,       //   INCREMENT READ_3D
        HLE_YIELD,           // the HLE scheduler's yield while GET != PUT
        HLE_MMFREE,          // HLE MmFreeContiguousMemory (an idle-poll style sync)
        WRITE_FLUSH,         // a store into a page queued draws read
        STEP,                // the capture tool's per-step run
        UI_FRAME,            // the frontend's per-frame run
        KICK,                // the lag model: a DMA_PUT write (XERMU_GPU_MODEL=lag)
        POLL_RDI,
        POLL_DMA_GET,        // a guest read of DMA_GET with unread push buffer            // a PGRAPH RDI constant access / context read-in
        CAUSE_N
    };
    static const char* cause_name(uint32_t c) {
        static const char* const n[CAUSE_N] = {"get-wrap", "poll-cache1", "poll-runout", "poll-dma-push",
                                               "poll-pgraph", "halt", "rel-intr", "rel-fifo", "rel-incr",
                                               "hle-yield", "hle-mmfree", "write-flush", "step", "ui-frame",
                                               "kick", "poll-rdi", "poll-dma-get"};
        return c < CAUSE_N ? n[c] : "?";
    }
    S0Counter runs_by_cause[CAUSE_N];
    // Hook calls that did not run the pusher: the same (PUT, GET) pair as
    // the last run of that hook, or PUT == GET (get-wrap: PUT >= GET).
    S0Counter norun_same_pair[CAUSE_N];
    S0Counter norun_put_eq_get[CAUSE_N];

    // Kicks (DMA_PUT writes, PFIFO and user area): bytes = the PUT delta,
    // as a histogram by power of two (bucket k: delta < 2^k, k = 0 for 0);
    // kicks with PUT moving backwards are counted apart.
    static constexpr uint32_t HIST_N = 33;
    S0Counter kicks, kicks_backwards, kick_bytes;
    S0Counter kick_hist[HIST_N];
    uint32_t last_put = 0;
    void kick(uint32_t put) {
        kicks.add();
        if (put < last_put) kicks_backwards.add();
        else {
            const uint32_t d = put - last_put;
            uint32_t k = 0;
            while (k < 32 && (d >> k) != 0) ++k;
            kick_hist[k].add();
            kick_bytes.add(d);
        }
        last_put = put;
    }

    // Pusher runs that rendered (run_gpu_pusher called render()), those
    // that moved GET, the method dwords and batches they processed.
    S0Counter runs, runs_moved, dwords, batches;

    // Stalls (the run ended trapped, in a flip stall, at a DMA fault): the
    // CACHE1 entries held at the stall (sum, max), and the device ticks from
    // the stall to its release (trap: the run that finds it acknowledged;
    // otherwise the next run that moves GET or ends unstalled).
    enum StallKind : uint32_t { STALL_TRAP, STALL_FLIP, STALL_DMA_FAULT, STALL_N };
    S0Counter stalls[STALL_N];
    S0Counter cache1_held_sum, cache1_held_max;
    S0Counter stall_ticks_sum, stall_ticks_max, stalls_released;
    int32_t  stall_open = -1;   // kind, -1: none
    uint64_t stall_t0 = 0;
    void stall_close(uint64_t now) {
        if (stall_open < 0) return;
        const uint64_t d = now >= stall_t0 ? now - stall_t0 : 0;
        stall_ticks_sum.add(d);
        stall_ticks_max.max(d);
        stalls_released.add();
        stall_open = -1;
    }

    // Flip stall releases the guest gave (INCREMENT READ_3D): guest frames.
    S0Counter flips;

    // The lag model (XERMU_GPU_MODEL=lag, nv2a_vk_frame.hpp Nv2aLagModel):
    // input events (kicks, the three stall releases), effect batches
    // committed at their due time and early (at a barrier), barriers, the
    // runs where the stall scanner and the parser disagreed on the stop
    // (nv2a_fetch.hpp), the dwords the CPU thread fetched, and how far
    // effects lagged their input (device ticks, sum).
    S0Counter lag_inputs, lag_commits, lag_commits_early, lag_barriers, lag_mismatch, lag_fetched, lag_ticks_sum;
    S0Counter lag_effect_mismatch;   // a job's effects differed from the scanner's (the stop agreed)
    S0Counter lag_kick_watches, lag_kick_watch_ns;   // RAM ranges watched at the fetch (Nv2aKickReads), time

    // The render thread (XERMU_VK_RENDER_THREAD=1, Nv2aLagModel): jobs
    // posted, and the CPU thread's waits for it by cause (only waits for a
    // job not done yet when the wait started), with the time waited.
    enum RtWait : uint32_t {
        RT_COMMIT,    // an effect batch is due and its job is not done
        RT_BARRIER,   // a barrier: a guest write of the pusher's registers, a capture
        RT_STORE,     // a CPU-thread store into a RAM-watched page while jobs are pending
        RT_RDI,       // a PGRAPH RDI access (the parser's vertex constants)
        RT_STORE_VTX, // a store into a page only vertex fetches read: its parse (the vertex arena)
        RT_GPU,       // GPU work a render left running (deferred render end): a store, barrier or RDI write
        RT_GUARD,     // the same: an access (any thread) to a page that work writes (Executor::guard_gpu_writes)
        RT_REPORT,    // a commit: the GPU work of the report list draws its reports count (nv2a_zpass_resolve)
        RT_REPORT_PAGE,   // an access (any thread) to a report's page that waited for that work and wrote the count
        RT_QUEUE,     // an input with the most jobs outstanding (Nv2aLagModelT::JOBS_MAX)
        RT_COST,      // a commit (the GPU time model): the pixel counts of its run's draws (Nv2aLagModelT::resolve)
        RT_N
    };
    static const char* rt_wait_name(uint32_t c) {
        static const char* const n[RT_N] = {"commit", "barrier", "store", "rdi", "store-vtx", "gpu", "guard", "report", "report-page", "queue", "cost-counts"};
        return c < RT_N ? n[c] : "?";
    }
    S0Counter rt_jobs, rt_fetch_jobs, rt_scan_jobs, rt_waits[RT_N], rt_wait_ns[RT_N];
    // The time the render thread spent in its jobs, and when it started
    // (steady clock, ns; 0: no thread): its busy share tells whether fewer
    // CPU waits for it can gain anything.
    S0Counter rt_busy_ns;
    uint64_t  rt_start_ns = 0;
    // Reports whose count was left to their page's first access (the page
    // guarded until then), and the times a page got that guard anew (each
    // one after an access lifted the last).
    S0Counter rt_reports_lazy, rt_report_guards;
    // Stores that copied the pages they wrote for the parses still to come
    // instead of waiting for them (Nv2aLagModelT::copy_on_write).
    S0Counter rt_store_copies;

    // The push buffer store watch (XERMU_PB_STORE_STATS=1).  The pusher's
    // state after its last run: the address of the oldest CACHE1 entry not
    // executed (committed GET; GET, the fetch position, when none is held),
    // the entries held, and whether it is stalled;
    // guest stores into the watched pages, by where they land.
    static bool store_stats_on() {
        static const bool on = [] { const char* v = getenv("XERMU_PB_STORE_STATS"); return v && v[0] == '1'; }();
        return on;
    }
    enum StoreClass : uint32_t {
        PB_FETCHED,          // [committed GET, fetch position): fetched, not executed
        PB_UNFETCHED,        // [fetch position, PUT), pusher not stalled
        PB_STALLED_NEAR,     // [fetch position, PUT) behind a stalled pusher, within 128 entries
        PB_STALLED_FAR,      //   and beyond
        PB_OUTSIDE,          // a watched push buffer page, outside [committed GET, PUT)
        STORE_N
    };
    S0Counter pb_stores[STORE_N];
    S0Counter pb_arms;
    std::atomic<uint32_t> pb_base{0}, pb_committed{0}, pb_held{0}, pb_stalled{0};
};

// One reading of every S0 counter (Nv2aS0Stats, the renderer's, the parser's
// control block fields and the executor's RAM watch counters), so that a
// window can print its own counts (cur - prev).  All uint64_t.
struct Nv2aS0Snapshot {
    uint64_t runs_by_cause[Nv2aS0Stats::CAUSE_N] = {};
    uint64_t norun_same_pair[Nv2aS0Stats::CAUSE_N] = {};
    uint64_t norun_put_eq_get[Nv2aS0Stats::CAUSE_N] = {};
    uint64_t kicks = 0, kicks_backwards = 0, kick_bytes = 0;
    uint64_t kick_hist[Nv2aS0Stats::HIST_N] = {};
    uint64_t runs = 0, runs_moved = 0, dwords = 0, batches = 0;
    uint64_t jumps = 0, calls = 0, returns = 0;
    uint64_t stalls[Nv2aS0Stats::STALL_N] = {};
    uint64_t cache1_held_sum = 0, cache1_held_max = 0, stall_ticks_sum = 0, stall_ticks_max = 0, stalls_released = 0;
    uint64_t reports = 0, reports_zpass = 0, report_draws = 0;
    uint64_t write_flushes = 0, watch_fault_flush = 0, watch_fault_gpu_read = 0, watch_fault_other = 0;
    uint64_t run_lifts = 0, mprotect_calls = 0;
    uint64_t renders = 0, renders_work = 0, submits = 0, fence_waits = 0, frames = 0, flips = 0;
    uint64_t pb_arms = 0;
    uint64_t pb_stores[Nv2aS0Stats::STORE_N] = {};
    uint64_t lag_inputs = 0, lag_commits = 0, lag_commits_early = 0, lag_barriers = 0, lag_mismatch = 0, lag_effect_mismatch = 0;
    uint64_t lag_fetched = 0, lag_ticks_sum = 0, lag_kick_watches = 0, lag_kick_watch_ns = 0;
    uint64_t rt_jobs = 0, rt_fetch_jobs = 0, rt_scan_jobs = 0, rt_waits[Nv2aS0Stats::RT_N] = {}, rt_wait_ns[Nv2aS0Stats::RT_N] = {};
    uint64_t rt_reports_lazy = 0, rt_report_guards = 0, rt_store_copies = 0;
    uint64_t rt_busy_ns = 0, rt_alive_ns = 0;
    uint64_t waits[NW_N] = {}, wait_ns[NW_N] = {};
    uint64_t submit_kind[NS_N] = {}, submit_gpu_ns[NS_N] = {};
    uint64_t batch_end[NB_N] = {}, batch_end_raster[NB_N] = {};

    // cur - prev, field by field (the maxima are kept as they are).
    Nv2aS0Snapshot delta(const Nv2aS0Snapshot& prev) const {
        constexpr size_t K = sizeof(Nv2aS0Snapshot) / sizeof(uint64_t);
        static_assert(sizeof(Nv2aS0Snapshot) == K * sizeof(uint64_t), "all uint64_t");
        uint64_t a[K], b[K];
        memcpy(a, this, sizeof a);
        memcpy(b, &prev, sizeof b);
        for (size_t i = 0; i < K; ++i) a[i] -= b[i];
        Nv2aS0Snapshot d;
        memcpy(&d, a, sizeof a);
        d.cache1_held_max = cache1_held_max;
        d.stall_ticks_max = stall_ticks_max;
        return d;
    }

    // The counters as lines, each starting with `prefix`.
    std::string format(const char* prefix) const {
        std::string out;
        char buf[512];
        auto line = [&](const std::string& s) { out += prefix; out += s; out += '\n'; };
        auto ratio = [](uint64_t a, uint64_t b) { return b ? double(a) / double(b) : 0.0; };
        {
            std::string s = "pusher runs by cause:";
            uint64_t total = 0;
            for (uint32_t c = 0; c < Nv2aS0Stats::CAUSE_N; ++c) {
                total += runs_by_cause[c];
                if (!runs_by_cause[c]) continue;
                snprintf(buf, sizeof buf, " %s %llu", Nv2aS0Stats::cause_name(c), (unsigned long long)runs_by_cause[c]);
                s += buf;
            }
            snprintf(buf, sizeof buf, " (total %llu); hook calls without a run:", (unsigned long long)total);
            s += buf;
            for (uint32_t c = 0; c < Nv2aS0Stats::CAUSE_N; ++c) {
                if (!norun_same_pair[c] && !norun_put_eq_get[c]) continue;
                snprintf(buf, sizeof buf, " %s same-pair %llu put==get %llu", Nv2aS0Stats::cause_name(c),
                         (unsigned long long)norun_same_pair[c], (unsigned long long)norun_put_eq_get[c]);
                s += buf;
            }
            line(s);
        }
        {
            snprintf(buf, sizeof buf, "kicks %llu (PUT backwards %llu), bytes %llu (%.0f per forward kick); bytes < 2^k:",
                     (unsigned long long)kicks, (unsigned long long)kicks_backwards, (unsigned long long)kick_bytes,
                     ratio(kick_bytes, kicks - kicks_backwards));
            std::string s = buf;
            for (uint32_t k = 0; k < Nv2aS0Stats::HIST_N; ++k) {
                if (!kick_hist[k]) continue;
                snprintf(buf, sizeof buf, " %u:%llu", k, (unsigned long long)kick_hist[k]);
                s += buf;
            }
            line(s);
        }
        snprintf(buf, sizeof buf,
                 "runs %llu (GET moved %llu), dwords %llu (%.0f per run), batches %llu (%.2f per run, %.2f per kick); "
                 "JUMP %llu CALL %llu RETURN %llu",
                 (unsigned long long)runs, (unsigned long long)runs_moved, (unsigned long long)dwords,
                 ratio(dwords, runs), (unsigned long long)batches, ratio(batches, runs), ratio(batches, kicks),
                 (unsigned long long)jumps, (unsigned long long)calls, (unsigned long long)returns);
        line(buf);
        {
            const uint64_t n = stalls[0] + stalls[1] + stalls[2];
            snprintf(buf, sizeof buf,
                     "stalls: trap %llu flip %llu dma-fault %llu; CACHE1 held %.1f avg %llu max; released %llu after "
                     "%.0f device ticks avg, %llu max",
                     (unsigned long long)stalls[0], (unsigned long long)stalls[1], (unsigned long long)stalls[2],
                     ratio(cache1_held_sum, n), (unsigned long long)cache1_held_max,
                     (unsigned long long)stalls_released, ratio(stall_ticks_sum, stalls_released),
                     (unsigned long long)stall_ticks_max);
            line(buf);
        }
        snprintf(buf, sizeof buf, "GET_REPORT %llu (ZPASS counting on %llu), draws per report %.1f",
                 (unsigned long long)reports, (unsigned long long)reports_zpass, ratio(report_draws, reports));
        line(buf);
        snprintf(buf, sizeof buf,
                 "write flushes %llu; watch faults: flush %llu gpu-read %llu other %llu; run lifts %llu; mprotect calls %llu",
                 (unsigned long long)write_flushes, (unsigned long long)watch_fault_flush,
                 (unsigned long long)watch_fault_gpu_read, (unsigned long long)watch_fault_other,
                 (unsigned long long)run_lifts, (unsigned long long)mprotect_calls);
        line(buf);
        snprintf(buf, sizeof buf,
                 "render() calls %llu (with work %llu), submissions %llu, fence waits %llu; frames %llu, flips %llu; "
                 "per flip: renders %.1f submissions %.1f fence waits %.1f",
                 (unsigned long long)renders, (unsigned long long)renders_work, (unsigned long long)submits,
                 (unsigned long long)fence_waits, (unsigned long long)frames, (unsigned long long)flips,
                 ratio(renders_work, flips), ratio(submits, flips), ratio(fence_waits, flips));
        line(buf);
        {
            const double fl = flips ? double(flips) : 1.0;
            uint64_t n = 0, ns = 0;
            for (uint32_t k = 0; k < NW_N; ++k) { n += waits[k]; ns += wait_ns[k]; }
            snprintf(buf, sizeof buf, "GPU waits %llu (%.2f per flip, %.1f ms waited) by cause:", (unsigned long long)n,
                     double(n) / fl, double(ns) * 1e-6);
            std::string s = buf;
            for (uint32_t k = 0; k < NW_N; ++k) {
                if (!waits[k]) continue;
                snprintf(buf, sizeof buf, " %s %llu (%.2f, %.1f ms)", nv2a_wait_cause_name(k),
                         (unsigned long long)waits[k], double(waits[k]) / fl, double(wait_ns[k]) * 1e-6);
                s += buf;
            }
            line(s);
            n = ns = 0;
            for (uint32_t k = 0; k < NS_N; ++k) { n += submit_kind[k]; ns += submit_gpu_ns[k]; }
            snprintf(buf, sizeof buf, "submissions %llu (%.2f per flip, GPU %.1f ms timed) by kind:", (unsigned long long)n,
                     double(n) / fl, double(ns) * 1e-6);
            s = buf;
            for (uint32_t k = 0; k < NS_N; ++k) {
                if (!submit_kind[k]) continue;
                snprintf(buf, sizeof buf, " %s %llu (%.2f, GPU %.1f ms)", nv2a_submit_kind_name(k),
                         (unsigned long long)submit_kind[k], double(submit_kind[k]) / fl, double(submit_gpu_ns[k]) * 1e-6);
                s += buf;
            }
            line(s);
            n = 0;
            uint64_t nr = 0;
            for (uint32_t k = 0; k < NB_N; ++k) { n += batch_end[k]; nr += batch_end_raster[k]; }
            snprintf(buf, sizeof buf, "parses %llu (%.2f per flip; with raster work %llu, %.2f) by end:",
                     (unsigned long long)n, double(n) / fl, (unsigned long long)nr, double(nr) / fl);
            s = buf;
            for (uint32_t k = 0; k < NB_N; ++k) {
                if (!batch_end[k]) continue;
                snprintf(buf, sizeof buf, " %s %llu/%llu", nv2a_batch_end_name(k), (unsigned long long)batch_end[k],
                         (unsigned long long)batch_end_raster[k]);
                s += buf;
            }
            line(s);
        }
        if (lag_inputs) {
            snprintf(buf, sizeof buf,
                     "lag model: inputs %llu, commits %llu (early at a barrier %llu, %.0f device ticks after the "
                     "input avg), barriers %llu; scanner/parser stop mismatches %llu, effect mismatches %llu; fetched dwords %llu",
                     (unsigned long long)lag_inputs, (unsigned long long)lag_commits,
                     (unsigned long long)lag_commits_early, ratio(lag_ticks_sum, lag_commits),
                     (unsigned long long)lag_barriers, (unsigned long long)lag_mismatch,
                     (unsigned long long)lag_effect_mismatch,
                     (unsigned long long)lag_fetched);
            line(buf);
            if (lag_kick_watches) {
                snprintf(buf, sizeof buf, "lag model: RAM ranges watched at the fetch %llu (%.1f ms)",
                         (unsigned long long)lag_kick_watches, double(lag_kick_watch_ns) * 1e-6);
                line(buf);
            }
        }
        if (rt_jobs) {
            const double fl = flips ? double(flips) : 1.0;
            uint64_t n = 0, ns = 0;
            for (uint32_t k = 0; k < Nv2aS0Stats::RT_N; ++k) { n += rt_waits[k]; ns += rt_wait_ns[k]; }
            snprintf(buf, sizeof buf, "render thread: jobs %llu (CACHE1 fetch only %llu, effects from the scanner %llu); CPU waits for it %llu (%.2f per flip, %.1f ms waited) by cause:",
                     (unsigned long long)rt_jobs, (unsigned long long)rt_fetch_jobs, (unsigned long long)rt_scan_jobs, (unsigned long long)n, double(n) / fl, double(ns) * 1e-6);
            std::string s = buf;
            if (rt_alive_ns) {
                snprintf(buf, sizeof buf, "render thread: busy %.0f%% (%.1f of %.1f ms in its jobs)",
                         100.0 * double(rt_busy_ns) / double(rt_alive_ns), double(rt_busy_ns) * 1e-6, double(rt_alive_ns) * 1e-6);
                line(buf);
            }
            for (uint32_t k = 0; k < Nv2aS0Stats::RT_N; ++k) {
                if (!rt_waits[k]) continue;
                snprintf(buf, sizeof buf, " %s %llu (%.2f, %.1f ms)", Nv2aS0Stats::rt_wait_name(k),
                         (unsigned long long)rt_waits[k], double(rt_waits[k]) / fl, double(rt_wait_ns[k]) * 1e-6);
                s += buf;
            }
            if (rt_store_copies) {
                snprintf(buf, sizeof buf, "; stores copied instead %llu", (unsigned long long)rt_store_copies);
                s += buf;
            }
            if (rt_reports_lazy) {
                snprintf(buf, sizeof buf, "; reports left to their page's first access %llu, page guards set %llu",
                         (unsigned long long)rt_reports_lazy, (unsigned long long)rt_report_guards);
                s += buf;
            }
            line(s);
        }
        if (Nv2aS0Stats::store_stats_on()) {
            snprintf(buf, sizeof buf,
                     "push buffer stores (XERMU_PB_STORE_STATS): armed %llu; fetched-unexecuted %llu, kicked-unfetched "
                     "%llu, behind a stall within 128 entries %llu, beyond %llu, outside %llu",
                     (unsigned long long)pb_arms, (unsigned long long)pb_stores[0], (unsigned long long)pb_stores[1],
                     (unsigned long long)pb_stores[2], (unsigned long long)pb_stores[3],
                     (unsigned long long)pb_stores[4]);
            line(buf);
        }
        return out;
    }
};

} // namespace systems::xbox
