// Executor: the XERMU_CPU_STATS report (cpu_stats.hpp).
#include "executor.hpp"
#include "log.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace {

// 1234567 -> "1.23M"
std::string si(double v) {
    char b[32];
    if (v >= 1e9)       std::snprintf(b, sizeof b, "%.2fG", v / 1e9);
    else if (v >= 1e6)  std::snprintf(b, sizeof b, "%.2fM", v / 1e6);
    else if (v >= 1e4)  std::snprintf(b, sizeof b, "%.1fk", v / 1e3);
    else if (v >= 10 || v == 0) std::snprintf(b, sizeof b, "%.0f", v);
    else                std::snprintf(b, sizeof b, "%.1f", v);
    return b;
}

} // namespace

double CpuStats::requested_interval() {
    static const double v = [] {
        const char* e = std::getenv("XERMU_CPU_STATS");
        if (!e || !*e || (e[0] == '0' && e[1] == 0)) return 0.0;
        const double s = std::atof(e);
        return s > 0.0 ? s : 2.0;
    }();
    return v;
}

void Executor::cpu_stats_tick() {
    stats->add(CpuStats::DISPATCH);
    if ((++stats->tick & 0xFFF) != 0) return;
    const double window_ns = CpuStats::requested_interval() * 1e9;
    if (double(CpuStats::now_ns() - stats->window_start.ns) >= window_ns) report_cpu_stats(false);
}

// A window's line (total = false; the first call only starts the run) or the
// run's total.  Windows give rates per second, the total counts.
void Executor::report_cpu_stats(bool total) {
    CpuStats& s = *stats;
    CpuStats::Snapshot now = {};
    for (uint32_t i = 0; i < CpuStats::COUNT; ++i) now.n[i] = s.get(CpuStats::Counter(i));
    now.x[CpuStats::TLB_HIT_R]      = tlb.hits[0] + tlb.hits[2];
    now.x[CpuStats::TLB_HIT_W]      = tlb.hits[1] + tlb.hits[3];
    now.x[CpuStats::TLB_HIT_FLAGS]  = tlb.hits[2] + tlb.hits[3];
    now.x[CpuStats::TLB_FLUSHES]    = tlb.flushes;
    now.x[CpuStats::TLB_VA_FLUSHES] = tlb.va_flushes;
    std::vector<uint64_t> per_region;
    if (ctx.mmio)
        for (const MmioRegion& r : ctx.mmio->regions()) {
            now.x[CpuStats::MMIO_READS]  += r.reads;
            now.x[CpuStats::MMIO_WRITES] += r.writes;
            per_region.push_back(r.reads + r.writes);
        }
    now.x[CpuStats::BUILT]          = traces_built;
    now.x[CpuStats::FAST_FORWARDED] = countdown_skipped + counter_loop_skipped + poll_skipped;
    now.x[CpuStats::WATCH_FLUSH]    = watch_fault_flush.load(std::memory_order_relaxed);
    now.x[CpuStats::WATCH_GPU_READ] = watch_fault_gpu_read.load(std::memory_order_relaxed);
    now.x[CpuStats::WATCH_OTHER]    = watch_fault_other.load(std::memory_order_relaxed);
    now.x[CpuStats::MPROTECTS]      = mprotect_calls.load(std::memory_order_relaxed);
    now.ns = CpuStats::now_ns();

    if (!total && s.run_start.ns == 0) {   // the start of the run
        s.run_start = s.window_start = now;
        s.mmio_window_start = per_region;
        return;
    }
    const CpuStats::Snapshot& base = total ? s.run_start : s.window_start;
    const double secs = double(now.ns - base.ns) / 1e9;
    if (secs <= 0) return;
    const double scale = total ? 1.0 : 1.0 / secs;   // windows: per second
    auto n = [&](CpuStats::Counter c) { return si(double(now.n[c] - base.n[c]) * scale); };
    auto x = [&](CpuStats::Extra e) { return si(double(now.x[e] - base.x[e]) * scale); };

    // The three busiest MMIO regions.
    std::string top;
    if (ctx.mmio) {
        const auto& regions = ctx.mmio->regions();
        const std::vector<uint64_t>& from = total || s.mmio_window_start.size() != per_region.size()
                                                ? std::vector<uint64_t>(per_region.size(), 0)
                                                : s.mmio_window_start;
        std::vector<std::pair<uint64_t, size_t>> busy;
        for (size_t i = 0; i < per_region.size(); ++i)
            if (per_region[i] > from[i]) busy.push_back({ per_region[i] - from[i], i });
        std::sort(busy.begin(), busy.end(), [](auto& a, auto& b) { return a.first > b.first; });
        for (size_t i = 0; i < busy.size() && i < 3; ++i) {
            char b[48];
            std::snprintf(b, sizeof b, "%s%08X %s", i ? ", " : " [", regions[busy[i].second].base,
                          si(double(busy[i].first) * scale).c_str());
            top += b;
        }
        if (!busy.empty()) top += "]";
    }
    const double handler_ms = double(now.n[CpuStats::FAULT_NS] - base.n[CpuStats::FAULT_NS]) / 1e6;

    // At warning, the default threshold: setting XERMU_CPU_STATS asks for it.
    xlog::print(xlog::Level::warning,
        "[cpu-stats] %s %.2f s%s: dispatch %s (priv %s, fault %s, budget %s, no-budget %s, unlinked %s, "
        "indirect %s; irq %s, held by sti %s; cli/sti inline %s, stop %s), device ticks %s (halted %s), hle %s, ff %s (poll proofs %s, no-room %s; decode hit %s, miss %s) | built %s, prot %s, inval %s, reset %s, "
        "ibtc-clear %s, decode reused %s/redone %s | self-check %s (changed %s) | tlb hit %s/%s (r/w; flags live %s), miss %s, #pf %s, flush %s/%s "
        "(all/page), split %s | mmio %s/%s (r/w)%s | faults: mmio-patch %s, mmio-emul %s, mmio-step %s, "
        "smc-code %s, smc-data %s, watch %s, other %s; in the handler %.3f ms (%.3f%%) | RAM watch faults: flush %s, "
        "gpu-read lift %s, other %s; mprotect %s\n",
        total ? "total over" : "window", secs, total ? "" : ", per second",
        n(CpuStats::DISPATCH).c_str(), n(CpuStats::DISPATCH_PRIV).c_str(), n(CpuStats::DISPATCH_FAULT).c_str(),
        n(CpuStats::DISPATCH_BUDGET).c_str(), n(CpuStats::DISPATCH_NO_BUDGET).c_str(),
        n(CpuStats::DISPATCH_UNLINKED).c_str(), n(CpuStats::DISPATCH_INDIRECT).c_str(),
        n(CpuStats::IRQ_DELIVERED).c_str(), n(CpuStats::IRQ_SHADOW).c_str(), n(CpuStats::INLINE_IF).c_str(), n(CpuStats::INLINE_IF_STOP).c_str(),
        n(CpuStats::TICK).c_str(), n(CpuStats::TICK_HALTED).c_str(),
        n(CpuStats::HLE_CALL).c_str(), x(CpuStats::FAST_FORWARDED).c_str(),
        n(CpuStats::POLL_PROOF).c_str(), n(CpuStats::POLL_PROOF_NO_ROOM).c_str(),
        n(CpuStats::POLL_DECODE_HIT).c_str(), n(CpuStats::POLL_DECODE_MISS).c_str(),
        x(CpuStats::BUILT).c_str(), n(CpuStats::CODE_PAGE_PROTECTED).c_str(),
        n(CpuStats::CODE_PAGE_INVALIDATED).c_str(), n(CpuStats::TRANSLATION_RESET).c_str(),
        n(CpuStats::IBTC_CLEAR).c_str(),
        n(CpuStats::DECODE_REUSED).c_str(), n(CpuStats::DECODE_REDONE).c_str(),
        n(CpuStats::SELF_CHECK).c_str(), n(CpuStats::SELF_CHECK_CHANGED).c_str(),
        x(CpuStats::TLB_HIT_R).c_str(), x(CpuStats::TLB_HIT_W).c_str(), x(CpuStats::TLB_HIT_FLAGS).c_str(),
        n(CpuStats::TLB_MISS).c_str(),
        n(CpuStats::TLB_WALK_FAULT).c_str(), x(CpuStats::TLB_FLUSHES).c_str(), x(CpuStats::TLB_VA_FLUSHES).c_str(),
        n(CpuStats::SPLIT_ACCESS).c_str(),
        x(CpuStats::MMIO_READS).c_str(), x(CpuStats::MMIO_WRITES).c_str(), top.c_str(),
        n(CpuStats::FAULT_MMIO_PATCHED).c_str(), n(CpuStats::FAULT_MMIO_EMULATED).c_str(),
        n(CpuStats::FAULT_MMIO_STEP).c_str(), n(CpuStats::FAULT_SMC_CODE).c_str(),
        n(CpuStats::FAULT_SMC_DATA).c_str(), n(CpuStats::FAULT_WATCH).c_str(), n(CpuStats::FAULT_OTHER).c_str(),
        handler_ms, handler_ms / 10.0 / secs, x(CpuStats::WATCH_FLUSH).c_str(), x(CpuStats::WATCH_GPU_READ).c_str(),
        x(CpuStats::WATCH_OTHER).c_str(), x(CpuStats::MPROTECTS).c_str());
    if (!total) {
        s.window_start = now;
        s.mmio_window_start = per_region;
        return;
    }
    // The run's busiest trace -> target returns to the run loop.
    std::vector<std::pair<uint64_t, CpuStats::Edge>> edges(s.edges.begin(), s.edges.end());
    const size_t shown = std::min<size_t>(edges.size(), 16);
    std::partial_sort(edges.begin(), edges.begin() + shown, edges.end(),
                      [](auto& a, auto& b) { return a.second.n > b.second.n; });
    static const char* const why[] = { "priv", "fault", "budget", "no-budget", "unlinked", "indirect" };
    std::string list;
    for (size_t i = 0; i < shown; ++i) {
        char b[80];
        const unsigned c = unsigned(edges[i].second.cause - CpuStats::DISPATCH_PRIV);
        std::snprintf(b, sizeof b, "%s%08X->%08X %s %s", i ? ", " : "", uint32_t(edges[i].first >> 32),
                      uint32_t(edges[i].first), c < 6 ? why[c] : "?", si(double(edges[i].second.n)).c_str());
        list += b;
    }
    if (!list.empty()) xlog::print(xlog::Level::warning, "[cpu-stats] busiest dispatches: %s\n", list.c_str());
}
