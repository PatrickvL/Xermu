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
//     (the store).  A linear texture so marked is read from RAM (direct
//     path) at its next use instead, and decoded only at a use with no such
//     write since the last: a render target sampled after each store costs
//     no decode pass.
//   - Bindings 6 (table, host-visible), 7 (arena) and 8 (the arena as an
//     R8G8B8A8_UNORM uniform texel buffer).
//   - Host images (when the device has non-uniform sampled image array
//     indexing and passed the filter self-test): a 2D or cube map colour
//     texture without in-image border, of sizes up to 4096 (powers of two
//     unless linear: the draw shader filters those itself), is kept as RGBA8 (kind 1 / 4) and also as an RGBA8 image of its levels
//     (an array image: a cube map's six faces are its layers), copied from the
//     arena after its decode in the same submit (binding 10, an array of
//     sampled images; binding 11 the 9 samplers by U / V address mode).  The
//     draws whose stage state allows it then sample it with the device's
//     filter (class bit 9, nv2a_tex_key.glsl): host_mask().  An image lives
//     and dies with its entry (or is dropped alone, least recently used, at
//     the image count or memory budget).  XERMU_TEXCACHE_HOSTIMG=0 turns
//     them off, XERMU_TEXCACHE_IMG_MB sets the budget (default 256).
// Off by default: XERMU_TEXCACHE=1 turns it on (off, the draw shader is
// built without the cached paths: specialization constant 7).
// XERMU_TEXCACHE_TEXBUF=0 keeps RGBA8 entries on storage-buffer loads (kind 1).
// XERMU_TEXCACHE_MB sets the arena size (default 256, at most maxStorageBufferRange); XERMU_TEXCACHE_STATS=1
// logs counters (debug level) every 256 renders.
// ---------------------------------------------------------------------------

#include <volk.h>
#include <cstdint>
#include "nv2a_vertex_arena.hpp"
#include "nv2a_vk_blocks.hpp"
#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <unordered_map>
#include <vector>

namespace systems::inline microsoft::xbox {

// Guest RAM pages the CPU thread copied just before a store into them
// landed (copy on write, Nv2aLagModelT::store_parse): the parses of the
// jobs posted before the store, up to the copy's tag, read the copy there
// instead of RAM, as the GPU would have read the page by then.  The CPU
// thread takes copies (take()) and frees them once job `tag` is parsed
// (reclaim()); the render thread reads guest RAM first, then the copies
// that apply to the job it parses (covers(), patch()).  (x86-64 ordering:
// the copy is published before the guest store runs; the render thread's
// acquire fence after its RAM read then sees the copy whenever the read saw
// the store.)
struct Nv2aPageCopies {
    static constexpr uint32_t SLOTS = 64;
    struct Slot {
        std::atomic<uint64_t> tag{0};   // 0: free
        uint32_t page = 0;
        uint8_t data[4096];
    };
    std::unique_ptr<Slot[]> slot;       // (made at the first copy)
    std::atomic<uint64_t> newest{0};    // the highest tag taken
    // Set by the render thread once every batch can read copied pages
    // through snapshots (Nv2aVkRenderer::render: the reserves below exist);
    // the CPU thread takes copies only then.
    std::atomic<bool> ok{false};
    uint64_t job = 0;                   // the render thread's: the job it parses (0: none)

    // CPU thread.  Frees the copies whose jobs `parsed(tag)` says are parsed.
    template <class Parsed> void reclaim(Parsed&& parsed) {
        if (!slot) return;
        for (uint32_t i = 0; i < SLOTS; ++i) {
            const uint64_t t = slot[i].tag.load(std::memory_order_relaxed);
            if (t && parsed(t)) slot[i].tag.store(0, std::memory_order_relaxed);
        }
    }
    // CPU thread: page `page` (of `ram`) copied for the jobs up to `tag`, or
    // held already; false: no free slot.
    bool take(uint32_t page, uint64_t tag, const uint8_t* ram) {
        if (!slot) slot.reset(new Slot[SLOTS]);
        Slot* free = nullptr;
        for (uint32_t i = 0; i < SLOTS; ++i) {
            const uint64_t t = slot[i].tag.load(std::memory_order_relaxed);
            if (t == tag && slot[i].page == page) return true;
            if (!t && !free) free = &slot[i];
        }
        if (!free) return false;
        std::memcpy(free->data, ram + (size_t(page) << 12), 4096);
        free->page = page;
        free->tag.store(tag, std::memory_order_release);
        if (tag > newest.load(std::memory_order_relaxed)) newest.store(tag, std::memory_order_release);
        return true;
    }
    // Render thread: whether a copy applies to bytes [lo, hi) of the job it parses.
    bool covers(uint32_t lo, uint32_t hi) const {
        std::atomic_thread_fence(std::memory_order_acquire);
        if (!job || hi <= lo || newest.load(std::memory_order_acquire) < job) return false;
        for (uint32_t i = 0; i < SLOTS; ++i)
            if (applies(i) && slot[i].page >= lo >> 12 && slot[i].page <= (hi - 1) >> 12) return true;
        return false;
    }
    // Render thread: `dst` holds bytes [lo, hi) read from RAM; the copies
    // over them (per page the one of the oldest jobs still to parse).
    void patch(uint8_t* dst, uint32_t lo, uint32_t hi) const {
        if (!covers(lo, hi)) return;
        for (uint32_t i = 0; i < SLOTS; ++i) {
            const uint32_t p = slot[i].page;
            if (!applies(i) || p < lo >> 12 || p > (hi - 1) >> 12) continue;
            bool oldest = true;
            for (uint32_t k = 0; k < SLOTS && oldest; ++k)
                oldest = k == i || !applies(k) || slot[k].page != p ||
                         slot[k].tag.load(std::memory_order_relaxed) >= slot[i].tag.load(std::memory_order_relaxed);
            if (!oldest) continue;
            const uint32_t a = std::max(lo, p << 12), b = uint32_t(std::min<uint64_t>(hi, (uint64_t(p) + 1) << 12));
            std::memcpy(dst + (a - lo), slot[i].data + (a & 0xFFFu), b - a);
        }
    }

private:
    bool applies(uint32_t i) const { return slot[i].tag.load(std::memory_order_acquire) >= job; }
};

struct Nv2aTexCache {
    // Table layout (dwords), mirrored in nv2a_texel.glsl.
    static constexpr uint32_t NONE        = 0xFFFFFFFFu;
    static constexpr uint32_t SLOT_DW     = 16;
    static constexpr uint32_t MAX_DRAWS   = 1024;
    static constexpr uint32_t REC_DW      = SLOT_DW + MAX_DRAWS * 4;
    static constexpr uint32_t REC_DWORDS  = 24;
    static constexpr uint32_t REC_IMAGE   = 20;   // the record's host image (NONE: none)
    static constexpr uint32_t MAX_RECORDS = 4096;
    static constexpr uint32_t JOB_DW      = REC_DW + MAX_RECORDS * REC_DWORDS;
    static constexpr uint32_t JOB_DWORDS  = 20;
    static constexpr uint32_t MAX_JOBS    = 1024;
    static constexpr uint32_t TABLE_DWORDS = JOB_DW + MAX_JOBS * JOB_DWORDS;
    static constexpr uint32_t DECODE_GROUPS = 4096;   // texdecode.comp.glsl TC_DECODE_GROUPS

    bool enabled = false;          // XERMU_TEXCACHE=1 and the buffers exist

    // The guest RAM write watch (Executor::watch_ram_gen / ram_write_gen
    // by guest physical address); none: hashing only.  XERMU_TEXCACHE_WATCH=0
    // ignores it.  (Generations only: what pending draws read is watched
    // at their kick, watch_kick_reads.)
    struct RamWatch {
        void* user = nullptr;
        void (*watch)(void* user, uint32_t pa, uint32_t size) = nullptr;
        uint32_t (*gen)(void* user, uint32_t pa) = nullptr;
        // Whether a store to the page now bumps its generation (watched).
        bool (*watched)(void* user, uint32_t pa) = nullptr;
        // Pages draws read (watch_sources(); Executor::watch_gpu_reads).
        void (*watch_gpu)(void* user, uint32_t pa, uint32_t size) = nullptr;
        // Pages only vertex fetches read, copied at the parse (the vertex
        // arena; Executor::watch_gpu_vertex_reads).  Unset: watch_gpu.
        void (*watch_vtx)(void* user, uint32_t pa, uint32_t size) = nullptr;
        // (Statistics: what the GPU reads there, 1 surface, 2 texture or
        // palette, 4 vertex array on RAM; Executor::note_gpu_kind.)
        void (*gpu_kind)(void* user, uint32_t pa, uint32_t size, uint32_t kind) = nullptr;
        // (The renderer's RAM mirror: Executor::ram_copy_changed.)
        void (*copy_changed)(void* user, uint32_t* gen, uint32_t pages, bool all,
                             void (*copy)(void*, uint32_t, uint32_t), void* copy_user) = nullptr;
    };
    RamWatch ram_watch;
    bool use_watch = true;
    // The watch of an Executor (watch_ram_gen, ram_write_gen).
    template <class Exec> static RamWatch ram_watch_of(Exec& exec) {
        RamWatch w;
        w.user = &exec;
        w.watch = [](void* u, uint32_t pa, uint32_t size) { static_cast<Exec*>(u)->watch_ram_gen(pa, size); };
        w.gen = [](void* u, uint32_t pa) { return static_cast<Exec*>(u)->ram_write_gen(pa); };
        w.watched = [](void* u, uint32_t pa) { return static_cast<Exec*>(u)->ram_write_watched(pa); };
        w.watch_gpu = [](void* u, uint32_t pa, uint32_t size) { static_cast<Exec*>(u)->watch_gpu_reads(pa, size); };
        w.watch_vtx = [](void* u, uint32_t pa, uint32_t size) { static_cast<Exec*>(u)->watch_gpu_vertex_reads(pa, size); };
        w.gpu_kind = [](void* u, uint32_t pa, uint32_t size, uint32_t kind) { static_cast<Exec*>(u)->note_gpu_kind(pa, size, kind); };
        w.copy_changed = [](void* u, uint32_t* gen, uint32_t pages, bool all, void (*copy)(void*, uint32_t, uint32_t),
                            void* cu) { static_cast<Exec*>(u)->ram_copy_changed(gen, pages, all, copy, cu); };
        return w;
    }
    VkBuffer table_buf = VK_NULL_HANDLE, arena_buf = VK_NULL_HANDLE;
    VkDeviceMemory table_mem = VK_NULL_HANDLE, arena_mem = VK_NULL_HANDLE;
    VkPipeline decode_pipeline = VK_NULL_HANDLE;   // created by the renderer
    VkBufferView arena_view = VK_NULL_HANDLE;      // binding 8 (always created)

    // Buffers (always created: the descriptors must be valid; disabled
    // with tiny ones when the cache is off).
    // `slots`: the renderer's state slots (nv2a_state_slots.hpp): the table
    // is kept once per slot (see set_slot()).
    bool create(VkDevice dev, VkPhysicalDevice phys, uint32_t slots = 1);
    static constexpr uint32_t MAX_SLOTS = 24;  // (>= the renderer's state slots)
    // State slots: the table's host-written per-batch part (the draws'
    // texture slots, the decode jobs, the enable word) exists once per slot,
    // at table_offset(slot), so that a batch still on the GPU keeps reading
    // its own while the next batch is prepared in another slot.  Records
    // (per entry) are written to a host copy and to the current slot's table,
    // and reach the other slots' tables when they next become current.
    // set_slot(s): slot s's earlier batch has finished on the GPU; later
    // batches are prepared in it (its table disabled until prepare_batch()).
    // From one slot to `n` (the renderer's arm_state_slots(), the device idle).
    bool set_slots(uint32_t n);
    void set_slot(uint32_t s);
    uint32_t slot_count() const { return slots; }
    VkDeviceSize table_offset(uint32_t s) const { return VkDeviceSize(s) * table_stride * 4; }
    VkDeviceSize table_range() const { return table_stride ? VkDeviceSize(TABLE_DWORDS) * 4 : VK_WHOLE_SIZE; }
    // Set by the renderer while batches prepared earlier may still run on
    // the GPU (state slots), else unset: ram_written, whether those batches
    // may write guest RAM [lo, hi) (their surface stores); images before a
    // host image is made or dropped and the image descriptors change (waits
    // until no batch may still use them).
    struct Hooks {
        void* user = nullptr;
        bool (*ram_written)(void* user, uint32_t lo, uint32_t hi) = nullptr;
        void (*images)(void* user) = nullptr;
        // watch_sources(): each RAM range the batch's draws read.
        void (*gpu_read)(void* user, uint32_t pa, uint32_t size) = nullptr;
    };
    Hooks hooks;
    // Set by the renderer while it prepares batches in state slots: the
    // batch's table stays enabled after end_batch() (the batch may still
    // run) until set_slot() reuses the slot.
    bool slots_active = false;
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

    // Host images.  init_host_images(): after the self-tests; `max_images`
    // the descriptor array's size (0: the device cannot index it, none).
    // Creates the samplers and a 1x1 placeholder image for the unused
    // array elements; host images are on when the cache is, max_images > 0
    // and filter_exact.  Always call it (bindings 10 / 11 need the
    // placeholder and samplers).
    bool init_host_images(VkDevice dev, VkPhysicalDevice phys, VkQueue queue, uint32_t family, uint32_t max_images);
    // The descriptor set the images go to (bindings 10 / 11), filled now.
    void bind_host_images(const VkDescriptorSet* sets, uint32_t count);
    // Another set of the layout (the scanout's): bindings 10 / 11 with the
    // placeholder and the samplers, never sampled there.  (Every element is
    // written: lavapipe (Mesa 22.3) reads a bound set's samplers whether a
    // shader uses them or not, and a null one crashes it.)
    void fill_host_bindings(VkDescriptorSet set) const { write_host_bindings(set, false); }
    bool host_images = false;     // on (set by the renderer: capable and filter_exact)
    bool host_capable = false;    // init_host_images() could set them up
    bool host_vol = false;        // 3D host images too (the device's 3D RGBA8 images: init_host_images())
    uint32_t image_slots = 0;
    // Stage t's texture has a host image this batch in draw slot `draw`:
    // bit t (prepare_batch()).
    uint32_t host_mask(uint32_t draw) const { return draw < MAX_DRAWS ? host_masks[draw] : 0u; }
    // For the renderer's per-stage image bindings: stage t's host image
    // slot in draw slot `draw` this batch (NONE: none), a slot's view (the
    // placeholder for NONE or an empty slot) and generation (it changes
    // whenever the slot's view does), and sampler i of the 9.
    uint32_t host_slot(uint32_t draw, uint32_t t) const {
        return draw < MAX_DRAWS && host_slots[draw][t] != 0xFFFFu ? host_slots[draw][t] : NONE;
    }
    VkImageView slot_view(uint32_t slot) const {
        return slot < images.size() && images[slot].view ? images[slot].view : dummy_view;
    }
    // Whether a slot's image is a 3D texture's (a 3D view), and the 3D placeholder.
    bool slot_vol(uint32_t slot) const { return slot < images.size() && images[slot].view && images[slot].vol; }
    VkImageView vol_placeholder() const { return dummy_vol_view; }
    uint32_t slot_gen(uint32_t slot) const { return slot < slot_gens.size() ? slot_gens[slot] : 0u; }
    VkSampler host_sampler(uint32_t i) const { return samplers[i]; }

    // A render() starts / its dirty list restarts at 0.
    void begin_render();
    // The parser's written ranges since the last call (dirty[0, count),
    // count > max: overflow).  reset_list: the caller then zeroes the count.
    void consume_dirty(const uint32_t* dirty, uint32_t count, uint32_t max, bool reset_list);
    // A batch's draws (CPU-known): fill the slots of draws [0, draws) and
    // queue the decodes.  `state`: the state buffer contents to read (the
    // CPU pusher's host copy when there is one).  Enables the slots.
    void prepare_batch(const uint32_t* state, uint32_t draws, const uint8_t* ram, uint32_t ram_bytes);
    // Source snapshots (set before each prepare_batch(); data = nullptr:
    // none): a decode job's texture and palette bytes, copied from guest RAM
    // at the parse into the vertex arena's data area (`data`, dwords
    // [used, cap): after the batch's vertex arrays), where its decode reads
    // them (texdecode.comp.glsl): a CPU store there after the parse needs
    // the parse only (watched as the vertex arena's pages are), as the GPU
    // would have read the texture by then.  A job whose source GPU passes
    // queued or of this batch may write (gpu_writes), or that does not fit
    // (the renderer then grows the arena for the next batches), reads guest
    // RAM as before: whole jobs only.
    struct Snapshots {
        uint32_t* data = nullptr;
        uint32_t used = 0, cap = 0;
        bool (*gpu_writes)(void* user, uint32_t lo, uint32_t hi) = nullptr;
        void* user = nullptr;
    } snap;
    // Copied pages (Nv2aPageCopies) and what each batch keeps for the
    // textures that read them once cow.ok is set, so that every such texture
    // decodes from a snapshot: snapshot dwords (RESERVE_SNAP_DW; the vertex
    // fill and the other snapshots leave them), decode jobs (RESERVE_JOBS)
    // and arena dwords (RESERVE_DWS: an entry the arena has no room for,
    // for one batch).  The CPU thread takes copies only for textures within
    // these (cow_sizes()), and only where no GPU work may write them, so the
    // snapshot's GPU-write check does not apply to them.  A texture the GPU
    // would read from RAM instead (direct path, no snapshot, no decode room)
    // is watched as GPU-read first (guard_ram()): a store after that waits
    // for the parse and the GPU work, as without copies.
    Nv2aPageCopies cow;
    static constexpr uint32_t RESERVE_SNAP_DW = 128 * 1024, RESERVE_JOBS = 64, RESERVE_DWS = 1u << 20;
    bool reserve_ok() const { return enabled && reserve_at != 0; }
    // A texture's sizes in the cache: source bytes as snapshot() takes them
    // (its palette included) and arena dwords (an upper bound); false: one
    // lookup() never caches.  (Any thread: arena_dwords is fixed.)
    bool cow_sizes(uint32_t fmt, uint32_t off, uint32_t control1, uint32_t palette, uint32_t rect, uint32_t ram_bytes,
                   uint32_t& src, uint32_t& dws) const;
    // Resident render targets (the renderer's surface pool): a job that
    // reads guest RAM (no snapshot) whose source a valid colour or zeta
    // target holds reads that target instead (texdecode.comp.glsl; dwords
    // 12-18: entry, RAM base, bytes, pitch, format, x1, y1), through the
    // descriptor set `source` returns (VK_NULL_HANDLE: none).
    // A linear texture (format word, offset, pitch, image rect), or a
    // swizzled one on a swizzled surface, that a resident target holds
    // exactly, sampled from it: its host slot
    // (POOL_SLOT + entry, host_slot()) from `image`, else NONE.
    struct SurfaceSources {
        VkDescriptorSet (*source)(void* user, uint32_t lo, uint32_t hi, uint32_t* j) = nullptr;
        uint32_t (*image)(void* user, uint32_t fmt, uint32_t offset, uint32_t pitch, uint32_t rect) = nullptr;
        void* user = nullptr;
    } surf;
    static constexpr uint32_t POOL_SLOT = 0xF00;   // (above every image slot, below the stage set key's NONE)
    // The batch loads pool entry `entry` (its target no longer holds what
    // the jobs found): their decodes read guest RAM.
    void surface_reloaded(uint32_t entry);
    // The render thread's job's kick snapshot (Nv2aLagModelT::snapshot_
    // vertex): arena attributes it covers are not watched (no parse reads
    // their RAM any more).
    const Nv2aVertexArena::Snapshot* vtx_snap = nullptr;
    // The RAM pages draw [0, draws) read: the textures it samples (and their
    // palettes), the ranges its vertex arrays fetch, and the batch's colour
    // and zeta surfaces ([color_pa, +color_bytes), [zeta_pa, +zeta_bytes)),
    // watched through ram_watch whether the cache is on or not: a CPU store
    // there runs the pending push buffer first (Nv2aState::write_flush).
    // watch = false: hooks.gpu_read only (the state slots' hazard pages).
    // `arena_masks` (per draw; nullptr: none): the attributes the draws
    // fetch from the vertex arena (nv2a_vertex_arena.hpp).  The GPU does not
    // read their RAM: no hooks.gpu_read; watched as vertex-only pages
    // (ram_watch.watch_vtx), since the parse that copies them must still run
    // before a store there.  So are the textures the batch's GPU work reads
    // only from the arena (cached, or decoded from a snapshot: parse_masks).
    // The guest RAM a texture's draws read: [lo, lo + size) (its levels and
    // faces) and, for P8, the 1 KB palette at pal_lo (else ~0u).  From the
    // stage's TEXTURE_FORMAT, OFFSET, CONTROL1, PALETTE and IMAGE_RECT.
    static bool texture_source(uint32_t fmt, uint32_t off, uint32_t control1, uint32_t palette, uint32_t rect,
                               uint32_t ram_bytes, uint32_t& lo, uint32_t& size, uint32_t& pal_lo);
    void watch_sources(const uint32_t* state, uint32_t draws, uint32_t ram_bytes,
                       uint32_t color_pa, uint32_t color_bytes,
                       uint32_t zeta_pa, uint32_t zeta_bytes, bool watch = true,
                       const uint32_t* arena_masks = nullptr);
    // Record the queued decodes (after the surface load, before the draws).
    // A job reading a resident target binds its set 2; returns whether one
    // did (the caller then rebinds its own).
    bool record_decodes(VkCommandBuffer cmd, VkPipelineLayout layout);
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
        bool by_write = false;                  // needs_decode from a parsed RAM write
        uint32_t epoch = 0;                     // render of the last validation
        uint64_t last_use = 0;                  // batch serial
        uint64_t job_batch = 0;
        uint64_t ram_job_batch = 0;             // batch of its last decode from guest RAM (no snapshot)
        bool host_ok = false;                   // may have a host image
        uint32_t img = NONE;                    // its host image slot
        uint64_t copy_batch = 0;                // batch of its last image fill
        uint32_t sx = 0, sy = 0, levels = 0;    // (host_ok: the image's size)
        uint32_t sz = 1;                        // (a 3D texture's depth: a 3D image)
        uint32_t faces = 1;                     // 6: a cube map (its image's layers)
        bool rgba_spare = false;                // RGBA8 only because the arena had room (rgba_spare below)
        bool in_reserve = false;                // arena room from the copies' reserve: this batch only
    };
    struct HostImage {
        VkImage image = VK_NULL_HANDLE;
        Nv2aVkBlocks::Allocation mem;
        VkImageView view = VK_NULL_HANDLE;
        VkDeviceSize bytes = 0;
        uint32_t owner = NONE;                  // entry id
        bool vol = false;                       // a 3D image (view type 3D)
    };
    uint32_t* table = nullptr;     // mapped (written only)
    uint32_t arena_dwords = 0;
    std::vector<Entry> entries;    // by record id
    std::vector<uint32_t> free_ids;   // (the lowest id taken first)
    uint32_t ids_used = 0;            // ids below it may be live: the scans stop there
    std::unordered_map<Key, uint32_t, KeyHash> index;
    std::map<uint32_t, uint32_t> free_space;   // arena dword offset -> dwords
    uint32_t epoch = 1;
    uint64_t batch_serial = 1;
    uint32_t dirty_seen = 0;
    std::vector<uint32_t> batch_ranges;        // { lo, hi } since the last end_batch
    bool batch_overflow = false;
    std::vector<uint32_t> jobs;                // record ids queued for this batch
    std::vector<VkDescriptorSet> job_sets;     // their resident target's set (VK_NULL_HANDLE: none)
    bool jobs_recorded = false;

    VkDevice dev_ = VK_NULL_HANDLE;
    VkPhysicalDevice phys_ = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> img_sets;      // (one per state slot)
    uint32_t slots = 1, cur_slot = 0;
    uint32_t table_stride = 0;                 // dwords between the slots' tables (0: one table)
    uint32_t* table_base = nullptr;            // slot 0's table (`table`: the current slot's)
    std::vector<uint32_t> rec_shadow;          // the records (slots > 1)
    std::vector<uint64_t> rec_stale[MAX_SLOTS];   // per slot: records changed since it was current
    uint32_t* rec(uint32_t id) {
        return slots > 1 ? rec_shadow.data() + size_t(id) * REC_DWORDS : table + REC_DW + id * REC_DWORDS;
    }
    void rec_commit(uint32_t id);
    std::vector<HostImage> images;              // by slot
    std::vector<uint32_t> free_slots;
    VkDeviceSize img_bytes = 0, img_budget = 0;
    uint32_t img_type = 0;                      // memory type of the images
    Nv2aVkBlocks img_blocks;                    // their memory
    VkImage dummy_image = VK_NULL_HANDLE;
    VkDeviceMemory dummy_mem = VK_NULL_HANDLE;
    VkImageView dummy_view = VK_NULL_HANDLE;
    VkImage dummy_vol_image = VK_NULL_HANDLE;      // (the 3D placeholder, 1 x 1 x 1)
    VkDeviceMemory dummy_vol_mem = VK_NULL_HANDLE;
    VkImageView dummy_vol_view = VK_NULL_HANDLE;
    VkSampler samplers[9] = {};
    std::vector<uint32_t> copies;               // entry ids whose image is (re)filled this batch
    uint8_t host_masks[MAX_DRAWS] = {};
    uint8_t parse_masks[MAX_DRAWS] = {};        // stages whose GPU reads are the arena's only (bit t)
    bool snapshot(uint32_t* j, const Entry& e, const uint8_t* ram, uint32_t ram_bytes, bool copied);
    bool copied(const Entry& e) const {
        return cow.covers(e.src_lo, e.src_hi) || (e.pal_hi && cow.covers(e.pal_lo, e.pal_hi));
    }
    bool guard_ram(const Entry& e);
    void drop_reserved();
    uint32_t reserve_at = 0, reserve_used = 0;  // the copies' arena reserve (dwords)
    std::vector<uint8_t> cow_buf;               // (rehash of copied bytes)
    uint16_t host_slots[MAX_DRAWS][4] = {};     // (0xFFFF: none)
    std::vector<uint32_t> slot_gens;            // by slot
    bool make_image(uint32_t id);
    void drop_image(uint32_t id);
    void write_image_descriptor(uint32_t slot);
    void write_host_bindings(VkDescriptorSet set, bool with_images) const;
    void free_images();

    bool make_arena_view(VkDevice dev, uint32_t max_elems, VkDeviceSize bytes);
    bool watching() const { return use_watch && ram_watch.watch && ram_watch.gen; }
    uint64_t gen_sum(const Entry& e) const;
    void rehash(Entry& e, const uint8_t* ram);
    uint32_t lookup(const Key& k, uint32_t ram_bytes, bool reserve = false);
    bool alloc(uint32_t dws, uint32_t& at);
    void release(uint32_t id);
    void invalidate_range(uint32_t lo, uint32_t hi);
    void invalidate_all();

public:
    struct Stats {
        uint64_t lookups = 0, hits = 0, decodes = 0, decoded_texels = 0, uncached = 0;
        uint64_t decodes_written = 0, texels_written = 0, decodes_linear = 0, texels_linear = 0, direct_written = 0;
        uint64_t hashed_bytes = 0, hash_ns = 0, evictions = 0, renders = 0, gen_skips = 0, hash_skips = 0;
        uint64_t images_made = 0, images_dropped = 0, image_copies = 0, host_stages = 0, pool_stages = 0, pool_decodes = 0;
        uint64_t rgba_spare = 0, rgba_spare_denied = 0, rgba_spare_released = 0;
        uint64_t snapshots = 0, snapshot_bytes = 0, snapshot_ns = 0;
        uint64_t snapshot_full = 0, snapshot_hazards = 0;   // jobs left on guest RAM: no room; GPU writes pending
        uint64_t surface_decodes = 0, surface_reloaded = 0;  // of those: read from a resident target; sent back to RAM
        uint32_t snapshot_max_batch_bytes = 0;
        uint64_t cow_entries = 0, cow_reserved = 0;          // entries read with copied pages; of those in the arena reserve
    } stats;
private:
    bool log_stats = false;
    // XERMU_TEXCACHE_RGBA (default on): a colour texture of the raw-word kind
    // (3) is stored as RGBA8 instead (kind 1 / 4: the fragment shader reads
    // its bytes, no per-texel decode) while the arena's free space holds it
    // with a quarter of the arena left over.  The arena is not enlarged and
    // no entry is evicted for it; when space runs out, these entries are the
    // first released (and come back as kind 3).
    bool rgba_spare = true;
};

} // namespace systems::xbox
