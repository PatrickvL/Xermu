#pragma once
// Text of one decoded guest instruction, for the instruction trace
// (Executor::set_insn_trace):  "8001CE37  F3A5             rep movsd".
// With XERMU_DISASM (CMake option, builds Zydis' formatter) the operands are
// formatted in Intel syntax; without it the text is the mnemonic alone.

#include <Zydis/Zydis.h>
#include <cstddef>
#include <cstdint>
#include <cstdio>

inline void format_guest_insn(char* out, size_t size, uint32_t eip, const uint8_t* bytes,
                              const ZydisDecodedInstruction& insn,
                              const ZydisDecodedOperand* ops) {
    size_t n = 0;
    auto put = [&](int written) {
        if (written > 0) n += size_t(written);
        if (n >= size) n = size - 1;
    };
    put(std::snprintf(out, size, "%08X  ", eip));
    for (uint8_t i = 0; i < insn.length; ++i)
        put(std::snprintf(out + n, size - n, "%02X", bytes[i]));
    put(std::snprintf(out + n, size - n, "%*s", int(2 * (ZYDIS_MAX_INSTRUCTION_LENGTH - insn.length) + 2), ""));
#if XERMU_DISASM
    static const ZydisFormatter formatter = [] {
        ZydisFormatter f;
        ZydisFormatterInit(&f, ZYDIS_FORMATTER_STYLE_INTEL);
        return f;
    }();
    if (ZYAN_SUCCESS(ZydisFormatterFormatInstruction(&formatter, &insn, ops,
                                                     insn.operand_count_visible, out + n,
                                                     size - n, eip, nullptr)))
        return;
#else
    (void)ops;
#endif
    std::snprintf(out + n, size - n, "%s", ZydisMnemonicGetString(insn.mnemonic));
}
