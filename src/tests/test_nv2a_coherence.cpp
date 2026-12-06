// test_nv2a_coherence — the RAM pages a queued GPU batch reads
// (Nv2aTexCache::watch_sources) and the executor hook that runs pending GPU
// work before a CPU store into one of them (Executor::gpu_flush_before_store,
// which HLE / C-helper stores and the IDE DMA use).
//
// No GPU: the watch collector and the flush callback only record calls.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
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

}  // namespace

int main() {
    test_watch_sources();
    test_executor_flush();
    if (g_failures) { std::printf("%d FAILED\n", g_failures); return 1; }
    std::printf("nv2a coherence: all checks passed\n");
    return 0;
}
