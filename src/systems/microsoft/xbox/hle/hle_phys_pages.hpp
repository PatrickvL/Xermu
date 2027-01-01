#pragma once
// The HLE kernel's physical pages, handed out as the stock kernel does
// (doc/design/memory-manager.md): 32 free lists by page colour, taken
// from their heads round-robin; pages given back at the head (paged
// memory) or the tail (contiguous memory); contiguous memory found by a
// top-down search that may take paged pages, which the caller then moves.
// Free pages under the XBE image's virtual range (where the stock kernel
// has the image itself) are held in reserve lists: contiguous memory takes
// them as any free page, paged memory only once the free lists are empty.
// Host-side arrays only: the guest sees no page frame database.
#include <cstdint>
#include <vector>

namespace xbe {

struct PhysPages {
    static constexpr uint16_t END = 0xFFFFu;
    static constexpr uint32_t NONE = ~0u;
    static constexpr uint32_t COLOURS = 32;
    enum State : uint8_t {
        ABSENT,      // not RAM the allocator manages
        FREE,        // in its colour's free list
        RESERVE,     // free, in its colour's reserve list
        PAGED,       // paged memory: mapped at `va`, movable while unlocked
        CONTIG,      // contiguous memory (reached at 0x80000000 + PA)
        FIXED,       // kept by the system, never handed out
    };
    // Where a paged page is mapped (how relocation maps it again).
    enum Kind : uint8_t { SYS, USER, IMAGE };
    // The stock kernel's busy types (MmQueryStatistics, PFN map comparison).
    enum Busy : uint8_t { STACK = 1, POOL = 4, VIRTUAL = 5, SYSTEM = 6, EXEC = 7 };

    std::vector<uint8_t> state, kind, busy;
    std::vector<uint32_t> va;
    // Free pages: the list links.  Paged pages: `next` is the first page of
    // the run the page was taken with (pages the HLE reaches as one block
    // of RAM, moved together), `prev` the run's length.
    std::vector<uint16_t> next, prev, locks;
    // Lists 0..31 free pages by colour, 32..63 the reserve.
    uint16_t head[2 * COLOURS], tail[2 * COLOURS];
    uint32_t cursor = 0, free_count = 0, reserve_count = 0;
    uint32_t used_by_busy[16] = {};

    uint32_t size() const { return uint32_t(state.size()); }
    void init(uint32_t pages) {
        state.assign(pages, ABSENT);
        kind.assign(pages, 0);
        busy.assign(pages, 0);
        va.assign(pages, 0);
        next.assign(pages, END);
        prev.assign(pages, END);
        locks.assign(pages, 0);
        for (uint32_t c = 0; c < 2 * COLOURS; ++c) head[c] = tail[c] = END;
        cursor = free_count = reserve_count = 0;
        for (uint32_t& n : used_by_busy) n = 0;
    }
    // Links hold the page's index within its colour.
    static uint32_t page_of(uint16_t link, uint32_t colour) { return (uint32_t(link) << 5) | colour; }

    uint32_t list_of(uint32_t p) const { return (p & 31) | (state[p] == RESERVE ? COLOURS : 0); }
    // Page `p`, its state set (FREE or RESERVE), joins its list.
    void link(uint32_t p, bool at_head) {
        const uint32_t c = list_of(p);
        const uint16_t me = uint16_t(p >> 5);
        if (head[c] == END) {
            next[p] = prev[p] = END;
            head[c] = tail[c] = me;
        } else if (at_head) {
            prev[p] = END;
            next[p] = head[c];
            prev[page_of(head[c], c & 31)] = me;
            head[c] = me;
        } else {
            next[p] = END;
            prev[p] = tail[c];
            next[page_of(tail[c], c & 31)] = me;
            tail[c] = me;
        }
        ++(c < COLOURS ? free_count : reserve_count);
    }
    void unlink(uint32_t p) {
        const uint32_t c = list_of(p), colour = p & 31;
        if (prev[p] == END) head[c] = next[p];
        else next[page_of(prev[p], colour)] = next[p];
        if (next[p] == END) tail[c] = prev[p];
        else prev[page_of(next[p], colour)] = prev[p];
        --(c < COLOURS ? free_count : reserve_count);
    }
    bool is_free(uint32_t p) const { return p < size() && (state[p] == FREE || state[p] == RESERVE); }

    // A free page leaves the free memory as `s` (O(1)).
    void take_free(uint32_t p, State s) {
        unlink(p);
        state[p] = s;
    }
    // Page `p` (not free) becomes free, at its list's head or tail (the
    // reserve's with `reserve`).
    void make_free(uint32_t p, bool at_head, bool reserve) {
        if (state[p] == PAGED && busy[p] < 16) --used_by_busy[busy[p]];
        locks[p] = 0;
        state[p] = reserve ? RESERVE : FREE;
        link(p, at_head);
    }
    // A free page moves to the reserve (O(1)).
    void to_reserve(uint32_t p) {
        if (state[p] != FREE) return;
        unlink(p);
        state[p] = RESERVE;
        link(p, true);
    }
    void set_paged(uint32_t p, Kind k, Busy b, uint32_t at, uint32_t first, uint32_t len) {
        state[p] = PAGED;
        kind[p] = k;
        busy[p] = b;
        va[p] = at;
        next[p] = uint16_t(first);
        prev[p] = uint16_t(len);
        ++used_by_busy[b];
    }
    // Any free page (O(1): the head of the next non-empty list from the
    // colour cursor, the reserve's once the free lists are empty), as paged
    // memory mapped at `at`; NONE if none.
    uint32_t take(Kind k, Busy b, uint32_t at) {
        const uint32_t base = free_count ? 0 : COLOURS;
        for (uint32_t i = 0; i < COLOURS; ++i) {
            const uint32_t c = (cursor + i) & 31;
            if (head[base + c] == END) continue;
            const uint32_t p = page_of(head[base + c], c);
            unlink(p);
            set_paged(p, k, b, at, p, 1);
            cursor = (c + 1) & 31;
            return p;
        }
        return NONE;
    }
    // `n` free pages in a row, aligned to `align` pages, as one run of
    // paged memory mapped from `at` (blocks the HLE reaches as one piece of
    // RAM, or hosts whose views map only larger units); NONE if none.  The
    // run page-by-page taking would give when it exists, else the lowest
    // (of free pages, else of free and reserve ones).
    // Scans: not for the paths that run often.
    uint32_t take_run(uint32_t n, uint32_t align, Kind k, Busy b, uint32_t at) {
        // First the pages `n` takes in a row would give (each the head of
        // its colour's list, in order): the run then leaves the lists as
        // page-by-page taking does.
        if (align == 1)
            for (uint32_t i = 0; i < COLOURS; ++i) {
                const uint32_t c = (cursor + i) & 31;
                if (head[c] == END) continue;
                const uint32_t s = page_of(head[c], c);
                uint32_t j = 0;
                while (j < n && s + j < size() && state[s + j] == FREE && head[(s + j) & 31] == uint16_t((s + j) >> 5)) ++j;
                if (j < n) break;
                for (j = 0; j < n; ++j) {
                    unlink(s + j);
                    set_paged(s + j, k, b, at + (j << 12), s, n);
                }
                cursor = (s + n) & 31;
                return s;
            }
        for (const bool any : {false, true})
            for (uint32_t s = 0; s + n <= size(); s += align) {
                uint32_t i = 0;
                while (i < n && (state[s + i] == FREE || (any && state[s + i] == RESERVE))) ++i;
                if (i < n) continue;
                for (i = 0; i < n; ++i) {
                    unlink(s + i);
                    set_paged(s + i, k, b, at + (i << 12), s, n);
                }
                return s;
            }
        return NONE;
    }
    // A contiguous request may take a page that is free or paged and not
    // locked (its run's other pages are checked when it moves).
    bool acceptable(uint32_t p) const {
        return state[p] == FREE || state[p] == RESERVE || (state[p] == PAGED && !locks[p]);
    }
    // The stock kernel's top-down search: the first window of `n` pages,
    // aligned to `align` pages, within [lo, hi] (pages), whose pages are all
    // acceptable; a page that is not restarts below it.  NONE if none.
    uint32_t find_window(uint32_t n, uint32_t align, uint32_t lo, uint32_t hi) const {
        if (!n || hi >= size()) return NONE;
        const uint32_t span = (n + align - 1) / align * align;   // n rounded up to the alignment
        int64_t top = int64_t(hi) + 1;                            // the search's exclusive upper end
        for (;;) {
            const int64_t start = (top / align) * align - span;
            if (start < int64_t(lo)) return NONE;
            int64_t q = start + n - 1;
            while (q >= start && acceptable(uint32_t(q))) --q;
            if (q < start) return uint32_t(start);
            top = q;
        }
    }
};

// Save states (doc/design/save-states.md): every field is the guest's.
template<class Ar> void state(Ar& ar, PhysPages& p) {
    ar(p.state, p.kind, p.busy, p.va, p.next, p.prev, p.locks, p.head, p.tail, p.cursor, p.free_count,
       p.reserve_count, p.used_by_busy);
}

}  // namespace xbe
