// ---------------------------------------------------------------------------
// mac_check.comp.glsl -- the MAC unit's rounded-product MUL (hw_mul1) against
// the full 48-bit product (hw_mul_wide) on the GPU (run_gpu_mac_check.sh), bit
// for bit, on pseudo-random operands (job word 0 seeds them). Result words: 0
// mismatches, 1-2 the first mismatch's a and b.
// ---------------------------------------------------------------------------
#version 450
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_control_flow_attributes : require
#define NV2A_WRITABLE
#include "nv2a_common.glsl"

layout(local_size_x = 64) in;
layout(set = 0, binding = 6) buffer JobBuffer { uint w[]; } job;
layout(set = 0, binding = 7) buffer ResultBuffer { uint w[]; } res;

vec4 vsh_const(uint i) { return vec4(0.0f); }
void vsh_const_write(uint i, vec4 v, uint mask) {}

#include "nv2a_vsh.glsl"

uint g_rng;
uint next() { g_rng = g_rng * 1664525u + 1013904223u; return g_rng; }
void report(uint a, uint b) {
    if (atomicAdd(res.w[0], 1u) == 0u) { res.w[1] = a; res.w[2] = b; }
}

void main() {
    g_rng = job.w[0] * 2654435761u + gl_LocalInvocationIndex * 40503u + 1u;
    for (uint n = 0u; n < 4096u; n++) {
        uint ua = next(), ub = next();
        if ((n & 1u) != 0u) {   // exponent sums near the normal range's ends
            uint ea = (ua >> 23) & 0xFFu, k = next() % 16u;
            uint eb = (k < 8u ? 123u + k - ea : 373u + k - ea) & 0xFFu;
            ub = (ub & 0x807FFFFFu) | eb << 23;
        }
        float a = uintBitsToFloat(ua), b = uintBitsToFloat(ub);
        if (floatBitsToUint(hw_mul1(a, b)) != floatBitsToUint(hw_mul_wide(a, b))) report(ua, ub);
    }
}
