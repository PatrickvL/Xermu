// nv2a_fs_key.hpp -- the specialisation key of the NV2A draw fragment shader.
//
// A key holds one 32-bit value per specialisation constant of
// nv2a_draw.frag.glsl / nv2a_texel.glsl (index = constant_id); 0 means
// "generic" (read the value from the draw's state at run time, as the uber
// shader does).  The all-zero key (with TC_ON) is the uber pipeline; the
// renderer builds the other keys' pipelines in the background and draws with
// the uber pipeline until a variant is ready (nv2a_vk_renderer.cpp, FS
// variants).
//
// Index ranges:
//   0 - 15   reserved (render-perf)
//   16       TC_ON: the texture cache's paths compiled in (texcache)
//   17 - 20  per texture stage: the sample-path class word (texcache,
//            nv2a_tex_stage_key)
//   21 - 31  reserved (texcache)
//   32 - 68  the combiner configuration (see nv2a_draw.frag.glsl SC_COMB_*)
#pragma once
#include <cstddef>
#include <cstdint>
#include <cstring>
// The texture stage's class word for key index TEX_STAGE + stage (texcache,
// nv2a_fs_key_tex.hpp): nv2a_tex_stage_key(ds, ext, stage, host_image), 0 = generic.
#if __has_include("nv2a_fs_key_tex.hpp")
#include "nv2a_fs_key_tex.hpp"
#define NV2A_FS_KEY_TEX 1
#endif

namespace xbox {
#ifndef NV2A_FS_KEY_TEX
inline uint32_t nv2a_tex_stage_key(const uint32_t*, const uint32_t*, unsigned, bool = false) { return 0; }
#endif

struct Nv2aFsKey {
    static constexpr uint32_t COUNT = 69;
    static constexpr uint32_t TC_ON = 16;
    static constexpr uint32_t TEX_STAGE = 17;          // + stage
    static constexpr uint32_t COMB_ON = 32, COMB_STAGES = 33, COMB_CONTROL = 34;
    static constexpr uint32_t COMB_CICW = 35, COMB_COCW = 43, COMB_AICW = 51, COMB_AOCW = 59;   // + stage
    static constexpr uint32_t COMB_CW0 = 67, COMB_CW1 = 68;

    uint32_t sc[COUNT] = {};

    bool operator==(const Nv2aFsKey& o) const { return std::memcmp(sc, o.sc, sizeof sc) == 0; }
    bool operator!=(const Nv2aFsKey& o) const { return !(*this == o); }
    // The uber pipeline's key (TC_ON aside, every value generic).
    bool generic() const {
        for (uint32_t i = 0; i < COUNT; ++i)
            if (i != TC_ON && sc[i] != 0) return false;
        return true;
    }
    size_t hash() const {
        uint64_t h = 1469598103934665603ull;
        for (uint32_t v : sc) { h ^= v; h *= 1099511628211ull; }
        return size_t(h ^ (h >> 32));
    }
};
struct Nv2aFsKeyHash { size_t operator()(const Nv2aFsKey& k) const { return k.hash(); } };


// Which axes the key builder fills (XERMU_FS_VARIANTS: 0 = none, i.e. the uber
// pipeline only; default all).
struct Nv2aFsAxes { bool combiner = true, texture = true; };

// The key of a draw: ds / ext as above; tc_on = the texture cache's paths;
// host_mask: bit t, stage t's texture has a host image this batch (the
// texture cache's, Nv2aTexCache::host_mask(); 0: none).
inline Nv2aFsKey nv2a_fs_key_for(const uint32_t* ds, const uint32_t* ext, bool tc_on, const Nv2aFsAxes& axes,
                                 uint32_t host_mask = 0) {
    Nv2aFsKey k;
    k.sc[Nv2aFsKey::TC_ON] = tc_on ? 1u : 0u;
    if (axes.texture)
        for (unsigned t = 0; t < 4; ++t) k.sc[Nv2aFsKey::TEX_STAGE + t] = nv2a_tex_stage_key(ds, ext, t, (host_mask >> t) & 1u);
    if (axes.combiner) {
        // Snapshot dwords (nv2a_common.glsl DS_*): 20 COMBINER_CONTROL, 21 /
        // 29 / 37 / 45 + s colour / alpha input and output words, 108 / 109
        // the final combiner's.  Only the stages in use count.
        const uint32_t control = ds[20];
        uint32_t stages = control & 0xFFu;
        stages = stages < 1 ? 1 : stages > 8 ? 8 : stages;
        k.sc[Nv2aFsKey::COMB_ON] = 1;
        k.sc[Nv2aFsKey::COMB_STAGES] = stages;
        k.sc[Nv2aFsKey::COMB_CONTROL] = control;
        for (uint32_t s = 0; s < stages; ++s) {
            k.sc[Nv2aFsKey::COMB_CICW + s] = ds[21 + s];
            k.sc[Nv2aFsKey::COMB_COCW + s] = ds[29 + s];
            k.sc[Nv2aFsKey::COMB_AICW + s] = ds[37 + s];
            k.sc[Nv2aFsKey::COMB_AOCW + s] = ds[45 + s];
        }
        k.sc[Nv2aFsKey::COMB_CW0] = ds[108];
        k.sc[Nv2aFsKey::COMB_CW1] = ds[109];
    }
    return k;
}

// The ds/ext state nv2a_fs_key_for() reads (plus the host-image address test
// of nv2a_tex_stage_key()), kept by the renderer's per-draw-slot key memo: a
// hit compares these and copies the cached key, skipping both the four
// nv2a_tex_stage_key() calls and the 69-word FNV hash.  A comparison that is
// over-conservative is only a false miss; missing a word the key reads would
// return a wrong pipeline, so this covers every dword the key path reads.
struct Nv2aFsKeyInputs {
    uint32_t shader_stages = 0;        // ext[EXT_SHADER_STAGES] (5 bits per stage)
    uint32_t tex[4][3] = {};           // per stage: TEXTURE_FORMAT, CONTROL0, FILTER
    uint32_t tex_addr[4] = {};         // per stage: SET_TEXTURE_ADDRESS (the host-image test)
    uint32_t control = 0;              // COMBINER_CONTROL (ds[20])
    uint32_t cicw[8] = {}, cocw[8] = {}, aicw[8] = {}, aocw[8] = {};   // only `stages` used
    uint32_t cw0 = 0, cw1 = 0;         // ds[108], ds[109]
};

inline void nv2a_fs_inputs_for(Nv2aFsKeyInputs& in, const uint32_t* ds, const uint32_t* ext) {
    // The same snapshot fields as nv2a_fs_key_tex.cpp / nv2a_common.glsl.
    constexpr uint32_t DS_TEX_FORMAT = 57, DS_TEX_CONTROL0 = 61, DS_TEX_FILTER = 65, EXT_TEX_ADDRESS = 8,
                       EXT_SHADER_STAGES = 12;
    in.shader_stages = ext[EXT_SHADER_STAGES];
    for (unsigned t = 0; t < 4; ++t) {
        in.tex[t][0] = ds[DS_TEX_FORMAT + t];
        in.tex[t][1] = ds[DS_TEX_CONTROL0 + t];
        in.tex[t][2] = ds[DS_TEX_FILTER + t];
        in.tex_addr[t] = ext[EXT_TEX_ADDRESS + t];
    }
    const uint32_t control = ds[20];
    in.control = control;
    uint32_t stages = control & 0xFFu;
    stages = stages < 1 ? 1 : stages > 8 ? 8 : stages;
    for (uint32_t s = 0; s < 8; ++s) {
        in.cicw[s] = s < stages ? ds[21 + s] : 0;
        in.cocw[s] = s < stages ? ds[29 + s] : 0;
        in.aicw[s] = s < stages ? ds[37 + s] : 0;
        in.aocw[s] = s < stages ? ds[45 + s] : 0;
    }
    in.cw0 = ds[108];
    in.cw1 = ds[109];
}

inline bool nv2a_fs_inputs_match(const Nv2aFsKeyInputs& in, const uint32_t* ds, const uint32_t* ext,
                                 const Nv2aFsAxes& axes) {
    constexpr uint32_t DS_TEX_FORMAT = 57, DS_TEX_CONTROL0 = 61, DS_TEX_FILTER = 65, EXT_TEX_ADDRESS = 8,
                       EXT_SHADER_STAGES = 12;
    if (axes.texture) {
        if (in.shader_stages != ext[EXT_SHADER_STAGES]) return false;
        for (unsigned t = 0; t < 4; ++t)
            if (in.tex[t][0] != ds[DS_TEX_FORMAT + t] || in.tex[t][1] != ds[DS_TEX_CONTROL0 + t] ||
                in.tex[t][2] != ds[DS_TEX_FILTER + t] || in.tex_addr[t] != ext[EXT_TEX_ADDRESS + t])
                return false;
    }
    if (axes.combiner) {
        const uint32_t control = ds[20];
        if (in.control != control) return false;
        uint32_t stages = control & 0xFFu;
        stages = stages < 1 ? 1 : stages > 8 ? 8 : stages;
        for (uint32_t s = 0; s < stages; ++s)
            if (in.cicw[s] != ds[21 + s] || in.cocw[s] != ds[29 + s] || in.aicw[s] != ds[37 + s] ||
                in.aocw[s] != ds[45 + s])
                return false;
        if (in.cw0 != ds[108] || in.cw1 != ds[109]) return false;
    }
    return true;
}

} // namespace xbox
