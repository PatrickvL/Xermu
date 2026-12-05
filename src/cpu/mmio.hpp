#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

using MmioReadFn  = uint32_t (*)(uint32_t pa, unsigned size, void* user);
using MmioWriteFn = void     (*)(uint32_t pa, uint32_t val, unsigned size, void* user);

struct MmioRegion {
    uint32_t    base;
    uint32_t    size;
    MmioReadFn  read;
    MmioWriteFn write;
    void*       user;
    // Guest time of one access, in device clock steps (as port I/O:
    // Executor::io_cost): a read waits for the device, a write may be
    // posted.  Charged only while the CPU runs (MmioMap::tl_steps).
    uint32_t    read_cost  = 0;
    uint32_t    write_cost = 0;
    // Guest accesses, counted while MmioMap::count is on (XERMU_CPU_STATS).
    mutable uint64_t reads  = 0;
    mutable uint64_t writes = 0;

    bool contains(uint32_t pa) const { return pa - base < size; }
};

// Physical address ranges served by device callbacks.  The first region
// containing an address handles it; unclaimed reads float the bus.
class MmioMap {
public:
    static constexpr uint32_t BUS_FLOAT = 0xFFFF'FFFFu;

    MmioMap() = default;
    MmioMap(const MmioMap& o) : regions_(o.regions_), overlapping_(o.overlapping_) {}
    MmioMap& operator=(const MmioMap& o) {
        regions_ = o.regions_;
        overlapping_ = o.overlapping_;
        last_ = 0;
        return *this;
    }

    void add(uint32_t base, uint32_t size, MmioReadFn r, MmioWriteFn w, void* u = nullptr,
             uint32_t read_cost = 0, uint32_t write_cost = 0) {
        for (const MmioRegion& o : regions_)
            if (uint64_t(base) < uint64_t(o.base) + o.size && uint64_t(o.base) < uint64_t(base) + size)
                overlapping_ = true;
        regions_.push_back({ base, size, r, w, u, read_cost, write_cost });
    }

    // Where the access costs go: set by Executor::run on its thread while
    // it runs (guest accesses), null elsewhere (host code, device threads).
    static inline thread_local uint64_t* tl_steps = nullptr;
    // Count guest accesses per region (XERMU_CPU_STATS, cpu_stats.hpp); only
    // those of the CPU thread (tl_steps set), so a single writer.
    static inline bool count = false;
    // While a trace runs (Executor::run, cycle time): brackets each access so
    // that a device reading the clock sees the time of the accessing
    // instruction, not of the dispatch's start (Executor::TraceTime).
    struct TimeHook { void (*enter)(void*); void (*leave)(void*); void* user; };
    static inline thread_local const TimeHook* tl_time = nullptr;

    uint32_t read(uint32_t pa, unsigned size) const {
        const MmioRegion* r = find(pa);
        if (r && tl_steps) {
            *tl_steps += r->read_cost;
            if (count) ++r->reads;
        }
        if (!r || !r->read) return BUS_FLOAT;
        const TimeHook* t = tl_time;
        if (t) t->enter(t->user);
        const uint32_t v = r->read(pa, size, r->user);
        if (t) t->leave(t->user);
        return v;
    }

    void write(uint32_t pa, uint32_t val, unsigned size) const {
        const MmioRegion* r = find(pa);
        if (r && tl_steps) {
            *tl_steps += r->write_cost;
            if (count) ++r->writes;
        }
        if (!r || !r->write) return;
        const TimeHook* t = tl_time;
        if (t) t->enter(t->user);
        r->write(pa, val, size, r->user);
        if (t) t->leave(t->user);
    }

    // Remove the region registered with this base address; false if none.
    bool remove(uint32_t base) {
        for (size_t i = 0; i < regions_.size(); ++i) {
            if (regions_[i].base == base) {
                regions_.erase(regions_.begin() + i);
                last_.store(0, std::memory_order_relaxed);
                overlapping_ = false;
                for (size_t a = 0; a < regions_.size() && !overlapping_; ++a)
                    for (size_t b = a + 1; b < regions_.size() && !overlapping_; ++b)
                        overlapping_ = uint64_t(regions_[a].base) < uint64_t(regions_[b].base) + regions_[b].size &&
                                       uint64_t(regions_[b].base) < uint64_t(regions_[a].base) + regions_[a].size;
                return true;
            }
        }
        return false;
    }

    const std::vector<MmioRegion>& regions() const { return regions_; }

private:
    // First region containing pa.  Drivers tend to hit the same device many
    // times in a row, so the last match is tried first.  That shortcut is
    // only exact when no regions overlap (otherwise "first wins" requires
    // the full scan).
    const MmioRegion* find(uint32_t pa) const {
        const size_t hint = last_.load(std::memory_order_relaxed);
        if (!overlapping_ && hint < regions_.size() && regions_[hint].contains(pa))
            return &regions_[hint];
        for (size_t i = 0; i < regions_.size(); ++i) {
            if (regions_[i].contains(pa)) {
                last_.store(i, std::memory_order_relaxed);
                return &regions_[i];
            }
        }
        return nullptr;
    }

    std::vector<MmioRegion> regions_;
    bool overlapping_ = false;
    mutable std::atomic<size_t> last_{0};
};
