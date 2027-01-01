// test_nv2a_coherence — the RAM pages a queued GPU batch reads
// (Nv2aTexCache::watch_sources) and the executor hook that runs pending GPU
// work before a CPU store into one of them (Executor::gpu_flush_before_store,
// which HLE / C-helper stores and the IDE DMA use).
//
// Also the raster part sizing (Nv2aVkRenderer::raster_cost_after).
//
// No GPU: the watch collector and the flush callback only record calls.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "cpu/executor.hpp"
#include "gpu/nv2a_ram_mirror.hpp"
#include "gpu/nv2a_vk_renderer.hpp"
#include "gpu/nv2a_vk_texcache.hpp"
#include "test_executor.hpp"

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
using namespace systems::xbox::nv2a_rec;
constexpr uint32_t DS_DW = DRAW_STATE_DW, DS_DWORDS = DRAW_STATE_DWORDS;
constexpr uint32_t EXT_DW = DRAW_EXT_DW, EXT_DWORDS = DRAW_EXT_DWORDS;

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
    systems::xbox::Nv2aTexCache c;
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
    auto exec = make_test_executor();
    exec->set_machine_options(true);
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

// A page with only the texture cache's generation watch (watch_ram_gen):
// a store waits for pending GPU work only while kick_watch_gap is set (the
// kick watch incomplete); another watch on the page makes it wait anyway.
void test_executor_gen_watch() {
    std::printf("Executor: a generation-only watch flushes only while the kick watch is incomplete\n");
    auto exec = make_test_executor();
    exec->set_machine_options(true);
    exec->unpaged_aliases = true;
    exec->memory_mode = MemoryMode::fastmem;
    if (!exec->init()) { check(false, "executor init"); return; }
    int flushes = 0;
    exec->gpu_flush_wanted = [](void*) { return true; };
    exec->gpu_flush = [](void* user) { ++*static_cast<int*>(user); };
    exec->gpu_flush_user = &flushes;
    exec->watch_ram_gen(0x200000u, 0x10u);
    check(exec->gpu_read_watched(0x200000u), "by default (kick watch incomplete): as a GPU-read page");
    exec->gpu_flush_before_store(0x200000u, 4u);
    check(flushes == 1, "and a store there flushes");
    exec->kick_watch_gap.store(false);
    exec->watch_ram_gen(0x200000u, 0x10u);
    check(exec->ram_write_watched(0x200000u) && !exec->gpu_read_watched(0x200000u), "kick watch complete: generations only");
    const uint32_t g = exec->ram_write_gen(0x200000u);
    exec->gpu_flush_before_store(0x200000u, 4u);
    check(flushes == 1, "no flush for it");
    exec->phys[0x200004u] = 1;   // (a host store: the generation moves)
    check(exec->ram_write_gen(0x200000u) != g, "the store still bumps the generation");
    exec->watch_ram_gen(0x201000u, 0x10u);
    exec->watch_ram_writes(0x201000u, 0x10u);
    exec->watch_ram_gen(0x201000u, 0x10u);
    check(exec->gpu_read_watched(0x201000u), "a full watch on the page stays full");
    exec->gpu_flush_before_store(0x201000u, 4u);
    check(flushes == 2, "and flushes");
    // A page the vertex fetch reads, and one the texture cache watches too:
    // the parse flush for its readers (once every pending kick watches its
    // own reads: kick_watch_gap clear).
    int parses = 0;
    exec->gpu_flush_user = &parses;
    exec->gpu_flush = [](void*) {};
    exec->gpu_flush_parse = [](void* u, uint32_t, uint32_t) { ++*static_cast<int*>(u); };
    exec->watch_gpu_vertex_reads(0x202000u, 0x10u);
    exec->gpu_flush_before_store(0x202000u, 4u);
    check(parses == 1, "a vertex-only page: the parse flush for its readers");
    exec->watch_gpu_vertex_reads(0x203000u, 0x10u);
    exec->watch_ram_gen(0x203000u, 0x10u);
    exec->gpu_flush_before_store(0x203000u, 4u);
    check(parses == 2, "with the texture cache's watch too: the same");
}

// The GPU write guards (Executor::guard_gpu_writes, the deferred render
// end): every access, from any thread, host code included, waits for the
// guarded serial first; other protection changes keep the guard.
void test_gpu_write_guards() {
    std::printf("Executor: pages the GPU still writes are guarded against every access\n");
    auto exec = make_test_executor();
    exec->set_machine_options(true);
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
    auto guard = [&](std::initializer_list<uint32_t> pas, uint64_t serial) {
        std::fill(bits.begin(), bits.end(), 0);
        for (uint32_t pa : pas) set(pa);
        return exec->guard_gpu_writes(bits.data(), exec->ram_size >> 12, serial);
    };
    std::memcpy(exec->phys + 0x300010u, "\x22\x22\x22\x22", 4);
    std::memcpy(exec->phys + 0x301020u, "\x33\x33\x33\x33", 4);
    std::memcpy(exec->phys + 0x305020u, "\x44\x44\x44\x44", 4);
    check(guard({0x300000u, 0x301000u, 0x303000u}, 5) && guard({0x305000u}, 6) && guard({0x308000u}, 7), "guarded");
    check(exec->gpu_write_guarded(0x300000u) && exec->gpu_write_guarded(0x305FFFu) && !exec->gpu_write_guarded(0x302000u),
          "the pages set, no others");
    // A RAM watch armed on a guarded page keeps it guarded.
    exec->watch_ram_writes(0x301000u, 16);
    check(exec->gpu_write_guarded(0x301000u), "a watch does not lift the guard");
    uint32_t v = 0;
    std::memcpy(&v, exec->phys + 0x300010u, 4);   // (a host-code read: faults, waits)
    check(gpu.waits == 1 && gpu.done == 5 && v == 0x22222222u, "a read waits for the serial, then reads");
    check(!exec->gpu_write_guarded(0x300000u) && !exec->gpu_write_guarded(0x301000u) && !exec->gpu_write_guarded(0x303000u) &&
          exec->gpu_write_guarded(0x305000u) && exec->gpu_write_guarded(0x308000u),
          "every page of that work is lifted at once; later work's stay guarded");
    check(exec->ram_write_watched(0x301000u), "the watch is back after the guard");
    std::memcpy(&v, exec->phys + 0x301020u, 4);
    check(gpu.waits == 1 && v == 0x33333333u, "the lifted pages: no more waits");
    std::thread t([&] { uint32_t w; std::memcpy(&w, exec->phys + 0x305020u, 4); v = w; });   // another thread
    t.join();
    check(gpu.waits == 2 && v == 0x44444444u, "another thread's read waits too");
    // A host write (prepare_host_write) waits first.
    exec->prepare_host_write(0x308000u, 8);
    check(gpu.waits == 3 && !exec->gpu_write_guarded(0x308000u), "a host write waits first");
    std::memcpy(exec->phys + 0x308000u, "\x55\x55\x55\x55", 4);
    std::memcpy(&v, exec->phys + 0x308000u, 4);
    check(v == 0x55555555u, "then lands");
    check(exec->gpu_guards_.load() == 0 && exec->gpu_guard_faults.load() == 3, "no guard left; three waits");
    // An access that meets a lift in progress on another thread (it clears
    // the guard first, then restores the protection; lift_gpu_guards): it
    // runs once that lift is done.
    std::memcpy(exec->phys + 0x30A020u, "\x66\x66\x66\x66", 4);   // (as the GPU wrote it)
    check(guard({0x30A000u}, 8), "guarded for the lift");
    std::atomic<bool> cleared{false};
    std::thread lift([&] {
        std::lock_guard<std::mutex> lock(exec->ram_watch_mutex_);
        exec->ram_gpu_guard_[0x30Au].store(0);
        exec->gpu_guard_bits_[0x30Au / 64] &= ~(uint64_t(1) << (0x30Au % 64));
        exec->gpu_guards_.fetch_sub(1);
        cleared = true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        exec->protect_views_run_raw(0x30Au, 1, 1);
    });
    while (!cleared) std::this_thread::yield();
    const int waits = gpu.waits;
    std::memcpy(&v, exec->phys + 0x30A020u, 4);
    lift.join();
    check(v == 0x66666666u && gpu.waits == waits, "a read during another thread's lift runs after it");
    // A code page among them: refused, nothing guarded.
    std::fill(bits.begin(), bits.end(), 0);
    exec->protect_code_page(0x400000u);
    set(0x400000u); set(0x401000u);
    check(!exec->guard_gpu_writes(bits.data(), exec->ram_size >> 12, 6) && !exec->gpu_write_guarded(0x401000u),
          "a code page among them: refused");
}

// Owned guards (Executor::GPU_OWNED): pages whose newer data the GPU keeps.
// An access from any thread asks the owner (a service thread here, as the
// render thread) for the write-back, which guards the page with its
// serial; the access waits for that serial, then runs.  Lifts keep owned
// pages; a page owned again after its write-back asks again.
void test_gpu_owned_guards() {
    std::printf("Executor: owned pages are written back before any access\n");
    auto exec = make_test_executor();
    exec->set_machine_options(true);
    exec->unpaged_aliases = true;
    exec->memory_mode = MemoryMode::fastmem;
    if (!exec->init()) { check(false, "executor init"); return; }
    struct Owner {
        Executor* exec = nullptr;
        std::vector<uint8_t>* bits = nullptr;
        std::atomic<uint64_t> done{0}, next{10};
        std::atomic<int> waits{0}, writebacks{0};
        std::mutex m;
        std::condition_variable cv;
        std::vector<uint32_t> asked;   // (under m)
        uint64_t served = 0, epoch = 0;
        bool stop = false;
        static void wait(void* u, uint64_t serial) {
            auto* o = static_cast<Owner*>(u);
            o->waits.fetch_add(1);
            if (o->done.load() < serial) o->done.store(serial);
        }
        // Any thread: queue the page, wake the service thread, wait for it.
        static void writeback(void* u, uint32_t pa) {
            auto* o = static_cast<Owner*>(u);
            std::unique_lock<std::mutex> lock(o->m);
            o->asked.push_back(pa);
            const uint64_t mine = ++o->epoch;
            o->cv.notify_all();
            o->cv.wait(lock, [&] { return o->served >= mine; });
        }
        // The service thread: the "write-back" of the asked pages = their
        // guard with a new serial (the GPU's copy is RAM's already here).
        void service() {
            std::unique_lock<std::mutex> lock(m);
            for (;;) {
                cv.wait(lock, [&] { return stop || served < epoch; });
                if (stop && served == epoch) return;
                const uint64_t upto = epoch;
                std::fill(bits->begin(), bits->end(), 0);
                for (uint32_t pa : asked) (*bits)[pa >> 15] |= uint8_t(1u << ((pa >> 12) & 7));
                asked.clear();
                writebacks.fetch_add(1);
                exec->guard_gpu_writes(bits->data(), exec->ram_size >> 12, next.fetch_add(1));
                served = upto;
                cv.notify_all();
            }
        }
    } own;
    std::vector<uint8_t> bits((exec->ram_size >> 12) / 8 + 1, 0), sbits = bits;
    own.exec = exec.get();
    own.bits = &sbits;
    exec->gpu_guard_wait = &Owner::wait;
    exec->gpu_guard_user = &own;
    auto guard = [&](std::initializer_list<uint32_t> pas, uint64_t serial) {
        std::fill(bits.begin(), bits.end(), 0);
        for (uint32_t pa : pas) bits[pa >> 15] |= uint8_t(1u << ((pa >> 12) & 7));
        return exec->guard_gpu_writes(bits.data(), exec->ram_size >> 12, serial);
    };
    check(!guard({0x500000u}, Executor::GPU_OWNED) && !exec->gpu_write_guarded(0x500000u),
          "no write-back hook: owning refused");
    exec->gpu_owned_writeback = &Owner::writeback;
    std::thread service([&] { own.service(); });
    std::memcpy(exec->phys + 0x500010u, "\x77\x77\x77\x77", 4);
    std::memcpy(exec->phys + 0x502010u, "\x88\x88\x88\x88", 4);
    check(guard({0x500000u, 0x501000u, 0x502000u}, Executor::GPU_OWNED) && guard({0x504000u}, 3), "owned and guarded");
    uint32_t v = 0;
    std::memcpy(&v, exec->phys + 0x504000u, 4);   // (lifts every guard done by serial 3)
    check(own.writebacks == 0 && exec->gpu_write_guarded(0x500000u) && exec->gpu_write_guarded(0x502000u),
          "a lift keeps the owned pages");
    std::memcpy(&v, exec->phys + 0x500010u, 4);
    check(v == 0x77777777u && own.writebacks == 1 && !exec->gpu_write_guarded(0x500000u) &&
          exec->gpu_write_guarded(0x501000u), "a read asks for the write-back of its page, waits, reads");
    uint32_t a = 0, b = 0;
    std::thread t1([&] { uint32_t w; std::memcpy(&w, exec->phys + 0x502010u, 4); a = w; });
    std::thread t2([&] { std::memcpy(exec->phys + 0x501010u, "\x99\x99\x99\x99", 4); b = 1; });
    t1.join(); t2.join();
    std::memcpy(&v, exec->phys + 0x501010u, 4);
    check(a == 0x88888888u && b == 1 && v == 0x99999999u && exec->gpu_guards_.load() == 0,
          "two threads (a read, a write) at once: both written back, both run");
    // Owned again after the write-back: asks again.
    const int wb = own.writebacks;
    check(guard({0x500000u}, Executor::GPU_OWNED), "owned again");
    exec->prepare_host_read(0x500000u, 4);
    check(own.writebacks == wb + 1 && !exec->gpu_write_guarded(0x500000u), "a host read (prepare_host_read) asks too");
    {
        std::lock_guard<std::mutex> lock(own.m);
        own.stop = true;
    }
    own.cv.notify_all();
    service.join();
}

// The pages a deferred render reads (Executor::note_gpu_reads): a store
// there, after the flush, waits for that render's serial only; a store into
// another watched page waits for no GPU work; an unknown page for all.
void test_gpu_read_serials() {
    std::printf("Executor: a store waits for the deferred renders that read its page\n");
    auto exec = make_test_executor();
    exec->set_machine_options(true);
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

// The renderer's RAM mirror in copy mode (Executor::ram_copy_changed): only
// the pages written since the last copy, through any thread; no GPU flush.
void test_ram_copy_changed() {
    std::printf("Executor: the RAM mirror copies the pages written since its last copy\n");
    auto exec = make_test_executor();
    exec->set_machine_options(true);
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

// Copy mode, the GPU's dirty list overflowed (nv2a_write_back_changed): only
// the bytes the GPU changed go back; the guest's stores since the mirror's
// copy stay, also in the pages the GPU wrote.
void test_write_back_changed() {
    std::printf("Copy mode: an overflowed dirty list writes back only the GPU's bytes\n");
    const size_t bytes = 4 * 4096;
    std::vector<uint8_t> ram(bytes), mirror(bytes), ref(bytes);
    for (size_t i = 0; i < bytes; ++i) ram[i] = uint8_t(i * 7);
    mirror = ram;   // (sync_ram_to_gpu)
    ref = mirror;
    mirror[0x1010] = 0xAA;                       // the GPU: page 1
    std::memset(&mirror[0x3000], 0x55, 16);      // and page 3
    ram[0x1011] = 0x01;                          // the guest meanwhile: page 1, beside the GPU's byte
    ram[0x2000] = 0x02;                          // and page 2, which the GPU left alone
    std::vector<uint8_t> want = ram;
    want[0x1010] = 0xAA;
    std::memset(&want[0x3000], 0x55, 16);
    systems::xbox::nv2a_write_back_changed(ram.data(), ref.data(), mirror.data(), bytes);
    check(ram == want, "the GPU's bytes in RAM, the guest's stores kept");
    check(ref == mirror, "the reference follows the mirror");
    ram[0x1010] = 0x03;                          // the guest again; the GPU wrote nothing since
    systems::xbox::nv2a_write_back_changed(ram.data(), ref.data(), mirror.data(), bytes);
    check(ram[0x1010] == 0x03, "a byte written back once is not written again");
}

// Copy mode, the dirty list: a listed range the mirror did not get whole (a
// semaphore release the lag model made in RAM at its due time) keeps RAM's
// value; the GPU's bytes in the range go back.
void test_write_back_dirty() {
    std::printf("Copy mode: a dirty range writes back only the GPU's bytes\n");
    const uint32_t bytes = 2 * 4096;
    std::vector<uint8_t> ram(bytes, 0), mirror(bytes, 0), ref(bytes, 0);
    std::memcpy(&ram[0x1000], "\x05\x00\x00\x00", 4);   // the fence commit, past the mirror
    mirror[0x1008] = 0xAA;                               // the GPU, in the same range
    const uint32_t dirty[] = { 0x1000u, 16u, 0x1FFCu, 64u };   // (the last one clipped at RAM's end)
    systems::xbox::nv2a_write_back_dirty(ram.data(), ref.data(), mirror.data(), bytes, dirty, 2, 2);
    check(ram[0x1000] == 0x05 && ram[0x1008] == 0xAA, "the release kept, the GPU's byte written back");
    check(ref == mirror, "the reference follows the mirror");
}

}  // namespace

// Paged fastmem (guest pages mapped at their VAs): a guard unmaps every VA
// of the page, and none maps it again until the guard is lifted.
void test_gpu_write_guards_paged() {
    std::printf("Executor: guarded pages under paged fastmem\n");
    auto exec = make_test_executor();
    exec->set_machine_options(true);
    exec->memory_mode = MemoryMode::fastmem;
    if (!exec->init()) { check(false, "executor init"); return; }
    exec->vwin_init();
    if (!exec->vwin_on()) { std::printf("  (paged fastmem not available on this host)\n"); return; }
    struct Gpu {
        std::atomic<int> waits{0};
        static void wait(void* u, uint64_t) { static_cast<Gpu*>(u)->waits.fetch_add(1); }
    } gpu;
    exec->gpu_guard_wait = &Gpu::wait;
    exec->gpu_guard_user = &gpu;
    // VA 0-4 MB identity (one large page); VA 0x400000 -> PA 0x300000.
    const uint32_t pd = 0x10000u, pt = 0x11000u, pde0 = 0x83u, pde1 = pt | 3u, pte = 0x300003u;
    std::memcpy(exec->phys + pd, &pde0, 4);
    std::memcpy(exec->phys + pd + 4, &pde1, 4);
    std::memcpy(exec->phys + pt, &pte, 4);
    exec->ctx.cr3 = pd;
    uint32_t pa = 0;
    using F = Executor::VwinFault;
    check(exec->vwin_fault_in(0x300000u, false, pa) == F::mapped && exec->vwin_fault_in(0x400000u, true, pa) == F::mapped &&
          exec->vwin_mapped(0x300000u, false) && exec->vwin_mapped(0x400000u, true), "two VAs map the page");
    std::vector<uint8_t> bits((exec->ram_size >> 12) / 8 + 1, 0);
    bits[0x300000u >> 15] |= uint8_t(1u << ((0x300000u >> 12) & 7));
    check(exec->guard_gpu_writes(bits.data(), exec->ram_size >> 12, 5), "guarded under paged fastmem");
    check(!exec->vwin_mapped(0x300000u, false) && !exec->vwin_mapped(0x400000u, false), "both VAs unmapped");
    check(exec->vwin_fault_in(0x400010u, false, pa) == F::guarded && pa == 0x300010u && !exec->vwin_mapped(0x400000u, false),
          "an access meets the guard: its RAM PA, not mapped");
    check(exec->gpu_guard_fault(pa) && gpu.waits == 1 && !exec->gpu_write_guarded(pa), "waits, lifts");
    check(exec->vwin_fault_in(0x400010u, true, pa) == F::mapped && exec->vwin_mapped(0x400000u, true), "then maps again");
}

// Pending guards (Executor::GPU_PENDING, the surfaces a kick stores, set at
// the kick): a CPU-thread read runs the pending jobs first; a job's own
// guard then takes over (its serial is waited for), and the pages no job
// guarded are lifted at once.  Another thread's access lifts only the run of
// pending pages around its page.
void test_gpu_pending_guards() {
    std::printf("Executor: a kick's surfaces wait for its jobs before any access\n");
    auto exec = make_test_executor();
    exec->set_machine_options(true);
    exec->unpaged_aliases = true;
    exec->memory_mode = MemoryMode::fastmem;
    if (!exec->init()) { check(false, "executor init"); return; }
    struct Jobs {
        Executor* exec = nullptr;
        std::vector<uint8_t> bits;
        std::atomic<int> flushes{0}, waits{0};
        std::atomic<uint64_t> done{0};
        // (The jobs ran: their GPU work on page 0x601000 is done, page
        // 0x602000's left in flight, guarded with serial 9.)
        static void flush(void* u) {
            auto* j = static_cast<Jobs*>(u);
            j->flushes.fetch_add(1);
            std::fill(j->bits.begin(), j->bits.end(), 0);
            j->bits[0x602000u >> 15] |= uint8_t(1u << ((0x602000u >> 12) & 7));
            j->exec->guard_gpu_writes(j->bits.data(), j->exec->ram_size >> 12, 9);
        }
        static bool wanted(void* u) { return static_cast<Jobs*>(u)->flushes.load() == 0; }
        static void wait(void* u, uint64_t serial) {
            auto* j = static_cast<Jobs*>(u);
            j->waits.fetch_add(1);
            if (j->done.load() < serial) j->done.store(serial);
        }
    } jobs;
    jobs.exec = exec.get();
    jobs.bits.assign((exec->ram_size >> 12) / 8 + 1, 0);
    exec->gpu_flush_wanted = &Jobs::wanted;
    exec->gpu_flush = &Jobs::flush;
    exec->gpu_flush_user = &jobs;
    exec->gpu_guard_wait = &Jobs::wait;
    exec->gpu_guard_user = &jobs;
    std::memcpy(exec->phys + 0x601010u, "\x77\x77\x77\x77", 4);   // (as the GPU will have written it)
    exec->guard_gpu_pending(0x601000u, 0x3000u);
    exec->guard_gpu_pending(0x608000u, 0x2000u);
    check(exec->gpu_write_guarded(0x601000u) && exec->gpu_write_guarded(0x603FFFu) && exec->gpu_write_guarded(0x609000u) &&
          !exec->gpu_write_guarded(0x604000u), "the kick's surface pages, no others");
    uint32_t v = 0;
    std::thread t([&] {   // (a device thread)
        Executor::tl_device_thread = true;
        uint32_t w;
        std::memcpy(&w, exec->phys + 0x609000u, 4);
        v = w;
    });
    t.join();
    check(jobs.flushes == 0 && !exec->gpu_write_guarded(0x608000u) && !exec->gpu_write_guarded(0x609000u) &&
          exec->gpu_write_guarded(0x601000u), "another thread's access lifts its run only, without running the jobs");
    std::memcpy(&v, exec->phys + 0x601010u, 4);   // (this thread: the CPU's)
    check(jobs.flushes == 1 && v == 0x77777777u, "a read runs the jobs first, then reads");
    check(!exec->gpu_write_guarded(0x601000u) && !exec->gpu_write_guarded(0x603000u) && exec->gpu_write_guarded(0x602000u),
          "pages no job guarded are lifted; the job's guard stays");
    std::memcpy(&v, exec->phys + 0x602000u, 4);
    check(jobs.waits == 1 && jobs.done == 9 && !exec->gpu_write_guarded(0x602000u), "the job's guard: its serial is waited for");
    check(exec->gpu_guards_.load() == 0 && exec->gpu_pending_faults.load() == 2, "no guard left; two pending faults");
}

// A kick's surface page that still carries an earlier job's guard takes no
// pending guard (guard_gpu_pending), but keeps the kick's stamp: a CPU-thread
// read runs the kick's jobs before it waits, and so waits for their serial.
// A lift of the earlier guard before that read leaves the pending guard.
void test_gpu_pending_over_guard() {
    std::printf("Executor: a kick's surface under an earlier guard runs the kick's jobs first\n");
    auto exec = make_test_executor();
    exec->set_machine_options(true);
    exec->unpaged_aliases = true;
    exec->memory_mode = MemoryMode::fastmem;
    if (!exec->init()) { check(false, "executor init"); return; }
    struct Jobs {
        Executor* exec = nullptr;
        std::vector<uint8_t> bits;
        std::atomic<int> flushes{0};
        std::atomic<uint64_t> last_wait{0};
        void guard(uint32_t pa, uint64_t serial) {
            std::fill(bits.begin(), bits.end(), 0);
            bits[pa >> 15] |= uint8_t(1u << ((pa >> 12) & 7));
            exec->guard_gpu_writes(bits.data(), exec->ram_size >> 12, serial);
        }
        // (The kick's job ran: its GPU work on the surface page has serial 9.)
        static void flush(void* u) {
            auto* j = static_cast<Jobs*>(u);
            j->flushes.fetch_add(1);
            std::memcpy(j->exec->phys_open + 0x700010u, "\x99\x99\x99\x99", 4);
            j->guard(0x700000u, 9);
        }
        static bool wanted(void*) { return true; }
        static void wait(void* u, uint64_t serial) { static_cast<Jobs*>(u)->last_wait.store(serial); }
    } jobs;
    jobs.exec = exec.get();
    jobs.bits.assign((exec->ram_size >> 12) / 8 + 1, 0);
    exec->gpu_flush_wanted = &Jobs::wanted;
    exec->gpu_flush = &Jobs::flush;
    exec->gpu_flush_user = &jobs;
    exec->gpu_guard_wait = &Jobs::wait;
    exec->gpu_guard_user = &jobs;
    std::memcpy(exec->phys + 0x710000u, "\x66\x66\x66\x66", 4);
    jobs.guard(0x700000u, 5);   // an earlier job's work on the surface
    exec->guard_gpu_pending(0x700000u, 0x1000u);
    check(exec->ram_gpu_guard_[0x700].load() == 5, "the earlier guard stays: no pending one");
    uint32_t v = 0;
    std::memcpy(&v, exec->phys + 0x700010u, 4);
    check(jobs.flushes == 1 && jobs.last_wait == 9 && v == 0x99999999u && exec->gpu_kick_faults.load() == 1,
          "the kick's surface: its jobs run first, their serial is waited for");
    jobs.guard(0x700000u, 12);
    std::memcpy(&v, exec->phys + 0x700010u, 4);
    check(jobs.flushes == 1 && jobs.last_wait == 12 && v == 0x99999999u, "the same page later, no new kick: no jobs run");
    // The earlier guard lifted before the guest gets there: the kick's
    // pending guard takes its place.
    jobs.guard(0x720000u, 15);
    jobs.guard(0x710000u, 16);
    exec->guard_gpu_pending(0x720000u, 0x1000u);
    std::memcpy(&v, exec->phys + 0x710000u, 4);
    check(jobs.flushes == 1 && jobs.last_wait == 16 && v == 0x66666666u && exec->ram_gpu_guard_[0x720].load() == Executor::GPU_PENDING,
          "a lift of earlier work leaves the kick's surface pending, and runs no jobs");
    std::memcpy(&v, exec->phys + 0x720000u, 4);
    check(jobs.flushes == 2 && v == 0 && !exec->gpu_write_guarded(0x720000u), "its read then runs the jobs");
}

// A store that lifts a RAM watch on a page a GPU write guard took meanwhile
// (the flush before the store ran a kick that writes the page): the lift
// leaves the guard, so the store waits for the GPU's write and lands after it.
void test_watch_lift_keeps_guard() {
    std::printf("Executor: a watch lifted on a guarded page keeps the guard\n");
    auto exec = make_test_executor();
    exec->set_machine_options(true);
    exec->unpaged_aliases = true;
    exec->memory_mode = MemoryMode::fastmem;
    if (!exec->init()) { check(false, "executor init"); return; }
    struct Gpu {
        std::atomic<int> waits{0};
        static void wait(void* u, uint64_t) { static_cast<Gpu*>(u)->waits.fetch_add(1); }
    } gpu;
    exec->gpu_guard_wait = &Gpu::wait;
    exec->gpu_guard_user = &gpu;
    constexpr uint32_t pa = 0x700000u;
    exec->watch_ram_writes(pa, 16);
    std::vector<uint8_t> bits((exec->ram_size >> 12) / 8 + 1, 0);
    bits[pa >> 15] |= uint8_t(1u << ((pa >> 12) & 7));
    check(exec->guard_gpu_writes(bits.data(), exec->ram_size >> 12, 9), "guarded");
    check(exec->ram_watch_written(pa, nullptr, false, uint64_t(uintptr_t(exec->phys + pa))), "the store lifts the watch");
    check(exec->gpu_write_guarded(pa), "the guard stays");
    std::memcpy(exec->phys + pa, "\x88\x88\x88\x88", 4);
    check(gpu.waits == 1, "the store waits for the GPU first");
}

// The time per list vertex a raster part leaves: a short part (fixed cost)
// never raises it, a long one does at once, and it decays after that.
void test_raster_cost() {
    using R = systems::xbox::Nv2aVkRenderer;
    constexpr double T = 50e6, START = 50e6 / 96;
    const double floor_ns = T / 65536;
    double e = START;
    for (int i = 0; i < 64; ++i) e = R::raster_cost_after(e, 0.5e6, 4, T, true);   // 4 vertices, 0.5 ms
    check(e == floor_ns, "short parts only decay the estimate, down to the largest chunk");
    e = R::raster_cost_after(e, 100e6, 60, T, true);   // 60 vertices, 100 ms
    check(e == 100e6 / 60, "a long part raises it at once");
    const double raised = e;
    e = R::raster_cost_after(e, 7e6, 1u << 16, T, true);   // long, cheap per vertex
    check(e == raised * 0.9, "after it a long cheap part decays it by 0.9");
    e = R::raster_cost_after(e, 1e6, 600, T, true);
    check(e == raised * 0.9 * 0.5, "a short part halves it");
    check(R::raster_cost_after(START, 1e6, 6, T, false) == START * 0.9, "without the fast decay: 0.9");
}

// The deferred render end's guards (Nv2aHazardPages::guard_fresh): only the
// pages written since the last guard get the newest serial.  A page an
// earlier batch wrote keeps its own serial until that is done; a page
// written again gets the new one; a lifted page written again is guarded
// again; writes wait as reads do; owned pages are left to their owner.
void test_gpu_fresh_guards() {
    std::printf("Nv2aHazardPages: a deferred end guards only the pages written since the last\n");
    auto exec = make_test_executor();
    exec->set_machine_options(true);
    exec->unpaged_aliases = true;
    exec->memory_mode = MemoryMode::fastmem;
    if (!exec->init()) { check(false, "executor init"); return; }
    struct Gpu {   // (atomics: the faulting access changes them behind the compiler's back)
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
    const uint32_t ram = exec->ram_size;
    Nv2aHazardPages hz;
    hz.reset(ram);
    auto end = [&](uint64_t serial, const uint8_t* own = nullptr, uint32_t own_lo = 0, uint32_t own_hi = 0) {
        return hz.guard_fresh(own, own_lo, own_hi, [&](const uint8_t* bits, uint32_t pages, uint32_t first) {
            return exec->guard_gpu_writes(bits, pages, serial, first);
        });
    };
    auto serial_of = [&](uint32_t pa) { return exec->ram_gpu_guard_[pa >> 12].load(); };
    const uint32_t A = 0x300000u, B = 0x301000u, C = 0x302000u, D = 0x304000u;
    std::memcpy(exec->phys + A + 0x10u, "\x22\x22\x22\x22", 4);   // (as the GPU wrote it)
    hz.mark(A, 0x1660u, ram);   // (two pages: A and B)
    check(end(5) && serial_of(A) == 5 && serial_of(B) == 5, "the first end guards what its batches wrote");
    hz.mark(B, 0x1000u, ram);
    hz.mark(C, 0x1000u, ram);
    hz.mark(D, 0x100u, ram, false);   // (read only)
    check(end(6), "the next end guards");
    check(serial_of(A) == 5, "a page written before keeps its serial (5, still in flight)");
    check(serial_of(B) == 6 && serial_of(C) == 6, "a page written again, and a new one, get the new serial");
    check(!exec->gpu_write_guarded(D) && hz.overlaps(A, A + 1, ram) && hz.overlaps(C, C + 1, ram),
          "pages only read are not guarded; the hazard set keeps every write");
    uint32_t v = 0;
    std::memcpy(&v, exec->phys + A + 0x10u, 4);
    check(gpu.waits == 1 && gpu.done == 5 && v == 0x22222222u, "a read of the earlier page waits for its own serial only");
    check(!exec->gpu_write_guarded(A) && serial_of(B) == 6 && serial_of(C) == 6, "its lift leaves later work guarded");
    hz.mark(A, 0x10u, ram);
    check(end(7) && serial_of(A) == 7 && serial_of(B) == 6, "a lifted page written again is guarded again");
    std::memcpy(exec->phys + C + 0x20u, "\x11\x22\x33\x44", 4);   // (a host-code write)
    check(gpu.waits == 2 && gpu.done == 6 && !exec->gpu_write_guarded(B) && serial_of(A) == 7,
          "a write waits for the serial that writes the page too");
    // Owned pages: left to the owner's guard, then in the hazard set.
    std::vector<uint8_t> own(hz.pages.size(), 0);
    own[D >> 15] |= uint8_t(1u << ((D >> 12) & 7));
    hz.mark(D, 0x10u, ram);
    hz.mark(C, 0x10u, ram);
    check(end(8, own.data(), D >> 12, (D >> 12) + 1), "an end with an owned store");
    check(!exec->gpu_write_guarded(D) && serial_of(C) == 8 && hz.overlaps(D, D + 1, ram), "the owned page: not guarded, still a hazard");
    check(end(9) && serial_of(C) == 8 && serial_of(A) == 7, "an end with no new writes guards nothing");
    hz.clear();
    check(!hz.marked && !hz.overlaps(A, D + 0x1000u, ram) && end(10) && serial_of(C) == 8, "cleared: nothing marked or guarded");
}

// A queued batch's colour marks (Nv2aHazardPages::color_use, the
// renderer's hz_mark_batch).  A depth-only batch on a resident colour marks
// nothing.  One that continues a postponed store marks the colour written
// even though it writes none itself: a completion in between may have
// cleared the earlier batch's marks, and its store carries those pixels.
// One that loads the colour from RAM marks it read: a CPU pusher write
// there waits for the load, reads and the deferred end's guards do not.
void test_color_use() {
    std::printf("Nv2aHazardPages: a queued batch's colour marks\n");
    using H = Nv2aHazardPages;
    const uint32_t ram = 64u << 20, color = 0x0u, bytes = 0x2000u;
    H hz;
    hz.reset(ram);
    auto mark = [&](H::ColorUse u) { if (u != H::COLOR_NONE) hz.mark(color, bytes, ram, u == H::COLOR_WRITE); };
    auto read_marked = [&] { return (hz.read_pages[0] & 3u) == 3u; };
    auto guarded = [&] {
        bool any = false;
        hz.guard_fresh(nullptr, 0, 0, [&](const uint8_t* bits, uint32_t, uint32_t) { any = (bits[0] & 3u) != 0; return true; });
        return any;
    };
    check(H::color_use(true, false, false) == H::COLOR_WRITE && H::color_use(true, false, true) == H::COLOR_WRITE,
          "a batch whose store may write the colour marks it written");
    mark(H::color_use(false, false, false));
    check(!hz.marked, "a depth-only batch on a resident colour marks nothing");
    mark(H::color_use(true, false, false));   // (the batch whose store is postponed)
    hz.clear();                               // (a completion with the store taken off pend_store)
    check(!hz.overlaps(color, color + bytes, ram), "a completion in between clears the earlier batch's marks");
    mark(H::color_use(false, true, false));   // (the depth-only batch continuing that store)
    check(hz.overlaps(color, color + bytes, ram) && read_marked() && guarded(),
          "a depth-only batch continuing a postponed store marks the colour written, and guards it");
    hz.clear();
    mark(H::color_use(false, false, true));
    check(!hz.overlaps(color, color + bytes, ram) && read_marked() && !guarded(),
          "a depth-only batch loading the colour from RAM marks it read only: no write mark, no guard");
}

int main() {
    test_color_use();
    test_raster_cost();
    test_watch_sources();
    test_executor_flush();
    test_executor_gen_watch();
    test_gpu_write_guards();
    test_gpu_write_guards_paged();
    test_gpu_owned_guards();
    test_gpu_fresh_guards();
    test_gpu_pending_guards();
    test_gpu_pending_over_guard();
    test_watch_lift_keeps_guard();
    test_gpu_read_serials();
    test_ram_copy_changed();
    test_write_back_changed();
    test_write_back_dirty();
    if (g_failures) { std::printf("%d FAILED\n", g_failures); return 1; }
    std::printf("nv2a coherence: all checks passed\n");
    return 0;
}
