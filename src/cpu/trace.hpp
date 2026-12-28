#pragma once
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <span>

// A compiled trace: a run of guest instructions from guest_eip up to (but not
// including) the first branch/call/ret, emitted into the code cache.
//
// Link slots: each trace can have up to 2 exit edges (e.g. Jcc taken +
// fallthrough).  A link slot records the JMP rel32 patch site and the target
// guest EIP.  When the target trace is compiled, the JMP is patched to go
// directly to the target's host_code, bypassing the run loop.
struct Trace {
    uint32_t  guest_eip   = 0;
    uint32_t  code_pa     = 0;         // guest physical address of code (for rebuild)
    uint32_t  guest_len   = 0;         // guest code bytes covered by the trace
    uint8_t*  host_code   = nullptr;   // pointer into CodeCache slab
    size_t    host_size   = 0;         // emitted host code size in bytes
    bool      valid       = false;
    // Self-checking trace (code on a page that is not write-protected, see
    // Executor::note_data_write_fault): its guest code bytes, saved at build
    // time at check_off in Executor::check_pool_, are compared on every entry.
    // Nothing links into it.  spill_pa: the physical page its last
    // instruction continues on (~0u: none).
    bool      self_check  = false;
    uint32_t  check_off   = 0;
    uint32_t  spill_pa    = ~0u;
    // Spin heuristics (Executor::spin_fast_forward): evaluations in a row that found this loop
    // computing (neither waiting nor a delay loop).  At COMPUTE_STREAK it
    // runs linked between evaluations (Executor::run).
    static constexpr uint8_t COMPUTE_STREAK = 4;
    uint8_t   compute_streak = 0;
    // Which memory the trace's code reads and writes (decoded on demand).
    bool      mem_use_known = false;
    bool      mem_reads = false;
    bool      mem_writes = false;
    bool      loop_computes() const { return compute_streak >= COMPUTE_STREAK; }

    // A countdown delay loop on a stack slot (Executor::stack_countdown):
    // 0 = not checked yet, 1 = no, 2 = yes, with its slot offset from ESP.
    uint8_t   countdown = 0;
    int8_t    countdown_disp = 0;
    // Cycle time: the cycles an exit back to this trace's start charges
    // (one iteration of a loop of this trace alone), 0 if none.
    uint32_t  loop_cycles = 0;

    bool links_to_self() const {
        for (int i = 0; i < num_links; ++i)
            if (!links[i].ic && links[i].target_eip == guest_eip) return true;
        return false;
    }
    // Whether `slot` (GuestContext::exit_slot) is this trace's own back edge.
    bool is_back_edge(const uint8_t* slot) const {
        for (int i = 0; i < num_links; ++i)
            if (!links[i].ic && links[i].target_eip == guest_eip && links[i].jmp_rel32 == slot) return true;
        return false;
    }

    // Block linking: up to 2 exit edges.
    static constexpr int MAX_LINKS = 2;
    struct LinkSlot {
        uint8_t* jmp_rel32 = nullptr;  // address of the rel32 field in the JMP
        uint32_t target_eip = 0;       // guest EIP this edge targets
        bool     linked     = false;   // true if patched to a real target
        bool     budgeted   = false;   // preceded by a link-budget check, so
                                       // it may be linked even backwards
        // A dynamic exit's inline cache (emit_exit_dynamic), else null: the
        // disp32 of its compare, -target_eip once armed (IC_UNSET before);
        // from there IC_MISS bytes on, the rel32 of its jump for other
        // targets, IC_ENTRY the address of the target's IBTC entry, IC_TAG
        // the disp32 of the compare with that entry's EIP.
        uint8_t* ic         = nullptr;

        // Back to falling through to the exit (an inline cache unarmed, as
        // emitted: no target or entry matches).
        void unlink() {
            const int32_t zero = 0, unset = IC_UNSET;
            if (ic) {
                const void* never = &ic_never;
                memcpy(ic, &unset, 4);
                memcpy(ic + IC_MISS, &zero, 4);
                memcpy(ic + IC_ENTRY, &never, 8);
                memcpy(ic + IC_TAG, &unset, 4);
            }
            memcpy(jmp_rel32, &zero, 4);
            linked = false;
        }
    };
    static constexpr int32_t IC_UNSET = 1;   // matches target ~0u only
    static constexpr uint32_t ic_never = 0;  // the IBTC entry EIP of an unarmed cache
    static constexpr int     IC_MISS  = 7;
    static constexpr int     IC_ENTRY = IC_MISS + 4 + 17 + 11 + 5 + 2;
    static constexpr int     IC_TAG   = IC_ENTRY + 8 + 3 + 2;
    LinkSlot links[MAX_LINKS] = {};
    int      num_links = 0;

    void add_link(uint8_t* patch_site, uint32_t target, bool budgeted, uint8_t* ic) {
        if (num_links < MAX_LINKS)
            links[num_links++] = { patch_site, target, false, budgeted, ic };
    }

    // Where each guest instruction's host code starts, in guest order:
    // host offset in the low 32 bits, guest offset (from guest_eip) in the
    // high 32 bits.  Stored in the code cache right after host_code.
    const uint64_t* insn_map  = nullptr;
    uint32_t        num_insns = 0;

    // Guest EIP of the instruction whose host code contains `host_addr`
    // (the last one starting at or before it), or ~0u outside the trace.
    uint32_t guest_eip_at(const uint8_t* host_addr) const {
        if (host_addr < host_code || host_addr >= host_code + host_size || num_insns == 0)
            return ~0u;
        const uint32_t off = uint32_t(host_addr - host_code);
        uint32_t lo = 0, hi = num_insns;  // first entry starting after off
        while (lo < hi) {
            const uint32_t mid = (lo + hi) / 2;
            if (uint32_t(insn_map[mid]) <= off) lo = mid + 1; else hi = mid;
        }
        return lo == 0 ? ~0u : guest_eip + uint32_t(insn_map[lo - 1] >> 32);
    }

    // Memory-op sites: where the trace's guest memory accesses are in its
    // host code, for the fault handler.  Stored in the code cache after
    // insn_map, sorted by host offset, one packed MemSite each.  A site's
    // guest EIP is that of the instruction containing it (guest_eip_at).
    //   patch_len >= 5: the fastmem instruction plus NOP pad, which
    //     patch_mem_site may overwrite with a JMP to a thunk;
    //   patch_len == 0: not patchable (ALU/FPU/SSE forms, DIV): emulated;
    //   rmw: a padded generic site, patched to a resolve thunk on its
    //     first MMIO fault.
    // API: find_mem_site (the site of a fault RIP), sites() (iterate),
    // patch_mem_site (back-patch a padded site).
    struct MemSite {
        uint32_t bits;   // host offset (20 bits), patch_len (6), rmw (1)
        static MemSite make(uint32_t off, uint32_t plen, bool rmw) {
            return { off | plen << 20 | uint32_t(rmw) << 26 };
        }
        uint32_t host_offset() const { return bits & 0xFFFFF; }
        uint32_t patch_len()   const { return bits >> 20 & 63; }
        bool     rmw()         const { return (bits >> 26) & 1; }
    };
    MemSite* mem_sites     = nullptr;
    uint32_t num_mem_sites = 0;
    std::span<MemSite> sites() const { return { mem_sites, num_mem_sites }; }

    // The site whose region holds host_addr (the last one starting at or
    // before it, if host_addr is within its patch_len bytes, or within
    // `span` bytes for a site without one), or nullptr.
    MemSite* find_mem_site(const uint8_t* host_addr, uint32_t span) const {
        if (host_addr < host_code) return nullptr;
        const uint32_t off = uint32_t(host_addr - host_code);
        uint32_t lo = 0, hi = num_mem_sites;  // first site starting after off
        while (lo < hi) {
            const uint32_t mid = (lo + hi) / 2;
            if (mem_sites[mid].host_offset() <= off) lo = mid + 1; else hi = mid;
        }
        if (lo == 0) return nullptr;
        MemSite* s = &mem_sites[lo - 1];
        return off < s->host_offset() + (s->patch_len() ? s->patch_len() : span) ? s : nullptr;
    }

    // Overwrite a padded site (patch_len >= 5) with JMP rel32 `target` and
    // NOP fill; it is not patchable afterwards (its faults are emulated).
    void patch_mem_site(MemSite& s, const uint8_t* target) const {
        uint8_t* p = host_code + s.host_offset();
        const int32_t rel = int32_t(target - (p + 5));
        p[0] = 0xE9;
        std::memcpy(p + 1, &rel, 4);
        std::memset(p + 5, 0x90, s.patch_len() - 5);
        s = MemSite::make(s.host_offset(), 0, false);
    }
};

// Two-level direct-mapped trace cache: page_map[eip >> 12][eip & 0xFFF].
// Level 1: fixed array indexed by (guest_page & L1_MASK).
// Level 2: per-page array of 4096 Trace* slots (one per byte), allocated on demand.
// Full guest_eip is verified on lookup to handle L1 aliasing.
struct TraceCache {
    static constexpr size_t L1_BITS = 15;                 // 32768 pages (128 MB)
    static constexpr size_t L1_SIZE = 1u << L1_BITS;
    static constexpr size_t L1_MASK = L1_SIZE - 1;
    // One slot per byte offset: traces may start at adjacent bytes (e.g.
    // after one-byte instructions, or one instruction per trace), and a
    // shared slot made them evict each other and be rebuilt over and over.
    static constexpr size_t L2_SIZE = 4096;

    struct PageTable {
        Trace* slots[L2_SIZE] = {};
    };

    PageTable* page_map[L1_SIZE] = {};

    TraceCache() = default;
    ~TraceCache() { destroy(); }

    // Free all page tables (destructor only — after this the cache is unusable).
    void destroy() {
        for (size_t i = 0; i < L1_SIZE; ++i) {
            delete page_map[i];
            page_map[i] = nullptr;
        }
    }

    // Mark every cached trace invalid and null all slots.
    // Page tables are kept allocated for reuse.
    void clear() {
        for (size_t i = 0; i < L1_SIZE; ++i) {
            if (!page_map[i]) continue;
            for (size_t j = 0; j < L2_SIZE; ++j) {
                Trace* t = page_map[i]->slots[j];
                if (t) { t->valid = false; page_map[i]->slots[j] = nullptr; }
            }
        }
    }

    void insert(Trace* t) {
        size_t l1 = (t->guest_eip >> 12) & L1_MASK;
        size_t l2 = t->guest_eip & 0xFFF;
        if (!page_map[l1]) page_map[l1] = new PageTable{};
        page_map[l1]->slots[l2] = t;
    }

    Trace* lookup(uint32_t eip) const {
        size_t l1 = (eip >> 12) & L1_MASK;
        if (!page_map[l1]) return nullptr;
        Trace* t = page_map[l1]->slots[eip & 0xFFF];
        return (t && t->guest_eip == eip) ? t : nullptr;
    }

    void invalidate(uint32_t eip) {
        size_t l1 = (eip >> 12) & L1_MASK;
        if (!page_map[l1]) return;
        size_t l2 = eip & 0xFFF;
        Trace* t = page_map[l1]->slots[l2];
        if (t && t->guest_eip == eip) {
            t->valid = false;
            page_map[l1]->slots[l2] = nullptr;
        }
    }
};
