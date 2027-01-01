#version 450
// costselftest.frag.glsl — each fragment counted, as the draw fragment
// shader counts a draw's pixels (OPT_COST).
layout(std430, binding = 0) buffer Count { uint n; };
void main() { atomicAdd(n, 1u); }
