// test_nv2a_vxf_table: the vertex pre-transform pass's dispatch table
// (gpu/nv2a_vxf_table.hpp, shaders/nv2a_vxf_table.glsl): the workgroup to
// draw lookup of nv2a_vxf.comp.glsl, run for every invocation of a merged
// dispatch, gives each draw each of its vertices exactly once and its
// invocation 0 once (also an empty draw: its header), with the draw's own
// entry; the workgroup boundaries of single-vertex, 63 / 64 / 65-vertex and
// empty draws, the last draw slot, and a full table (nothing written, the
// draw left to a dispatch of its own).
#include <cstdio>
#include <map>
#include <set>
#include <utility>
#include <vector>
#include "gpu/nv2a_vxf_table.hpp"

using namespace nv2a_vxf;

static int failures = 0;
static void check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++failures; }
}

struct Draw { uint32_t draw, count, header, index_base; };

// Runs a merged dispatch of `groups` workgroups from word `wg0` as the pass
// does; checks what each draw's invocations see.
static void run(const std::vector<uint32_t>& t, uint32_t wg0, uint32_t groups, const std::vector<Draw>& draws) {
    std::map<uint32_t, std::set<uint32_t>> seen;
    std::map<uint32_t, int> headers;
    for (uint32_t g = 0; g < groups; ++g)
        for (uint32_t l = 0; l < VXF_LANES; ++l) {
            const uint32_t w = t[VXF_WG_DW + wg0 + g];
            const uint32_t draw = vxf_wg_draw(w), s = vxf_wg_first(w) + l;
            const uint32_t* e = &t[VXF_ENTRY_DW + draw * 4u];
            if (s == 0u) ++headers[draw];
            if (s >= e[1]) continue;
            check(seen[draw].insert(s).second, "a vertex runs once");
        }
    for (const Draw& d : draws) {
        const uint32_t* e = &t[VXF_ENTRY_DW + d.draw * 4u];
        check(e[0] == d.header && e[1] == d.count && e[2] == d.index_base, "the draw's own entry");
        check(headers[d.draw] == 1, "invocation 0 once per draw (its header)");
        check(seen[d.draw].size() == d.count && (d.count == 0 || *seen[d.draw].rbegin() == d.count - 1),
              "every vertex of the draw");
    }
}

int main() {
    std::vector<uint32_t> t(VXF_TABLE_DWORDS, 0xDEADBEEFu);
    check(vxf_workgroups(0) == 1 && vxf_workgroups(1) == 1 && vxf_workgroups(64) == 1 && vxf_workgroups(65) == 2,
          "workgroups per draw");
    // One range: boundaries, a single vertex, an empty draw, the last slot.
    const std::vector<Draw> a = { { 5, 1, 100, 0 },  { 0, 63, 200, 7 }, { 9, 64, 300, 0 }, { 3, 65, 0x80000010u, 12 },
                                  { 7, 0, 400, 0 },  { VXF_TABLE_DRAWS - 1, 1000, 500, 3 } };
    uint32_t used = 0;
    for (const Draw& d : a) check(table_add(t.data(), used, d.draw, d.header, d.count, d.index_base), "fits");
    check(used == 1 + 1 + 1 + 2 + 1 + 16, "workgroup words");
    run(t, 0, used, a);
    // A second range of the batch appends after the first.
    const std::vector<Draw> b = { { 11, 130, 600, 0 } };
    const uint32_t wg0 = used;
    check(table_add(t.data(), used, 11, 600, 130, 0), "second range fits");
    run(t, wg0, used - wg0, b);
    run(t, 0, wg0, a);   // (the first range's words unchanged)
    // A full table: nothing written, `used` unchanged; an exact fit still goes in.
    const uint32_t left = VXF_WG_MAX - used;
    const std::vector<uint32_t> before = t;
    uint32_t u2 = used;
    check(!table_add(t.data(), u2, 12, 1, (left + 1) * VXF_LANES, 0) && u2 == used && t == before, "no room: nothing written");
    check(!table_add(t.data(), u2, VXF_TABLE_DRAWS, 1, 1, 0) && u2 == used, "no entry beyond the draw slots");
    check(table_add(t.data(), u2, 12, 700, left * VXF_LANES, 0) && u2 == VXF_WG_MAX, "an exact fit");
    run(t, used, left, { { 12, left * VXF_LANES, 700, 0 } });
    std::printf(failures ? "%d failures\n" : "vxf table: all passed\n", failures);
    return failures ? 1 : 0;
}
