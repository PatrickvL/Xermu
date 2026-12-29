// ---------------------------------------------------------------------------
// nv2a_tables.glsl — the shaders' constant tables, read from a buffer.
//
// A CONST_ARRAY indexed at run time becomes a per-invocation copy in the
// SPIR-V (glslang's "indexable" function variable, initialised from the
// constant).  Mesa moves such copies to constant data; Intel's Windows
// compiler (IGC) keeps them in scratch memory and fills it on every
// invocation: Ford Racing 2's draw shader spent ~87% of its time per pixel
// there (10.9 ns per fragment, 1.4 without the copies, Iris Xe).  So the
// shaders read the tables from one read-only storage buffer (set 0, binding
// 12), filled once at device init from the same CONST_ARRAYs
// (Nv2aCpuPusher::fill_const_tables()), through the accessor next to each
// table: CTAB() / CTAB4() read the buffer in GLSL and index the array in C++
// (nv2a_cpu_pusher.cpp, the tests), so the CONST_ARRAY stays the one
// definition of the data.
//
// The tables' offsets in the buffer (dwords; a uvec4 table's on a multiple
// of 4): macros, so every includer (GLSL, the C++ structs) sees them once.  Nv2aCpuPusher::fill_const_tables() asserts that each table fits.
// ---------------------------------------------------------------------------
#ifndef NV2A_TABLES_GLSL
#define NV2A_TABLES_GLSL

#define CT_FMT_RECORD       0u      // NV_FMT_RECORD [67] uvec4 (nv2a_texlayout.glsl)
#define CT_NAMED_ATTRIBUTE  268u    // NAMED_ATTRIBUTE [32] uvec4 (nv2a_method_code.glsl)
#define CT_METHOD_CODE      396u    // NV_METHOD_CODE [1024] (nv2a_method_code.glsl)
#define CT_DITHER_MASK      1420u   // NV_DITHER_MASK [112] (nv2a_dither.glsl)
#define CT_FOG_EXP          1532u   // NV_FOG_EXP [33] (nv2a_common.glsl)
#define CT_FOG_EXP2         1565u   // NV_FOG_EXP2 [33] (nv2a_common.glsl)
#define CT_RCP_EST          1598u   // HW_RCP_EST [16] (nv2a_common.glsl)
#define CT_RSQ_EST          1614u   // HW_RSQ_EST [32] (nv2a_vsh.glsl)
#define CT_ILU_EXPP         1646u   // ILU_EXPP [33] (nv2a_vsh.glsl)
#define CT_ILU_LOGP         1679u   // ILU_LOGP [33] (nv2a_vsh.glsl)
#define CT_DWORDS           1712u

#ifndef __cplusplus   // (GLSL; C++ (the parser, TexDecode) indexes the arrays)
layout(set = 0, binding = 12) readonly buffer ConstTables { uint d[]; } ctab;
layout(set = 0, binding = 12) readonly buffer ConstTablesQuads { uvec4 v[]; } ctab4;
#define CTAB(name, off, i) ctab.d[(off) + (i)]
#define CTAB4(name, off, i) ctab4.v[((off) >> 2) + (i)]
#else
#define CTAB(name, off, i) name[i]
#define CTAB4(name, off, i) name[i]
#endif

#endif   // NV2A_TABLES_GLSL
