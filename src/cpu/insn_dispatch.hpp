#pragma once
#include "emitter.hpp"
#include "context.hpp"
#include <Zydis/Zydis.h>
#include <cstring>
#include <cstdint>
#include <initializer_list>

// ---------------------------------------------------------------------------
// Target CPU feature level.
// Default = Pentium III Coppermine: SSE1 + MMX.  No SSE2.
//
//   TARGET_SSE  Minimum CPU           SIMD features included
//   ────────── ────────────────────── ─────────────────────────────
//   0           Pentium / Pentium MMX  Base MMX only
//   1 (default) Pentium III            SSE1 float + SSE1 MMX extensions
//   2           Pentium 4              SSE2 double + SSE2 integer SIMD
//
// All integer/FPU/privileged dispatch is unconditional (386+ / 486+ / P5+).
// ---------------------------------------------------------------------------
#ifndef TARGET_SSE
#define TARGET_SSE 1
#endif

// ---------------------------------------------------------------------------
// Forward declarations for handler context
// ---------------------------------------------------------------------------

struct Emitter;
struct GuestContext;

// ---------------------------------------------------------------------------
// Instruction class — properties and emit handler for a mnemonic group
// ---------------------------------------------------------------------------

// Handler callback: emits host code for one guest instruction.
// Returns true on success, false if operand form is unsupported.
using EmitHandler = bool (*)(Emitter&                         e,
                              const ZydisDecodedInstruction&   insn,
                              const ZydisDecodedOperand*       ops,
                              const uint8_t*                   raw,
                              GuestContext*                    ctx,
                              bool                             save_flags);

// ---------------------------------------------------------------------------
// Guest ISA filter.  Zydis decodes every extension up to AVX-512; the guest
// CPU (TARGET_SSE) must raise #UD for what it does not have, or the trace
// would copy a 66-prefixed PADDB xmm, MOVDQA, LFENCE, POPCNT... to the host
// and run it there.  Decoder modes that reinterpret old encodings are turned
// off, so F3 0F BD / F3 0F BC decode as BSR / BSF (as on a Pentium III) and
// the MPX / CET / CLDEMOTE hint encodings stay plain NOPs.
// ---------------------------------------------------------------------------
inline void init_guest_decoder(ZydisDecoder& d) {
    ZydisDecoderInit(&d, ZYDIS_MACHINE_MODE_LEGACY_32, ZYDIS_STACK_WIDTH_32);
    for (auto m : { ZYDIS_DECODER_MODE_MPX, ZYDIS_DECODER_MODE_CET,
                    ZYDIS_DECODER_MODE_LZCNT, ZYDIS_DECODER_MODE_TZCNT,
                    ZYDIS_DECODER_MODE_CLDEMOTE, ZYDIS_DECODER_MODE_IPREFETCH })
        ZydisDecoderEnableMode(&d, m, ZYAN_FALSE);
}

// Whether a Jcc/SETcc/CMOVcc condition holds for guest flags `fl`.
inline bool cond_true(ZydisMnemonic m, uint32_t fl) {
    const bool cf = fl & 0x001, pf = fl & 0x004, zf = fl & 0x040, sf = fl & 0x080, of = fl & 0x800;
    switch (m) {
    case ZYDIS_MNEMONIC_JO:   case ZYDIS_MNEMONIC_SETO:   case ZYDIS_MNEMONIC_CMOVO:   return of;
    case ZYDIS_MNEMONIC_JNO:  case ZYDIS_MNEMONIC_SETNO:  case ZYDIS_MNEMONIC_CMOVNO:  return !of;
    case ZYDIS_MNEMONIC_JB:   case ZYDIS_MNEMONIC_SETB:   case ZYDIS_MNEMONIC_CMOVB:   return cf;
    case ZYDIS_MNEMONIC_JNB:  case ZYDIS_MNEMONIC_SETNB:  case ZYDIS_MNEMONIC_CMOVNB:  return !cf;
    case ZYDIS_MNEMONIC_JZ:   case ZYDIS_MNEMONIC_SETZ:   case ZYDIS_MNEMONIC_CMOVZ:   return zf;
    case ZYDIS_MNEMONIC_JNZ:  case ZYDIS_MNEMONIC_SETNZ:  case ZYDIS_MNEMONIC_CMOVNZ:  return !zf;
    case ZYDIS_MNEMONIC_JBE:  case ZYDIS_MNEMONIC_SETBE:  case ZYDIS_MNEMONIC_CMOVBE:  return cf || zf;
    case ZYDIS_MNEMONIC_JNBE: case ZYDIS_MNEMONIC_SETNBE: case ZYDIS_MNEMONIC_CMOVNBE: return !cf && !zf;
    case ZYDIS_MNEMONIC_JS:   case ZYDIS_MNEMONIC_SETS:   case ZYDIS_MNEMONIC_CMOVS:   return sf;
    case ZYDIS_MNEMONIC_JNS:  case ZYDIS_MNEMONIC_SETNS:  case ZYDIS_MNEMONIC_CMOVNS:  return !sf;
    case ZYDIS_MNEMONIC_JP:   case ZYDIS_MNEMONIC_SETP:   case ZYDIS_MNEMONIC_CMOVP:   return pf;
    case ZYDIS_MNEMONIC_JNP:  case ZYDIS_MNEMONIC_SETNP:  case ZYDIS_MNEMONIC_CMOVNP:  return !pf;
    case ZYDIS_MNEMONIC_JL:   case ZYDIS_MNEMONIC_SETL:   case ZYDIS_MNEMONIC_CMOVL:   return sf != of;
    case ZYDIS_MNEMONIC_JNL:  case ZYDIS_MNEMONIC_SETNL:  case ZYDIS_MNEMONIC_CMOVNL:  return sf == of;
    case ZYDIS_MNEMONIC_JLE:  case ZYDIS_MNEMONIC_SETLE:  case ZYDIS_MNEMONIC_CMOVLE:  return zf || sf != of;
    case ZYDIS_MNEMONIC_JNLE: case ZYDIS_MNEMONIC_SETNLE: case ZYDIS_MNEMONIC_CMOVNLE: return !zf && sf == of;
    default: return false;
    }
}

inline bool is_jcc(ZydisMnemonic m) {
    switch (m) {
    case ZYDIS_MNEMONIC_JO: case ZYDIS_MNEMONIC_JNO: case ZYDIS_MNEMONIC_JB: case ZYDIS_MNEMONIC_JNB:
    case ZYDIS_MNEMONIC_JZ: case ZYDIS_MNEMONIC_JNZ: case ZYDIS_MNEMONIC_JBE: case ZYDIS_MNEMONIC_JNBE:
    case ZYDIS_MNEMONIC_JS: case ZYDIS_MNEMONIC_JNS: case ZYDIS_MNEMONIC_JP: case ZYDIS_MNEMONIC_JNP:
    case ZYDIS_MNEMONIC_JL: case ZYDIS_MNEMONIC_JNL: case ZYDIS_MNEMONIC_JLE: case ZYDIS_MNEMONIC_JNLE:
        return true;
    default: return false;
    }
}

// A near branch with a 16-bit operand size (66h), whose target wraps at
// 64 KB: the trace builder leaves it to Executor::near_branch16.
inline bool is_near_branch16(const ZydisDecodedInstruction& insn) {
    if (insn.operand_width != 16 || insn.meta.branch_type == ZYDIS_BRANCH_TYPE_FAR) return false;
    switch (insn.mnemonic) {
    case ZYDIS_MNEMONIC_JMP:  case ZYDIS_MNEMONIC_CALL:  case ZYDIS_MNEMONIC_RET:
    case ZYDIS_MNEMONIC_LOOP: case ZYDIS_MNEMONIC_LOOPE: case ZYDIS_MNEMONIC_LOOPNE:
    case ZYDIS_MNEMONIC_JCXZ: case ZYDIS_MNEMONIC_JECXZ:
        return true;
    default:
        return is_jcc(insn.mnemonic);
    }
}

inline bool guest_isa_supported(const ZydisDecodedInstruction& insn) {
    switch (insn.meta.isa_set) {
    case ZYDIS_ISA_SET_I86:           case ZYDIS_ISA_SET_I186:
    case ZYDIS_ISA_SET_I286REAL:      case ZYDIS_ISA_SET_I286PROTECTED:
    case ZYDIS_ISA_SET_I386:          case ZYDIS_ISA_SET_I486REAL:
    case ZYDIS_ISA_SET_I486:          case ZYDIS_ISA_SET_PENTIUMREAL:
    case ZYDIS_ISA_SET_PPRO:          case ZYDIS_ISA_SET_CMOV:
    case ZYDIS_ISA_SET_LAHF:          case ZYDIS_ISA_SET_RDPMC:
    case ZYDIS_ISA_SET_FAT_NOP:       case ZYDIS_ISA_SET_PAUSE:  // F3 90 = REP NOP
    case ZYDIS_ISA_SET_X87:           case ZYDIS_ISA_SET_FCMOV:
    case ZYDIS_ISA_SET_FCOMI:         case ZYDIS_ISA_SET_PENTIUMMMX:
        return true;
#if TARGET_SSE >= 1
    case ZYDIS_ISA_SET_SSE:           case ZYDIS_ISA_SET_SSEMXCSR:
    case ZYDIS_ISA_SET_SSE_PREFETCH:  case ZYDIS_ISA_SET_FXSAVE:
        return true;
#endif
#if TARGET_SSE >= 2
    case ZYDIS_ISA_SET_SSE2:          case ZYDIS_ISA_SET_SSE2MMX:
    case ZYDIS_ISA_SET_CLFSH:
        return true;
#endif
    default:
        return false;
    }
}

// Which instructions raise #NM (device not available) while CR0.TS is set
// (SDM Vol. 3A 2.5, Table 2-2): every x87 instruction, MMX, SSE (also
// LDMXCSR/STMXCSR, FXSAVE/FXRSTOR); WAIT/FWAIT only when CR0.MP is set too.
// PREFETCHh and SFENCE do not.  (CR0.EM is not modelled: no Xbox kernel
// sets it.)
enum class NmClass : uint8_t { none, fpu, wait };

inline NmClass nm_class(const ZydisDecodedInstruction& insn) {
    if (insn.mnemonic == ZYDIS_MNEMONIC_FWAIT) return NmClass::wait;
    switch (insn.meta.isa_set) {
    case ZYDIS_ISA_SET_X87:    case ZYDIS_ISA_SET_FCMOV:   case ZYDIS_ISA_SET_FCOMI:
    case ZYDIS_ISA_SET_PENTIUMMMX:
    case ZYDIS_ISA_SET_SSE:    case ZYDIS_ISA_SET_SSEMXCSR: case ZYDIS_ISA_SET_FXSAVE:
    case ZYDIS_ISA_SET_SSE2:   case ZYDIS_ISA_SET_SSE2MMX:
        return insn.mnemonic == ZYDIS_MNEMONIC_SFENCE ? NmClass::none : NmClass::fpu;
    default:
        return NmClass::none;
    }
}

// ---------------------------------------------------------------------------
// decode_guest: the one way to decode a guest instruction.  Clamps `avail`
// to 15 bytes, decodes with a decoder from init_guest_decoder, and applies
// guest_isa_supported.  Every caller must handle each status itself:
//   ok           `insn`/`ops` describe what a Pentium III runs;
//   undecodable  no instruction (or cut short by `avail`);
//   not_p3       a later extension: #UD on the guest.  `insn`/`ops` hold
//                the decode (for logs).  A matcher must refuse such code.
// A Pentium III has no SSE2: the operand-size prefix (66h) on an MMX
// instruction is ignored and the MMX form runs (reported for Dr. Muto),
// where a later CPU and Zydis read 66 0F xx as the SSE2 XMM form.  So when
// an instruction the guest CPU lacks carries 66h and the bytes with every
// 66h turned into DS (3Eh: same length, a null prefix for flat memory and
// in 64-bit mode) decode as a supported form on MMX registers, that form is
// the result (ok), and `bytes->raw` points at those bytes; so it does for
// 82 /r, as 80 /r; otherwise `bytes->raw` is `code`.
// ---------------------------------------------------------------------------
enum class GuestDecode : uint8_t { ok, undecodable, not_p3 };

struct GuestBytes {
    uint8_t        patched[ZYDIS_MAX_INSTRUCTION_LENGTH];
    const uint8_t* raw = nullptr;   // the bytes to emit for `insn`
};

[[nodiscard]] inline GuestDecode decode_guest(const ZydisDecoder& d, const uint8_t* code, size_t avail,
                                              ZydisDecodedInstruction& insn, ZydisDecodedOperand* ops,
                                              GuestBytes* bytes = nullptr) {
    GuestBytes local;
    GuestBytes& b = bytes ? *bytes : local;
    b.raw = code;
    if (avail > ZYDIS_MAX_INSTRUCTION_LENGTH) avail = ZYDIS_MAX_INSTRUCTION_LENGTH;
    if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&d, code, avail, &insn, ops))) return GuestDecode::undecodable;
    if (guest_isa_supported(insn)) {
        // 82 /r (the 80 /r group's alias, valid in 32-bit code) raises #UD in
        // 64-bit mode: it is decoded and run as the 80 form.
        if (insn.opcode_map == ZYDIS_OPCODE_MAP_DEFAULT && insn.opcode == 0x82) {
            std::memcpy(b.patched, code, insn.length);
            b.patched[insn.raw.prefix_count] = 0x80;
            b.raw = b.patched;
            if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&d, b.patched, insn.length, &insn, ops)))
                return GuestDecode::undecodable;
        }
        return GuestDecode::ok;
    }
    // (Zydis counts a 66h it reads as a mandatory prefix in raw.prefix_count
    // but not in ZYDIS_ATTRIB_HAS_OPERANDSIZE.)
    std::memcpy(b.patched, code, insn.length);
    bool any = false;
    for (uint8_t i = 0; i < insn.raw.prefix_count; ++i)
        if (b.patched[i] == 0x66) { b.patched[i] = 0x3E; any = true; }
    if (!any) return GuestDecode::not_p3;
    ZydisDecodedInstruction alt;
    ZydisDecodedOperand     alt_ops[ZYDIS_MAX_OPERAND_COUNT];
    if (!ZYAN_SUCCESS(ZydisDecoderDecodeFull(&d, b.patched, insn.length, &alt, alt_ops)) ||
        alt.length != insn.length || !guest_isa_supported(alt))
        return GuestDecode::not_p3;
    bool mmx = false;
    for (uint8_t i = 0; i < alt.operand_count; ++i)
        if (alt_ops[i].type == ZYDIS_OPERAND_TYPE_REGISTER &&
            ZydisRegisterGetClass(alt_ops[i].reg.value) == ZYDIS_REGCLASS_MMX)
            mmx = true;
    if (!mmx) return GuestDecode::not_p3;
    insn = alt;
    std::memcpy(ops, alt_ops, sizeof alt_ops);
    b.raw = b.patched;
    return GuestDecode::ok;
}

enum InsnClassFlags : uint8_t {
    ICF_NONE         = 0,
    ICF_HAS_DISPATCH = 1 << 0,  // has fastmem CMP — may clobber EFLAGS
    ICF_CLEAN_COPY   = 1 << 1,  // verbatim-copy (or re-encode), no mem access
    ICF_TERMINATOR   = 1 << 2,  // trace terminator (branch/call/ret)
    ICF_PRIVILEGED   = 1 << 3,  // privileged instruction — trap/UD2
};

struct InsnClass {
    EmitHandler    handler;
    InsnClassFlags flags;
};

// ---------------------------------------------------------------------------
// Emit handlers — declared here, defined in trace_builder.cpp
// ---------------------------------------------------------------------------

bool emit_handler_clean(Emitter& e, const ZydisDecodedInstruction& insn,
                        const ZydisDecodedOperand* ops, const uint8_t* raw,
                        GuestContext* ctx, bool save_flags);

bool emit_handler_lea(Emitter& e, const ZydisDecodedInstruction& insn,
                      const ZydisDecodedOperand* ops, const uint8_t* raw,
                      GuestContext* ctx, bool save_flags);

bool emit_handler_mov_mem(Emitter& e, const ZydisDecodedInstruction& insn,
                          const ZydisDecodedOperand* ops, const uint8_t* raw,
                          GuestContext* ctx, bool save_flags);

bool emit_handler_alu_mem(Emitter& e, const ZydisDecodedInstruction& insn,
                          const ZydisDecodedOperand* ops, const uint8_t* raw,
                          GuestContext* ctx, bool save_flags);

bool emit_handler_push(Emitter& e, const ZydisDecodedInstruction& insn,
                       const ZydisDecodedOperand* ops, const uint8_t* raw,
                       GuestContext* ctx, bool save_flags);

bool emit_handler_pop(Emitter& e, const ZydisDecodedInstruction& insn,
                      const ZydisDecodedOperand* ops, const uint8_t* raw,
                      GuestContext* ctx, bool save_flags);

bool emit_handler_push_imm(Emitter& e, const ZydisDecodedInstruction& insn,
                           const ZydisDecodedOperand* ops, const uint8_t* raw,
                           GuestContext* ctx, bool save_flags);

bool emit_handler_leave(Emitter& e, const ZydisDecodedInstruction& insn,
                        const ZydisDecodedOperand* ops, const uint8_t* raw,
                        GuestContext* ctx, bool save_flags);

bool emit_handler_movzx_mem(Emitter& e, const ZydisDecodedInstruction& insn,
                            const ZydisDecodedOperand* ops, const uint8_t* raw,
                            GuestContext* ctx, bool save_flags);

bool emit_handler_movsx_mem(Emitter& e, const ZydisDecodedInstruction& insn,
                            const ZydisDecodedOperand* ops, const uint8_t* raw,
                            GuestContext* ctx, bool save_flags);

bool emit_handler_test_mem(Emitter& e, const ZydisDecodedInstruction& insn,
                           const ZydisDecodedOperand* ops, const uint8_t* raw,
                           GuestContext* ctx, bool save_flags);

bool emit_handler_fpu_mem(Emitter& e, const ZydisDecodedInstruction& insn,
                          const ZydisDecodedOperand* ops, const uint8_t* raw,
                          GuestContext* ctx, bool save_flags);

bool emit_handler_pushfd(Emitter& e, const ZydisDecodedInstruction& insn,
                         const ZydisDecodedOperand* ops, const uint8_t* raw,
                         GuestContext* ctx, bool save_flags);

bool emit_handler_popfd(Emitter& e, const ZydisDecodedInstruction& insn,
                        const ZydisDecodedOperand* ops, const uint8_t* raw,
                        GuestContext* ctx, bool save_flags);

bool emit_handler_string(Emitter& e, const ZydisDecodedInstruction& insn,
                         const ZydisDecodedOperand* ops, const uint8_t* raw,
                         GuestContext* ctx, bool save_flags);

bool emit_handler_pushad(Emitter& e, const ZydisDecodedInstruction& insn,
                         const ZydisDecodedOperand* ops, const uint8_t* raw,
                         GuestContext* ctx, bool save_flags);

bool emit_handler_popad(Emitter& e, const ZydisDecodedInstruction& insn,
                        const ZydisDecodedOperand* ops, const uint8_t* raw,
                        GuestContext* ctx, bool save_flags);

bool emit_handler_flagmem(Emitter& e, const ZydisDecodedInstruction& insn,
                          const ZydisDecodedOperand* ops, const uint8_t* raw,
                          GuestContext* ctx, bool save_flags);

bool emit_handler_enter(Emitter& e, const ZydisDecodedInstruction& insn,
                        const ZydisDecodedOperand* ops, const uint8_t* raw,
                        GuestContext* ctx, bool save_flags);

bool emit_handler_xlatb(Emitter& e, const ZydisDecodedInstruction& insn,
                        const ZydisDecodedOperand* ops, const uint8_t* raw,
                        GuestContext* ctx, bool save_flags);

bool emit_handler_rdtsc(Emitter& e, const ZydisDecodedInstruction& insn,
                        const ZydisDecodedOperand* ops, const uint8_t* raw,
                        GuestContext* ctx, bool save_flags);

// ---------------------------------------------------------------------------
// Dispatch table — Level 1 maps mnemonic → compact index, Level 2 has class
// ---------------------------------------------------------------------------

// Compact class IDs (0 = no entry → fall through to generic path)
enum InsnClassId : uint8_t {
    IC_NONE = 0,
    IC_CLEAN,       // INC/DEC r32 re-encode, others verbatim
    IC_LEA,         // LEA — no memory access, re-encode
    IC_MOV_MEM,     // MOV r,[m] / MOV [m],r / MOV [m],imm
    IC_ALU_MEM,     // ADD/SUB/AND/OR/XOR/CMP/ADC/SBB r,[m] / [m],r / [m],imm
    IC_TEST_MEM,    // TEST r,[m] / [m],r / [m],imm
    IC_PUSH,        // PUSH r32
    IC_POP,         // POP r32
    IC_PUSH_IMM,    // PUSH imm8/imm32
    IC_LEAVE,       // LEAVE
    IC_MOVZX_MEM,   // MOVZX r32, [m]
    IC_MOVSX_MEM,   // MOVSX r32, [m]
    IC_FPU_MEM,     // x87 instructions with memory operand forms
    IC_SSE_MEM,     // SSE/MMX instructions with memory operand forms
    IC_PUSHFD,      // PUSHFD — push EFLAGS onto guest stack
    IC_POPFD,       // POPFD — pop EFLAGS from guest stack
    IC_STRING,      // MOVS/STOS/LODS/CMPS/SCAS (with optional REP prefix)
    IC_PUSHAD,      // PUSHAD — push all GP regs onto guest stack
    IC_POPAD,       // POPAD — pop all GP regs from guest stack
    IC_FLAGMEM,     // SETcc/CMOVcc [mem] — reads EFLAGS, has memory operand
    IC_ENTER,       // ENTER imm16, imm8 — create stack frame
    IC_XLATB,       // XLATB — table lookup [EBX + AL]
    IC_RDTSC,       // RDTSC — the machine's time-stamp counter, via a helper
    IC_TERMINATOR,  // JMP/CALL/RET/Jcc/LOOP — trace exit
    IC_PRIVILEGED,  // HLT/LGDT/CLI/... — trap
    IC_MAX
};

// Level 2: one entry per InsnClassId
inline constexpr InsnClass INSN_CLASS_TABLE[] = {
    /* IC_NONE       */ { nullptr,                ICF_NONE },
    /* IC_CLEAN      */ { emit_handler_clean,     ICF_CLEAN_COPY },
    /* IC_LEA        */ { emit_handler_lea,       ICF_CLEAN_COPY },
    /* IC_MOV_MEM    */ { emit_handler_mov_mem,   ICF_HAS_DISPATCH },
    /* IC_ALU_MEM    */ { emit_handler_alu_mem,   ICF_HAS_DISPATCH },
    /* IC_TEST_MEM   */ { emit_handler_test_mem,  ICF_HAS_DISPATCH },
    /* IC_PUSH       */ { emit_handler_push,      ICF_HAS_DISPATCH },
    /* IC_POP        */ { emit_handler_pop,       ICF_HAS_DISPATCH },
    /* IC_PUSH_IMM   */ { emit_handler_push_imm,  ICF_HAS_DISPATCH },
    /* IC_LEAVE      */ { emit_handler_leave,     ICF_HAS_DISPATCH },
    /* IC_MOVZX_MEM  */ { emit_handler_movzx_mem, ICF_HAS_DISPATCH },
    /* IC_MOVSX_MEM  */ { emit_handler_movsx_mem, ICF_HAS_DISPATCH },
    /* IC_FPU_MEM    */ { emit_handler_fpu_mem,   ICF_HAS_DISPATCH },
    /* IC_SSE_MEM    */ { emit_handler_fpu_mem,   ICF_HAS_DISPATCH }, // shares rewrite handler
    /* IC_PUSHFD     */ { emit_handler_pushfd,    ICF_HAS_DISPATCH },
    /* IC_POPFD      */ { emit_handler_popfd,     ICF_HAS_DISPATCH },
    /* IC_STRING     */ { emit_handler_string,    ICF_HAS_DISPATCH },
    /* IC_PUSHAD     */ { emit_handler_pushad,    ICF_HAS_DISPATCH },
    /* IC_POPAD      */ { emit_handler_popad,     ICF_HAS_DISPATCH },
    /* IC_FLAGMEM    */ { emit_handler_flagmem,   ICF_HAS_DISPATCH },
    /* IC_ENTER      */ { emit_handler_enter,     ICF_HAS_DISPATCH },
    /* IC_XLATB      */ { emit_handler_xlatb,     ICF_HAS_DISPATCH },
    /* IC_RDTSC      */ { emit_handler_rdtsc,     ICF_HAS_DISPATCH },
    /* IC_TERMINATOR */ { nullptr,                ICF_TERMINATOR },
    /* IC_PRIVILEGED */ { nullptr,                ICF_PRIVILEGED },
};
static_assert(sizeof(INSN_CLASS_TABLE)/sizeof(INSN_CLASS_TABLE[0]) == IC_MAX);

// Level 1: mnemonic → InsnClassId
// Initialized at program startup by init_mnemonic_table().
// Size is ~1.8 KB (one byte per mnemonic enum value).
inline uint8_t MNEMONIC_CLASS[ZYDIS_MNEMONIC_MAX_VALUE + 1] = {};

inline void init_mnemonic_table() {
    // ---- Terminators ----
    for (auto m : {
        ZYDIS_MNEMONIC_JMP,  ZYDIS_MNEMONIC_CALL, ZYDIS_MNEMONIC_RET,
        ZYDIS_MNEMONIC_IRETD,
        ZYDIS_MNEMONIC_JB,   ZYDIS_MNEMONIC_JBE,  ZYDIS_MNEMONIC_JCXZ,
        ZYDIS_MNEMONIC_JECXZ,ZYDIS_MNEMONIC_JL,   ZYDIS_MNEMONIC_JLE,
        ZYDIS_MNEMONIC_JNB,  ZYDIS_MNEMONIC_JNBE, ZYDIS_MNEMONIC_JNL,
        ZYDIS_MNEMONIC_JNLE, ZYDIS_MNEMONIC_JNO,  ZYDIS_MNEMONIC_JNP,
        ZYDIS_MNEMONIC_JNS,  ZYDIS_MNEMONIC_JNZ,  ZYDIS_MNEMONIC_JO,
        ZYDIS_MNEMONIC_JP,   ZYDIS_MNEMONIC_JS,   ZYDIS_MNEMONIC_JZ,
        ZYDIS_MNEMONIC_LOOP, ZYDIS_MNEMONIC_LOOPE,ZYDIS_MNEMONIC_LOOPNE,
    }) MNEMONIC_CLASS[m] = IC_TERMINATOR;

    // ---- Privileged ----
    for (auto m : {
        ZYDIS_MNEMONIC_HLT,    ZYDIS_MNEMONIC_LGDT,   ZYDIS_MNEMONIC_LIDT,
        ZYDIS_MNEMONIC_LLDT,   ZYDIS_MNEMONIC_LTR,    ZYDIS_MNEMONIC_CLTS,
        ZYDIS_MNEMONIC_SGDT,   ZYDIS_MNEMONIC_SIDT,
        ZYDIS_MNEMONIC_SLDT,   ZYDIS_MNEMONIC_STR,
        ZYDIS_MNEMONIC_LAR,    ZYDIS_MNEMONIC_LSL,    // the guest's GDT/LDT, not the host's
        ZYDIS_MNEMONIC_VERR,   ZYDIS_MNEMONIC_VERW,
        ZYDIS_MNEMONIC_INVD,   ZYDIS_MNEMONIC_WBINVD, ZYDIS_MNEMONIC_INVLPG,
        ZYDIS_MNEMONIC_RDMSR,  ZYDIS_MNEMONIC_WRMSR,
        ZYDIS_MNEMONIC_RDPMC,  ZYDIS_MNEMONIC_IN,     ZYDIS_MNEMONIC_OUT,
        ZYDIS_MNEMONIC_INSB,   ZYDIS_MNEMONIC_INSD,   ZYDIS_MNEMONIC_INSW,
        ZYDIS_MNEMONIC_OUTSB,  ZYDIS_MNEMONIC_OUTSD,  ZYDIS_MNEMONIC_OUTSW,
        ZYDIS_MNEMONIC_CLI,    ZYDIS_MNEMONIC_STI,    ZYDIS_MNEMONIC_LMSW,
        ZYDIS_MNEMONIC_CPUID,
        ZYDIS_MNEMONIC_INT,    ZYDIS_MNEMONIC_INT3,   ZYDIS_MNEMONIC_INT1,
        ZYDIS_MNEMONIC_INTO,
        ZYDIS_MNEMONIC_SYSENTER, ZYDIS_MNEMONIC_SYSEXIT,
        ZYDIS_MNEMONIC_LES,    ZYDIS_MNEMONIC_LDS,    // C4/C5 are VEX in 64-bit
        // BCD/obsolete instructions: invalid in 64-bit long mode, must be emulated.
        ZYDIS_MNEMONIC_DAA,    ZYDIS_MNEMONIC_DAS,
        ZYDIS_MNEMONIC_AAA,    ZYDIS_MNEMONIC_AAS,
        ZYDIS_MNEMONIC_AAM,    ZYDIS_MNEMONIC_AAD,
        ZYDIS_MNEMONIC_SALC,   ZYDIS_MNEMONIC_BOUND,
        ZYDIS_MNEMONIC_ARPL,
    }) MNEMONIC_CLASS[m] = IC_PRIVILEGED;

    // ---- LEA — no memory access ----
    MNEMONIC_CLASS[ZYDIS_MNEMONIC_LEA]    = IC_LEA;

    // ---- MOV (reg/mem forms — handler inspects operands) ----
    MNEMONIC_CLASS[ZYDIS_MNEMONIC_MOV]    = IC_MOV_MEM;

    // ---- ALU with memory operand forms ----
    for (auto m : {
        ZYDIS_MNEMONIC_ADD, ZYDIS_MNEMONIC_SUB, ZYDIS_MNEMONIC_AND,
        ZYDIS_MNEMONIC_OR,  ZYDIS_MNEMONIC_XOR, ZYDIS_MNEMONIC_CMP,
        ZYDIS_MNEMONIC_ADC, ZYDIS_MNEMONIC_SBB,
        ZYDIS_MNEMONIC_INC, ZYDIS_MNEMONIC_DEC,
        ZYDIS_MNEMONIC_NEG, ZYDIS_MNEMONIC_NOT,
        ZYDIS_MNEMONIC_SHL, ZYDIS_MNEMONIC_SHR, ZYDIS_MNEMONIC_SAR,
        ZYDIS_MNEMONIC_ROL, ZYDIS_MNEMONIC_ROR,
        ZYDIS_MNEMONIC_RCL, ZYDIS_MNEMONIC_RCR,
        ZYDIS_MNEMONIC_XCHG,   ZYDIS_MNEMONIC_CMPXCHG,
        ZYDIS_MNEMONIC_XADD,
        ZYDIS_MNEMONIC_SHLD,   ZYDIS_MNEMONIC_SHRD,
        ZYDIS_MNEMONIC_BT,     ZYDIS_MNEMONIC_BTS,
        ZYDIS_MNEMONIC_BTR,    ZYDIS_MNEMONIC_BTC,
        ZYDIS_MNEMONIC_BSF,    ZYDIS_MNEMONIC_BSR,
        ZYDIS_MNEMONIC_IMUL,
        ZYDIS_MNEMONIC_MUL,    ZYDIS_MNEMONIC_DIV,
        ZYDIS_MNEMONIC_IDIV,
    }) MNEMONIC_CLASS[m] = IC_ALU_MEM;

    // ---- Flag-reading instructions with memory operand forms ----
    // SETcc/CMOVcc read EFLAGS; the inline SUB/ADD for guest ESP management
    // would clobber flags.  IC_FLAGMEM uses a special emit pattern that
    // saves/restores EFLAGS around the memory dispatch sequence.
    for (auto m : {
        ZYDIS_MNEMONIC_SETB,   ZYDIS_MNEMONIC_SETBE,
        ZYDIS_MNEMONIC_SETL,   ZYDIS_MNEMONIC_SETLE,
        ZYDIS_MNEMONIC_SETNB,  ZYDIS_MNEMONIC_SETNBE,
        ZYDIS_MNEMONIC_SETNL,  ZYDIS_MNEMONIC_SETNLE,
        ZYDIS_MNEMONIC_SETNO,  ZYDIS_MNEMONIC_SETNP,
        ZYDIS_MNEMONIC_SETNS,  ZYDIS_MNEMONIC_SETNZ,
        ZYDIS_MNEMONIC_SETO,   ZYDIS_MNEMONIC_SETP,
        ZYDIS_MNEMONIC_SETS,   ZYDIS_MNEMONIC_SETZ,
        ZYDIS_MNEMONIC_CMOVB,  ZYDIS_MNEMONIC_CMOVBE,
        ZYDIS_MNEMONIC_CMOVL,  ZYDIS_MNEMONIC_CMOVLE,
        ZYDIS_MNEMONIC_CMOVNB, ZYDIS_MNEMONIC_CMOVNBE,
        ZYDIS_MNEMONIC_CMOVNL, ZYDIS_MNEMONIC_CMOVNLE,
        ZYDIS_MNEMONIC_CMOVNO, ZYDIS_MNEMONIC_CMOVNP,
        ZYDIS_MNEMONIC_CMOVNS, ZYDIS_MNEMONIC_CMOVNZ,
        ZYDIS_MNEMONIC_CMOVO,  ZYDIS_MNEMONIC_CMOVP,
        ZYDIS_MNEMONIC_CMOVS,  ZYDIS_MNEMONIC_CMOVZ,
    }) MNEMONIC_CLASS[m] = IC_FLAGMEM;

    // ---- TEST — read-only, separate handler ----
    MNEMONIC_CLASS[ZYDIS_MNEMONIC_TEST]   = IC_TEST_MEM;

    // ---- Stack-implicit ----
    MNEMONIC_CLASS[ZYDIS_MNEMONIC_PUSH]   = IC_PUSH;
    MNEMONIC_CLASS[ZYDIS_MNEMONIC_POP]    = IC_POP;
    MNEMONIC_CLASS[ZYDIS_MNEMONIC_LEAVE]  = IC_LEAVE;
    MNEMONIC_CLASS[ZYDIS_MNEMONIC_ENTER]  = IC_ENTER;

    // ---- XLATB — implicit [EBX+AL] memory access ----
    MNEMONIC_CLASS[ZYDIS_MNEMONIC_XLAT]   = IC_XLATB;
    MNEMONIC_CLASS[ZYDIS_MNEMONIC_RDTSC]  = IC_RDTSC;

    // ---- Zero/sign extending loads ----
    MNEMONIC_CLASS[ZYDIS_MNEMONIC_MOVZX]  = IC_MOVZX_MEM;
    MNEMONIC_CLASS[ZYDIS_MNEMONIC_MOVSX]  = IC_MOVSX_MEM;

    // ---- PUSHFD / POPFD (guest stack, not host RSP) ----
    MNEMONIC_CLASS[ZYDIS_MNEMONIC_PUSHFD]  = IC_PUSHFD;
    MNEMONIC_CLASS[ZYDIS_MNEMONIC_POPFD]   = IC_POPFD;
    MNEMONIC_CLASS[ZYDIS_MNEMONIC_PUSHF]   = IC_PUSHFD;  // 66 9C: the handler pushes a word
    MNEMONIC_CLASS[ZYDIS_MNEMONIC_POPF]    = IC_POPFD;   // 66 9D

    // ---- PUSHAD / POPAD, PUSHA / POPA (66: words) (guest stack, all GP regs) ----
    MNEMONIC_CLASS[ZYDIS_MNEMONIC_PUSHAD]  = IC_PUSHAD;
    MNEMONIC_CLASS[ZYDIS_MNEMONIC_POPAD]   = IC_POPAD;
    MNEMONIC_CLASS[ZYDIS_MNEMONIC_PUSHA]   = IC_PUSHAD;
    MNEMONIC_CLASS[ZYDIS_MNEMONIC_POPA]    = IC_POPAD;

    // ---- String instructions (with optional REP/REPE/REPNE prefix) ----
    // Note: MOVSD and CMPSD share Zydis mnemonic with SSE2 scalar-double ops.
    // Safe at TARGET_SSE=1 (SSE2 off); if SSE2 is enabled, the handler
    // disambiguates via operand type.
    for (auto m : {
        ZYDIS_MNEMONIC_MOVSB, ZYDIS_MNEMONIC_MOVSW, ZYDIS_MNEMONIC_MOVSD,
        ZYDIS_MNEMONIC_STOSB, ZYDIS_MNEMONIC_STOSW, ZYDIS_MNEMONIC_STOSD,
        ZYDIS_MNEMONIC_LODSB, ZYDIS_MNEMONIC_LODSW, ZYDIS_MNEMONIC_LODSD,
        ZYDIS_MNEMONIC_CMPSB, ZYDIS_MNEMONIC_CMPSW, ZYDIS_MNEMONIC_CMPSD,
        ZYDIS_MNEMONIC_SCASB, ZYDIS_MNEMONIC_SCASW, ZYDIS_MNEMONIC_SCASD,
    }) MNEMONIC_CLASS[m] = IC_STRING;

    // ---- x87 FPU (mnemonics that CAN have memory operand forms) ----
    // Register-only forms are handled by the fallback in the handler
    // (clean copy). Memory forms use the generic rewriter.
    for (auto m : {
        ZYDIS_MNEMONIC_FLD,    ZYDIS_MNEMONIC_FST,    ZYDIS_MNEMONIC_FSTP,
        ZYDIS_MNEMONIC_FILD,   ZYDIS_MNEMONIC_FIST,   ZYDIS_MNEMONIC_FISTP,
        ZYDIS_MNEMONIC_FBLD,   ZYDIS_MNEMONIC_FBSTP,
        ZYDIS_MNEMONIC_FADD,   ZYDIS_MNEMONIC_FSUB,   ZYDIS_MNEMONIC_FSUBR,
        ZYDIS_MNEMONIC_FMUL,   ZYDIS_MNEMONIC_FDIV,   ZYDIS_MNEMONIC_FDIVR,
        ZYDIS_MNEMONIC_FCOM,   ZYDIS_MNEMONIC_FCOMP,
        ZYDIS_MNEMONIC_FIADD,  ZYDIS_MNEMONIC_FISUB,  ZYDIS_MNEMONIC_FISUBR,
        ZYDIS_MNEMONIC_FIMUL,  ZYDIS_MNEMONIC_FIDIV,  ZYDIS_MNEMONIC_FIDIVR,
        ZYDIS_MNEMONIC_FICOM,  ZYDIS_MNEMONIC_FICOMP,
        ZYDIS_MNEMONIC_FLDCW,  ZYDIS_MNEMONIC_FNSTCW,
        ZYDIS_MNEMONIC_FLDENV, ZYDIS_MNEMONIC_FNSTENV,
        ZYDIS_MNEMONIC_FNSTSW,
    }) MNEMONIC_CLASS[m] = IC_FPU_MEM;

    // ---- Base MMX (Pentium MMX+) — always available ----
    // These mnemonics are shared with SSE2 XMM forms (same Zydis enum);
    // the handler works for both register widths.
    for (auto m : {
        ZYDIS_MNEMONIC_MOVD,    ZYDIS_MNEMONIC_MOVQ,
        // Arithmetic
        ZYDIS_MNEMONIC_PADDB,   ZYDIS_MNEMONIC_PADDW,
        ZYDIS_MNEMONIC_PADDD,
        ZYDIS_MNEMONIC_PSUBB,   ZYDIS_MNEMONIC_PSUBW,
        ZYDIS_MNEMONIC_PSUBD,
        ZYDIS_MNEMONIC_PMULLW,  ZYDIS_MNEMONIC_PMULHW,
        // Logical
        ZYDIS_MNEMONIC_PAND,    ZYDIS_MNEMONIC_PANDN,
        ZYDIS_MNEMONIC_POR,     ZYDIS_MNEMONIC_PXOR,
        // Compare
        ZYDIS_MNEMONIC_PCMPEQB, ZYDIS_MNEMONIC_PCMPEQW,
        ZYDIS_MNEMONIC_PCMPEQD, ZYDIS_MNEMONIC_PCMPGTB,
        ZYDIS_MNEMONIC_PCMPGTW, ZYDIS_MNEMONIC_PCMPGTD,
        // Shift
        ZYDIS_MNEMONIC_PSLLW,   ZYDIS_MNEMONIC_PSLLD,
        ZYDIS_MNEMONIC_PSLLQ,   ZYDIS_MNEMONIC_PSRLW,
        ZYDIS_MNEMONIC_PSRLD,   ZYDIS_MNEMONIC_PSRLQ,
        ZYDIS_MNEMONIC_PSRAW,   ZYDIS_MNEMONIC_PSRAD,
        // Pack / unpack
        ZYDIS_MNEMONIC_PACKSSWB, ZYDIS_MNEMONIC_PACKSSDW,
        ZYDIS_MNEMONIC_PACKUSWB,
        ZYDIS_MNEMONIC_PUNPCKLBW, ZYDIS_MNEMONIC_PUNPCKLWD,
        ZYDIS_MNEMONIC_PUNPCKLDQ,
        ZYDIS_MNEMONIC_PUNPCKHBW, ZYDIS_MNEMONIC_PUNPCKHWD,
        ZYDIS_MNEMONIC_PUNPCKHDQ,
    }) MNEMONIC_CLASS[m] = IC_SSE_MEM;

#if TARGET_SSE >= 1
    // ---- SSE1 (Pentium III) ----
    // Register-only forms are verbatim-copied; memory forms use the
    // generic rewriter.  Only single-precision (PS/SS) variants exist.
    for (auto m : {
        // Data movement
        ZYDIS_MNEMONIC_MOVAPS,  ZYDIS_MNEMONIC_MOVUPS,
        ZYDIS_MNEMONIC_MOVSS,
        ZYDIS_MNEMONIC_MOVLPS,  ZYDIS_MNEMONIC_MOVHPS,
        ZYDIS_MNEMONIC_MOVNTPS,
        // Arithmetic (packed single / scalar single)
        ZYDIS_MNEMONIC_ADDPS,   ZYDIS_MNEMONIC_ADDSS,
        ZYDIS_MNEMONIC_SUBPS,   ZYDIS_MNEMONIC_SUBSS,
        ZYDIS_MNEMONIC_MULPS,   ZYDIS_MNEMONIC_MULSS,
        ZYDIS_MNEMONIC_DIVPS,   ZYDIS_MNEMONIC_DIVSS,
        ZYDIS_MNEMONIC_SQRTPS,  ZYDIS_MNEMONIC_SQRTSS,
        ZYDIS_MNEMONIC_RCPPS,   ZYDIS_MNEMONIC_RCPSS,
        ZYDIS_MNEMONIC_RSQRTPS, ZYDIS_MNEMONIC_RSQRTSS,
        ZYDIS_MNEMONIC_MAXPS,   ZYDIS_MNEMONIC_MAXSS,
        ZYDIS_MNEMONIC_MINPS,   ZYDIS_MNEMONIC_MINSS,
        // Logical
        ZYDIS_MNEMONIC_ANDPS,   ZYDIS_MNEMONIC_ANDNPS,
        ZYDIS_MNEMONIC_ORPS,    ZYDIS_MNEMONIC_XORPS,
        // Compare
        ZYDIS_MNEMONIC_CMPPS,   ZYDIS_MNEMONIC_CMPSS,
        ZYDIS_MNEMONIC_COMISS,  ZYDIS_MNEMONIC_UCOMISS,
        // Conversion (integer ↔ single)
        ZYDIS_MNEMONIC_CVTSI2SS,  ZYDIS_MNEMONIC_CVTSS2SI,
        ZYDIS_MNEMONIC_CVTTSS2SI,
        ZYDIS_MNEMONIC_CVTPI2PS,  ZYDIS_MNEMONIC_CVTPS2PI,
        ZYDIS_MNEMONIC_CVTTPS2PI,
        // Shuffle / unpack
        ZYDIS_MNEMONIC_SHUFPS,
        ZYDIS_MNEMONIC_UNPCKLPS, ZYDIS_MNEMONIC_UNPCKHPS,
        // MXCSR
        ZYDIS_MNEMONIC_LDMXCSR, ZYDIS_MNEMONIC_STMXCSR,
    }) MNEMONIC_CLASS[m] = IC_SSE_MEM;

    // ---- SSE1 extensions to MMX (Pentium III) ----
    for (auto m : {
        ZYDIS_MNEMONIC_PMULHUW,
        ZYDIS_MNEMONIC_PSHUFW,
        ZYDIS_MNEMONIC_PMINUB,  ZYDIS_MNEMONIC_PMAXUB,
        ZYDIS_MNEMONIC_PMINSW,  ZYDIS_MNEMONIC_PMAXSW,
        ZYDIS_MNEMONIC_PAVGB,   ZYDIS_MNEMONIC_PAVGW,
        ZYDIS_MNEMONIC_PSADBW,
        ZYDIS_MNEMONIC_MASKMOVQ,
        ZYDIS_MNEMONIC_MOVNTQ,
    }) MNEMONIC_CLASS[m] = IC_SSE_MEM;
#endif // TARGET_SSE >= 1

#if TARGET_SSE >= 2
    // ---- SSE2 (Pentium 4) — NOT present on Pentium III ----
    for (auto m : {
        // Double-precision float data movement
        ZYDIS_MNEMONIC_MOVAPD,  ZYDIS_MNEMONIC_MOVUPD,
        ZYDIS_MNEMONIC_MOVSD,
        ZYDIS_MNEMONIC_MOVLPD,  ZYDIS_MNEMONIC_MOVHPD,
        ZYDIS_MNEMONIC_MOVNTPD, ZYDIS_MNEMONIC_MOVNTDQ,
        ZYDIS_MNEMONIC_MOVDQA,  ZYDIS_MNEMONIC_MOVDQU,
        // Double-precision arithmetic
        ZYDIS_MNEMONIC_ADDPD,   ZYDIS_MNEMONIC_ADDSD,
        ZYDIS_MNEMONIC_SUBPD,   ZYDIS_MNEMONIC_SUBSD,
        ZYDIS_MNEMONIC_MULPD,   ZYDIS_MNEMONIC_MULSD,
        ZYDIS_MNEMONIC_DIVPD,   ZYDIS_MNEMONIC_DIVSD,
        ZYDIS_MNEMONIC_SQRTPD,  ZYDIS_MNEMONIC_SQRTSD,
        ZYDIS_MNEMONIC_MAXPD,   ZYDIS_MNEMONIC_MAXSD,
        ZYDIS_MNEMONIC_MINPD,   ZYDIS_MNEMONIC_MINSD,
        // Double-precision logical
        ZYDIS_MNEMONIC_ANDPD,   ZYDIS_MNEMONIC_ANDNPD,
        ZYDIS_MNEMONIC_ORPD,    ZYDIS_MNEMONIC_XORPD,
        // Double-precision compare
        ZYDIS_MNEMONIC_CMPPD,   ZYDIS_MNEMONIC_CMPSD,
        ZYDIS_MNEMONIC_COMISD,  ZYDIS_MNEMONIC_UCOMISD,
        // Conversion (double / packed-integer)
        ZYDIS_MNEMONIC_CVTPS2PD,  ZYDIS_MNEMONIC_CVTPD2PS,
        ZYDIS_MNEMONIC_CVTSS2SD,  ZYDIS_MNEMONIC_CVTSD2SS,
        ZYDIS_MNEMONIC_CVTPS2DQ,  ZYDIS_MNEMONIC_CVTDQ2PS,
        ZYDIS_MNEMONIC_CVTTPS2DQ, ZYDIS_MNEMONIC_CVTTPD2DQ,
        ZYDIS_MNEMONIC_CVTPD2DQ,  ZYDIS_MNEMONIC_CVTDQ2PD,
        ZYDIS_MNEMONIC_CVTSI2SD,  ZYDIS_MNEMONIC_CVTSD2SI,
        ZYDIS_MNEMONIC_CVTTSD2SI,
        // Double-precision shuffle / unpack
        ZYDIS_MNEMONIC_SHUFPD,
        ZYDIS_MNEMONIC_UNPCKLPD,  ZYDIS_MNEMONIC_UNPCKHPD,
        // SSE2-only integer SIMD (XMM register forms)
        ZYDIS_MNEMONIC_PADDQ,   ZYDIS_MNEMONIC_PSUBQ,
        ZYDIS_MNEMONIC_PMULUDQ,
        ZYDIS_MNEMONIC_PUNPCKLQDQ, ZYDIS_MNEMONIC_PUNPCKHQDQ,
        ZYDIS_MNEMONIC_PSHUFD,  ZYDIS_MNEMONIC_PSHUFHW,
        ZYDIS_MNEMONIC_PSHUFLW,
        ZYDIS_MNEMONIC_MASKMOVDQU,
    }) MNEMONIC_CLASS[m] = IC_SSE_MEM;
#endif // TARGET_SSE >= 2
}

// O(1) lookup: returns the InsnClassFlags for a mnemonic.
inline InsnClassFlags lookup_flags(ZydisMnemonic m) {
    uint8_t id = MNEMONIC_CLASS[m];
    return INSN_CLASS_TABLE[id].flags;
}

// O(1) lookup: returns the InsnClass for a decoded instruction.
// Returns nullptr if the mnemonic has no special handler (generic path).
inline const InsnClass* lookup_insn_class(ZydisMnemonic m) {
    uint8_t id = MNEMONIC_CLASS[m];
    return id ? &INSN_CLASS_TABLE[id] : nullptr;
}
