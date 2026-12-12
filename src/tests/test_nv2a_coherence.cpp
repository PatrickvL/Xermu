// test_nv2a_coherence — the RAM pages a queued GPU batch reads
// (Nv2aTexCache::watch_sources) and the executor hook that runs pending GPU
// work before a CPU store into one of them (Executor::gpu_flush_before_store,
// which HLE / C-helper stores and the IDE DMA use).
//
// No GPU: the watch collector and the flush callback only record calls.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <memory>
#include <thread>
#include <vector>

#include "cpu/executor.hpp"
#include "gpu/nv2a_vk_renderer.hpp"
#include "gpu/nv2a_vk_texcache.hpp"

namespace {

struct Watch {
    std::vector<std::pair<uint32_t, uint32_t>> ranges;   // [lo, lo + size)
    static void record(void* user, uint32_t pa, uint32_t size) {
        static_cast<Watch*>(user)->ranges.emplace_back(pa, size);
    }
    bool covers(uint32_t pa) const {
        for (const auto& r : ranges)
            if (pa >= r.first && pa - r.first < r.second) return true;
        return false;
    }
    void clear() { ranges.clear(); }
};

int g_failures = 0;
bool check(bool ok, const char* what) {
    std::printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++g_failures;
    return ok;
}

// The draw state / extension record offsets (nv2a_common.glsl).
constexpr uint32_t STATE_BYTES = 0x100000;
constexpr uint32_t DS_DW = 0x20000 / 4, DS_DWORDS = 128;
constexpr uint32_t EXT_DW = 0xC0000 / 4, EXT_DWORDS = 80;
constexpr uint32_t DS_STREAM_COUNT = 89, DS_ATTR_FORMAT = 73, DS_ATTR_OFFSET = 110;
constexpr uint32_t DS_DRAW_KIND = 126, DS_FIRST = 127, EXT_INDEX_MIN = 64, EXT_INDEX_MAX = 65;

void set_draw(std::vector<uint32_t>& state, uint32_t d, uint32_t kind, uint32_t first, uint32_t count,
              uint32_t attr_base, uint32_t attr_format) {
    uint32_t* ds = state.data() + DS_DW + d * DS_DWORDS;
    ds[DS_DRAW_KIND] = kind;
    ds[DS_FIRST] = first;
    ds[DS_STREAM_COUNT] = count;
    ds[DS_ATTR_FORMAT + 0] = attr_format;
    ds[DS_ATTR_OFFSET + 0] = attr_base;
}

void test_watch_sources() {
    std::printf("watch_sources: vertex arrays and the batch's surfaces\n");
    std::vector<uint32_t> state(STATE_BYTES / 4);
    Watch w;
    xbox::Nv2aTexCache c;
    c.ram_watch.watch_gpu = Watch::record;
    c.ram_watch.user = &w;

    // Type F, 4 components, stride 16 (0x10): format = 2 | 4 << 4 | 16 << 8.
    const uint32_t fmt_f4s16 = 2u | (4u << 4) | (16u << 8);
    // Draw 0: arrays, vertices 3..7, base 0x100000 -> [0x100030, 0x100080).
    set_draw(state, 0, 0u, 3u, 5u, 0x100000u, fmt_f4s16);
    // Draw 1: indexed, indices 0..1000 (the parser's range), base 0x200000
    // -> [0x200000, 0x200000 + 1000 * 16 + 16).
    set_draw(state, 1, 1u, 0u, 2u, 0x200000u, fmt_f4s16);
    uint32_t* ext = state.data() + EXT_DW + 1 * EXT_DWORDS;
    ext[EXT_INDEX_MIN] = 0u;
    ext[EXT_INDEX_MAX] = 1000u;
    // Draw 2: inline vertices (state buffer only): no guest RAM range.
    set_draw(state, 2, 2u, 0u, 4u, 0x300000u, fmt_f4s16);

    c.watch_sources(state.data(), 3, 64u << 20, 0x400000u, 0x10000u, 0x500000u, 0x8000u);

    check(w.covers(0x100030), "arrays: first vertex's page");
    check(w.covers(0x10007F), "arrays: last vertex's byte");
    check(!w.covers(0x100090), "arrays: beyond the range not watched");
    check(w.covers(0x200000), "indexed: lowest index");
    check(w.covers(0x200000u + 1000u * 16u + 15u), "indexed: highest index's last byte");
    check(!w.covers(0x300000), "inline vertices: no guest RAM page");
    check(w.covers(0x400000), "colour surface watched");
    check(w.covers(0x40FFFF), "colour surface end watched");
    check(w.covers(0x500000), "zeta surface watched");
    check(w.covers(0x507FFF), "zeta surface end watched");

    // An inserted index range across draws is watched once (union).
    w.clear();
    set_draw(state, 0, 0u, 0u, 64u, 0x100000u, fmt_f4s16);
    c.watch_sources(state.data(), 1, 64u << 20, 0, 0, 0, 0);
    check(w.ranges.size() == 1, "one attribute range for one draw");
}

void test_executor_flush() {
    std::printf("Executor: a store into a GPU-read page flushes pending work\n");
    auto exec = std::make_unique<Executor>();
    exec->xbox = true;
    exec->unpaged_aliases = true;
    exec->memory_mode = MemoryMode::fastmem;
    if (!exec->init()) { check(false, "executor init"); return; }
    struct State { int flushes = 0; bool want = true; } st;
    exec->gpu_flush_wanted = [](void* user) { return static_cast<State*>(user)->want; };
    exec->gpu_flush = [](void* user) { ++static_cast<State*>(user)->flushes; };
    exec->gpu_flush_user = &st;
    exec->watch_gpu_reads(0x200000u, 0x10u);
    exec->gpu_flush_before_store(0x900000u, 4u);
    check(st.flushes == 0, "an unwatched page does not flush");
    exec->gpu_flush_before_store(0x200010u, 4u);
    check(st.flushes == 1, "store into a watched page runs pending GPU work");
    st.want = false;   // (the kick was consumed by that flush)
    exec->gpu_flush_before_store(0x200010u, 4u);
    check(st.flushes == 1, "no second flush for the same kick");
}

// The GPU write guards (Executor::guard_gpu_writes, the deferred render
// end): every access, from any thread, host code included, waits for the
// guarded serial first; other protection changes keep the guard.
void test_gpu_write_guards() {
    std::printf("Executor: pages the GPU still writes are guarded against every access\n");
    auto exec = std::make_unique<Executor>();
    exec->xbox = true;
    exec->unpaged_aliases = true;
    exec->memory_mode = MemoryMode::fastmem;
    if (!exec->init()) { check(false, "executor init"); return; }
    // (The wait hook stands for the GPU: once it returns, serial is done.)
    struct Gpu {
        std::atomic<uint64_t> done{0};
        std::atomic<int> waits{0};
        static void wait(void* u, uint64_t serial) {
            auto* g = static_cast<Gpu*>(u);
            g->waits.fetch_add(1);
            if (g->done.load() < serial) g->done.store(serial);
        }
    } gpu;
    exec->gpu_guard_wait = &Gpu::wait;
    exec->gpu_guard_user = &gpu;
    std::vector<uint8_t> bits((exec->ram_size >> 12) / 8 + 1, 0);
    auto set = [&](uint32_t pa) { bits[pa >> 15] |= uint8_t(1u << ((pa >> 12) & 7)); };
    set(0x300000u); set(0x301000u); set(0x305000u);
    std::memcpy(exec->phys + 0x300010u, "\x22\x22\x22\x22", 4);
    std::memcpy(exec->phys + 0x301020u, "\x33\x33\x33\x33", 4);
    check(exec->guard_gpu_writes(bits.data(), exec->ram_size >> 12, 5), "guarded");
    check(exec->gpu_write_guarded(0x300000u) && exec->gpu_write_guarded(0x305FFFu) && !exec->gpu_write_guarded(0x302000u),
          "the pages set, no others");
    uint32_t v = 0;
    std::memcpy(&v, exec->phys + 0x300010u, 4);   // (a host-code read: faults, waits)
    check(gpu.waits == 1 && gpu.done == 5 && v == 0x22222222u, "a read waits for the serial, then reads");
    check(!exec->gpu_write_guarded(0x300000u) && exec->gpu_write_guarded(0x301000u), "only that page is lifted");
    std::memcpy(&v, exec->phys + 0x300014u, 4);
    check(gpu.waits == 1, "the lifted page: no more waits");
    // A RAM watch armed on a guarded page keeps it guarded.
    exec->watch_ram_writes(0x301000u, 16);
    std::thread t([&] { uint32_t w; std::memcpy(&w, exec->phys + 0x301020u, 4); v = w; });   // another thread
    t.join();
    check(gpu.waits == 2 && v == 0x33333333u, "a watch does not lift the guard; another thread's read waits too");
    check(exec->ram_write_watched(0x301000u), "the watch is back after the guard");
    // A host write (prepare_host_write) waits first.
    exec->prepare_host_write(0x305000u, 8);
    check(gpu.waits == 3 && !exec->gpu_write_guarded(0x305000u), "a host write waits first");
    std::memcpy(exec->phys + 0x305000u, "\x55\x55\x55\x55", 4);
    std::memcpy(&v, exec->phys + 0x305000u, 4);
    check(v == 0x55555555u, "then lands");
    check(exec->gpu_guards_.load() == 0 && exec->gpu_guard_faults.load() == 3, "no guard left; three waits");
    // A code page among them: refused, nothing guarded.
    std::fill(bits.begin(), bits.end(), 0);
    exec->protect_code_page(0x400000u);
    set(0x400000u); set(0x401000u);
    check(!exec->guard_gpu_writes(bits.data(), exec->ram_size >> 12, 6) && !exec->gpu_write_guarded(0x401000u),
          "a code page among them: refused");
}

// The pages a deferred render reads (Executor::note_gpu_reads): a store
// there, after the flush, waits for that render's serial only; a store into
// another watched page waits for no GPU work; an unknown page for all.
void test_gpu_read_serials() {
    std::printf("Executor: a store waits for the deferred renders that read its page\n");
    auto exec = std::make_unique<Executor>();
    exec->xbox = true;
    exec->unpaged_aliases = true;
    exec->memory_mode = MemoryMode::fastmem;
    if (!exec->init()) { check(false, "executor init"); return; }
    struct State { int flushes = 0, waits = 0; uint64_t serial = 0; } st;
    exec->gpu_flush_wanted = [](void*) { return true; };
    exec->gpu_flush = [](void* user) { ++static_cast<State*>(user)->flushes; };
    exec->gpu_flush_user = &st;
    exec->gpu_read_wait = [](void* user, uint64_t serial) {
        auto* s = static_cast<State*>(user);
        ++s->waits;
        s->serial = serial;
    };
    exec->gpu_guard_user = &st;
    exec->watch_gpu_reads(0x200000u, 0x2000u);
    std::vector<uint8_t> bits((exec->ram_size >> 12) / 8 + 1, 0);
    bits[0x200000u >> 15] |= uint8_t(1u << ((0x200000u >> 12) & 7));
    exec->note_gpu_reads(bits.data(), exec->ram_size >> 12, 7);
    exec->gpu_flush_before_store(0x200010u, 4u);
    check(st.flushes == 1 && st.waits == 1 && st.serial == 7, "a page a deferred render reads: waits for its serial");
    exec->gpu_flush_before_store(0x201010u, 4u);
    check(st.flushes == 2 && st.waits == 1, "a watched page no deferred render reads: the jobs only");
    exec->gpu_flush_before_store(0x200ffeu, 4u);
    check(st.flushes == 3 && st.waits == 2 && st.serial == 7, "a store across both pages: the serial");
    exec->gpu_flush_timed(0);
    check(st.waits == 3 && st.serial == ~uint64_t(0), "an unknown page: all the GPU work");
}

// The hot rule (XERMU_VK_DEFER_HOT): a render whose written pages met a
// guard lately is not guarded (it drains).
void test_gpu_guard_hot() {
    std::printf("Executor: pages that met a guard lately are not guarded again\n");
    auto exec = std::make_unique<Executor>();
    exec->xbox = true;
    exec->unpaged_aliases = true;
    exec->memory_mode = MemoryMode::fastmem;
    if (!exec->init()) { check(false, "executor init"); return; }
    exec->gpu_guard_wait = [](void*, uint64_t) {};
    exec->gpu_guard_hot_window = 2;
    std::vector<uint8_t> a((exec->ram_size >> 12) / 8 + 1, 0), b = a;
    a[0x300000u >> 15] |= uint8_t(1u << ((0x300000u >> 12) & 7));
    b[0x310000u >> 15] |= uint8_t(1u << ((0x310000u >> 12) & 7));
    check(exec->guard_gpu_writes(a.data(), exec->ram_size >> 12, 1), "first: guarded");
    auto touch = [&](uint32_t pa) { return *reinterpret_cast<volatile uint32_t*>(exec->phys + pa); };
    touch(0x300000u);   // (meets the guard)
    check(!exec->guard_gpu_writes(a.data(), exec->ram_size >> 12, 2) && exec->gpu_guard_refused_hot.load() == 1,
          "met lately: refused");
    check(exec->guard_gpu_writes(b.data(), exec->ram_size >> 12, 3), "other pages: guarded");
    touch(0x310000u);
    check(exec->guard_gpu_writes(a.data(), exec->ram_size >> 12, 4), "after the window: guarded again");
    touch(0x300000u);
}

// The renderer's RAM mirror in copy mode (Executor::ram_copy_changed): only
// the pages written since the last copy, through any thread; no GPU flush.
void test_ram_copy_changed() {
    std::printf("Executor: the RAM mirror copies the pages written since its last copy\n");
    auto exec = std::make_unique<Executor>();
    exec->xbox = true;
    exec->unpaged_aliases = true;
    exec->memory_mode = MemoryMode::fastmem;
    if (!exec->init()) { check(false, "executor init"); return; }
    struct State { int flushes = 0; std::vector<uint32_t> pages; } st;
    exec->gpu_flush_wanted = [](void*) { return true; };
    exec->gpu_flush = [](void* user) { ++static_cast<State*>(user)->flushes; };
    exec->gpu_flush_user = &st;
    const uint32_t pages = exec->ram_size >> 12;
    std::vector<uint32_t> gen(pages, 0);
    auto copy = [](void* user, uint32_t first, uint32_t count) {
        for (uint32_t n = first; n < first + count; ++n) static_cast<State*>(user)->pages.push_back(n);
    };
    exec->ram_copy_changed(gen.data(), pages, true, copy, &st);
    check(st.pages.size() == pages, "first: all pages");
    st.pages.clear();
    exec->ram_copy_changed(gen.data(), pages, false, copy, &st);
    check(st.pages.empty(), "nothing written: nothing copied");
    std::memcpy(exec->phys + 0x123010u, "\x11\x11\x11\x11", 4);   // (a host store: faults, lifts)
    std::thread t([&] { std::memcpy(exec->phys + 0x200FFEu, "\x22\x22\x22\x22", 4); });   // across two pages
    t.join();
    exec->gpu_flush_before_store(0x123010u, 4u);
    check(st.flushes == 0, "a mirror-watched page: no GPU flush");
    exec->ram_copy_changed(gen.data(), pages, false, copy, &st);
    check(st.pages == std::vector<uint32_t>({0x123u, 0x200u, 0x201u}), "the written pages, only");
    st.pages.clear();
    exec->watch_gpu_reads(0x300000u, 0x10u);
    exec->ram_copy_changed(gen.data(), pages, false, copy, &st);
    check(st.pages.empty(), "a watch of its own on a page: not a write");
    std::memcpy(exec->phys + 0x300000u, "\x33", 1);   // (lifts the GPU's watch)
    exec->ram_copy_changed(gen.data(), pages, false, copy, &st);
    exec->ram_copy_changed(gen.data(), pages, false, copy, &st);
    check(st.pages == std::vector<uint32_t>({0x300u, 0x300u}), "a GPU-read page lifted: copied while not watched");
    check(!exec->ram_write_watched(0x300000u), "and not watched by the mirror (no GPU flush)");
    st.pages.clear();
    exec->rearm_gpu_reads();
    exec->ram_copy_changed(gen.data(), pages, false, copy, &st);
    exec->ram_copy_changed(gen.data(), pages, false, copy, &st);
    check(st.pages == std::vector<uint32_t>({0x300u}), "watched again by the GPU: once more, then tracked");
}

}  // namespace

int main() {
    test_watch_sources();
    test_executor_flush();
    test_gpu_write_guards();
    test_gpu_read_serials();
    test_gpu_guard_hot();
    test_ram_copy_changed();
    if (g_failures) { std::printf("%d FAILED\n", g_failures); return 1; }
    std::printf("nv2a coherence: all checks passed\n");
    return 0;
}
