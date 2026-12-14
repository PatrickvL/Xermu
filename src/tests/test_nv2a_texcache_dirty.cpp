// test_nv2a_texcache_dirty — the decoded-texture cache's dirty-list
// invalidation (Nv2aTexCache::consume_dirty / end_batch) against the push
// buffer parser's own mark_dirty (pushbuf_parse.glsl, its C++ build).
//
// mark_dirty() drops a range equal to the list's last one.  With a list kept
// across parses (the GPU parser), a surface stored again after its texture
// was decoded must still invalidate the entry: render to texture, sampled
// by the next batch (Vertex_shader_rounding_tests Compositing_*).  No GPU:
// the cache's bookkeeping only.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <vector>
#include "gpu/nv2a_cpu_pusher.hpp"
#include "gpu/nv2a_vk_renderer.hpp"
#include "gpu/nv2a_vk_texcache.hpp"

namespace systems::inline microsoft::xbox {
struct TexCacheTest {
    Nv2aTexCache c;
    std::vector<uint32_t> table = std::vector<uint32_t>(Nv2aTexCache::TABLE_DWORDS);
    TexCacheTest() {
        c.table = table.data();
        c.arena_dwords = 1u << 16;
        c.enabled = true;
        c.reset();
    }
    // An entry decoded from [lo, hi).
    uint32_t add(uint32_t lo, uint32_t hi) {
        const uint32_t id = c.free_ids.back();
        c.free_ids.pop_back();
        c.ids_used = std::max(c.ids_used, id + 1);
        auto& e = c.entries[id];
        e.live = true;
        e.src_lo = lo;
        e.src_hi = hi;
        e.needs_decode = false;
        e.hash_valid = true;
        return id;
    }
    bool stale(uint32_t id) const { return c.entries[id].needs_decode; }
    void decoded(uint32_t id) { c.entries[id].needs_decode = false; }
};
} // namespace systems::xbox

int main() {
    using namespace systems::xbox;
    int bad = 0;
    auto check = [&](bool ok, const char* what) {
        if (!ok) { std::printf("FAIL %s\n", what); ++bad; }
    };
    std::vector<uint32_t> state(0x10000 / 4);   // up to the end of the control block
    auto* ctl = reinterpret_cast<PfifoControlBlock*>(state.data() + 0x8000 / 4);
    const uint32_t X = 0x100000, SIZE = 0x40000;   // a surface, also a texture

    TexCacheTest t;
    const uint32_t e = t.add(X, X + SIZE);
    const uint32_t other = t.add(X + SIZE, X + 2 * SIZE);
    t.c.begin_render();
    // Batch N: its store of X (marked by the parse), consumed before its
    // decodes, invalidates again after its raster.
    Nv2aCpuPusher::mark_dirty(state.data(), X, SIZE);
    check(ctl->dirty_count == 1, "first store listed");
    t.c.consume_dirty(ctl->dirty, ctl->dirty_count, PfifoControlBlock::MAX_DIRTY, false);
    check(t.stale(e), "batch N: entry over X stale before its decode");
    t.decoded(e);
    t.c.end_batch();
    check(t.stale(e), "batch N: entry over X stale after its store");
    check(!t.stale(other), "batch N: entry beside X kept");
    // Batch N+1: the parser stores X again (dropped: equal to the last
    // range), the entry is decoded from N's store, then N+1's store
    // rewrites X: the entry must be stale after N+1.
    Nv2aCpuPusher::mark_dirty(state.data(), X, SIZE);
    check(ctl->dirty_count == 1, "repeated store dropped by mark_dirty (the premise)");
    t.c.consume_dirty(ctl->dirty, ctl->dirty_count, PfifoControlBlock::MAX_DIRTY, false);
    t.decoded(e);
    t.c.end_batch();
    check(t.stale(e), "batch N+1: entry over X stale after the repeated store");
    check(!t.stale(other), "batch N+1: entry beside X kept");
    // A list reset per parse (CPU parser): every store is listed anew.
    TexCacheTest r;
    const uint32_t f = r.add(X, X + SIZE);
    r.c.begin_render();
    for (int n = 0; n < 2; ++n) {
        ctl->dirty_count = 0;
        Nv2aCpuPusher::mark_dirty(state.data(), X, SIZE);
        r.c.consume_dirty(ctl->dirty, ctl->dirty_count, PfifoControlBlock::MAX_DIRTY, true);
        r.decoded(f);
        r.c.end_batch();
        check(r.stale(f), "reset list: entry stale after each store");
    }
    if (bad) return 1;
    std::printf("texcache dirty list: all checks passed\n");
    return 0;
}
