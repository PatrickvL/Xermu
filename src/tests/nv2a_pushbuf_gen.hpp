// nv2a_pushbuf_gen.hpp — generated push buffers for the lag model's tests
// (test_nv2a_fetch, test_nv2a_render_thread): the guest RAM layout the
// tests share, a seeded generator of commands that stop the pusher in every
// way (classes bound through RAMHT, flip counters, traps with long runs
// behind them, flip stalls, JUMP / CALL / RETURN, non-increasing runs, parse
// errors, SET_REFERENCE, semaphore releases), and the ring they are written
// to as a guest writes it.
#pragma once

#include <cstdint>
#include <vector>

namespace nv2a_gen {

constexpr uint32_t RAM = 4u << 20;
constexpr uint32_t PB_BASE = 0x100000, PB_BYTES = 0x40000;   // the push buffer (a ring)
constexpr uint32_t PRAMIN = 0x300000;                         // instance memory
constexpr uint32_t RAMHT_REG = 0x10;                          // RAMHT at PRAMIN + 0x1000, 4 KB
constexpr uint32_t SEM = 0x200000;                            // semaphore / notifier target

struct Rng {
    uint32_t s;
    uint32_t next() { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
    uint32_t below(uint32_t n) { return next() % n; }
};

// The push buffer, written as a guest writes it: commands at a write
// position, the ring wrapped with a JUMP to its start.
template <class RigT>
struct Writer {
    RigT& rig;   // (rig.w32(address, value) writes guest RAM)
    Rng& rng;
    uint32_t pos = 0;      // GET offset of the next command
    uint32_t kelvin_subch = 0;
    std::vector<uint32_t> cmd;

    void header(uint32_t subch, uint32_t method, uint32_t count, bool nonincreasing = false) {
        cmd.push_back((nonincreasing ? 0x40000000u : 0u) | (count << 18) | (subch << 13) | method);
    }
    void method1(uint32_t subch, uint32_t method, uint32_t d) { header(subch, method, 1); cmd.push_back(d); }

    // One generated command (or a few).
    void gen(bool flips) {
        const uint32_t k = rng.below(100);
        const uint32_t sc = rng.below(4);
        if (k < 8) {   // SET_OBJECT
            static const uint32_t handles[] = {0x11, 0x22, 0x33, 0x44, 0x99 /* not in RAMHT */};
            method1(sc, 0x0000, handles[rng.below(5)]);
        } else if (k < 16) {   // a trap (also on a non-Kelvin subchannel: then none)
            method1(sc, 0x0100, 1 + rng.below(5));
        } else if (k < 22) {   // NO_OPERATION without a parameter
            method1(sc, 0x0100, 0);
        } else if (k < 30 && flips) {   // flip counters
            const uint32_t m = 0x0120 + 4 * rng.below(4);
            method1(sc, m, rng.below(4));
        } else if (k < 36 && flips) {   // FLIP_STALL (with the modulo set up, sometimes)
            if (rng.below(2)) { method1(sc, 0x0128, 2 + rng.below(2)); method1(sc, 0x012C, 0); }
            method1(sc, 0x0130, 0);
        } else if (k < 44) {   // a long increasing run of Kelvin state
            const uint32_t n = 1 + rng.below(300);
            header(sc, 0x1A00, n > 64 ? 64 : n);   // (fog / misc registers)
            for (uint32_t i = 0; i < (n > 64 ? 64 : n); ++i) cmd.push_back(rng.next());
        } else if (k < 52) {   // a non-increasing run (SET_COLOR_CLEAR_VALUE)
            const uint32_t n = 1 + rng.below(200);
            header(sc, 0x1D90, n, true);
            for (uint32_t i = 0; i < n; ++i) cmd.push_back(rng.next());
        } else if (k < 56) {   // a run with a trap inside (increasing: NO_OPERATION, then flips...)
            header(sc, 0x00FC, 3);   // 0x00FC, 0x0100 (trap if Kelvin), 0x0104 (NOTIFY)
            cmd.push_back(rng.next());
            cmd.push_back(1);
            cmd.push_back(0);
        } else if (k < 60) {   // SET_REFERENCE, semaphore release
            method1(sc, 0x0050, rng.next());
            method1(sc, 0x01A4, 0x55);   // SET_CONTEXT_DMA_SEMAPHORE
            method1(sc, 0x1D6C, 4 * rng.below(16));
            method1(sc, 0x1D70, rng.next());
        } else if (k < 62) {   // NOP headers, a parse error
            cmd.push_back(0);
            if (rng.below(4) == 0) cmd.push_back(0x00000003u);
        } else if (k < 64) {   // CALL a subroutine (written right here, jumped over)
            // [JUMP over] [sub: run, RETURN] [CALL sub]
            const uint32_t sub = pos + 4 * uint32_t(cmd.size()) + 4;
            std::vector<uint32_t> body;
            body.push_back((2u << 18) | (sc << 13) | 0x1A00);
            body.push_back(rng.next());
            body.push_back(rng.next());
            body.push_back(0x00020000u);   // RETURN
            cmd.push_back(((sub + 4 * uint32_t(body.size())) & ~3u) | 1u);   // JUMP over the body
            for (uint32_t v : body) cmd.push_back(v);
            cmd.push_back(sub | 2u);   // CALL
        } else {   // pattern-class work on a subchannel (NV044 colour: PGRAPH 0xB10)
            method1(sc, 0x0310, rng.next());
        }
    }
    // Where the next batch of commands (at most BATCH bytes) goes: on at
    // pos, or (a JUMP to the start written there) at 0.
    static constexpr uint32_t BATCH = 0x4000;
    uint32_t next_start() const { return pos + BATCH > PB_BYTES ? 0 : pos; }
    // Room for a batch without overwriting [get, put), the commands not
    // fetched yet.
    bool room(uint32_t get, uint32_t put) const {
        const uint32_t start = next_start();
        if (get <= put) return start != 0 || BATCH <= get || get == put;
        return start == put && put + BATCH <= get;
    }
    void begin() {
        if (next_start() == 0 && pos != 0) {
            rig.w32(PB_BASE + pos, 0x00000001u);   // JUMP 0
            pos = 0;
        }
    }
    // Write the commands at pos; returns the new write position (a command
    // boundary).
    uint32_t flush() {
        for (uint32_t v : cmd) { rig.w32(PB_BASE + pos, v); pos += 4; }
        cmd.clear();
        return pos;
    }
};

} // namespace nv2a_gen
