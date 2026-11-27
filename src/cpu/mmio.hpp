#pragma once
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

    void add(uint32_t base, uint32_t size, MmioReadFn r, MmioWriteFn w, void* u = nullptr) {
        regions_.push_back({ base, size, r, w, u });
    }

    uint32_t read(uint32_t pa, unsigned size) const {
        for (const MmioRegion& r : regions_)
            if (r.contains(pa)) return r.read ? r.read(pa, size, r.user) : BUS_FLOAT;
        return BUS_FLOAT;
    }

    void write(uint32_t pa, uint32_t val, unsigned size) const {
        for (const MmioRegion& r : regions_) {
            if (r.contains(pa)) {
                if (r.write) r.write(pa, val, size, r.user);
                return;
            }
        }
    }

    const std::vector<MmioRegion>& regions() const { return regions_; }

private:
    std::vector<MmioRegion> regions_;
};
