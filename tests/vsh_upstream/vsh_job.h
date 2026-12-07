// ---------------------------------------------------------------------------
// vsh_job.h -- one vertex-interpreter call as dwords, shared by vsh_bridge.cpp
// (records and replays calls) and vsh_compare.comp.glsl (runs them on the GPU).
// Job: a0 (float bits), v0-v15, r0-r11, o0-o12, c0-c191, then the 136 program
// slots of nv2a_vsh.glsl's encoding. Result: a0 (float bits), r0-r11, o0-o12,
// c0-c191 after the run.
// ---------------------------------------------------------------------------
#pragma once

enum : unsigned {
    kJobA0 = 0,
    kJobV = 4,        // 16 vec4
    kJobR = 68,       // 12 vec4
    kJobO = 116,      // 13 vec4
    kJobC = 168,      // 192 vec4
    kJobProg = 936,   // 136 slots x 4 dwords
    kJobWords = 1480,
    kResA0 = 0,
    kResR = 4,        // 12 vec4
    kResO = 52,       // 13 vec4
    kResC = 104,      // 192 vec4
    kResWords = 872,
};
