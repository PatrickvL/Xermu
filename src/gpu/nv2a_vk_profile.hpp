// ---------------------------------------------------------------------------
// nv2a_vk_profile.hpp — opt-in GPU profiling for the NV2A Vulkan renderer.
//
// XERMU_GPU_PROFILE=<seconds> (any value > 0; non-numeric = 2) turns it on.
// Every pusher iteration then writes a timestamp before and after each of
// its passes (parse, surface clear, load, texture decode, vertex
// pre-transform, draw, store), and the draw pass is wrapped in a
// pipeline-statistics query (vertex invocations, clipped primitives,
// fragment invocations) when the device supports them.  Work recorded
// outside an iteration's marks is timed as a span (span()): a postponed
// store flushed before an iteration counts as store, its save copies as
// save.  The CPU side of render() — guest-RAM sync, submit + wait, dirty write-back —
// is timed too, and each submission's GPU time from its first command to
// its last: submit-wait beyond that is submission latency or another
// process's GPU work (timings then are not valid).  One summary line is
// logged (xlog trace) per window, and a total at shutdown.  Off (the
// default), every hook is a single test of a null handle.
// ---------------------------------------------------------------------------
#pragma once

#include <volk.h>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include "cpu/log.hpp"

namespace systems::inline microsoft::xbox {

struct Nv2aVkProfiler {
    // GPU phases of one pusher iteration, in recording order (PARSE..STORE:
    // MARKS timestamps per iteration), then SAVE, timed by spans only.
    enum Phase : uint32_t { PARSE, CLEAR, LOAD, DECODE, VXF, DRAW, STORE, SAVE, PHASES };
    static constexpr uint32_t MARKS = STORE + 2;
    // CPU phases of render().
    enum CpuPhase : uint32_t { RAM_SYNC, SUBMIT_WAIT, WRITE_BACK, CPU_PARSE, CPU_PHASES };

    static const char* phase_name(uint32_t p) {
        static const char* n[PHASES] = { "parse", "clear", "load", "decode", "vxf", "draw", "store", "save" };
        return n[p];
    }
    static const char* cpu_name(uint32_t p) {
        static const char* n[CPU_PHASES] = { "ram-sync", "submit-wait", "write-back", "cpu-parse" };
        return n[p];
    }

    // Reporting window in seconds, or 0 when profiling is off.
    static double requested_interval() {
        static const double v = [] {
            const char* e = getenv("XERMU_GPU_PROFILE");
            if (!e || !*e || (e[0] == '0' && e[1] == 0)) return 0.0;
            double s = atof(e);
            return s > 0.0 ? s : 2.0;
        }();
        return v;
    }
    static bool requested() { return requested_interval() > 0.0; }

    // prepare_device() turns on pipelineStatisticsQuery when profiling and
    // records it here, since init() cannot read back a device's features.
    static bool& stats_feature_enabled() { static bool b = false; return b; }

    bool init(VkDevice dev, VkPhysicalDevice phys, uint32_t family, uint32_t iterations) {
        if (!requested()) return false;
        device = dev;
        iters = iterations;
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(phys, &props);
        uint32_t nq = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, nullptr);
        VkQueueFamilyProperties qf[16];
        nq = nq > 16 ? 16 : nq;
        vkGetPhysicalDeviceQueueFamilyProperties(phys, &nq, qf);
        uint32_t valid_bits = family < nq ? qf[family].timestampValidBits : 0;
        if (!valid_bits || !props.limits.timestampComputeAndGraphics) {
            xlog::print(xlog::Level::warning, "[gpu-profile] no timestamp support on this queue; profiling off\n");
            return false;
        }
        ns_per_tick = props.limits.timestampPeriod;
        tick_mask = valid_bits >= 64 ? ~0ull : (1ull << valid_bits) - 1;

        VkQueryPoolCreateInfo qi = {};
        qi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = queries();
        // One set of pools per submission slot (submissions in flight, see
        // Nv2aVkRenderer::SUBMIT_SLOTS).
        for (uint32_t k = 0; k < SLOTS; ++k)
            if (vkCreateQueryPool(device, &qi, nullptr, &ts_pools[k]) != VK_SUCCESS) {
                for (uint32_t j = 0; j < k; ++j) vkDestroyQueryPool(device, ts_pools[j], nullptr);
                for (VkQueryPool& q : ts_pools) q = VK_NULL_HANDLE;
                ts_pool = VK_NULL_HANDLE;
                return false;
            }
        if (stats_feature_enabled()) {
            qi.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS;
            qi.queryCount = iters;
            qi.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT |
                                    VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT |
                                    VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT;
            bool ok = true;
            for (uint32_t k = 0; k < SLOTS; ++k)
                if (vkCreateQueryPool(device, &qi, nullptr, &stats_pools[k]) != VK_SUCCESS) {
                    stats_pools[k] = VK_NULL_HANDLE;
                    ok = false;
                }
            if (!ok)
                for (VkQueryPool& q : stats_pools)
                    if (q) { vkDestroyQueryPool(device, q, nullptr); q = VK_NULL_HANDLE; }
        }
        ts_pool = ts_pools[0];
        stats_pool = stats_pools[0];
        xlog::print(xlog::Level::trace, "[gpu-profile] on: %s, timestamp %.2f ns/tick, %u bits, pipeline stats %s, "
                                        "window %.1f s\n", props.deviceName, ns_per_tick, valid_bits,
                    stats_pool ? "on" : "off", requested_interval());
        window_start = start = clock::now();
        return true;
    }

    void destroy() {
        if (!ts_pool) return;
        Totals t = total;
        t.add(window);   // the open window
        report("total", t, std::chrono::duration<double>(clock::now() - start).count(), xlog::Level::info);
        for (VkQueryPool& q : ts_pools) if (q) { vkDestroyQueryPool(device, q, nullptr); q = VK_NULL_HANDLE; }
        for (VkQueryPool& q : stats_pools) if (q) { vkDestroyQueryPool(device, q, nullptr); q = VK_NULL_HANDLE; }
        ts_pool = stats_pool = VK_NULL_HANDLE;
    }

    bool on() const { return ts_pool != VK_NULL_HANDLE; }

    // --- Recording (cmd is outside a render pass for all of these) ---
    // (`n` iterations in this submission, at most those given to init();
    // `slot` = its submission slot: the queries of a slot still in flight
    // stay untouched)
    void begin_submit(VkCommandBuffer cmd, uint32_t n, uint32_t slot = 0) {
        if (!on()) return;
        slot %= SLOTS;
        ts_pool = ts_pools[slot];
        stats_pool = stats_pools[slot];
        submit_iters = slot_iters[slot] = n < iters ? n : iters;
        slot_pre[slot] = false;
        cur_slot = slot;
        slot_spans[slot] = 0;
        vkCmdResetQueryPool(cmd, ts_pool, 0, queries());
        if (stats_pool) vkCmdResetQueryPool(cmd, stats_pool, 0, iters);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, ts_pool, iters * MARKS);
    }
    // The iterations a submission wrote, when begin_submit() could not tell.
    void set_iters(uint32_t slot, uint32_t n) { if (on()) slot_iters[slot % SLOTS] = n < iters ? n : iters; }
    // Around vertex pre-transform passes recorded ahead of the submission's
    // iterations (end = 0 before them, 1 after): their time counts as VXF.
    void mark_pre(VkCommandBuffer cmd, uint32_t end) {
        if (!on()) return;
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ts_pool, iters * MARKS + 2 + end);
        slot_pre[cur_slot] = true;
    }
    // Around `record`, work outside the iterations' marks (follows a full
    // barrier and ends with one): its time counts as phase `p`.
    template <class F> void span(VkCommandBuffer cmd, Phase p, F&& record) {
        const uint32_t k = on() ? slot_spans[cur_slot] : MAX_SPANS;
        if (k >= MAX_SPANS) { record(); return; }
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ts_pool, span_query(k));
        record();
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ts_pool, span_query(k) + 1);
        span_phase[cur_slot][k] = uint8_t(p);
        slot_spans[cur_slot] = k + 1;
    }
    // After the submission's last command.
    void end_commands(VkCommandBuffer cmd) {
        if (!on()) return;
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ts_pool, iters * MARKS + 1);
    }
    // Timestamp `point` (0 = before PARSE, p + 1 = after phase p) of
    // iteration `i`; each follows a full barrier, so it times the phase.
    void mark(VkCommandBuffer cmd, uint32_t i, uint32_t point) {
        if (!on()) return;
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, ts_pool, i * MARKS + point);
    }
    void begin_draw_stats(VkCommandBuffer cmd, uint32_t i) {
        if (stats_pool) vkCmdBeginQuery(cmd, stats_pool, i, 0);
    }
    void end_draw_stats(VkCommandBuffer cmd, uint32_t i) {
        if (stats_pool) vkCmdEndQuery(cmd, stats_pool, i);
    }

    // --- After the submission's fence: fold its queries in ---
    void end_submit(uint32_t slot = 0) {
        if (!on()) return;
        slot %= SLOTS;
        const VkQueryPool tsp = ts_pools[slot], stp = stats_pools[slot];
        const uint32_t iters = slot_iters[slot];   // the queries written
        const uint32_t n = iters * MARKS;
        uint64_t ts[256];
        if (n > 256) return;
        if (n && vkGetQueryPoolResults(device, tsp, 0, n, sizeof ts, ts, sizeof(uint64_t),
                                       VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) != VK_SUCCESS)
            return;
        for (uint32_t i = 0; i < iters; ++i)
            for (uint32_t p = 0; p + 1 < MARKS; ++p) {
                const double ns = ticks_ns(ts[i * MARKS + p], ts[i * MARKS + p + 1]);
                window.gpu_ns[p] += ns;
                if (p == PARSE && ns > window.max_parse_ns) window.max_parse_ns = ns;
            }
        const uint32_t spans = slot_spans[slot];
        if (spans && vkGetQueryPoolResults(device, tsp, span_query(0), 2 * spans, sizeof ts, ts, sizeof(uint64_t),
                                           VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS)
            for (uint32_t k = 0; k < spans; ++k) window.gpu_ns[span_phase[slot][k]] += ticks_ns(ts[2 * k], ts[2 * k + 1]);
        window.iterations += iters;
        window.submits += 1;
        uint64_t pre[2];
        if (slot_pre[slot] &&
            vkGetQueryPoolResults(device, tsp, this->iters * MARKS + 2, 2, sizeof pre, pre, sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS)
            window.gpu_ns[VXF] += ticks_ns(pre[0], pre[1]);
        uint64_t span[2];
        if (vkGetQueryPoolResults(device, tsp, this->iters * MARKS, 2, sizeof span, span, sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS)
        {
            const double ns = ticks_ns(span[0], span[1]);
            window.span_ns += ns;
            if (ns > window.max_span_ns) window.max_span_ns = ns;
        }
        if (stp) {
            uint64_t st[64 * 3];
            if (iters && iters <= 64 &&
                vkGetQueryPoolResults(device, stp, 0, iters, sizeof st, st, 3 * sizeof(uint64_t),
                                      VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS)
                for (uint32_t i = 0; i < iters; ++i) {   // results in bit order
                    window.vs += st[i * 3 + 0];
                    window.prims += st[i * 3 + 1];
                    window.fs += st[i * 3 + 2];
                }
        }
    }

    // --- CPU side ---
    using clock = std::chrono::steady_clock;
    clock::time_point now() const { return on() ? clock::now() : clock::time_point(); }
    void add_cpu(CpuPhase p, clock::time_point since) {
        if (on()) window.cpu_ns[p] += std::chrono::duration<double, std::nano>(clock::now() - since).count();
    }
    // Around one render(): `methods` is the number of methods it parsed.
    // Renders of at most SMALL_METHODS methods (a title polling the GPU,
    // a fence or two) are also summed apart: their fixed cost.
    static constexpr uint32_t SMALL_METHODS = 16;
    void begin_render() {
        if (!on()) return;
        at_render = window;
    }
    void end_render(uint32_t methods = SMALL_METHODS + 1) {
        if (!on()) return;
        if (methods <= SMALL_METHODS) {
            window.small_renders += 1;
            for (uint32_t p = 0; p < PHASES; ++p) window.small_gpu_ns[p] += window.gpu_ns[p] - at_render.gpu_ns[p];
            window.small_span_ns += window.span_ns - at_render.span_ns;
            for (uint32_t p = 0; p < CPU_PHASES; ++p) window.small_cpu_ns += window.cpu_ns[p] - at_render.cpu_ns[p];
            window.small_submits += window.submits - at_render.submits;
        }
        window.renders += 1;
        double secs = std::chrono::duration<double>(clock::now() - window_start).count();
        if (secs < requested_interval()) return;
        report("window", window, secs);
        total.add(window);
        window = {};
        window_start = clock::now();
    }

private:
    // Per submission slot: iterations * MARKS marks, the submission's first
    // and last command, mark_pre()'s two, then two per span (a flushed
    // store and save copies per batch, at most).
    static constexpr uint32_t MAX_SPANS = 32;
    uint32_t queries() const { return iters * MARKS + 4 + 2 * MAX_SPANS; }
    uint32_t span_query(uint32_t k) const { return iters * MARKS + 4 + 2 * k; }
    double ticks_ns(uint64_t a, uint64_t b) const { return double((b - a) & tick_mask) * ns_per_tick; }

    struct Totals {
        double gpu_ns[PHASES] = {};
        double cpu_ns[CPU_PHASES] = {};
        double span_ns = 0;
        double max_span_ns = 0, max_parse_ns = 0;   // the longest submission / parser dispatch
        double small_gpu_ns[PHASES] = {}, small_span_ns = 0, small_cpu_ns = 0;
        uint64_t small_renders = 0, small_submits = 0;
        uint64_t renders = 0, submits = 0, iterations = 0, vs = 0, prims = 0, fs = 0;
        void add(const Totals& o) {
            for (uint32_t p = 0; p < PHASES; ++p) gpu_ns[p] += o.gpu_ns[p];
            for (uint32_t p = 0; p < CPU_PHASES; ++p) cpu_ns[p] += o.cpu_ns[p];
            span_ns += o.span_ns;
            if (o.max_span_ns > max_span_ns) max_span_ns = o.max_span_ns;
            if (o.max_parse_ns > max_parse_ns) max_parse_ns = o.max_parse_ns;
            for (uint32_t p = 0; p < PHASES; ++p) small_gpu_ns[p] += o.small_gpu_ns[p];
            small_span_ns += o.small_span_ns; small_cpu_ns += o.small_cpu_ns;
            small_renders += o.small_renders; small_submits += o.small_submits;
            renders += o.renders; submits += o.submits; iterations += o.iterations;
            vs += o.vs; prims += o.prims; fs += o.fs;
        }
    };

    void report(const char* what, const Totals& t, double secs, xlog::Level level = xlog::Level::trace) {
        double gpu = 0;
        for (double v : t.gpu_ns) gpu += v;
        // One line, built first and logged once.
        std::string line;
        char part[160];
        auto add = [&](const char* fmt, auto... args) {
            snprintf(part, sizeof part, fmt, args...);
            line += part;
        };
        add("[gpu-profile] %s %.2fs: %llu renders %llu submits %llu iters | GPU ms",
            what, secs, (unsigned long long)t.renders, (unsigned long long)t.submits,
            (unsigned long long)t.iterations);
        for (uint32_t p = 0; p < PHASES; ++p) add(" %s %.2f", phase_name(p), t.gpu_ns[p] * 1e-6);
        add(" = %.2f (%.0f%% busy)", gpu * 1e-6, secs > 0 ? gpu * 1e-7 / secs : 0.0);
        // The submissions' own GPU time, first command to last, and the
        // rest of the fence waits: submission latency, or another process's
        // GPU work (then the phase times above include some of it too).
        add(" | submissions %.2f, other %.2f", t.span_ns * 1e-6, (t.cpu_ns[SUBMIT_WAIT] - t.span_ns) * 1e-6);
        // The longest submission and parser dispatch (drivers reset the GPU
        // when one submission runs too long: Windows' TDR, ~2 s).
        add(" | longest submission %.2f, parse %.2f", t.max_span_ns * 1e-6, t.max_parse_ns * 1e-6);
        if (stats_pool)
            add(" | vs %.3fM prims %.3fM fs %.3fM (draw %.2f ns/frag)",
                t.vs * 1e-6, t.prims * 1e-6, t.fs * 1e-6, t.fs ? t.gpu_ns[DRAW] / double(t.fs) : 0.0);
        line += " | CPU ms";
        for (uint32_t p = 0; p < CPU_PHASES; ++p) add(" %s %.2f", cpu_name(p), t.cpu_ns[p] * 1e-6);
        if (t.small_renders) {
            const double n = double(t.small_renders);
            add(" | small renders (<= %u methods) %llu, %llu submits, ms per render: GPU", SMALL_METHODS,
                (unsigned long long)t.small_renders, (unsigned long long)t.small_submits);
            for (uint32_t p = 0; p < PHASES; ++p) add(" %s %.3f", phase_name(p), t.small_gpu_ns[p] * 1e-6 / n);
            add(", span %.3f, CPU %.3f", t.small_span_ns * 1e-6 / n, t.small_cpu_ns * 1e-6 / n);
        }
        xlog::print(level, "%s\n", line.c_str());
    }

    VkDevice    device     = VK_NULL_HANDLE;
public:
    static constexpr uint32_t SLOTS = 24;
private:
    VkQueryPool ts_pools[SLOTS]    = {};
    VkQueryPool stats_pools[SLOTS] = {};
    VkQueryPool ts_pool    = VK_NULL_HANDLE;   // the recording slot's (begin_submit)
    VkQueryPool stats_pool = VK_NULL_HANDLE;
    uint32_t    iters      = 0;
    uint32_t    submit_iters = 0;
    uint32_t    slot_iters[SLOTS] = {};
    bool     slot_pre[SLOTS] = {};   // mark_pre() wrote the slot's two queries
    uint32_t slot_spans[SLOTS] = {};   // span()s recorded
    uint8_t  span_phase[SLOTS][MAX_SPANS] = {};
    uint32_t cur_slot = 0;
    float       ns_per_tick = 1.0f;
    uint64_t    tick_mask  = ~0ull;
    Totals      window, total, at_render;
    clock::time_point start, window_start;
};

} // namespace systems::xbox
