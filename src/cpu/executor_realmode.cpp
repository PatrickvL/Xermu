// Executor: the real-mode boot stub interpreter (reset vector to the first
// protected-mode far jump).
#include "executor.hpp"
#include "log.hpp"
#include <cstring>

// ---------------------------------------------------------------------------
// Real-mode boot stub interpreter.
//
// The x86 reset vector (0xFFFFFFF0) executes in 16-bit real mode.  The Xbox
// BIOS prologue is a small sequence: JMP, LGDT, LIDT, MOV CR0 (PE=1), far JMP
// to 32-bit protected mode.  Rather than implementing a full 16-bit decoder,
// we interpret just enough instructions to reach the far JMP, then switch to
// the JIT for 32-bit protected mode execution.
//
// Supports: JMP rel8, LGDT/LIDT, MOV EAX,CR0, OR AL,imm8, MOV CR0,EAX,
//           JMP ptr16:32, NOP, CLI, CLD.
// ---------------------------------------------------------------------------
bool Executor::interpret_real_mode_boot() {
    // Real mode after reset: CS base = 0xFFFF0000, flat physical addressing.
    uint32_t cs_base = 0xFFFF0000u;
    uint32_t eip = 0xFFF0u;  // CS:IP = F000:FFF0 → PA 0xFFFFFFF0

    auto fetch_byte = [&](uint32_t pa) -> uint8_t {
        if (pa < ram_size) return ram[pa];
        if (ctx.mmio) return (uint8_t)ctx.mmio->read(pa, 1);
        return 0xCC;
    };
    auto fetch_word = [&](uint32_t pa) -> uint16_t {
        uint8_t lo = fetch_byte(pa), hi = fetch_byte(pa + 1);
        return (uint16_t)((hi << 8) | lo);
    };
    auto fetch_dword = [&](uint32_t pa) -> uint32_t {
        uint16_t lo = fetch_word(pa), hi = fetch_word(pa + 2);
        return ((uint32_t)hi << 16) | lo;
    };

    for (int step = 0; step < 100; ++step) {
        uint32_t pa = cs_base + eip;
        uint8_t b0 = fetch_byte(pa);

        // Check for prefixes.
        bool has_66 = false;
        bool has_seg = false;
        uint32_t seg_base = cs_base;
        int prefix_len = 0;

        while (b0 == 0x66 || b0 == 0x2E || b0 == 0x90 || b0 == 0xFC || b0 == 0xFA) {
            if (b0 == 0x66) has_66 = true;
            else if (b0 == 0x2E) { has_seg = true; seg_base = cs_base; }
            else if (b0 == 0x90) { eip++; pa = cs_base + eip; b0 = fetch_byte(pa); continue; } // NOP
            else if (b0 == 0xFC) { /* CLD — ignored, DF already 0 */ }
            else if (b0 == 0xFA) { ctx.virtual_if = false; } // CLI
            prefix_len++;
            b0 = fetch_byte(pa + prefix_len);
        }
        pa += prefix_len;
        eip += prefix_len;

        // JMP rel8
        if (b0 == 0xEB) {
            int8_t rel = (int8_t)fetch_byte(pa + 1);
            eip += 2 + rel;
            continue;
        }

        // 0F group (LGDT, LIDT, MOV CR)
        if (b0 == 0x0F) {
            uint8_t b1 = fetch_byte(pa + 1);

            // LGDT/LIDT: 0F 01 /2 or 0F 01 /3, mod=00, rm=6 → [disp16]
            if (b1 == 0x01) {
                uint8_t modrm = fetch_byte(pa + 2);
                uint8_t reg = (modrm >> 3) & 7;
                // mod=00, rm=6 → [disp16] in 16-bit addressing
                uint16_t disp = fetch_word(pa + 3);
                uint32_t desc_pa = (has_seg ? seg_base : cs_base) + disp;

                // Load 6-byte pseudo-descriptor: 2-byte limit, 4-byte base
                // (with 66 prefix, base is 32-bit; without, only 24-bit)
                uint16_t limit = fetch_word(desc_pa);
                uint32_t base;
                if (has_66)
                    base = fetch_dword(desc_pa + 2);
                else
                    base = fetch_word(desc_pa + 2) | ((uint32_t)fetch_byte(desc_pa + 4) << 16);

                if (reg == 2) { // LGDT
                    ctx.gdtr_base = base;
                    ctx.gdtr_limit = limit;
                } else if (reg == 3) { // LIDT
                    ctx.idtr_base = base;
                    ctx.idtr_limit = limit;
                }
                eip += 5; // 0F 01 modrm disp16
                continue;
            }

            // MOV r32, CR0: 0F 20 C0 (ModRM = 11 000 000 → CR0 → EAX)
            if (b1 == 0x20) {
                uint8_t modrm = fetch_byte(pa + 2);
                uint8_t rm = modrm & 7;
                ctx.gp[rm] = ctx.cr0;
                eip += 3;
                continue;
            }

            // MOV CR0, r32: 0F 22 C0
            if (b1 == 0x22) {
                uint8_t modrm = fetch_byte(pa + 2);
                uint8_t rm = modrm & 7;
                ctx.cr0 = ctx.gp[rm] | 0x10u;   // ET: hardwired to 1 on the P6 family
                eip += 3;
                // If PE is now set, next instruction should be a far JMP.
                continue;
            }
            // Unknown 0F instruction in boot stub.
            xlog::print(xlog::Level::info, "[boot16] unhandled 0F %02X at PA %08X\n", b1, pa);
            return false;
        }

        // OR AL, imm8
        if (b0 == 0x0C) {
            uint8_t imm = fetch_byte(pa + 1);
            ctx.gp[GP_EAX] = (ctx.gp[GP_EAX] & ~0xFF) | ((ctx.gp[GP_EAX] & 0xFF) | imm);
            eip += 2;
            continue;
        }

        // Far JMP: EA offset selector (16-bit: offset16 sel16; with 66: offset32 sel16)
        if (b0 == 0xEA) {
            uint32_t target;
            uint16_t sel;
            if (has_66) {
                target = fetch_dword(pa + 1);
                sel = fetch_word(pa + 5);
            } else {
                target = fetch_word(pa + 1);
                sel = fetch_word(pa + 3);
            }
            // Switch to protected mode: set EIP, we're done with real mode.
            ctx.eip    = target;
            ctx.cs_sel = sel;
            ctx.cr0 |= 1; // ensure PE=1
            xlog::print(xlog::Level::info, "[boot16] Far JMP to %04X:%08X - entering protected mode\n", sel, target);
            return true;
        }

        // XOR EAX, EAX (33 C0) — might appear in some boot stubs
        if (b0 == 0x33) {
            uint8_t modrm = fetch_byte(pa + 1);
            if (modrm == 0xC0) {
                ctx.gp[GP_EAX] = 0;
                eip += 2;
                continue;
            }
        }

        xlog::print(xlog::Level::info, "[boot16] unhandled opcode %02X at PA %08X (eip=%04X)\n",
                b0, pa, eip);
        return false;
    }

    xlog::print(xlog::Level::info, "[boot16] exceeded step limit\n");
    return false;
}
