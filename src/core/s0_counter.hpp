// A statistics counter: the NV2A render-thread design's S0 counters
// (Nv2aS0Stats, src/systems/microsoft/xbox/nv2a_s0_stats.hpp) and the APU's
// busy time.  One writer at a time (the
// owning thread, or a pusher run under the frontend's lock), read by
// another thread for a log line.  A relaxed load and store, no locked
// instruction: as cheap as a plain increment.  Nothing reads it back to
// decide anything.
#pragma once

#include <atomic>
#include <cstdint>

// Machine-independent runtime: the global namespace, as cermu's src/core.
struct S0Counter {
    std::atomic<uint64_t> v{0};
    void add(uint64_t n = 1) { v.store(v.load(std::memory_order_relaxed) + n, std::memory_order_relaxed); }
    void max(uint64_t n) { if (n > v.load(std::memory_order_relaxed)) v.store(n, std::memory_order_relaxed); }
    uint64_t get() const { return v.load(std::memory_order_relaxed); }
};
