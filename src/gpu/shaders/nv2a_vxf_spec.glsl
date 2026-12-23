// ---------------------------------------------------------------------------
// nv2a_vxf_spec.glsl -- the vertex pre-transform pass for one vertex program
// (nv2a_vxf.comp.glsl built with VXF_SPEC_SLOTS = 8 / 16 / 32): the
// program's XF_SPEC_LEN instruction words (w[1..3] of each slot, from the
// program start up to its final one) are specialisation constants, so the
// compiler folds its decode, operand selection and register indices away
// and keeps the instructions' arithmetic (vsh_step(): the same exact
// operations as the interpreter).  Constant ids 100 + k / 200 + k / 300 + k:
// slot k's words.
// ---------------------------------------------------------------------------

layout(constant_id = 21) const uint XF_SPEC_LEN = 1u;

#define VXF_SLOT(k) \
    layout(constant_id = 100 + k) const uint SW##k##_1 = 0u; \
    layout(constant_id = 200 + k) const uint SW##k##_2 = 0u; \
    layout(constant_id = 300 + k) const uint SW##k##_3 = 1u;
#define VXF_STEP(k) \
    if (uint(k) < XF_SPEC_LEN) vsh_step(uvec4(0u, SW##k##_1, SW##k##_2, SW##k##_3));
#define VXF_SLOTS_0(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7)
#define VXF_SLOTS_1(X) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15)
#define VXF_SLOTS_2(X) X(16) X(17) X(18) X(19) X(20) X(21) X(22) X(23) \
                       X(24) X(25) X(26) X(27) X(28) X(29) X(30) X(31)
#define VXF_SLOTS(X) VXF_SLOTS_0(X) \
    VXF_IF_16(VXF_SLOTS_1(X)) VXF_IF_32(VXF_SLOTS_2(X))
#if VXF_SPEC_SLOTS > 8
#define VXF_IF_16(x) x
#else
#define VXF_IF_16(x)
#endif
#if VXF_SPEC_SLOTS > 16
#define VXF_IF_32(x) x
#else
#define VXF_IF_32(x)
#endif

VXF_SLOTS(VXF_SLOT)
void run_program_spec() { VXF_SLOTS(VXF_STEP) }
