// Executor: guest memory — code-page write protection (SMC detection, also
// for writes from other threads), the page-table walk and block access to
// guest virtual memory.
#include <chrono>
#include "executor.hpp"
#include "log.hpp"
#include "jit_helpers.hpp"
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <mutex>

// ---------------------------------------------------------------------------
// SMC page protection — mark code pages read-only, invalidate on write.
// ---------------------------------------------------------------------------

// Call fn(host, length) for every host mapping of RAM bytes [lo, lo + len)
// (whole pages): the RAM view itself, any alias views in the fastmem window
// and the physical view when it is a mapping of its own (an identity
// remap), through which HLE code and devices write.  Each contiguous host
// range gets one call: a window range covers its part of [lo, lo + len);
// the HLE's paged user views join while their VAs are adjacent too (not on
// Windows: each page there is a view of its own, and VirtualProtect stays
// within one view).
template <class Fn>
static void for_each_view(const Executor& exec, uint32_t lo, uint32_t len, Fn fn) {
    const platform::AliasedWindow& w = exec.fastmem_window;
    if (!w.base) { fn(exec.ram + lo, len, -1); return; }
    const uint64_t hi = uint64_t(lo) + len;
    for (int i = 0; i < w.range_count; ++i) {
        const platform::WindowRange& r = w.ranges[i];
        if (!r.view) continue;
        const uint64_t a = std::max<uint64_t>(lo, r.backing_offset);
        const uint64_t b = std::min<uint64_t>(hi, r.backing_offset + r.length);
        if (a < b) fn(static_cast<uint8_t*>(w.base) + r.offset + (a - r.backing_offset), size_t(b - a), i);
    }
    if (exec.phys && exec.phys != exec.ram) fn(exec.phys + lo, len, Executor::VIEW_PHYS);
    // HLE paged user memory: a VA per page.
    uint32_t va_first = 0, va_len = 0;
    for (uint32_t page = lo; page < hi; page += GUEST_PAGE_SIZE) {
        const uint32_t va = exec.user_host_view(page);
#ifndef _WIN32
        if (va && va_len && va == va_first + va_len) { va_len += GUEST_PAGE_SIZE; continue; }
#endif
        if (va_len) fn(static_cast<uint8_t*>(w.base) + va_first, va_len, -1);
        va_first = va;
        va_len   = va ? GUEST_PAGE_SIZE : 0;
    }
    if (va_len) fn(static_cast<uint8_t*>(w.base) + va_first, va_len, -1);
}

uint32_t Executor::ram_pa_of_window_offset(uint64_t offset) const {
    const platform::AliasedWindow& w = fastmem_window;
    if (!w.base) return offset < ram_size ? uint32_t(offset) : ~0u;
    for (int i = 0; i < w.range_count; ++i) {
        const platform::WindowRange& r = w.ranges[i];
        if (r.view && offset >= r.offset && offset - r.offset < r.length)
            return uint32_t(r.backing_offset + (offset - r.offset));
    }
    // A host-mapped page of the HLE's paged user range or system region (host_map_user).
    if (!user_host_va_.empty() && offset < 0x100000000ull && host_mappable(uint32_t(offset), 1)) {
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
    code_gen_.fetch_add(1, std::memory_order_relaxed);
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
                if (lk.linked) lk.unlink();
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
                {
                    std::lock_guard<std::mutex> lock(ram_watch_mutex_);
                    watches_[i].armed.store(true, std::memory_order_release);
                    protect_views(page, false);
                }
                if (on_watch_rearmed) on_watch_rearmed(*this, page, watch_user);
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
        if (lk.linked) lk.unlink();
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

std::vector<Executor::CodePage> Executor::code_footprint() const {
    std::vector<CodePage> out;
    for (uint32_t n = 0; n < page_traces_.size() && n < page_dropped_code_.size(); ++n) {
        if (page_traces_[n].empty() && page_dropped_code_[n].empty()) continue;
        CodePage p;
        p.page = n;
        p.protect = is_code_page(n << 12);
        p.code = page_dropped_code_[n];
        for (const Trace* t : page_traces_[n]) {
            uint32_t lo, hi;
            trace_code_on_page(t, n << 12, lo, hi);
            p.code.emplace_back(lo, hi);
        }
        std::sort(p.code.begin(), p.code.end());
        size_t k = 0;
        for (size_t i = 0; i < p.code.size(); ++i) {
            if (k && p.code[i].first <= p.code[k - 1].second)
                p.code[k - 1].second = std::max(p.code[k - 1].second, p.code[i].second);
            else
                p.code[k++] = p.code[i];
        }
        p.code.resize(k);
        out.push_back(std::move(p));
    }
    return out;
}

void Executor::set_code_footprint(const std::vector<CodePage>& pages) {
    for (const CodePage& p : pages) {
        if (p.page >= page_dropped_code_.size()) continue;
        page_dropped_code_[p.page] = p.code;
        if (p.protect) protect_code_page(p.page << 12);
    }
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
    protect_views_run(page >> 12, 1, writable);
}

void Executor::protect_views_run(uint32_t first, uint32_t count, bool writable) {
    if (!count) return;
    // Pages the GPU still writes keep no access (guard_gpu_writes).
    if (gpu_guards_.load(std::memory_order_acquire)) {
        const uint32_t end = first + count;
        auto guarded = [&](uint32_t n) { return n < RAM_PAGES && ram_gpu_guard_[n].load(std::memory_order_relaxed) != 0; };
        for (uint32_t s = first; s < end;) {
            const bool g = guarded(s);
            uint32_t e = s + 1;
            while (e < end && guarded(e) == g) ++e;
            if (!g) protect_views_run_raw(s, e - s, writable ? 1 : 0);
            s = e;
        }
        return;
    }
    protect_views_run_raw(first, count, writable ? 1 : 0);
}

// f(n) for each page n in [first, pages) whose bit is set in `bits` (one
// per page, LSB first), 64 at a time: the zero words cost one test.  Stops
// when f returns false (then false).
template <class F> static bool each_page_bit(const uint8_t* bits, uint32_t first, uint32_t pages, F&& f) {
    for (uint32_t w = first & ~63u; w < pages; w += 64) {
        uint64_t v = 0;
        if (pages - w >= 64) {
            std::memcpy(&v, bits + w / 8, 8);   // (a whole word: one load)
        } else {
            std::memcpy(&v, bits + w / 8, (pages - w + 7) / 8);
            v &= (uint64_t(1) << (pages - w)) - 1;
        }
        if (w < first) v &= ~uint64_t(0) << (first - w);
        for (; v; v &= v - 1)
            if (!f(w + uint32_t(std::countr_zero(v)))) return false;
    }
    return true;
}

bool Executor::guard_gpu_writes(const uint8_t* bits, uint32_t pages, uint64_t serial, uint32_t first) {
    if (!gpu_guard_wait || !serial || (serial == GPU_OWNED && !gpu_owned_writeback)) return false;
    pages = std::min<uint32_t>(pages, std::min<uint32_t>(RAM_PAGES, ram_size >> 12));
    std::lock_guard<std::mutex> lock(ram_watch_mutex_);
    if (!each_page_bit(bits, first, pages, [&](uint32_t n) { return !is_code_page(n << 12); })) return false;
    uint32_t run_first = 0, run_count = 0;
    auto flush = [&] { if (run_count) protect_views_run_raw(run_first, run_count, 2); run_count = 0; };
    each_page_bit(bits, first, pages, [&](uint32_t n) {
        // (Every writer of ram_gpu_guard_ holds ram_watch_mutex_: a load and a
        // store do what an exchange does, without its locked write.)
        const uint64_t old = ram_gpu_guard_[n].load(std::memory_order_acquire);
        ram_gpu_guard_[n].store(serial, std::memory_order_release);
        if (old) return true;   // (no access already)
        gpu_guard_bits_[n / 64] |= uint64_t(1) << (n % 64);
        gpu_guards_.fetch_add(1, std::memory_order_acq_rel);
        gpu_guard_pages_set.fetch_add(1, std::memory_order_relaxed);
        vwin_unmap_page_locked(n);
        if (run_count && n == run_first + run_count) { ++run_count; return true; }
        flush();
        run_first = n;
        run_count = 1;
        return true;
    });
    flush();
    return true;
}

int Executor::guard_gpu_page(uint32_t pa, uint64_t serial, uint64_t mine) {
    const uint32_t n = pa >> 12;
    if (!gpu_guard_wait || !phys_open || !serial || n >= std::min<uint32_t>(RAM_PAGES, ram_size >> 12)) return 0;
    std::lock_guard<std::mutex> lock(ram_watch_mutex_);
    const uint64_t old = ram_gpu_guard_[n].load(std::memory_order_acquire);
    // (A watched page: the write through phys_open would pass its watch.)
    if ((old && old != mine) || is_code_page(n << 12) || ram_watched_[n].load(std::memory_order_acquire) ||
        watch_armed(n << 12) || gpu_read_watched(n << 12))
        return 0;
    if (old >= serial) return 1;
    ram_gpu_guard_[n].store(serial, std::memory_order_release);
    if (old) return 1;
    gpu_guard_bits_[n / 64] |= uint64_t(1) << (n % 64);
    gpu_guards_.fetch_add(1, std::memory_order_acq_rel);
    gpu_guard_pages_set.fetch_add(1, std::memory_order_relaxed);
    vwin_unmap_page_locked(n);
    protect_views_run_raw(n, 1, 2);
    return 2;
}

bool Executor::write_guarded(uint32_t pa, uint64_t serial, uint32_t value) {
    const uint32_t n = pa >> 12;
    if (!phys_open || !serial || n >= RAM_PAGES || (pa & 0xFFFu) > 0xFFCu) return false;
    std::lock_guard<std::mutex> lock(ram_watch_mutex_);   // (no lift meanwhile)
    if (ram_gpu_guard_[n].load(std::memory_order_acquire) != serial) return false;
    std::memcpy(phys_open + pa, &value, 4);
    return true;
}

void Executor::note_gpu_reads(const uint8_t* bits, uint32_t pages, uint64_t serial, uint32_t first) {
    pages = std::min<uint32_t>(pages, std::min<uint32_t>(RAM_PAGES, ram_size >> 12));
    each_page_bit(bits, first, pages, [&](uint32_t n) {
        ram_gpu_read_serial_[n].store(serial, std::memory_order_release);
        return true;
    });
}

void Executor::gpu_flush_timed(uint32_t kind, uint32_t pa, uint32_t size) {
    const auto t0 = std::chrono::steady_clock::now();
    gpu_flush(gpu_flush_user);
    if (gpu_read_wait) {
        uint64_t s = size ? 0 : ~uint64_t(0);
        for (uint32_t p = pa & ~0xFFFu; size && p - (pa & ~0xFFFu) < size + (pa & 0xFFFu); p += 0x1000u)
            if ((p >> 12) < RAM_PAGES) s = std::max(s, ram_gpu_read_serial_[p >> 12].load(std::memory_order_acquire));
        if (s) gpu_read_wait(gpu_guard_user, s);
    }
    const uint64_t ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - t0).count());
    gpu_flush_kind_n[kind & 7].fetch_add(1, std::memory_order_relaxed);
    gpu_flush_kind_ns[kind & 7].fetch_add(ns, std::memory_order_relaxed);
}

bool Executor::gpu_guard_fault(uint32_t pa) {
    const uint32_t n = pa >> 12;
    if (n >= RAM_PAGES) return false;
    uint64_t s = ram_gpu_guard_[n].load(std::memory_order_acquire);
    if (!s) return false;
    gpu_guard_faults.fetch_add(1, std::memory_order_relaxed);
    // An earlier guard on a page a later kick stores (ram_gpu_kick_): the
    // CPU thread runs that kick's jobs first; their guard then replaces it.
    if (s != GPU_PENDING && !tl_device_thread && gpu_flush_wanted &&
        int32_t(ram_gpu_kick_[n].load(std::memory_order_acquire) - gpu_kick_flushed_.load(std::memory_order_relaxed)) > 0) {
        const uint32_t stamp = gpu_kick_stamp_.load(std::memory_order_relaxed);
        if (gpu_flush_wanted(gpu_flush_user)) {
            gpu_flush(gpu_flush_user);
            gpu_kick_faults.fetch_add(1, std::memory_order_relaxed);
        }
        gpu_kick_flushed_.store(stamp, std::memory_order_relaxed);
        s = ram_gpu_guard_[n].load(std::memory_order_acquire);
        if (!s) return true;
    }
    for (;;) {
        if (s == GPU_PENDING) {
            // The CPU thread: the jobs posted so far run (their guards replace
            // this one); then every page none of them guarded is lifted.
            const auto t0 = std::chrono::steady_clock::now();
            const uint32_t stamp = gpu_kick_stamp_.load(std::memory_order_relaxed);
            if (!tl_device_thread && gpu_flush_wanted && gpu_flush_wanted(gpu_flush_user)) gpu_flush(gpu_flush_user);
            if (!tl_device_thread) gpu_kick_flushed_.store(stamp, std::memory_order_relaxed);   // (the kicks so far have run)
            std::lock_guard<std::mutex> lock(ram_watch_mutex_);
            const uint64_t now = ram_gpu_guard_[n].load(std::memory_order_acquire);
            if (now == GPU_PENDING) lift_gpu_pending(tl_device_thread ? n : ~0u);
            gpu_pending_faults.fetch_add(1, std::memory_order_relaxed);
            gpu_pending_ns.fetch_add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now() - t0).count()), std::memory_order_relaxed);
            if (now == GPU_PENDING || !now) return true;
            s = now;
            continue;
        }
        if (s == GPU_OWNED) {                  // (the owner writes it back first)
            gpu_owned_writeback(gpu_guard_user, n << 12);
            s = ram_gpu_guard_[n].load(std::memory_order_acquire);
            if (!s) return true;
            continue;
        }
        gpu_guard_wait(gpu_guard_user, s);
        std::lock_guard<std::mutex> lock(ram_watch_mutex_);
        const uint64_t now = ram_gpu_guard_[n].load(std::memory_order_acquire);
        if (!now) return true;                 // (lifted by another thread meanwhile)
        if (now != s) { s = now; continue; }   // guarded again (later work, or owned)
        lift_gpu_guards(s);
        return true;
    }
}

bool Executor::gpu_guard_just_lifted(uint32_t pa, bool write) {
    const uint32_t n = pa >> 12;
    if (n >= RAM_PAGES || !gpu_guard_pages_set.load(std::memory_order_relaxed)) return false;
    // A store the restored protection still stops (code, a write watch): the
    // steps after this one take it, without this lock.
    const uint32_t p = n << 12;
    if (write && ((is_code_page(p) && !is_self_check_page(p)) || ram_write_watched(p) || watch_armed(p))) return false;
    // Only a guard takes all access, so once the lift is done the access
    // runs (or, guarded again meanwhile, waits in gpu_guard_fault); not a
    // store through a view a watch's lift left read-only (lift_view_locked).
    std::lock_guard<std::mutex> lock(ram_watch_mutex_);   // (a lift in progress ends)
    return !(write && ram_ro_views_[n]);
}

// Every guarded page `lift(guard)` accepts gets back the protection its
// other watches want, one host call per run of pages with the same
// protection; caller holds ram_watch_mutex_.
template <class F> static void lift_guards_if(Executor& x, uint32_t first_word, uint32_t end_word, F&& lift) {
    uint32_t run_first = 0, run_count = 0;
    int run_mode = 0;
    auto flush = [&] { if (run_count) x.protect_views_run_raw(run_first, run_count, run_mode); run_count = 0; };
    for (uint32_t w = first_word; w < end_word; ++w)
        for (uint64_t v = x.gpu_guard_bits_[w]; v; v &= v - 1) {
            const uint32_t n = w * 64 + uint32_t(std::countr_zero(v));
            if (!lift(n, x.ram_gpu_guard_[n].load(std::memory_order_acquire))) continue;
            x.ram_gpu_guard_[n].store(0, std::memory_order_release);
            x.gpu_guard_bits_[w] &= ~(uint64_t(1) << (n % 64));
            x.gpu_guards_.fetch_sub(1, std::memory_order_acq_rel);
            const uint32_t p = n << 12;
            const int mode = (x.is_code_page(p) && !x.is_self_check_page(p)) || x.ram_write_watched(p) || x.watch_armed(p) ? 0 : 1;
            if (run_count && n == run_first + run_count && mode == run_mode) { ++run_count; continue; }
            flush();
            run_first = n;
            run_count = 1;
            run_mode = mode;
        }
    flush();
}

void Executor::lift_gpu_guards(uint64_t done) {
    // (Not later work.  A page a kick stores whose jobs may not have run yet
    // keeps a guard, the kick's pending one: see ram_gpu_kick_.)
    const uint32_t flushed = gpu_kick_flushed_.load(std::memory_order_relaxed);
    lift_guards_if(*this, 0, RAM_PAGES / 64, [&](uint32_t n, uint64_t g) {
        if (g > done) return false;
        if (int32_t(ram_gpu_kick_[n].load(std::memory_order_acquire) - flushed) <= 0) return true;
        ram_gpu_guard_[n].store(GPU_PENDING, std::memory_order_release);
        return false;
    });
}

void Executor::lift_gpu_pending(uint32_t n) {
    if (n == ~0u) {
        lift_guards_if(*this, 0, RAM_PAGES / 64, [](uint32_t, uint64_t g) { return g == GPU_PENDING; });
        return;
    }
    // (The run of pending pages around n: a job's own reads of its surface
    // meet them all, one host call instead of a fault per page.)
    uint32_t lo = n, hi = n;
    while (lo && ram_gpu_guard_[lo - 1].load(std::memory_order_relaxed) == GPU_PENDING) --lo;
    while (hi + 1 < RAM_PAGES && ram_gpu_guard_[hi + 1].load(std::memory_order_relaxed) == GPU_PENDING) ++hi;
    lift_guards_if(*this, lo / 64, hi / 64 + 1, [lo, hi](uint32_t m, uint64_t g) { return m >= lo && m <= hi && g == GPU_PENDING; });
    // (A device thread's: the job's end puts back those a kick still needs.)
    gpu_dev_lifts_.emplace_back(lo, hi);
    gpu_dev_lifted_.store(true, std::memory_order_release);
}

void Executor::guard_gpu_pending(uint32_t pa, uint32_t size) {
    if (!gpu_flush || !size || pa >= ram_size) return;
    if (size > ram_size - pa) size = ram_size - pa;
    std::lock_guard<std::mutex> lock(ram_watch_mutex_);
    pend_pages_locked(pa >> 12, uint32_t((uint64_t(pa) + size - 1) >> 12), gpu_kick_stamp_.fetch_add(1, std::memory_order_relaxed) + 1);
}

// Pages [first, last] get the pending guard where they have none.  `stamp`:
// a kick's (kept in every page); 0: only the pages a kick stamped since the
// last flush (repend_gpu_kicks).
void Executor::pend_pages_locked(uint32_t first, uint32_t last, uint32_t stamp) {
    uint32_t run_first = 0, run_count = 0;
    auto flush = [&] { if (run_count) protect_views_run_raw(run_first, run_count, 2); run_count = 0; };
    const uint32_t flushed = gpu_kick_flushed_.load(std::memory_order_relaxed);
    for (uint32_t n = first; n <= last; ++n) {
        if (is_code_page(n << 12)) continue;   // (code pages keep their own protection)
        if (stamp) ram_gpu_kick_[n].store(stamp, std::memory_order_release);   // (also where an earlier guard stays)
        else if (int32_t(ram_gpu_kick_[n].load(std::memory_order_acquire) - flushed) <= 0) continue;
        uint64_t none = 0;
        if (!ram_gpu_guard_[n].compare_exchange_strong(none, GPU_PENDING, std::memory_order_acq_rel)) continue;
        gpu_guard_bits_[n / 64] |= uint64_t(1) << (n % 64);
        gpu_guards_.fetch_add(1, std::memory_order_acq_rel);
        gpu_guard_pages_set.fetch_add(1, std::memory_order_relaxed);
        vwin_unmap_page_locked(n);
        if (run_count && n == run_first + run_count) { ++run_count; continue; }
        flush();
        run_first = n;
        run_count = 1;
    }
    flush();
}

void Executor::repend_gpu_kicks() {
    if (!gpu_dev_lifted_.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(ram_watch_mutex_);
    for (const auto& [lo, hi] : gpu_dev_lifts_) pend_pages_locked(lo, hi, 0);
    gpu_dev_lifts_.clear();
    gpu_dev_lifted_.store(false, std::memory_order_release);
}

void Executor::protect_host(uint8_t* p, size_t len, int mode) {
#ifdef _WIN32
    // VirtualProtect stays within one view (or allocation): the window's
    // RAM views are 64 KB granular, so one call per 64 KB block at most
    // (window_map's views are single pages, which for_each_view passes
    // one at a time).
    while (len) {
        const size_t chunk = std::min<size_t>(len, 0x10000 - (uintptr_t(p) & 0xFFFF));
        if (mode == 2) platform::protect_pages_none(p, chunk);
        else platform::protect_pages(p, chunk, mode == 1);
        mprotect_calls.fetch_add(1, std::memory_order_relaxed);
        mprotect_pages.fetch_add(chunk >> 12, std::memory_order_relaxed);
        p   += chunk;
        len -= chunk;
    }
#else
    if (mode == 2) platform::protect_pages_none(p, len);
    else platform::protect_pages(p, len, mode == 1);   // (adjacent mappings: one call is fine)
    mprotect_calls.fetch_add(1, std::memory_order_relaxed);
    mprotect_pages.fetch_add(len >> 12, std::memory_order_relaxed);
#endif
}

void Executor::protect_views_run_raw(uint32_t first, uint32_t count, int mode) {
    // Read-only again: the views a store left read-only (lift_view_locked)
    // need no call; runs split where that set changes.
    const uint32_t end = first + count;
    auto ro = [&](uint32_t n) -> uint16_t { return mode == 0 && n < RAM_PAGES ? ram_ro_views_[n] : 0; };
    for (uint32_t s = first; s < end;) {
        const uint16_t skip = ro(s);
        uint32_t e = s + 1;
        while (e < end && ro(e) == skip) ++e;
        protect_views_pages(s, e - s, mode, skip);
        s = e;
    }
}

void Executor::protect_views_pages(uint32_t first, uint32_t count, int mode, uint16_t skip) {
    const bool writable = mode == 1;
    const uint32_t end = first + count;
    // Protected again for any reason: no longer "lifted by a RAM watch".
    if (mode == 0)
        for (uint32_t n = first; n < end && n < RAM_PAGES; ++n)
            if (ram_watched_[n].load(std::memory_order_relaxed) == RAM_LIFTED)
                ram_watched_[n].store(0, std::memory_order_release);
    if (first < RAM_PAGES) std::fill(ram_ro_views_ + first, ram_ro_views_ + std::min<uint32_t>(end, RAM_PAGES), uint16_t(0));
    for_each_view(*this, first << 12, count << 12, [this, mode, skip](uint8_t* p, size_t len, int view) {
        if (view < 0 || !(skip >> view & 1)) protect_host(p, len, mode);
    });
    if (mode != 2 && first < pa_ro_.size())
        vwin_protect_run(first, std::min<uint32_t>(end, uint32_t(pa_ro_.size())) - first, writable);
}

void Executor::lift_view_locked(uint32_t n, uint64_t host) {
    // A GPU write guard keeps every view of the page without access until
    // the GPU's write lands (protect_views leaves it so): the store, run
    // again, waits for it in gpu_guard_fault.
    if (ram_gpu_guard_[n].load(std::memory_order_acquire)) { protect_views(uint32_t(n) << 12, true); return; }
    // The views of page n that for_each_view protects one call each, and
    // the one whose page `host` is in.
    const platform::AliasedWindow& w = fastmem_window;
    const uint64_t pa = uint64_t(n) << 12, at = host & ~uint64_t(GUEST_PAGE_SIZE - 1);
    uint16_t views = 0;
    int view = -1;
    for (int i = 0; w.base && i < w.range_count; ++i) {
        const platform::WindowRange& r = w.ranges[i];
        if (!r.view || pa - r.backing_offset >= r.length) continue;
        views |= uint16_t(1u << i);
        if (uint64_t(uintptr_t(w.base)) + r.offset + (pa - r.backing_offset) == at) view = i;
    }
    if (w.base && phys && phys != ram) {
        views |= uint16_t(1u << VIEW_PHYS);
        if (uint64_t(uintptr_t(phys)) + pa == at) view = VIEW_PHYS;
    }
    const uint16_t ro = ram_ro_views_[n] ? ram_ro_views_[n] : uint16_t(views | RO_PARTIAL);
    if (view < 0 || !(ro >> view & 1)) { protect_views(uint32_t(pa), true); return; }   // (all, as before)
    protect_host(reinterpret_cast<uint8_t*>(uintptr_t(at)), GUEST_PAGE_SIZE, 1);
    ram_ro_views_[n] = uint16_t(ro & ~(1u << view));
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

void Executor::watch_ram_pages_locked(uint32_t first, uint32_t last, uint32_t& run_first, uint32_t& run_count) {
    for (uint32_t n = first; n <= last; ++n) {
        const uint8_t state = ram_watched_[n].load(std::memory_order_relaxed);
        if (state == RAM_HOST || state == RAM_HOST_WANT || state == RAM_HOST_NEW) {   // a host write in progress: protected later
            ram_watched_[n].store(RAM_HOST_WANT, std::memory_order_release);
            continue;
        }
        // (Watched already: the load spares the exchange's locked write.)
        if (state == RAM_WATCHED || ram_watched_[n].exchange(RAM_WATCHED, std::memory_order_acq_rel) == RAM_WATCHED) continue;
        if (is_code_page(n << 12) || watch_armed(n << 12)) continue;   // protected already
        // To protect: joins the run when adjacent, else the run is
        // protected first.  (A page set RAM_WATCHED above is not
        // RAM_LIFTED, so protect_views' reset does not apply to the run.)
        if (run_count && n == run_first + run_count) { ++run_count; continue; }
        protect_views_run(run_first, run_count, false);
        run_first = n;
        run_count = 1;
    }
}

void Executor::watch_ram_writes(uint32_t pa, uint32_t size) { watch_ram_marked(pa, size, GPU_FULL); }
void Executor::watch_ram_gen(uint32_t pa, uint32_t size) { watch_ram_marked(pa, size, GPU_FULL_GEN); }

void Executor::watch_ram_marked(uint32_t pa, uint32_t size, uint8_t mark) {
    if (!size || pa >= ram_size) return;
    if (size > ram_size - pa) size = ram_size - pa;
    const uint32_t first = pa >> 12, last = uint32_t((uint64_t(pa) + size - 1) >> 12);
    std::lock_guard<std::mutex> lock(ram_watch_mutex_);
    // (A reader other than the vertex fetch: a store waits for the GPU;
    // GPU_FULL_GEN only while kick_watch_gap.)
    for (uint32_t n = first; n <= last; ++n) {
        const uint8_t f = ram_gpu_full_[n].load(std::memory_order_relaxed);
        if (f != GPU_FULL && (mark == GPU_FULL || !f)) ram_gpu_full_[n].store(mark, std::memory_order_relaxed);
    }
    uint32_t run_first = 0, run_count = 0;
    watch_ram_pages_locked(first, last, run_first, run_count);
    protect_views_run(run_first, run_count, false);
}

void Executor::ram_copy_changed(uint32_t* gen, uint32_t pages, bool all,
                                void (*copy)(void* user, uint32_t first, uint32_t count), void* user) {
    pages = std::min<uint32_t>(pages, std::min<uint32_t>(RAM_PAGES, ram_size >> 12));
    auto changed = [&](uint32_t n) {
        return all || ram_watched_[n].load(std::memory_order_relaxed) != RAM_WATCHED ||
               ram_write_gen_[n].load(std::memory_order_relaxed) != gen[n];
    };
    std::lock_guard<std::mutex> lock(ram_watch_mutex_);
    for (uint32_t n = 0; n < pages;) {
        if (!changed(n)) { ++n; continue; }
        uint32_t end = n + 1;
        while (end < pages && changed(end)) ++end;
        // Watched (protected) first, then copied: a store after the
        // protection bumps the page's generation and is copied next time.
        // Not a page the GPU reads: watching it would make its stores wait
        // for the GPU (gpu_read_watched), which the guest may see.  Those
        // stay as they are and are copied again next time (gen - 1), until
        // their own watch tracks them.
        uint32_t run_first = 0, run_count = 0;
        for (uint32_t m = n; m < end; ++m) {
            const bool gpu = ram_gpu_full_[m].load(std::memory_order_relaxed) || ram_gpu_read_[m].load(std::memory_order_relaxed);
            if (!gpu) watch_ram_pages_locked(m, m, run_first, run_count);
            const uint32_t g = ram_write_gen_[m].load(std::memory_order_acquire);
            gen[m] = gpu && ram_watched_[m].load(std::memory_order_relaxed) != RAM_WATCHED ? g - 1 : g;
        }
        protect_views_run(run_first, run_count, false);
        copy(user, n, end - n);
        n = end;
    }
}

void Executor::watch_gpu_vertex_reads(uint32_t pa, uint32_t size) {
    if (!size || pa >= ram_size) return;
    if (size > ram_size - pa) size = ram_size - pa;
    const uint32_t first = pa >> 12, last = uint32_t((uint64_t(pa) + size - 1) >> 12);
    std::lock_guard<std::mutex> lock(ram_watch_mutex_);
    if (gpu_lifted_.capacity() < RAM_PAGES) { gpu_lifted_.reserve(RAM_PAGES); gpu_rearm_.reserve(RAM_PAGES); }
    for (uint32_t n = first; n <= last; ++n)
        if (!ram_gpu_read_[n].load(std::memory_order_relaxed)) ram_gpu_read_[n].store(GPU_READ, std::memory_order_relaxed);
    uint32_t run_first = 0, run_count = 0;
    watch_ram_pages_locked(first, last, run_first, run_count);
    protect_views_run(run_first, run_count, false);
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
    // As watch_ram_writes(p, 0x1000) for each page, in page order (each
    // page is listed once and protected on its own terms: the order does
    // not change the result), so that adjacent pages share their calls.
    std::sort(gpu_rearm_.begin(), gpu_rearm_.end());
    {
        std::lock_guard<std::mutex> lock(ram_watch_mutex_);
        uint32_t run_first = 0, run_count = 0;
        for (uint32_t p : gpu_rearm_)
            if (p < ram_size) watch_ram_pages_locked(p >> 12, p >> 12, run_first, run_count);
        protect_views_run(run_first, run_count, false);
    }
    gpu_rearm_.clear();
}

void Executor::ram_host_write(uint32_t pa, bool cpu_thread, bool stores) {
    const uint32_t n = pa >> 12;
    if (n >= RAM_PAGES) return;
    if (gpu_write_guarded(pa)) gpu_guard_fault(pa);   // (the GPU's writes land first)
    // On the CPU thread a page held open stays so until the next trace
    // boundary, which only this thread runs (process_pending_code_writes):
    // no lock for the next write to it.
    const uint8_t seen = ram_watched_[n].load(std::memory_order_acquire);
    if (cpu_thread && ram_host_held(seen)) return;
    // A page nobody watches, written with plain stores on the CPU thread
    // (an HLE kernel object's fields): a watch another thread takes
    // meanwhile protects it before or after a store; a store after the
    // protection faults and is noted like a guest store (ram_watch_written).
    // Only a system call writing it (EFAULT, no fault) needs it held open.
    if (cpu_thread && stores && seen == 0) return;
    // (Under the lock even for a page nobody watches: a watch asked for on
    // another thread before the host write lands must wait for it too.)
    std::lock_guard<std::mutex> lock(ram_watch_mutex_);
    const uint8_t state = ram_watched_[n].load(std::memory_order_relaxed);
    if (ram_host_held(state)) return;   // (already held open)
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

// A page draws read, lifted as by a store to it (ram_watch_written's
// per-page path); `n` RAM_WATCHED, liftable, marked.  Lock held.
void Executor::lift_gpu_read_page_locked(uint32_t n) {
    ram_write_gen_[n].fetch_add(1, std::memory_order_acq_rel);
    if (ram_gpu_read_[n].load(std::memory_order_relaxed) == GPU_READ) {
        ram_gpu_read_[n].store(GPU_READ_LISTED, std::memory_order_relaxed);
        gpu_lifted_.push_back(n << 12);
    }
    ram_watched_[n].store(RAM_LIFTED, std::memory_order_release);
}

bool Executor::gpu_read_run_page(uint32_t n) const {
    return n < RAM_PAGES && (uint64_t(n) << 12) < ram_size &&
           ram_watched_[n].load(std::memory_order_relaxed) == RAM_WATCHED &&
           ram_gpu_read_[n].load(std::memory_order_relaxed) != 0 &&
           !is_code_page(n << 12) && !watch_armed(n << 12);
}

bool Executor::ram_watch_written(uint32_t pa, bool* gpu_read, bool run, uint64_t host) {
    const uint32_t n = pa >> 12;
    if (n >= RAM_PAGES || ram_watched_[n].load(std::memory_order_acquire) == 0) return false;   // (no lock)
    std::lock_guard<std::mutex> lock(ram_watch_mutex_);
    // Lifted by another store meanwhile: that one made it writable (unless
    // code or a write watch keep it protected, which the caller handles).
    // Lifted through other views only: this one too.
    const uint8_t state = ram_watched_[n].load(std::memory_order_relaxed);
    if (state == RAM_LIFTED && ram_ro_views_[n]) {
        lift_view_locked(n, host);
        return true;
    }
    if (state != RAM_WATCHED) return state != 0;   // lifted, or held open for a host write
    ram_watch_faults.fetch_add(1, std::memory_order_relaxed);
    const bool lift = !is_code_page(n << 12) && !watch_armed(n << 12);
    if (gpu_read) *gpu_read = ram_gpu_read_[n].load(std::memory_order_relaxed) != 0;
    // The whole run of adjacent pages draws read, still watched, on this
    // one fault (`run`: the caller found no GPU flush wanted, so none is
    // until the next kick, whose rearm_gpu_reads watches them again): each
    // page as a store to it would have lifted it, one protection call.
    if (run && lift && ram_gpu_read_[n].load(std::memory_order_relaxed) != 0) {
        uint32_t first = n, last = n;
        while (first > 0 && gpu_read_run_page(first - 1)) --first;
        while (gpu_read_run_page(last + 1)) ++last;
        for (uint32_t m = first; m <= last; ++m) lift_gpu_read_page_locked(m);
        gpu_run_lifts.fetch_add(1, std::memory_order_relaxed);
        gpu_run_pages.fetch_add(last - first + 1, std::memory_order_relaxed);
        protect_views_run(first, last - first + 1, true);
        return true;
    }
    ram_write_gen_[n].fetch_add(1, std::memory_order_acq_rel);
    if (ram_gpu_read_[n].load(std::memory_order_relaxed) == GPU_READ) {
        ram_gpu_read_[n].store(GPU_READ_LISTED, std::memory_order_relaxed);
        gpu_lifted_.push_back(n << 12);   // (within the capacity reserved: at most one entry per page)
    }
    // LIFTED only while this mechanism keeps the page writable: a later
    // fault on it for another reason is not resumed blindly.
    ram_watched_[n].store(lift ? RAM_LIFTED : 0, std::memory_order_release);
    if (lift) lift_view_locked(n, host);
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

bool Executor::watched_page_written(uint32_t pa, const WatchSite& site) {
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
    if (on_watched_write) on_watched_write(*this, pa, site, watch_user);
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
    if (!paging_enabled()) return unpaged_pages_apart(ctx, next_va) ? unpaged_alias(ctx, next_va) : (code_pa | 0xFFF) + 1;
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
    if (ram_gpu_guard_[n].load(std::memory_order_acquire)) {   // (not mapped while guarded)
        pa_out = (n << 12) | (va & 0xFFF);
        return VwinFault::guarded;
    }
    if (is_write) e |= VW_WRITE_OK;
    const bool rw = (e & VW_WRITE_OK) && !pa_ro_[n];
    const auto prot = rw ? platform::WindowProt::read_write : platform::WindowProt::read;
    if (e & VW_MAPPED) {
        if (rw != ((e & VW_RW) != 0)) {
            mprotect_calls.fetch_add(1, std::memory_order_relaxed);
            mprotect_pages.fetch_add(1, std::memory_order_relaxed);
            if (!platform::window_protect(vwin_, uint64_t(vpn) << 12, GUEST_PAGE_SIZE, prot)) return VwinFault::failed;
        }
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

void Executor::vwin_unmap_page_locked(uint32_t n) {
    if (n >= vwin_alias_.size()) return;
    for (auto& list = vwin_alias_[n]; !list.empty();) vwin_unmap_locked(list.back());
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

void Executor::vwin_protect_run(uint32_t first, uint32_t count, bool writable) {
    const uint32_t end = first + count;
    for (uint32_t n = first; n < end; ++n) pa_ro_[n] = !writable;
    if (!vwin_on()) return;
    // The aliases that change, gathered while their VPNs are adjacent and
    // change the same way; each run: one call, then its entries.  (A VPN
    // maps one RAM page: it is met at most once here.)  A run the host
    // cannot change is unmapped instead (after the walk, which reads the
    // alias lists): its entries would say an access the window does not
    // give, or give one they do not say (a store missing SMC); unmapped,
    // its next access faults it in afresh (vwin_fault_in).
    uint32_t run_vpn = 0, run_len = 0;
    bool run_rw = false;
    std::vector<uint32_t> unmap;
    auto flush = [&] {
        if (!run_len) return;
        const bool ok = platform::window_protect(vwin_, uint64_t(run_vpn) << 12, size_t(run_len) * GUEST_PAGE_SIZE,
                                                 run_rw ? platform::WindowProt::read_write : platform::WindowProt::read);
        mprotect_calls.fetch_add(1, std::memory_order_relaxed);
        mprotect_pages.fetch_add(run_len, std::memory_order_relaxed);
        for (uint32_t v = run_vpn; v < run_vpn + run_len; ++v) {
            if (!ok) { unmap.push_back(v); continue; }
            uint32_t& e = vwin_page_[v];
            e = run_rw ? (e | VW_RW) : (e & ~uint32_t(VW_RW));
        }
        run_len = 0;
    };
    for (uint32_t n = first; n < end; ++n)
        for (const uint32_t vpn : vwin_alias_[n]) {
            const uint32_t e = vwin_page_[vpn];
            const bool rw = writable && (e & VW_WRITE_OK);
            if (rw == ((e & VW_RW) != 0)) continue;
            if (run_len && vpn == run_vpn + run_len && rw == run_rw) { ++run_len; continue; }
            flush();
            run_vpn = vpn;
            run_len = 1;
            run_rw  = rw;
        }
    flush();
    for (const uint32_t v : unmap) vwin_unmap_locked(v);
}
