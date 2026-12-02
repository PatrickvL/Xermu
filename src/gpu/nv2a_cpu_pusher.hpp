#pragma once
// ---------------------------------------------------------------------------
// nv2a_cpu_pusher.hpp — the NV2A push buffer parser on a CPU thread.
//
// A 1:1 C++ translation of src/gpu/shaders/pushbuf_parse.comp.glsl (and the
// parts of nv2a_common.glsl, nv2a_vsh.glsl and nv2a_fetch.glsl it uses): one
// dispatch() writes exactly the state buffer and RAM dwords that one
// vkCmdDispatch of the parser with PARSE_LANES = 1 writes.  Method logic
// changes must go into both (the .cpp keeps the shader's function names and
// order, so that fixes port by diff).
// ---------------------------------------------------------------------------

#include <cstdint>
#include <vector>

namespace xbox {

struct Nv2aCpuPusher {
    // One parser dispatch, as one vkCmdDispatch of pushbuf_parse.comp with
    // PARSE_LANES = 1.  `state`: the renderer's state buffer (dword-addressed
    // as gpu.data[] in the shader, GpuBufferLayout::TOTAL_SIZE bytes); `ram`:
    // guest RAM, `ram_bytes` (a power of two) long, as CTL_RAM_SIZE says;
    // `frame_id`: the push constant (the parser does not read it).
    void dispatch(uint32_t* state, uint8_t* ram, uint32_t ram_bytes, uint32_t frame_id);

    // The parser reads only a host-memory copy of the state buffer (mapped
    // GPU memory can be uncached or write-combined for CPU reads) and writes
    // every change to both.  Before each dispatch it refreshes the copy from
    // `state` in dwords [refresh_first, refresh_first + refresh_count): the
    // only ones written by others between dispatches (the control block:
    // the renderer's CPU -> GPU fields, the GPU's occlusion count).  Set by
    // the renderer before the first dispatch; invalidate() after anything
    // else writes the state buffer (power-on), so that the next dispatch
    // copies all of it.
    uint32_t state_dwords = 0, refresh_first = 0, refresh_count = 0;
    void invalidate() { shadow_valid = false; }

private:
    std::vector<uint32_t> shadow;
    bool shadow_valid = false;
};

} // namespace xbox
