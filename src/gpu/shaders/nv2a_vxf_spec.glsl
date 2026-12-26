// ---------------------------------------------------------------------------
// nv2a_vxf_spec.glsl -- the vertex pre-transform pass for one vertex program
// (nv2a_vxf.comp.glsl built with VXF_SPEC_SLOTS = 8 / 16 / 32 / 64 / 136): the
// program's XF_SPEC_LEN instruction words (w[1..3] of each slot, from the
// program start up to its final one) are specialisation constants, so the
// compiler folds its decode, operand selection and register indices away
// and keeps the instructions' arithmetic (vsh_step(): the same exact
// operations as the interpreter).  Constant ids 200 + k / 400 + k / 600 + k:
// slot k's words.
// ---------------------------------------------------------------------------

layout(constant_id = 21) const uint XF_SPEC_LEN = 1u;

#define VXF_SLOT(k) \
    layout(constant_id = 200 + k) const uint SW##k##_1 = 0u; \
    layout(constant_id = 400 + k) const uint SW##k##_2 = 0u; \
    layout(constant_id = 600 + k) const uint SW##k##_3 = 1u;
#define VXF_STEP(k) \
    if (uint(k) < XF_SPEC_LEN) vsh_step(uvec4(0u, SW##k##_1, SW##k##_2, SW##k##_3));
#define VXF_SLOTS_0(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7)
#define VXF_SLOTS_1(X) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15)
#define VXF_SLOTS_2(X) X(16) X(17) X(18) X(19) X(20) X(21) X(22) X(23) \
                       X(24) X(25) X(26) X(27) X(28) X(29) X(30) X(31)
#define VXF_SLOTS_3(X) X(32) X(33) X(34) X(35) X(36) X(37) X(38) X(39) \
                       X(40) X(41) X(42) X(43) X(44) X(45) X(46) X(47) \
                       X(48) X(49) X(50) X(51) X(52) X(53) X(54) X(55) \
                       X(56) X(57) X(58) X(59) X(60) X(61) X(62) X(63)
#define VXF_SLOTS_4(X) X(64) X(65) X(66) X(67) X(68) X(69) X(70) X(71) \
                       X(72) X(73) X(74) X(75) X(76) X(77) X(78) X(79) \
                       X(80) X(81) X(82) X(83) X(84) X(85) X(86) X(87) \
                       X(88) X(89) X(90) X(91) X(92) X(93) X(94) X(95) \
                       X(96) X(97) X(98) X(99) X(100) X(101) X(102) X(103) \
                       X(104) X(105) X(106) X(107) X(108) X(109) X(110) X(111) \
                       X(112) X(113) X(114) X(115) X(116) X(117) X(118) X(119) \
                       X(120) X(121) X(122) X(123) X(124) X(125) X(126) X(127) \
                       X(128) X(129) X(130) X(131) X(132) X(133) X(134) X(135)
#define VXF_SLOTS(X) VXF_SLOTS_0(X) \
    VXF_IF_16(VXF_SLOTS_1(X)) VXF_IF_32(VXF_SLOTS_2(X)) VXF_IF_64(VXF_SLOTS_3(X)) \
    VXF_IF_136(VXF_SLOTS_4(X))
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
#if VXF_SPEC_SLOTS > 32
#define VXF_IF_64(x) x
#else
#define VXF_IF_64(x)
#endif
#if VXF_SPEC_SLOTS > 64
#define VXF_IF_136(x) x
#else
#define VXF_IF_136(x)
#endif

VXF_SLOTS(VXF_SLOT)
void run_program_spec() { VXF_SLOTS(VXF_STEP) }
