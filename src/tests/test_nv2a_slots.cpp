// test_nv2a_slots — the register slots against the list they come from
// (gpu/nv2a_slot_table.hpp):
//   - gpu/shaders/nv2a_slots.h (NAME_SLOT, NAME_VS, the blocks) is what
//     the list's layout gives (`--print` prints it), and the methods'
//     entries (nv2a_method_code.glsl) hold its slots;
//   - a record's registers lie inside the record, off each other and off
//     the fields the parser fills per draw;
//   - no two methods share a slot but the sink's, so the methods' view of
//     the register file (nv2a_register_view(), for tests and dumps) holds
//     every stored value;
//   - the arrays the fragment shader reads four words at a time start on
//     a quadruple of a vertex state version.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <vector>
#include "gpu/nv2a_glsl_cpp.hpp"
#include "gpu/nv2a_slot_table.hpp"

#if defined(__clang__)
#pragma clang diagnostic ignored "-Wunused-function"   // (nv2a_method_code.glsl's functions)
#elif defined(__GNUC__)
#pragma GCC diagnostic ignored "-Wunused-function"
#endif

namespace {
using namespace systems::xbox;
using namespace systems::xbox::glsl;
using uint = uint32_t;
#define CONST static constexpr
#define CONST_ARRAY(T, name, n) static constexpr T name[n] = {
#define CONST_ARRAY_END }
#include "gpu/shaders/nv2a_method_code.glsl"

uint table_entry(uint m) { return (NV_METHOD_CODE[m >> 3] >> ((m & 4u) << 2)) & 0xFFFFu; }
bool versioned(uint m) {
    const uint c = table_entry(m) >> MC_SHIFT;
    return c == MC_GENERAL_VERSIONED || c == MC_VERSIONED;
}
uint table_slot(uint m) { const uint e = table_entry(m); return e < MC_ATTRS ? uint(SINK_SLOT) : e & MC_SLOT_MASK; }

void print_header(const Nv2aSlotLayout& l) {
    std::printf("// nv2a_slots.h — where each Kelvin register the emulation reads by name is\n"
                "// stored: NAME_SLOT is its dword in the parser's register file, NAME_VS (a\n"
                "// register the vertex state holds) its dword in a vertex state version.\n"
                "// Shared by the shaders and the C++ code.\n"
                "// Generated: test_nv2a_slots --print, from gpu/nv2a_slot_table.hpp (the\n"
                "// test checks this file against it).  Do not edit.\n"
                "#ifndef NV2A_SLOTS_H\n#define NV2A_SLOTS_H\n\n"
                "// The register file's blocks: the open draw record (the state record's\n"
                "// dwords, then the extension record's from REC_EXT_SLOT), the vertex\n"
                "// state (VS_SLOTS dwords, then the current attributes: a version is both),\n"
                "// the parser's own registers, the sink of the methods nothing reads;\n"
                "// METHOD_REG_SLOTS in all.\n");
    std::printf("#define REC_EXT_SLOT %uu\n#define REC_SLOTS %uu\n#define VS_FIRST_SLOT %uu\n#define VS_SLOTS %uu\n"
                "#define ATTR_SLOT %uu\n#define ATTR_VS %uu\n#define SINK_SLOT %uu\n#define METHOD_REG_SLOTS %uu\n\n",
                l.rec_ext, l.rec_end, l.vs_first, l.vs_end - l.vs_first, l.attr, l.attr - l.vs_first, l.sink, l.slots);
    std::printf("// Slots between two lights' blocks (SET_LIGHT, SET_BACK_LIGHT); a texture\n"
                "// stage's register (the stages follow each other).\n"
                "#define LIGHT_SLOT_STRIDE %uu\n#define BACK_LIGHT_SLOT_STRIDE %uu\n"
                "#define TEX_SLOT(m, t) (m##_SLOT + (t))\n#define TEX_VS(m, t) (m##_VS + (t))\n\n",
                NV097_LIGHT_STRIDE / 4u, NV097_BACK_LIGHT_STRIDE / 4u);
    // (By slot; names of one slot in the list's order.)
    std::vector<uint> order;
    for (uint i = 0; i < NV2A_SLOT_NAMES; i++) if (NV2A_SLOTS[i].kind != Nv2aSlot::BUMP) order.push_back(i);
    std::stable_sort(order.begin(), order.end(), [&l](uint a, uint b) { return l.entry[a] < l.entry[b]; });
    for (uint i : order) std::printf("#define %s_SLOT %uu\n", NV2A_SLOTS[i].name, l.entry[i]);
    std::printf("\n// The vertex state's registers, from a version's start.\n");
    for (uint i : order)
        if (l.entry[i] >= l.vs_first && l.entry[i] < l.vs_end) std::printf("#define %s_VS %uu\n", NV2A_SLOTS[i].name, l.entry[i] - l.vs_first);
    std::printf("\n#endif\n");
}
}  // namespace

int main(int argc, char** argv) {
    const Nv2aSlotLayout l = nv2a_slot_layout();
    if (argc > 1 && std::strcmp(argv[1], "--print") == 0) { print_header(l); return 0; }
    int bad = 0;
    const auto check = [&bad](bool ok, const char* what, const char* name = "") {
        if (!ok && bad++ < 20) std::printf("FAIL %s %s\n", what, name);
    };
    // The generated files.
    check(REC_EXT_SLOT == l.rec_ext && REC_SLOTS == l.rec_end && VS_FIRST_SLOT == l.vs_first && VS_SLOTS == l.vs_end - l.vs_first &&
          ATTR_SLOT == l.attr && ATTR_VS == l.attr - l.vs_first && SINK_SLOT == l.sink && METHOD_REG_SLOTS == l.slots &&
          LIGHT_SLOT_STRIDE == NV097_LIGHT_STRIDE / 4u && BACK_LIGHT_SLOT_STRIDE == NV097_BACK_LIGHT_STRIDE / 4u,
          "nv2a_slots.h: the blocks differ from the list (test_nv2a_slots --print)");
    for (uint i = 0; i < NV2A_SLOT_NAMES; i++)
        check(NV2A_SLOTS[i].kind == Nv2aSlot::BUMP || NV2A_SLOTS[i].slot == l.entry[i],
              "nv2a_slots.h differs from the list (test_nv2a_slots --print):", NV2A_SLOTS[i].name);
    for (uint m = 0; m < NV2A_METHODS; m++)
        if (table_slot(m * 4u) != l.method[m]) { check(false, "nv2a_method_code.glsl's slots differ from the list (test_nv2a_method_code --print)"); break; }
    // A write makes a vertex state version exactly when its slot is in the version's block.
    for (uint m = 0; m < NV2A_METHODS; m++)
        if (table_entry(m * 4u) >= MC_ATTRS && versioned(m * 4u) != (l.method[m] >= l.vs_first && l.method[m] < l.vs_end)) {
            check(false, "nv2a_method_code.glsl: a versioned code outside the vertex state block, or a plain one inside"); break;
        }
    // The record: registers inside it, off each other and off the per-draw fields.
    std::vector<uint8_t> used(l.slots, 0);
    using namespace nv2a_rec;
    for (uint f : {DS_PRIMITIVE, DS_STREAM_COUNT, DS_IMM_ATTR_MASK, DS_DRAW_KIND, DS_FIRST, l.rec_ext + EXT_VSTATE,
                   l.rec_ext + EXT_ZETA_KIND, l.rec_ext + EXT_TWO_SIDE_LIGHT, l.rec_ext + EXT_INDEX_MIN, l.rec_ext + EXT_INDEX_MAX,
                   l.rec_ext + EXT_VPROG, l.rec_ext + EXT_COST_TEX, l.rec_ext + EXT_COST_ROP, l.rec_ext + EXT_COST_KILLED,
                   l.rec_ext + EXT_COST_PASSED})
        used[f] = 1;
    for (const Nv2aSlot& e : NV2A_SLOTS) {
        if (e.kind != Nv2aSlot::RECORD) continue;
        const uint end = e.at < l.rec_ext ? l.rec_ext : l.rec_end;
        check(e.at + e.count * e.stages <= end, "a record register leaves its record:", e.name);
    }
    for (const Nv2aSlot& e : NV2A_SLOTS)
        if (e.kind == Nv2aSlot::ALIAS) {
            const Nv2aSlot& o = NV2A_SLOTS[e.at];
            check(o.kind != Nv2aSlot::ALIAS && e.of_i < o.count && e.method == o.method + e.of_i * 4u, "not a dword of its register:", e.name);
        }
    // The methods: one slot each, but the sink's.
    uint stored = 0;
    for (uint m = 0; m < NV2A_METHODS; m++) {
        const uint s = l.method[m];
        check(s < l.slots && !(s >= l.attr && s < l.attr + 64u), "a method's slot is outside the registers");
        if (s == l.sink) continue;
        check(used[s]++ == 0, "two methods (or a method and a per-draw field) share a slot");
        stored++;
    }
    // The methods' view of a register file holds every stored slot's value.
    std::vector<uint32_t> file(l.slots);
    for (uint s = 0; s < l.slots; s++) file[s] = 0x9E3779B9u * (s + 1u);
    const std::vector<uint32_t> view = nv2a_register_view(file.data(), l.method, l.sink);
    for (uint m = 0; m < NV2A_METHODS; m++)
        check(view[m] == (l.method[m] == l.sink ? 0u : file[l.method[m]]), "the methods' view");
    // Four-word reads.
    check(l.vs_first % 4u == 0u && l.rec_ext % 4u == 0u && l.attr % 4u == 0u && l.slots % 4u == 0u &&
          NV097_SET_WINDOW_CLIP_HORIZONTAL_VS % 4u == 0u && NV097_SET_WINDOW_CLIP_VERTICAL_VS % 4u == 0u, "a block or a quadruple is not aligned");
    std::printf("test_nv2a_slots: %u names, %u methods stored in %u slots (version %u dwords): %s (%d failures)\n",
                NV2A_SLOT_NAMES, stored, l.slots, l.attr + 64u - l.vs_first, bad ? "FAILED" : "all passed", bad);
    return bad ? 1 : 0;
}
