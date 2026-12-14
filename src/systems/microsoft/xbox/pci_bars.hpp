#pragma once
// ---------------------------------------------------------------------------
// pci_bars.hpp — PCI BAR relocation: where a BAR's device decodes.
//
// A device behind a BAR answers at the BAR's address while its command
// register enables that kind of decoding (bit 0 I/O, bit 1 memory).  The
// device models decode their canonical addresses (the ones the Xbox kernel
// uses); a moved BAR is served through a trampoline that rebases the port
// or address to the canonical one.  At the canonical address the handlers
// are registered directly, as before relocation existed.
//
// A move is refused (the device keeps decoding where it was, the BAR still
// reads the written value; logged once per BAR) when the new range would
// overlap RAM, the RAM mirror (0x0C000000-0x0FFFFFFF: the CPU's fastmem
// window maps that range straight to RAM, accesses there never reach a
// device), the unpaged RAM views (HLE), another device's MMIO region or
// I/O ports, or another BAR.  The GPU's BARs (registers with their fastmem
// view, RAM aperture) are not relocatable yet: they stay fixed whatever is
// written (logged once).
//
// No translation needs flushing on a move: every MMIO access looks its
// region up in MmioMap (JIT helpers, fault handler, interpreter) and every
// IN/OUT goes through Executor::io_read/io_write.
// ---------------------------------------------------------------------------
#include "cpu/executor.hpp"
#include "cpu/mmio.hpp"
#include "pci.hpp"
#include "cpu/log.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <vector>

namespace systems::inline microsoft::xbox {

class PciBarMap {
public:
    PciBarMap() = default;
    PciBarMap(const PciBarMap&) = delete;
    PciBarMap& operator=(const PciBarMap&) = delete;

    void attach(Executor* exec, MmioMap* mmio, PciState* pci) {
        exec_ = exec; mmio_ = mmio; pci_ = pci;
        pci->bars_changed = [](void* u, int bus, int dev, int fn) {
            static_cast<PciBarMap*>(u)->update(bus, dev, fn);
        };
        pci->bars_user = this;
    }

    // An I/O BAR whose device handles these port ranges (offsets from the
    // BAR's canonical base); mapped at once if the BAR decodes.  `cost`:
    // guest time per access (Executor::register_io_range, io_timing.hpp),
    // wherever the BAR is.
    struct IoPart { uint16_t offset, count; IoReadFn read; IoWriteFn write; void* user; };
    void add_io(int bus, int dev, int fn, int idx, std::vector<IoPart> parts, uint32_t cost = IO_COST_DEFAULT) {
        auto b = new_bar(bus, dev, fn, idx, true);
        b->canonical = pci_->bar_base(bus, dev, fn, idx);
        b->io_parts = std::move(parts);
        b->io_cost = cost;
        map_initial(*b);
        bars_.push_back(std::move(b));
    }
    // An MMIO BAR: the device's region (canonical size; a moved BAR maps
    // the BAR's own size).
    void add_mmio(int bus, int dev, int fn, int idx, uint32_t region_size, MmioReadFn read,
                  MmioWriteFn write, void* user, bool fixed = false, uint32_t read_cost = 0,
                  uint32_t write_cost = 0) {
        auto b = new_bar(bus, dev, fn, idx, false);
        b->canonical = pci_->bar_base(bus, dev, fn, idx);
        b->region_size = region_size;
        b->mread = read; b->mwrite = write; b->muser = user;
        b->fixed = fixed;
        b->mread_cost = read_cost; b->mwrite_cost = write_cost;
        map_initial(*b);
        bars_.push_back(std::move(b));
    }

    // Where a BAR's device decodes now (false: not decoding).
    bool decoded_at(int bus, int dev, int fn, int idx, uint32_t* base) const {
        for (const auto& b : bars_)
            if (b->bus == bus && b->dev == dev && b->fn == fn && b->idx == idx) {
                if (base) *base = b->base;
                return b->mapped;
            }
        return false;
    }

    // A function's BARs or command register changed.
    void update(int bus, int dev, int fn) {
        for (auto& bp : bars_) {
            Bar& b = *bp;
            if (b.bus != bus || b.dev != dev || b.fn != fn) continue;
            const bool on = pci_->decodes(bus, dev, fn, b.idx);
            const uint32_t want = pci_->bar_base(bus, dev, fn, b.idx);
            if (b.fixed) {
                if ((want != b.canonical || !on) && !b.logged) {
                    b.logged = true;
                    xlog::print(xlog::Level::warning,
                                "[pci] %d:%02d.%d BAR%d: moving or disabling it is not modelled; stays at 0x%08X\n",
                                bus, dev, fn, b.idx, b.canonical);
                }
                continue;
            }
            if (on == b.mapped && (!on || want == b.base)) continue;
            if (!on) { unmap(b); continue; }
            if (!fits(b, want)) {
                if (!b.logged) {
                    b.logged = true;
                    xlog::print(xlog::Level::warning,
                                "[pci] %d:%02d.%d BAR%d: refused move to 0x%08X (overlaps RAM, a RAM view or "
                                "another device); stays %s 0x%08X\n",
                                bus, dev, fn, b.idx, want, b.mapped ? "at" : "off, last", b.base);
                }
                continue;
            }
            unmap(b);
            map(b, want);
        }
    }

private:
    struct Tramp {      // rebases a moved BAR's accesses to the canonical base
        IoReadFn ior; IoWriteFn iow; MmioReadFn mr; MmioWriteFn mw; void* user; uint32_t delta;
    };
    struct Bar {
        int bus = 0, dev = 0, fn = 0, idx = 0;
        bool io = false;
        uint32_t canonical = 0, base = 0;
        bool mapped = false, fixed = false, logged = false;
        std::vector<IoPart> io_parts;
        uint32_t io_cost = IO_COST_DEFAULT;
        uint32_t region_size = 0;
        MmioReadFn mread = nullptr; MmioWriteFn mwrite = nullptr; void* muser = nullptr;
        uint32_t mread_cost = 0, mwrite_cost = 0;
        std::vector<std::unique_ptr<Tramp>> tramps;   // while moved
    };

    static std::unique_ptr<Bar> new_bar(int bus, int dev, int fn, int idx, bool io) {
        auto b = std::make_unique<Bar>();
        b->bus = bus; b->dev = dev; b->fn = fn; b->idx = idx; b->io = io;
        return b;
    }

    static uint32_t tr_io_read(uint16_t port, unsigned size, void* u) {
        auto* t = static_cast<Tramp*>(u);
        return t->ior(uint16_t(port + t->delta), size, t->user);
    }
    static void tr_io_write(uint16_t port, uint32_t v, unsigned size, void* u) {
        auto* t = static_cast<Tramp*>(u);
        t->iow(uint16_t(port + t->delta), v, size, t->user);
    }
    static uint32_t tr_mmio_read(uint32_t pa, unsigned size, void* u) {
        auto* t = static_cast<Tramp*>(u);
        return t->mr(pa + t->delta, size, t->user);
    }
    static void tr_mmio_write(uint32_t pa, uint32_t v, unsigned size, void* u) {
        auto* t = static_cast<Tramp*>(u);
        t->mw(pa + t->delta, v, size, t->user);
    }

    uint32_t bar_size(const Bar& b) const { return pci_->bar_size(b.bus, b.dev, b.fn, b.idx); }

    void map_initial(Bar& b) {
        if (b.fixed || pci_->decodes(b.bus, b.dev, b.fn, b.idx)) map(b, b.canonical);
    }

    void map(Bar& b, uint32_t base) {
        const bool moved = base != b.canonical;
        const uint32_t delta = b.canonical - base;
        b.tramps.clear();
        if (b.io) {
            for (const IoPart& p : b.io_parts) {
                if (!moved) {
                    exec_->register_io_range(uint16_t(base + p.offset), p.count, p.read, p.write, p.user, b.io_cost);
                    continue;
                }
                b.tramps.push_back(std::make_unique<Tramp>(Tramp{p.read, p.write, nullptr, nullptr, p.user, delta}));
                exec_->register_io_range(uint16_t(base + p.offset), p.count, p.read ? tr_io_read : nullptr,
                                         p.write ? tr_io_write : nullptr, b.tramps.back().get(), b.io_cost);
            }
        } else if (!moved) {
            mmio_->add(base, b.region_size, b.mread, b.mwrite, b.muser, b.mread_cost, b.mwrite_cost);
        } else {
            b.tramps.push_back(std::make_unique<Tramp>(Tramp{nullptr, nullptr, b.mread, b.mwrite, b.muser, delta}));
            mmio_->add(base, bar_size(b), b.mread ? tr_mmio_read : nullptr, b.mwrite ? tr_mmio_write : nullptr,
                       b.tramps.back().get(), b.mread_cost, b.mwrite_cost);
        }
        b.base = base;
        b.mapped = true;
    }

    void unmap(Bar& b) {
        if (!b.mapped) return;
        if (b.io) for (const IoPart& p : b.io_parts) exec_->unregister_io(uint16_t(b.base + p.offset));
        else      mmio_->remove(b.base);
        b.tramps.clear();
        b.mapped = false;
    }

    static bool overlaps(uint64_t a, uint64_t an, uint64_t b, uint64_t bn) { return a < b + bn && b < a + an; }

    // Whether b's device can decode at 'base' (see the header comment).
    bool fits(const Bar& b, uint32_t base) const {
        const uint64_t size = b.io ? 0 : bar_size(b);
        if (b.io) {
            for (const IoPart& p : b.io_parts) {
                const uint32_t first = base + p.offset;
                if (first + p.count > 0x10000u) return false;
                for (const IoPortEntry& e : exec_->io_ports)
                    if (overlaps(first, p.count, e.first, e.count) && !(b.mapped && owns(b, e))) return false;
            }
            return true;
        }
        if (overlaps(base, size, 0, std::max<uint64_t>(0x10000000u, exec_->ram_size))) return false;   // RAM, mirror
        if (exec_->unpaged_aliases)                                            // HLE RAM views
            for (uint32_t v : {0x80000000u, 0xF0000000u})
                if (overlaps(base, size, v, exec_->ram_size)) return false;
        for (const MmioRegion& r : mmio_->regions()) {
            if (b.mapped && r.base == b.base) continue;                       // its own current region
            if (overlaps(base, size, r.base, r.size)) return false;
        }
        return true;
    }
    // Whether an I/O entry is one of b's own current ranges.
    bool owns(const Bar& b, const IoPortEntry& e) const {
        for (const IoPart& p : b.io_parts)
            if (e.first == uint16_t(b.base + p.offset) && e.count == p.count) return true;
        return false;
    }

    Executor* exec_ = nullptr;
    MmioMap*  mmio_ = nullptr;
    PciState* pci_  = nullptr;
    std::vector<std::unique_ptr<Bar>> bars_;
};

} // namespace systems::xbox
