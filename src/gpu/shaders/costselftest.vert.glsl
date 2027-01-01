#version 450
// costselftest.vert.glsl — the GPU time model's count self-test
// (Nv2aVkRenderer::cost_selftest): three triangles in a 64 x 64 frame, in
// pixels.  A square of 32 x 32 pixels as two triangles (its diagonal runs
// through pixel centres: each counts once under the rasterization rules)
// and a triangle whose edges pass no pixel centre (171 pixels).
const vec2 P[9] = vec2[](vec2(8.0, 8.0), vec2(40.0, 8.0), vec2(40.0, 40.0),
                         vec2(8.0, 8.0), vec2(40.0, 40.0), vec2(8.0, 40.0),
                         vec2(44.0, 2.0), vec2(62.3, 2.0), vec2(44.0, 20.3));
void main() { gl_Position = vec4(P[gl_VertexIndex] / 32.0 - 1.0, 0.0, 1.0); }
