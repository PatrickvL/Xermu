// Executor: guest memory — code-page write protection (SMC detection, also
// for writes from other threads), the page-table walk and block access to
// guest virtual memory.
#include "executor.hpp"
#include "log.hpp"
#include "jit_helpers.hpp"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <mutex>

// ---------------------------------------------------------------------------
// SMC page protection — mark code pages read-only, invalidate on write.
// ---------------------------------------------------------------------------

// Call fn(host_page) for every host mapping of RAM page `page`: the RAM
// view itself, any alias views in the fastmem window and the physical view
// when it is a mapping of its own (an identity remap), through which HLE
// code and devices write.
template <class Fn>
static void for_each_view(const Executor& exec, uint32_t page, Fn fn) {
    const platform::AliasedWindow& w = exec.fastmem_window;
    if (!w.base) { fn(exec.ram + page); return; }
    for (int i = 0; i < w.range_count; ++i) {
        const platform::WindowRange& r = w.ranges[i];
        if (r.view && page >= r.backing_offset && page - r.backing_offset < r.length)
            fn(static_cast<uint8_t*>(w.base) + r.offset + (page - r.backing_offset));
    }
    if (exec.phys && exec.phys != exec.ram) fn(exec.phys + page);
    if (const uint32_t va = exec.user_host_view(page)) fn(static_cast<uint8_t*>(w.base) + va);   // HLE paged user memory
}

uint32_t Executor::ram_pa_of_window_offset(uint64_t offset) const {
    const platform::AliasedWindow& w = fastmem_window;
    if (!w.base) return offset < ram_size ? uint32_t(offset) : ~0u;
    for (int i = 0; i < w.range_count; ++i) {
        const platform::WindowRange& r = w.ranges[i];
        if (r.view && offset >= r.offset && offset - r.offset < r.length)
            return uint32_t(r.backing_offset + (offset - r.offset));
    }
    // A host-mapped page of the HLE's paged user range (host_map_user).
    if (!user_host_va_.empty() && offset - USER_PAGED_BASE < USER_PAGED_SIZE) {
        const uint32_t pa = unpaged_alias(ctx, uint32_t(offset));
        if (pa != uint32_t(offset) && pa < ram_size && user_host_view(pa) == (uint32_t(offset) & ~0xFFFu)) return pa;
    }
    return ~0u;
}

void Executor::protect_code_page(uint32_t pa) {
    uint32_t page = pa & GUEST_PAGE_MASK;
    if (is_code_page(page)) return; // already protected
    if (is_self_check_page(page)) return;  // its traces check themselves
    if (stats) stats->add_shared(CpuStats::CODE_PAGE_PROTECTED);
    // (Under ram_watch_mutex_: a RAM watch lifted on another thread must see
    // the code page, or it would make the page writable after this.)
    std::lock_guard<std::mutex> lock(ram_watch_mutex_);
    set_code_page(page);
    protect_views(page, false);
}

void Executor::invalidate_code_page(uint32_t pa) {
    uint32_t page = pa & GUEST_PAGE_MASK;
    if (!is_code_page(page)) return;
    if (stats) stats->add_shared(CpuStats::CODE_PAGE_INVALIDATED);
    clear_code_page(page);
    // Make the page writable again, in every view (unless a write watch
    // keeps it protected).
    set_code_page_writable(page, !watch_armed(page));
    // Invalidate the traces with code on this physical page, whatever
    // virtual address they run at, and every jump into them.
    std::vector<uint32_t> gone;
    if ((page >> 12) < page_traces_.size()) {
        auto& list = page_traces_[page >> 12];
        for (Trace* t : list) {
            if (!t->valid) continue;
            // Its own outbound links too: the trace may still be running
            // (a store into its own page) and must not jump on.
            for (int j = 0; j < t->num_links; ++j) {
                auto& lk = t->links[j];
                if (lk.linked) {
                    int32_t zero = 0;
                    memcpy(lk.jmp_rel32, &zero, 4);
                    lk.linked = false;
                }
            }
            t->valid = false;
            gone.push_back(t->guest_eip);
        }
        list.clear();
        page_dropped_code_[page >> 12].clear();
    }
    if (!gone.empty()) {
        unlink_targets(gone);
        ibtc_clear();
    }
}

thread_local const Executor* Executor::tl_cpu_executor = nullptr;
thread_local bool Executor::tl_device_thread = false;

bool Executor::on_cpu_thread() const { return tl_cpu_executor == this; }

void Executor::code_page_written(uint32_t pa) {
    const uint32_t page = pa & GUEST_PAGE_MASK;
    // Only the CPU thread touches the trace lists.  Any other thread
    // queues the page, even while no run() is active: the CPU thread may
    // enter run() at any moment (lib86cpu's cpu_run_until runs in slices),
    // and run() takes the queue before its first trace.
    if (on_cpu_thread()) {
        invalidate_code_page(page);
        return;
    }
    std::lock_guard<std::mutex> lock(pending_mutex_);
    if (!is_code_page(page)) return;
    set_code_page_writable(page, !watch_armed(page));
    if (!page_pending(page)) {
        set_page_pending(page, true);
        pending_pages_.push_back(page);
    }
    pending_code_writes_.store(true, std::memory_order_release);
}

bool Executor::process_pending_code_writes() {
    std::vector<uint32_t> pages, rearm;
    {
        std::lock_guard<std::mutex> lock(pending_mutex_);
        pages.swap(pending_pages_);
        rearm.swap(pending_rearm_);
        for (uint32_t page : pages) set_page_pending(page, false);
        pending_code_writes_.store(false, std::memory_order_relaxed);
    }
    for (uint32_t page : pages) invalidate_code_page(page);
    // RAM watches held open for host writes (prepare_host_write): the
    // writes are done at a trace boundary.  Asked for again meanwhile:
    // protected now, and counted as written (a store after the cache's
    // hash was not caught).
    {
        std::lock_guard<std::mutex> lock(ram_watch_mutex_);
        for (uint32_t page : ram_host_pages_) {
            const uint32_t n = page >> 12;
            const uint8_t state = ram_watched_[n].load(std::memory_order_relaxed);
            if (state == RAM_HOST_WANT) {
                ram_watched_[n].store(RAM_WATCHED, std::memory_order_release);
                ram_write_gen_[n].fetch_add(1, std::memory_order_acq_rel);
                if (!is_code_page(page) && !watch_armed(page)) protect_views(page, false);
            } else if (state == RAM_HOST) {
                ram_watched_[n].store(RAM_LIFTED, std::memory_order_release);
            } else if (state == RAM_HOST_NEW) {
                ram_watched_[n].store(0, std::memory_order_release);
            }
        }
        ram_host_pages_.clear();
    }
    for (uint32_t page : rearm)
        for (int i = 0; i < watch_count_.load(std::memory_order_acquire); ++i)
            if (watches_[i].page == page) {
                std::lock_guard<std::mutex> lock(ram_watch_mutex_);
                watches_[i].armed.store(true, std::memory_order_release);
                protect_views(page, false);
            }
    if (!translation_reset_requested_) return false;
    translation_reset_requested_ = false;
    xlog::print(xlog::Level::warning, "[exec] thunk slab full, dropping all translations\n");
    reset_translations();
    return true;
}

// The trace's code bytes [lo, hi) on `page`.
void Executor::trace_code_on_page(const Trace* t, uint32_t page, uint32_t& lo, uint32_t& hi) {
    if ((t->code_pa & GUEST_PAGE_MASK) == page) {
        lo = t->code_pa;
        hi = t->code_pa + t->guest_len;
    } else {          // spilled over from the page before (or another one)
        const uint32_t first = GUEST_PAGE_SIZE - (t->code_pa & 0xFFF);
        lo = page;
        hi = page + (t->guest_len > first ? t->guest_len - first : GUEST_PAGE_SIZE);
    }
}

bool Executor::code_overlaps(uint32_t pa, uint32_t len) const {
    const uint32_t page = pa & GUEST_PAGE_MASK;
    if ((page >> 12) >= page_traces_.size()) return true;
    const uint32_t end = pa + len;
    for (const Trace* t : page_traces_[page >> 12]) {
        uint32_t lo, hi;
        trace_code_on_page(t, page, lo, hi);
        if (pa < hi && lo < end) return true;
    }
    // Code of traces a code-cache reset dropped (page_dropped_code_).
    for (const auto& [lo, hi] : page_dropped_code_[page >> 12])
        if (pa < hi && lo < end) return true;
    return false;
}

// Mark `t` invalid (it is built anew at its next dispatch) and cut its own
// links: it may be running.  The caller unlinks the traces jumping to it.
void Executor::drop_trace_links(Trace* t) {
    for (int j = 0; j < t->num_links; ++j) {
        auto& lk = t->links[j];
        if (lk.linked) {
            int32_t zero = 0;
            memcpy(lk.jmp_rel32, &zero, 4);
            lk.linked = false;
        }
    }
    t->valid = false;
}

// Paged window: an access at `eip` that no thunk can take (RMW, flags kept,
// a short site) met a page the window does not map (MMIO).  From now on that
// instruction resolves its accesses in line through the soft TLB, against
// the PA window (TraceBuilder::tlb_eips), instead of a host fault and an
// emulation each; `t`, which holds it, is built anew at its next dispatch.
// Cycle time does not change: the trace keeps its instructions.
void Executor::vwin_resolve_in_line(Trace* t, uint32_t eip) {
    vwin_tlb_eips_.insert(eip);
    if (!t->valid) return;
    drop_trace_links(t);
    unlink_targets({ t->guest_eip });
    ibtc_clear();
}

bool Executor::note_data_write_fault(uint32_t pa) {
    const uint32_t n = pa >> 12;
    if (n >= data_write_faults_.size() || ++data_write_faults_[n] < SELF_CHECK_THRESHOLD)
        return false;
    self_check_page_[n] = 1;
    ++self_check_pages_;
    xlog::print(xlog::Level::info, "[smc] page %08X: data written next to code, traces check themselves\n",
                pa & GUEST_PAGE_MASK);
    // Traces whose build looked at this page as the next one
    // (page_next_deps_): drop them, so they are built anew as they would be
    // now, whatever was built or flushed before.  They stay in their pages'
    // lists (code_overlaps); the pages keep their protection.
    std::vector<uint32_t> gone;
    for (Trace* t : page_next_deps_[n])
        if (t->valid) {
            drop_trace_links(t);
            gone.push_back(t->guest_eip);
        }
    page_next_deps_[n].clear();
    if (!gone.empty()) {
        unlink_targets(gone);
        ibtc_clear();
    }
    invalidate_code_page(pa);  // writable from now on; traces built anew
    return true;
}

bool Executor::self_check_ok(const Trace* t) const {
    const uint8_t* saved = check_pool_.data() + t->check_off;
    const uint32_t first = std::min<uint32_t>(t->guest_len, GUEST_PAGE_SIZE - (t->code_pa & 0xFFF));
    if (!in_ram(t->code_pa, first) || std::memcmp(phys + t->code_pa, saved, first) != 0)
        return false;
    if (t->guest_len == first) return true;
    const uint32_t rest = t->guest_len - first;
    return t->spill_pa != ~0u && in_ram(t->spill_pa, rest) &&
           std::memcmp(phys + t->spill_pa, saved + first, rest) == 0;
}

void Executor::protect_views(uint32_t page, bool writable) {
    // Protected again for any reason: no longer "lifted by a RAM watch".
    const uint32_t n = page >> 12;
    if (!writable && n < RAM_PAGES && ram_watched_[n].load(std::memory_order_relaxed) == RAM_LIFTED)
        ram_watched_[n].store(0, std::memory_order_release);
    for_each_view(*this, page & GUEST_PAGE_MASK, [writable](uint8_t* p) {
        platform::protect_pages(p, GUEST_PAGE_SIZE, writable);
    });
    if (n < pa_ro_.size()) vwin_protect_pa(page, writable);
}

void Executor::set_code_page_writable(uint32_t page, bool writable) {
    // Every protection change of a page runs under ram_watch_mutex_ (lock
    // order: pending_mutex_, then this).  A page watched by
    // watch_ram_writes() stays protected.
    std::lock_guard<std::mutex> lock(ram_watch_mutex_);
    if (writable && ram_write_watched(page)) return;
    protect_views(page, writable);
}

// ---------------------------------------------------------------------------
// RAM write tracking for host caches (see Executor::watch_ram_writes).
// ---------------------------------------------------------------------------

void Executor::watch_ram_writes(uint32_t pa, uint32_t size) {
    if (!size || pa >= ram_size) return;
    if (size > ram_size - pa) size = ram_size - pa;
    const uint32_t first = pa >> 12, last = uint32_t((uint64_t(pa) + size - 1) >> 12);
    std::lock_guard<std::mutex> lock(ram_watch_mutex_);
    for (uint32_t n = first; n <= last; ++n) {
        const uint8_t state = ram_watched_[n].load(std::memory_order_relaxed);
        if (state == RAM_HOST || state == RAM_HOST_WANT || state == RAM_HOST_NEW) {   // a host write in progress: protected later
            ram_watched_[n].store(RAM_HOST_WANT, std::memory_order_release);
            continue;
        }
        if (ram_watched_[n].exchange(RAM_WATCHED, std::memory_order_acq_rel) == RAM_WATCHED) continue;
        if (is_code_page(n << 12) || watch_armed(n << 12)) continue;   // protected already
        protect_views(n << 12, false);
    }
}

void Executor::watch_gpu_reads(uint32_t pa, uint32_t size) {
    if (!size || pa >= ram_size) return;
    if (size > ram_size - pa) size = ram_size - pa;
    const uint32_t first = pa >> 12, last = uint32_t((uint64_t(pa) + size - 1) >> 12);
    {
        std::lock_guard<std::mutex> lock(ram_watch_mutex_);
        // Each page is listed at most once (GPU_READ_LISTED): the fault
        // handler never grows the list.
        if (gpu_lifted_.capacity() < RAM_PAGES) { gpu_lifted_.reserve(RAM_PAGES); gpu_rearm_.reserve(RAM_PAGES); }
        for (uint32_t n = first; n <= last; ++n)
            if (!ram_gpu_read_[n].load(std::memory_order_relaxed)) ram_gpu_read_[n].store(GPU_READ, std::memory_order_relaxed);
    }
    watch_ram_writes(pa, size);
}

// (CPU thread, possibly inside the fault handler of the kick's MMIO store:
// no allocation, the two lists keep their capacity.)
void Executor::rearm_gpu_reads() {
    {
        std::lock_guard<std::mutex> lock(ram_watch_mutex_);
        if (gpu_lifted_.empty()) return;
        for (uint32_t p : gpu_lifted_) ram_gpu_read_[p >> 12].store(GPU_READ, std::memory_order_relaxed);
        gpu_lifted_.swap(gpu_rearm_);
    }
    for (uint32_t p : gpu_rearm_) watch_ram_writes(p, 0x1000u);
    gpu_rearm_.clear();
}

void Executor::ram_host_write(uint32_t pa) {
    const uint32_t n = pa >> 12;
    if (n >= RAM_PAGES) return;
    // (Under the lock even for a page nobody watches: a watch asked for on
    // another thread before the host write lands must wait for it too.)
    std::lock_guard<std::mutex> lock(ram_watch_mutex_);
    const uint8_t state = ram_watched_[n].load(std::memory_order_relaxed);
    if (state == RAM_HOST || state == RAM_HOST_WANT || state == RAM_HOST_NEW) return;   // (already held open)
    if (state == 0) {             // writable already: only held
        ram_watched_[n].store(RAM_HOST_NEW, std::memory_order_release);
        ram_host_pages_.push_back(n << 12);
        pending_code_writes_.store(true, std::memory_order_release);
        return;
    }
    if (state == RAM_WATCHED) {
        ram_write_gen_[n].fetch_add(1, std::memory_order_acq_rel);
        ram_watch_faults.fetch_add(1, std::memory_order_relaxed);
    }
    // Writable until the next trace boundary (a host syscall writing here
    // must not meet a re-armed watch: EFAULT).
    ram_watched_[n].store(RAM_HOST, std::memory_order_release);
    if (!is_code_page(n << 12) && !watch_armed(n << 12)) protect_views(n << 12, true);
    ram_host_pages_.push_back(n << 12);
    pending_code_writes_.store(true, std::memory_order_release);
}

bool Executor::ram_watch_written(uint32_t pa) {
    const uint32_t n = pa >> 12;
    if (n >= RAM_PAGES || ram_watched_[n].load(std::memory_order_acquire) == 0) return false;   // (no lock)
    std::lock_guard<std::mutex> lock(ram_watch_mutex_);
    // Lifted by another store meanwhile: that one made it writable (unless
    // code or a write watch keep it protected, which the caller handles).
    const uint8_t state = ram_watched_[n].load(std::memory_order_relaxed);
    if (state != RAM_WATCHED) return state != 0;   // lifted, or held open for a host write
    ram_write_gen_[n].fetch_add(1, std::memory_order_acq_rel);
    ram_watch_faults.fetch_add(1, std::memory_order_relaxed);
    const bool lift = !is_code_page(n << 12) && !watch_armed(n << 12);
    if (ram_gpu_read_[n].load(std::memory_order_relaxed) == GPU_READ) {
        ram_gpu_read_[n].store(GPU_READ_LISTED, std::memory_order_relaxed);
        gpu_lifted_.push_back(n << 12);   // (within the capacity reserved: at most one entry per page)
    }
    // LIFTED only while this mechanism keeps the page writable: a later
    // fault on it for another reason is not resumed blindly.
    ram_watched_[n].store(lift ? RAM_LIFTED : 0, std::memory_order_release);
    if (lift) protect_views(n << 12, true);
    return true;
}

// ---------------------------------------------------------------------------
// Write watches (see Executor::watch_page).
// ---------------------------------------------------------------------------

bool Executor::watch_page(uint32_t pa) {
    const uint32_t page = pa & GUEST_PAGE_MASK;
    if (page >= ram_size) return false;
    const int n = watch_count_.load(std::memory_order_relaxed);
    for (int i = 0; i < n; ++i)
        if (watches_[i].page == page) return true;
    if (n == MAX_WATCHED_PAGES) return false;
    std::lock_guard<std::mutex> lock(ram_watch_mutex_);   // (see protect_code_page)
    watches_[n].page = page;
    watches_[n].armed.store(true, std::memory_order_release);
    watch_count_.store(n + 1, std::memory_order_release);
    protect_views(page, false);
    return true;
}

void Executor::unwatch_all() {
    const int n = watch_count_.exchange(0, std::memory_order_acq_rel);
    for (int i = 0; i < n; ++i) {
        watches_[i].armed.store(false, std::memory_order_relaxed);
        if (!is_code_page(watches_[i].page)) set_code_page_writable(watches_[i].page, true);
    }
    std::lock_guard<std::mutex> lock(pending_mutex_);
    pending_rearm_.clear();
}

bool Executor::watch_armed(uint32_t page) const {
    page &= GUEST_PAGE_MASK;
    const int n = watch_count_.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i)
        if (watches_[i].page == page) return watches_[i].armed.load(std::memory_order_acquire);
    return false;
}

bool Executor::watched_page_written(uint32_t pa) {
    const uint32_t page = pa & GUEST_PAGE_MASK;
    const int n = watch_count_.load(std::memory_order_acquire);
    int i = 0;
    while (i < n && watches_[i].page != page) ++i;
    if (i == n || !watches_[i].armed.exchange(false, std::memory_order_acq_rel)) return false;
    {
        std::lock_guard<std::mutex> lock(pending_mutex_);
        // A code page stays protected for SMC detection; the caller handles it.
        if (!is_code_page(page)) set_code_page_writable(page, true);
        pending_rearm_.push_back(page);
        pending_code_writes_.store(true, std::memory_order_release);
    }
    if (on_watched_write) on_watched_write(*this, pa, watch_user);
    return true;
}

bool Executor::register_trace_code(Trace* t, uint32_t code_pa, const uint8_t* bytes) {
    t->code_pa    = code_pa;
    t->spill_pa   = ~0u;
    t->self_check = is_self_check_page(code_pa);
    t->compute_streak = 0;
    t->mem_use_known = false;
    t->countdown = 0;
    auto add = [&](uint32_t pa) {
        if (pa >= ram_size || (pa >> 12) >= page_traces_.size()) return;
        page_traces_[pa >> 12].push_back(t);
        protect_code_page(pa);
    };
    add(code_pa);
    // The last instruction may continue on the next page.
    if ((code_pa & 0xFFF) + t->guest_len > GUEST_PAGE_SIZE) {
        const uint32_t next_pa = next_code_page(t->guest_eip, code_pa);
        if (next_pa != ~0u) {
            t->spill_pa = next_pa & GUEST_PAGE_MASK;
            t->self_check |= is_self_check_page(next_pa);
            add(next_pa);
        }
    }
    // The code bytes on each page: [code_pa, +first), then [spill_pa, +rest).
    const uint32_t first = std::min<uint32_t>(t->guest_len, GUEST_PAGE_SIZE - (code_pa & 0xFFF));
    const uint32_t rest  = t->guest_len - first;
    const bool spill_ram = rest && t->spill_pa != ~0u && in_ram(t->spill_pa, rest);
    if (t->self_check) {
        // Save the code bytes for the entry check: those it was built from,
        // so that a write since then fails the check.
        t->check_off = uint32_t(check_pool_.size());
        check_pool_.insert(check_pool_.end(), bytes, bytes + t->guest_len);
    }
    // Writes to a protected page fault and invalidate the page from here
    // on; one that came in before the protection, after the bytes were
    // read, did not.  (A self-check page is never protected: its traces
    // check themselves on entry.)
    if (in_ram(code_pa, first) && std::memcmp(phys + code_pa, bytes, first) != 0) return false;
    if (spill_ram && std::memcmp(phys + t->spill_pa, bytes + first, rest) != 0) return false;
    return true;
}

uint32_t Executor::next_code_page(uint32_t eip, uint32_t code_pa) {
    const uint32_t next_va = (eip | 0xFFF) + 1;
    if (!paging_enabled()) return in_user_paged(ctx, next_va) ? unpaged_alias(ctx, next_va) : (code_pa | 0xFFF) + 1;
    // Only a look-up (walk_va): no CR2, A bits or TLB fill.  Whether and
    // when a trace is built depends on the host (code cache flushes, links,
    // paged fastmem), which guest-visible state must not.
    return peek_va(next_va);
}

// ---------------------------------------------------------------------------
// VA → PA page-table walk (32-bit non-PAE, 4 KB pages).
//
// Page directory: 1024 × 4-byte entries at PA = CR3 & ~0xFFF.
//   PDE[31:12] = page table PA base
//   PDE[7]     = PS (page size): 1 = 4 MB page (direct map), 0 = 4 KB page table
//   PDE[0]     = P (present)
//
// Page table (if PS=0): 1024 × 4-byte entries.
//   PTE[31:12] = physical page base
//   PTE[1]     = R/W (0 = read-only)
//   PTE[0]     = P (present)
//
// Returns PA on success, ~0u on fault.
// On fault: sets CR2 = faulting VA.  The caller should deliver #PF (vector 14)
// with an appropriate error code.
// ---------------------------------------------------------------------------

uint32_t Executor::walk_va(uint32_t va, bool is_write) const {
    const uint32_t pde_pa = alias_pa(ctx, ctx.cr3 & GUEST_PAGE_MASK) + ((va >> 22) & 0x3FF) * 4;
    if (!in_ram(pde_pa, 4)) return ~0u;
    uint32_t pde;
    memcpy(&pde, phys + pde_pa, 4);
    if (!(pde & PTE_PRESENT)) return ~0u;
    if (pde & PDE_PS) {
        if (is_write && !(pde & PTE_RW)) return ~0u;
        return alias_pa(ctx, (pde & PDE_4MB_BASE) | (va & PDE_4MB_OFF));
    }
    const uint32_t pt_pa = alias_pa(ctx, pde & GUEST_PAGE_MASK) + ((va >> 12) & 0x3FF) * 4;
    if (!in_ram(pt_pa, 4)) return ~0u;
    uint32_t pte;
    memcpy(&pte, phys + pt_pa, 4);
    if (!(pte & PTE_PRESENT) || (is_write && !(pte & PTE_RW))) return ~0u;
    return alias_pa(ctx, (pte & GUEST_PAGE_MASK) | (va & 0xFFF));
}

uint32_t Executor::translate_va(uint32_t va, bool is_write) {
    // Software TLB lookup.
    {
        const uint32_t tlb_idx = (va >> 12) & tlb.mask;
        uint32_t pa;
        if (SoftTlb::lookup(is_write ? tlb.write_tlb[tlb_idx] : tlb.read_tlb[tlb_idx], va, pa)) return pa;
    }

    uint32_t pdir_pa = alias_pa(ctx, ctx.cr3 & GUEST_PAGE_MASK);
    uint32_t pdi     = (va >> 22) & 0x3FF;
    uint32_t pti     = (va >> 12) & 0x3FF;

    // Read PDE
    uint32_t pde_pa = pdir_pa + pdi * 4;
    if (!in_ram(pde_pa, 4)) goto fault_np;
    uint32_t pde;
    memcpy(&pde, phys + pde_pa, 4);

    if (!(pde & PTE_PRESENT)) goto fault_np;

    // 4 MB page (PS=1)?
    if (pde & PDE_PS) {
        uint32_t pa = alias_pa(ctx, (pde & PDE_4MB_BASE) | (va & PDE_4MB_OFF));
        if (is_write && !(pde & PTE_RW)) goto fault_prot;
        if (!(pde & PTE_ACCESSED) || (is_write && !(pde & PTE_DIRTY))) {
            pde |= PTE_ACCESSED;
            if (is_write) pde |= PTE_DIRTY;
            memcpy(phys + pde_pa, &pde, 4);
        }
        tlb.fill(va, pa, is_write);   // a write walk fills the read TLB too
        return pa;
    }

    // 4 KB page table
    {
        uint32_t pt_pa = alias_pa(ctx, (pde & GUEST_PAGE_MASK)) + pti * 4;
        if (!in_ram(pt_pa, 4)) goto fault_np;
        uint32_t pte;
        memcpy(&pte, phys + pt_pa, 4);

        if (!(pte & PTE_PRESENT)) goto fault_np;
        if (is_write && !(pte & PTE_RW)) goto fault_prot;

        uint32_t pa = alias_pa(ctx, (pte & GUEST_PAGE_MASK) | (va & 0xFFF));

        bool need_pde_update = !(pde & PTE_ACCESSED);
        bool need_pte_update = !(pte & PTE_ACCESSED) || (is_write && !(pte & PTE_DIRTY));
        if (need_pde_update) {
            pde |= PTE_ACCESSED;
            memcpy(phys + pde_pa, &pde, 4);
        }
        if (need_pte_update) {
            pte |= PTE_ACCESSED;
            if (is_write) pte |= PTE_DIRTY;
            memcpy(phys + pt_pa, &pte, 4);
        }

        tlb.fill(va, pa, is_write);
        return pa;
    }

fault_prot:
    ctx.cr2 = va;
    ctx.pf_error_code = 1u | (is_write ? 2u : 0u);  // P=1 (present), W/R, U/S=0
    return ~0u;

fault_np:
    ctx.cr2 = va;
    ctx.pf_error_code = (is_write ? 2u : 0u);  // P=0 (not present), W/R, U/S=0
    return ~0u;
}

// ---------------------------------------------------------------------------
// Block memory read: copy 'size' bytes from guest VA to host buffer.
// Handles paging translation and page boundary crossings.
// Returns false if any page translation faults.
// ---------------------------------------------------------------------------

bool Executor::read_guest_block(uint32_t va, uint32_t size, void* buf) {
    auto* dst = static_cast<uint8_t*>(buf);
    while (size > 0) {
        uint32_t pa;
        if (paging_enabled()) {
            pa = translate_va(va, /*is_write=*/false);
            if (pa == ~0u) return false;
        } else {
            pa = unpaged_alias(ctx, va);
        }
        if (pa >= ram_size) return false;

        uint32_t page_remain = GUEST_PAGE_SIZE - (pa & (GUEST_PAGE_SIZE - 1));
        uint32_t chunk = (size < page_remain) ? size : page_remain;
        memcpy(dst, phys + pa, chunk);
        dst  += chunk;
        va   += chunk;
        size -= chunk;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Block memory write: copy 'size' bytes from host buffer to guest VA.
// Handles paging translation and page boundary crossings.
// Returns false if any page translation faults.
// ---------------------------------------------------------------------------

bool Executor::write_guest_block(uint32_t va, uint32_t size, const void* buf) {
    auto* src = static_cast<const uint8_t*>(buf);
    while (size > 0) {
        uint32_t pa;
        if (paging_enabled()) {
            pa = translate_va(va, /*is_write=*/true);
            if (pa == ~0u) return false;
        } else {
            pa = unpaged_alias(ctx, va);
        }
        if (pa >= ram_size) return false;

        uint32_t page_remain = GUEST_PAGE_SIZE - (pa & (GUEST_PAGE_SIZE - 1));
        uint32_t chunk = (size < page_remain) ? size : page_remain;
        memcpy(phys + pa, src, chunk);
        src  += chunk;
        va   += chunk;
        size -= chunk;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Paged fastmem: guest pages mapped at their virtual addresses (vwin_).
// ---------------------------------------------------------------------------

void Executor::vwin_init() {
    // On by default (guest kernels, fastmem, a host that maps 4 KB pages);
    // XERMU_PAGED_FASTMEM=0 keeps the soft-TLB lookup (A/B checks).
    if (const char* env = std::getenv("XERMU_PAGED_FASTMEM"); env && std::atoi(env) == 0) return;
    if (memory_mode != MemoryMode::fastmem || hle_handler ||
        platform::window_map_granule(fastmem_window) != GUEST_PAGE_SIZE)
        return;
    vwin_ = platform::create_vwindow(fastmem_window);
    if (!vwin_.base) {
        xlog::print(xlog::Level::warning, "[mem] no window for paged fastmem: soft TLB\n");
        return;
    }
    vwin_page_.assign(size_t(1) << 20, 0);
    vwin_alias_.assign(ram_size >> 12, {});
    ctx.paged_fastmem = true;
    xlog::print(xlog::Level::info, "[mem] paged fastmem: guest pages mapped at %p\n", vwin_.base);
}

Executor::VwinFault Executor::vwin_fault_in(uint32_t va, bool is_write, uint32_t& pa_out) {
    // The walk the TLB path would make (a TLB hit, or A/D bits, #PF, CR2).
    const StopReason was = ctx.stop_reason;
    const uint32_t pa = translate_va_jit(&ctx, va, is_write);
    if (ctx.stop_reason != was) return VwinFault::page_fault;
    pa_out = pa;
    const uint32_t ram_pa = pa < ram_size ? pa : ram_pa_of_window_offset(pa);
    if (ram_pa == ~0u || (ram_pa >> 12) >= vwin_alias_.size()) return VwinFault::not_ram;
    const uint32_t vpn = va >> 12, n = ram_pa >> 12;

    std::lock_guard<std::mutex> lock(ram_watch_mutex_);
    uint32_t e = vwin_page_[vpn];
    if ((e & VW_MAPPED) && (e >> 12) != n) {   // a walk to another page (the TLB missed a stale entry)
        vwin_unmap_locked(vpn);
        e = 0;
    }
    if (is_write) e |= VW_WRITE_OK;
    const bool rw = (e & VW_WRITE_OK) && !pa_ro_[n];
    const auto prot = rw ? platform::WindowProt::read_write : platform::WindowProt::read;
    if (e & VW_MAPPED) {
        if (rw != ((e & VW_RW) != 0) && !platform::window_protect(vwin_, uint64_t(vpn) << 12, GUEST_PAGE_SIZE, prot))
            return VwinFault::failed;
    } else {
        if (!platform::window_map(vwin_, uint64_t(vpn) << 12, uint64_t(n) << 12, GUEST_PAGE_SIZE, prot))
            return VwinFault::failed;
        vwin_alias_[n].push_back(vpn);
        ++vwin_maps;
    }
    vwin_page_[vpn] = (n << 12) | VW_MAPPED | (e & VW_WRITE_OK) | (rw ? uint32_t(VW_RW) : 0u);
    if (is_write && !rw) {
        pa_out = (n << 12) | (va & 0xFFF);
        return VwinFault::protected_write;
    }
    return VwinFault::mapped;
}

void Executor::vwin_unmap_locked(uint32_t vpn) {
    const uint32_t e = vwin_page_[vpn];
    if (!(e & VW_MAPPED)) return;
    platform::window_unmap(vwin_, uint64_t(vpn) << 12, GUEST_PAGE_SIZE);
    auto& list = vwin_alias_[e >> 12];
    for (size_t i = 0; i < list.size(); ++i)
        if (list[i] == vpn) { list[i] = list.back(); list.pop_back(); break; }
    vwin_page_[vpn] = 0;
}

void Executor::vwin_flush_va(uint32_t va) {
    std::lock_guard<std::mutex> lock(ram_watch_mutex_);
    vwin_unmap_locked(va >> 12);
}

void Executor::vwin_flush_all() {
    std::lock_guard<std::mutex> lock(ram_watch_mutex_);
    ++vwin_flushes;
    const bool one_call = platform::window_unmap_all(vwin_);
    for (auto& list : vwin_alias_) {
        for (const uint32_t vpn : list) {
            if (!one_call) platform::window_unmap(vwin_, uint64_t(vpn) << 12, GUEST_PAGE_SIZE);
            vwin_page_[vpn] = 0;
        }
        list.clear();
    }
}

void Executor::vwin_protect_pa(uint32_t page, bool writable) {
    const uint32_t n = page >> 12;
    pa_ro_[n] = !writable;
    if (!vwin_on()) return;
    for (const uint32_t vpn : vwin_alias_[n]) {
        uint32_t& e = vwin_page_[vpn];
        const bool rw = writable && (e & VW_WRITE_OK);
        if (rw == ((e & VW_RW) != 0)) continue;
        platform::window_protect(vwin_, uint64_t(vpn) << 12, GUEST_PAGE_SIZE,
                                 rw ? platform::WindowProt::read_write : platform::WindowProt::read);
        e = rw ? (e | VW_RW) : (e & ~uint32_t(VW_RW));
    }
}
