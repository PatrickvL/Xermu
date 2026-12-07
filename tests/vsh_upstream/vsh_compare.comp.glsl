// ---------------------------------------------------------------------------
// vsh_compare.comp.glsl -- one recorded vertex-interpreter call (vsh_job.h)
// run by Xermu's nv2a_vsh.glsl on the GPU: the same source the draw and the
// pusher run, one invocation. Binding 6: the job; 7: the result.
// ---------------------------------------------------------------------------
#version 450
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_control_flow_attributes : require
#define NV2A_WRITABLE
#include "nv2a_common.glsl"

layout(local_size_x = 1) in;
layout(set = 0, binding = 6) buffer JobBuffer { uint w[]; } job;
layout(set = 0, binding = 7) buffer ResultBuffer { uint w[]; } res;

vec4 vsh_const(uint i) {
    uint b = VS_CONST_DW + min(i, 191u) * 4u;
    return vec4(uintBitsToFloat(gpu.data[b]), uintBitsToFloat(gpu.data[b + 1u]),
                uintBitsToFloat(gpu.data[b + 2u]), uintBitsToFloat(gpu.data[b + 3u]));
}
void vsh_const_write(uint i, vec4 v, uint mask) {
    uint b = VS_CONST_DW + min(i, 191u) * 4u;
    if ((mask & 8u) != 0u) gpu.data[b] = floatBitsToUint(v.x);
    if ((mask & 4u) != 0u) gpu.data[b + 1u] = floatBitsToUint(v.y);
    if ((mask & 2u) != 0u) gpu.data[b + 2u] = floatBitsToUint(v.z);
    if ((mask & 1u) != 0u) gpu.data[b + 3u] = floatBitsToUint(v.w);
}

#include "nv2a_vsh.glsl"

vec4 job_vec4(uint at) {
    return vec4(uintBitsToFloat(job.w[at]), uintBitsToFloat(job.w[at + 1u]),
                uintBitsToFloat(job.w[at + 2u]), uintBitsToFloat(job.w[at + 3u]));
}
void res_vec4(uint at, vec4 v) {
    res.w[at] = floatBitsToUint(v.x); res.w[at + 1u] = floatBitsToUint(v.y);
    res.w[at + 2u] = floatBitsToUint(v.z); res.w[at + 3u] = floatBitsToUint(v.w);
}

void main() {
    // Job -> the state the interpreter reads.
    for (uint i = 0u; i < 136u * 4u; i++) gpu.data[VS_PROGRAM_DW + i] = job.w[936u + i];
    for (uint i = 0u; i < 192u * 4u; i++) gpu.data[VS_CONST_DW + i] = job.w[168u + i];
    for (uint i = 0u; i < 16u; i++) v_regs[i] = job_vec4(4u + i * 4u);
    for (uint i = 0u; i < 12u; i++) r_regs[i] = job_vec4(68u + i * 4u);
    r_regs[12] = vec4(0.0f);
    for (uint i = 0u; i < 13u; i++) o_regs[i] = job_vec4(116u + i * 4u);
    a0 = int(uintBitsToFloat(job.w[0]));

    run_program(0u);

    // Interpreter state -> result.
    res.w[0] = floatBitsToUint(float(a0));
    for (uint i = 0u; i < 12u; i++) res_vec4(4u + i * 4u, r_regs[i]);
    for (uint i = 0u; i < 13u; i++) res_vec4(52u + i * 4u, o_regs[i]);
    for (uint i = 0u; i < 192u; i++) res_vec4(104u + i * 4u, vec4(
        uintBitsToFloat(gpu.data[VS_CONST_DW + i * 4u]), uintBitsToFloat(gpu.data[VS_CONST_DW + i * 4u + 1u]),
        uintBitsToFloat(gpu.data[VS_CONST_DW + i * 4u + 2u]), uintBitsToFloat(gpu.data[VS_CONST_DW + i * 4u + 3u])));
}
