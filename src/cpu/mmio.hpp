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

    void add(uint32_t base, uint32_t size, MmioReadFn r, MmioWriteFn w, void* u = nullptr) {
        for (const MmioRegion& o : regions_)
            if (uint64_t(base) < uint64_t(o.base) + o.size && uint64_t(o.base) < uint64_t(base) + size)
                overlapping_ = true;
        regions_.push_back({ base, size, r, w, u });
    }

    uint32_t read(uint32_t pa, unsigned size) const {
        const MmioRegion* r = find(pa);
        return r && r->read ? r->read(pa, size, r->user) : BUS_FLOAT;
    }

    void write(uint32_t pa, uint32_t val, unsigned size) const {
        const MmioRegion* r = find(pa);
        if (r && r->write) r->write(pa, val, size, r->user);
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
