// test_nv2a_slots — the register slots (gpu/shaders/nv2a_slots.h, the
// NAME_SLOT constants the shaders and the C++ code index the register file
// with) against the list they come from (gpu/nv2a_slot_table.hpp):
//   - every constant is the slot the layout gives its register;
//   - an alias names a dword inside its register, by method and by slot;
//   - no two registers share a method dword or a slot, so the slot -> method
//     table (nv2a_slot_method(), for tests and dumps) is the inverse.
// `--print` prints the header from the list.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include "gpu/nv2a_slot_table.hpp"

using namespace systems::xbox;

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--print") == 0) {
        std::printf("// nv2a_slots.h — where each Kelvin register the emulation reads by name is\n"
                    "// stored: NAME_SLOT is its dword in the parser's register file (and from a\n"
                    "// vertex state version's base, for a versioned register).  Shared by the\n"
                    "// shaders and the C++ code.\n"
                    "// Generated: test_nv2a_slots --print, from gpu/nv2a_slot_table.hpp (the\n"
                    "// test checks this file against it).  Do not edit.\n"
                    "#ifndef NV2A_SLOTS_H\n#define NV2A_SLOTS_H\n\n"
                    "// Slots between the same register of two texture stages, and between two\n"
                    "// lights' blocks (SET_LIGHT, SET_BACK_LIGHT).\n");
        std::printf("#define TEX_SLOT_STRIDE %uu\n#define LIGHT_SLOT_STRIDE %uu\n#define BACK_LIGHT_SLOT_STRIDE %uu\n",
                    NV2A_TEX_SLOT_STRIDE, NV2A_LIGHT_SLOT_STRIDE, NV2A_BACK_LIGHT_SLOT_STRIDE);
        std::printf("#define TEX_SLOT(m, t) (m##_SLOT + (t) * TEX_SLOT_STRIDE)   // register m of texture stage t\n\n");
        for (const Nv2aSlot& e : NV2A_SLOTS) {
            const uint32_t slot = e.of < 0 ? nv2a_slot_of(e) : nv2a_slot_of(NV2A_SLOTS[e.of]) + e.of_i;
            std::printf("#define %s_SLOT %uu\n", e.name, slot);
        }
        std::printf("\n#endif\n");
        return 0;
    }
    int bad = 0;
    const auto fail = [&bad](const Nv2aSlot& e, const char* what) {
        if (bad++ < 20) std::printf("FAIL %s: %s\n", e.name, what);
    };
    if (TEX_SLOT_STRIDE != NV2A_TEX_SLOT_STRIDE || LIGHT_SLOT_STRIDE != NV2A_LIGHT_SLOT_STRIDE ||
        BACK_LIGHT_SLOT_STRIDE != NV2A_BACK_LIGHT_SLOT_STRIDE) { std::printf("FAIL strides\n"); bad++; }
    std::map<uint32_t, uint32_t> by_method, by_slot;   // method dword / slot -> the other
    uint32_t dwords = 0;
    for (const Nv2aSlot& e : NV2A_SLOTS) {
        if (e.of >= 0) {
            const Nv2aSlot& o = NV2A_SLOTS[e.of];
            if (o.of >= 0 || e.of_i >= o.count || e.method != o.method + e.of_i * 4u) fail(e, "not a dword of its register");
            if (e.slot != nv2a_slot_of(o) + e.of_i) fail(e, "nv2a_slots.h differs from the list (test_nv2a_slots --print)");
            continue;
        }
        if (e.slot != nv2a_slot_of(e)) fail(e, "nv2a_slots.h differs from the list (test_nv2a_slots --print)");
        for (uint32_t t = 0; t < e.stages; t++)
            for (uint32_t i = 0; i < e.count; i++) {
                const uint32_t method = e.method + t * NV097_TEXTURE_STRIDE + i * 4u, slot = e.slot + t * TEX_SLOT_STRIDE + i;
                if (!by_method.emplace(method, slot).second) fail(e, "shares a method with another register");
                if (!by_slot.emplace(slot, method).second) fail(e, "shares a slot with another register");
                if (nv2a_slot_method(slot) != method) fail(e, "the slot -> method table is not the inverse");
                dwords++;
            }
    }
    if (nv2a_slot_method(~0u - 1u) != ~0u) { std::printf("FAIL an unlisted slot has a method\n"); bad++; }
    std::printf("test_nv2a_slots: %zu names, %u register dwords: %s (%d failures)\n", sizeof(NV2A_SLOTS) / sizeof(NV2A_SLOTS[0]),
                dwords, bad ? "FAILED" : "all passed", bad);
    return bad ? 1 : 0;
}
