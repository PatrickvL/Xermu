#pragma once
// ---------------------------------------------------------------------------
// nv2a_vk_texcache.hpp — the NV2A decoded-texture cache (Vulkan renderer).
//
// The draw fragment shader decodes texels from guest RAM in texel()
// (nv2a_texel.glsl): swizzling, DXT blocks, palettes, YUV, per filter tap.
// The cache keeps each texture's decoded texels (what texel() returns, all
// faces and levels) in a device-local arena, decoded once by a compute pass
// (texdecode.comp.glsl, the same texel() code), and the fragment shader
// reads them with one load per tap.  Filtering, addressing and the signed /
// colour key / shadow logic stay in the shader as they are, so the output
// is the same as without the cache.
//
//   - Kinds: 3 = the raw texel words at their own size, unswizzled (every
//     format but DXT and YUV: texel() decodes them as it does from RAM, so
//     depth formats and P8 too), 1 = RGBA8 (DXT1/3/5 and YUV, decoded: their
//     channels are n / 255), 4 = RGBA8 read through the texture unit (a
//     uniform texel buffer view, R8G8B8A8_UNORM, over the arena: binding 8;
//     only when the texel-buffer self-test found the fetch exact and the
//     entry lies inside maxTexelBufferElements).  Anything that does not fit
//     stays on the direct path.
//   - Key: RAM offset, TEXTURE_FORMAT, linear: IMAGE_RECT + pitch, P8:
//     palette address.
//   - Validity: at an entry's first use in each render() (CPU writes
//     between renders: guest, HLE, DMA): with a RAM write watch (the
//     executor's page write protection, set_ram_watch()) its pages' write
//     generations, unchanged: valid; otherwise (or without a watch) its
//     source bytes (texture, P8 palette) are hashed.  Inside a render, the
//     RAM ranges the parser reports as written (PfifoControlBlock::dirty:
//     surface stores, clears, 2D, M2MF) mark overlapping entries for a
//     decode, before the batch's decodes and again after its raster passes
//     (the store).
//   - Bindings 6 (table, host-visible), 7 (arena) and 8 (the arena as an
//     R8G8B8A8_UNORM uniform texel buffer).
// Off by default: XERMU_TEXCACHE=1 turns it on (off, the draw shader is
// built without the cached paths: specialization constant 7).
// XERMU_TEXCACHE_TEXBUF=0 keeps RGBA8 entries on storage-buffer loads (kind 1).
// XERMU_TEXCACHE_MB sets the arena size (default 256, at most maxStorageBufferRange); XERMU_TEXCACHE_STATS=1
// logs counters (debug level) every 256 renders.
// ---------------------------------------------------------------------------

#include <volk.h>
#include <cstdint>
#include <map>
#include <unordered_map>
#include <vector>

namespace xbox {

struct Nv2aTexCache {
    // Table layout (dwords), mirrored in nv2a_texel.glsl.
    static constexpr uint32_t NONE        = 0xFFFFFFFFu;
    static constexpr uint32_t SLOT_DW     = 16;
    static constexpr uint32_t MAX_DRAWS   = 1024;
    static constexpr uint32_t REC_DW      = SLOT_DW + MAX_DRAWS * 4;
    static constexpr uint32_t REC_DWORDS  = 20;
    static constexpr uint32_t MAX_RECORDS = 4096;
    static constexpr uint32_t JOB_DW      = REC_DW + MAX_RECORDS * REC_DWORDS;
    static constexpr uint32_t JOB_DWORDS  = 8;
    static constexpr uint32_t MAX_JOBS    = 1024;
    static constexpr uint32_t TABLE_DWORDS = JOB_DW + MAX_JOBS * JOB_DWORDS;
    static constexpr uint32_t DECODE_GROUPS = 4096;   // texdecode.comp.glsl TC_DECODE_GROUPS

    bool enabled = false;          // XERMU_TEXCACHE=1 and the buffers exist

    // The guest RAM write watch (Executor::watch_ram_writes / ram_write_gen
    // by guest physical address); none: hashing only.  XERMU_TEXCACHE_WATCH=0
    // ignores it.
    struct RamWatch {
        void* user = nullptr;
        void (*watch)(void* user, uint32_t pa, uint32_t size) = nullptr;
        uint32_t (*gen)(void* user, uint32_t pa) = nullptr;
    };
    RamWatch ram_watch;
    bool use_watch = true;
    // The watch of an Executor (watch_ram_writes, ram_write_gen).
    template <class Exec> static RamWatch ram_watch_of(Exec& exec) {
        RamWatch w;
        w.user = &exec;
        w.watch = [](void* u, uint32_t pa, uint32_t size) { static_cast<Exec*>(u)->watch_ram_writes(pa, size); };
        w.gen = [](void* u, uint32_t pa) { return static_cast<Exec*>(u)->ram_write_gen(pa); };
        return w;
    }
    VkBuffer table_buf = VK_NULL_HANDLE, arena_buf = VK_NULL_HANDLE;
    VkDeviceMemory table_mem = VK_NULL_HANDLE, arena_mem = VK_NULL_HANDLE;
    VkPipeline decode_pipeline = VK_NULL_HANDLE;   // created by the renderer
    VkBufferView arena_view = VK_NULL_HANDLE;      // binding 8 (always created)

    // Buffers (always created: the descriptors must be valid; disabled
    // with tiny ones when the cache is off).
    bool create(VkDevice dev, VkPhysicalDevice phys);
    void destroy(VkDevice dev);
    // Forget every entry (guest RAM re-attached, power-on).
    void reset();
    // The BC self-test (bcselftest.comp.glsl): for BC1 / BC2 / BC3, whether
    // texelFetch from a BC image returns dxt_texel()'s exact bits for a
    // fixed set of blocks.  Needs textureCompressionBC enabled (bc_feature).
    // Sets bc_exact[0..2]; logs the result.  XERMU_VK_DISABLE=bc skips it.
    void bc_selftest(VkDevice dev, VkPhysicalDevice phys, VkQueue queue, uint32_t family, bool bc_feature);
    bool bc_exact[3] = {};
    // The texel-buffer self-test (texbufselftest.comp.glsl): whether an
    // R8G8B8A8_UNORM uniform texel buffer fetch returns nv_u8()'s exact bits
    // for every byte value in every channel.  Sets texbuf (RGBA8 entries
    // become kind 4) unless XERMU_TEXCACHE_TEXBUF=0; logs the result.
    void texbuf_selftest(VkDevice dev, VkPhysicalDevice phys, VkQueue queue, uint32_t family);
    bool texbuf = false;
    uint32_t texbuf_elems = 0;     // the view's texels (dwords from the arena start)
    // The host filter self-test (filterselftest.comp.glsl): whether this
    // device's bilinear filter on an RGBA8 image, at the coordinate snapped to
    // the NV2A's 8-bit weights, gives back the NV2A's integer filter sum
    // (nv2a_filter.glsl) for wrap, mirror and clamp to edge on every level
    // tested.  Needs subTexelPrecisionBits >= 8 and linear filtering of
    // R8G8B8A8_UNORM.  Sets filter_exact; logs the result.
    void filter_selftest(VkDevice dev, VkPhysicalDevice phys, VkQueue queue, uint32_t family);
    bool filter_exact = false;

    // A render() starts / its dirty list restarts at 0.
    void begin_render();
    // The parser's written ranges since the last call (dirty[0, count),
    // count > max: overflow).  reset_list: the caller then zeroes the count.
    void consume_dirty(const uint32_t* dirty, uint32_t count, uint32_t max, bool reset_list);
    // A batch's draws (CPU-known): fill the slots of draws [0, draws) and
    // queue the decodes.  `state`: the state buffer contents to read (the
    // CPU pusher's host copy when there is one).  Enables the slots.
    void prepare_batch(const uint32_t* state, uint32_t draws, const uint8_t* ram, uint32_t ram_bytes);
    // Record the queued decodes (after the surface load, before the draws).
    void record_decodes(VkCommandBuffer cmd, VkPipelineLayout layout);
    // After the batch's last raster part: the store's ranges invalidate
    // again; the slots are disabled.
    void end_batch();

private:
    friend struct TexCacheTest;   // test_nv2a_texcache_dirty
    struct Key {
        uint32_t offset, format, rect, pitch, palette;
        bool operator==(const Key& o) const {
            return offset == o.offset && format == o.format && rect == o.rect && pitch == o.pitch &&
                   palette == o.palette;
        }
    };
    struct KeyHash {
        size_t operator()(const Key& k) const {
            uint64_t h = k.offset * 0x9E3779B97F4A7C15ull ^ k.format;
            h = (h ^ (uint64_t(k.rect) << 32 | k.pitch)) * 0xFF51AFD7ED558CCDull;
            return size_t(h ^ (h >> 29) ^ k.palette);
        }
    };
    struct Entry {
        Key key{};
        bool live = false;
        uint32_t kind = 0;
        uint32_t arena_dw = 0, arena_dws = 0;   // arena range (dwords)
        uint32_t total = 0;                     // stored texels
        uint32_t src_lo = 0, src_hi = 0;        // texture bytes [lo, hi)
        uint32_t pal_lo = 0, pal_hi = 0;        // P8 palette bytes (empty: none)
        uint64_t hash = 0;
        bool hash_valid = false;
        uint64_t gen_sum = 0;                   // RAM write generations of its pages at the last hash
        bool gen_valid = false;
        bool needs_decode = true;
        uint32_t epoch = 0;                     // render of the last validation
        uint64_t last_use = 0;                  // batch serial
        uint64_t job_batch = 0;
    };
    uint32_t* table = nullptr;     // mapped (written only)
    uint32_t arena_dwords = 0;
    std::vector<Entry> entries;    // by record id
    std::vector<uint32_t> free_ids;
    std::unordered_map<Key, uint32_t, KeyHash> index;
    std::map<uint32_t, uint32_t> free_space;   // arena dword offset -> dwords
    uint32_t epoch = 1;
    uint64_t batch_serial = 1;
    uint32_t dirty_seen = 0;
    std::vector<uint32_t> batch_ranges;        // { lo, hi } since the last end_batch
    bool batch_overflow = false;
    std::vector<uint32_t> jobs;                // record ids queued for this batch
    bool jobs_recorded = false;

    bool make_arena_view(VkDevice dev, uint32_t max_elems, VkDeviceSize bytes);
    bool watching() const { return use_watch && ram_watch.watch && ram_watch.gen; }
    uint64_t gen_sum(const Entry& e) const;
    uint32_t lookup(const Key& k, const uint32_t* ds, const uint32_t* ext, uint32_t ram_bytes);
    bool alloc(uint32_t dws, uint32_t& at);
    void release(uint32_t id);
    void invalidate_range(uint32_t lo, uint32_t hi);
    void invalidate_all();

    struct Stats {
        uint64_t lookups = 0, hits = 0, decodes = 0, decoded_texels = 0, uncached = 0;
        uint64_t hashed_bytes = 0, hash_ns = 0, evictions = 0, renders = 0, gen_skips = 0;
    } stats;
    bool log_stats = false;
};

} // namespace xbox
