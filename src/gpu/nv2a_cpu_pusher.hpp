#pragma once
// ---------------------------------------------------------------------------
// nv2a_cpu_pusher.hpp — the NV2A push buffer parser on a CPU thread.
//
// The GPU parser's source, src/gpu/shaders/pushbuf_parse.glsl (with the
// parts of nv2a_common.glsl, nv2a_vsh.glsl and nv2a_fetch.glsl it uses),
// compiled as C++ (see the .cpp): one dispatch() writes exactly the state
// buffer and RAM dwords that one vkCmdDispatch of the parser with
// PARSE_LANES = 1 writes.  Method logic changes go into that one source.
// ---------------------------------------------------------------------------

#include <cstdint>
#include <vector>

namespace xbox {

struct Nv2aCpuPusher {
    // One parser dispatch, as one vkCmdDispatch of pushbuf_parse.comp with
    // PARSE_LANES = 1.  `state`: the renderer's state buffer (dword-addressed
    // as gpu.data[] in the shader, GpuBufferLayout::TOTAL_SIZE bytes); `ram`:
    // the RAM the parser reads, `ram_bytes` (a power of two) long, as
    // CTL_RAM_SIZE says; `ram_copy` (optional): a second RAM image of the
    // same size that every RAM write also goes to (the renderer's copy mode:
    // `ram` is the mirror the GPU passes read and write, `ram_copy` guest
    // RAM); `frame_id`: the push constant (the parser does not read it).
    void dispatch(uint32_t* state, uint8_t* ram, uint32_t ram_bytes, uint32_t frame_id, uint8_t* ram_copy = nullptr);

    // The shared source's nv_unorm_to_float (nv2a_common.glsl), as this
    // C++ build of it computes it (test_nv2a_unorm).
    static float unorm_to_float(uint32_t v, uint32_t n);
    // The shared source's mark_dirty (pushbuf_parse.glsl) on a state
    // buffer (its control block's dirty list; test_nv2a_texcache_dirty).
    static void mark_dirty(uint32_t* state, uint32_t start, uint32_t size);

    // The parser reads only a host-memory copy of the state buffer (mapped
    // GPU memory can be uncached or write-combined for CPU reads: ~130 ns per
    // 64-byte line on Intel ANV vs ~6 ns from the heap) and writes every
    // change to both.  Before each dispatch it refreshes the copy from
    // `state` in the ranges below: the dwords the parser reads that others
    // write between dispatches (the renderer's CPU -> GPU control fields, the
    // GPU's occlusion count).  Set by the renderer before the first dispatch;
    // invalidate() after anything else writes the state buffer (power-on), so
    // that the next dispatch copies all of it.  XERMU_PUSHER_SHADOW_CHECK=1
    // compares the copy with the whole state buffer before each dispatch
    // (after the refresh) and reports dwords that differ.
    struct Range { uint32_t first, count; };
    static constexpr int MAX_REFRESH = 8;
    Range refresh[MAX_REFRESH] = {};
    int refresh_n = 0;
    uint32_t state_dwords = 0;
    void invalidate() { shadow_valid = false; }
    // The host copy (the state buffer as the last dispatch left it), or
    // null before the first dispatch.
    const uint32_t* host_state() const { return shadow_valid ? shadow.data() : nullptr; }

    static constexpr uint32_t EVAL_SCRATCH_DWORDS = 512;   // (eval_scratch, below)

private:
    std::vector<uint32_t> shadow;
    // The evaluator's coefficients and row buffers (pushbuf_parse.glsl
    // EV_*): written and read by the CPU parser only, so kept out of the
    // state buffer (whose writes also go to mapped GPU memory).
    uint32_t eval_scratch[EVAL_SCRATCH_DWORDS] = {};
    bool shadow_valid = false;
};

} // namespace xbox
