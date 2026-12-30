// ---------------------------------------------------------------------------
// cpu_stats.hpp — opt-in counters of the executor's costly paths.
//
// XERMU_CPU_STATS=<seconds> (any value > 0; non-numeric = 2) turns them on.
// Every window one line is logged (xlog warning, so that it shows at the
// default level), and a total when the executor is destroyed:
//   dispatch  trace entries through the run loop (an exit that was not
//             linked, an indirect-branch cache miss, an interrupt, a hook);
//             each costs a pass through Executor::run instead of a jump
//             (why: priv = a privileged instruction, fault, budget = the
//             linked iterations allowed up to the next device tick used up,
//             no-budget = a loop the spin heuristics judge one iteration at
//             a time, unlinked = a direct exit not linked, indirect = an
//             indirect branch the IBTC did not have; irq = interrupts
//             delivered; the total lists the busiest trace -> target pairs)
//   hle       HLE kernel calls and hooks (each leaves the trace)
//   ff        loop iterations fast-forwarded (delay, counting, polling loops);
//             poll proofs = polling-loop proofs run (no-room = not run, as
//             nothing could be skipped before the next tick), and their
//             instruction decodes taken from the cache / decoded
//   built     traces translated; prot = code pages write-protected (a host
//             page-protection call each), inval = code pages invalidated
//             (their traces dropped, the page unprotected), reset = all
//             translations dropped, ibtc-clear = indirect-branch cache emptied
//   self-check  entries of traces that compare their code bytes first
//             (code next to data written often, see note_data_write_fault),
//             and how many of those found the code changed
//   tlb       soft-TLB hits (counted by the JIT code, so only in traces
//             built while the stats are on; "flags live" = those that had to
//             keep the guest flags), misses (page walks), #PF from
//             a walk, full and single-page flushes; split = accesses
//             crossing a page boundary
//   mmio      device register reads and writes by the guest, and the
//             regions with the most of them
//   faults    host exceptions taken by the fault handler, by cause, and the
//             time spent in the handler (the kernel's dispatch of each one
//             costs more on top: several microseconds on Windows)
// Off (the default), every hook is a test of a null pointer or a false
// flag, and the JIT code has no counter.
// ---------------------------------------------------------------------------
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <unordered_map>
#include <vector>

struct CpuStats {
    enum Counter : uint32_t {
        DISPATCH, HLE_CALL, CODE_PAGE_PROTECTED, CODE_PAGE_INVALIDATED, TRANSLATION_RESET, IBTC_CLEAR,
        SELF_CHECK, SELF_CHECK_CHANGED,
        TLB_MISS, TLB_WALK_FAULT, SPLIT_ACCESS,   // hits and flushes: in SoftTlb; MMIO: in MmioRegion
        // Fault handler (any thread)
        FAULT_MMIO_PATCHED,    // an MMIO site patched into a jump to a thunk (once per site)
        FAULT_MMIO_EMULATED,   // an MMIO access emulated in the handler (each time)
        FAULT_MMIO_STEP,       // an MMIO access run against the bounce buffer, single-stepped
        FAULT_SMC_CODE,        // a store into code: its traces dropped
        FAULT_SMC_DATA,        // a store next to code: page unprotected for one instruction
        FAULT_WATCH,           // a store to a watched page
        FAULT_OTHER,           // #DE, #UD and the rest
        FAULT_NS,              // time spent in the handler
        // Why a dispatch came back to the run loop (CPU thread)
        DISPATCH_PRIV,         // a privileged instruction (IN/OUT, CLI/STI, MOV CRn, IRET, ...)
        DISPATCH_FAULT,        // #PF, #DE, #UD, #NM
        DISPATCH_BUDGET,       // linked loop iterations used up (next device tick, step limit)
        DISPATCH_NO_BUDGET,    // a loop given no linked iterations (spin heuristics judge it)
        DISPATCH_UNLINKED,     // a direct exit not linked (yet, or not linkable)
        DISPATCH_INDIRECT,     // an indirect branch the IBTC did not have
        IRQ_DELIVERED,         // interrupts delivered at a dispatch
        TICK,                  // device ticks fired by the run loop (as guest time passes)
        TICK_HALTED,           // those of them while the CPU is halted (HLT until an interrupt)
        INLINE_IF,             // CLI/STI run in the trace (if_inline_helper)
        INLINE_IF_STOP,        // CLI/STI that fell back to the privileged stop
        IRQ_SHADOW,            // interrupts held for the instruction after an STI (its shadow)
        // Polling-loop proofs (poll_iteration_repeats)
        POLL_PROOF,            // proofs run
        POLL_PROOF_NO_ROOM,    // proofs not run: nothing to skip before the next tick (n = 0)
        POLL_DECODE_HIT,       // instructions the proof took from its decode cache
        POLL_DECODE_MISS,      // instructions it decoded (Zydis)
        // Trace builder (CPU thread)
        DECODE_REUSED,         // emit-pass instructions that reused the scan pass's decode
        DECODE_REDONE,         // emit-pass instructions decoded again (not reached by the scan)
        COUNT
    };
    // The busiest returns to the run loop: (trace start << 32 | next EIP).
    struct Edge { uint64_t n; Counter cause; };
    std::unordered_map<uint64_t, Edge> edges;
    void note_dispatch(Counter cause, uint32_t from, uint32_t to) {
        add(cause);
        const uint64_t key = uint64_t(from) << 32 | to;
        auto it = edges.find(key);
        if (it != edges.end()) { ++it->second.n; it->second.cause = cause; }
        else if (edges.size() < (1u << 20)) edges.emplace(key, Edge{ 1, cause });
    }

    std::atomic<uint64_t> n[COUNT] = {};

    // The values beside these counters that the report reads (soft TLB,
    // MMIO regions, executor statistics), as of the start of the window and
    // of the run; and the reporter's clock.
    enum Extra : uint32_t { TLB_HIT_R, TLB_HIT_W, TLB_HIT_FLAGS, TLB_FLUSHES, TLB_VA_FLUSHES, MMIO_READS, MMIO_WRITES,
                            BUILT, FAST_FORWARDED, WATCH_FLUSH, WATCH_GPU_READ, WATCH_OTHER, MPROTECTS, EXTRAS };
    struct Snapshot { uint64_t n[COUNT]; uint64_t x[EXTRAS]; uint64_t ns; };
    Snapshot window_start = {}, run_start = {};
    std::vector<uint64_t> mmio_window_start;   // per MMIO region: reads + writes
    uint32_t tick = 0;

    // Single-writer counters (the CPU thread): no locked instruction.
    void add(Counter c, uint64_t v = 1) {
        n[c].store(n[c].load(std::memory_order_relaxed) + v, std::memory_order_relaxed);
    }
    // Counters any thread may bump (the fault handler).
    void add_shared(Counter c, uint64_t v = 1) { n[c].fetch_add(v, std::memory_order_relaxed); }
    uint64_t get(Counter c) const { return n[c].load(std::memory_order_relaxed); }

    // Reporting window in seconds, or 0 when the stats are off.
    static double requested_interval();   // cpu_stats.cpp
    static bool enabled() { return requested_interval() > 0.0; }

    // Nanoseconds since an arbitrary start (for FAULT_NS).
    static uint64_t now_ns() {
        return (uint64_t)std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }
};
