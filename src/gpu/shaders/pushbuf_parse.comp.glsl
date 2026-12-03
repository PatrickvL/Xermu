// ---------------------------------------------------------------------------
// pushbuf_parse.comp.glsl — the push buffer parser on the GPU: the shared
// source (pushbuf_parse.glsl, also the CPU parser's) as a compute shader.
// ---------------------------------------------------------------------------
#version 450
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_control_flow_attributes : require
#include "pushbuf_parse.glsl"
