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

namespace xbox {

struct Nv2aCpuPusher {
    // One parser dispatch, as one vkCmdDispatch of pushbuf_parse.comp with
    // PARSE_LANES = 1.  `state`: the renderer's state buffer (dword-addressed
    // as gpu.data[] in the shader, GpuBufferLayout::TOTAL_SIZE bytes); `ram`:
    // guest RAM, `ram_bytes` (a power of two) long, as CTL_RAM_SIZE says;
    // `frame_id`: the push constant (the parser does not read it).
    void dispatch(uint32_t* state, uint8_t* ram, uint32_t ram_bytes, uint32_t frame_id);
};

} // namespace xbox
