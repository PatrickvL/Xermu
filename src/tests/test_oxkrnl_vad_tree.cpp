// test_oxkrnl_vad_tree.cpp — model-based property test of oxkrnl's VAD tree
// (oxkrnl/src/vad_tree.cpp, ported from nboxkrnl), built on the host.
//
// The tree is an AVL tree keyed by the VAD start; ConstructVAD/DestructVAD
// carve, split and merge VADs so that they tile the user range.  The test
// drives the public API and compares the tree with an ordered list of
// ranges after every step:
//   1. raw phase: random InsertVADNode/EraseVADNode of single-page VADs
//      (AVL insert/erase/rotations; each node's payload stays with its key);
//   2. VAD phase: random ConstructVAD/DestructVAD of page ranges inside
//      free and reserved VADs, optionally with failed pool allocations
//      ("oom") to exercise the failure paths.
// Checked after every step: AVL order, heights and balance; node count
// against live pool blocks (leaks); node contents against the model;
// m_Vad.m_Start == m_Start; no gaps or overlaps; GetVADNode(x) is the VAD
// holding x; GetNextVAD/GetPrevVAD; MiLastFree and MiVadHint point to a
// live node; MiFirstVad is the leftmost node; CheckConflictingVAD (with
// whatever hint earlier calls left) agrees with the model.
//
//   test_oxkrnl_vad_tree [seed] [steps] [oom]
#include "../../oxkrnl/src/vad_tree.hpp"
#include <cstdio>
#include <cstring>
#include <random>
#include <set>
#include <vector>

namespace {

constexpr ULONG PAGE = 0x1000;
constexpr ULONG USER_LOW = 0x00010000, USER_SIZE = 0x7FFE0000;   // as oxkrnl's vm.cpp sets the tree up
constexpr ULONG N_PAGES = 256;                                   // the window the VAD phase works in

struct Seg {
    ULONG start, size;
    VAD_TYPE type;
    ULONG protect;
};
std::vector<Seg> model;
long step;
const char* last_op = "";

void dump();
[[noreturn]] void fail(const char* what) {
    fprintf(stderr, "FAIL at step %ld (%s): %s\n", step, last_op, what);
    if (getenv("DUMP")) dump();
    exit(1);
}

void merge_model() {
    for (size_t i = 0; i + 1 < model.size();) {
        if (model[i].type == Free && model[i + 1].type == Free) {
            model[i].size += model[i + 1].size;
            model.erase(model.begin() + i + 1);
        } else {
            ++i;
        }
    }
}

// Split model segments so that a boundary exists at addr.
void split_model(ULONG addr) {
    for (size_t i = 0; i < model.size(); ++i) {
        Seg& s = model[i];
        if (addr > s.start && addr < s.start + s.size) {
            Seg t = s;
            t.start = addr;
            t.size = s.start + s.size - addr;
            s.size = addr - s.start;
            model.insert(model.begin() + i + 1, t);
            return;
        }
    }
}

int check_avl(VAD_NODE* n, ULONG lo, ULONG hi, long& count, std::vector<VAD_NODE*>& order) {
    if (!n) return -1;
    if (n->m_Start < lo || n->m_Start > hi) fail("BST order");
    int hl = check_avl(n->m_Left, lo, n->m_Start ? n->m_Start - 1 : 0, count, order);
    order.push_back(n);
    ++count;
    int hr = check_avl(n->m_Right, n->m_Start + 1, hi, count, order);
    int h = (hl > hr ? hl : hr) + 1;
    if (h != n->m_Height) fail("stale height");
    if (hl - hr > 1 || hr - hl > 1) fail("AVL balance");
    return h;
}

void walk(VAD_NODE* n) {
    if (!n) return;
    walk(n->m_Left);
    fprintf(stderr, "  tree  %08x %08x %08x type %d prot %x\n", n->m_Start, n->m_Vad.m_Start, n->m_Vad.m_Size,
            n->m_Vad.m_Type, n->m_Vad.m_Protect);
    walk(n->m_Right);
}
void dump() {
    walk(MiVadRoot);
    for (const Seg& m : model) fprintf(stderr, "  model %08x %08x type %d prot %x\n", m.start, m.size, m.type, m.protect);
}

void check() {
    long count = 0;
    std::vector<VAD_NODE*> order;
    check_avl(MiVadRoot, 0, 0xFFFFFFFF, count, order);
    if (count != g_vad_live) fail("node count != live allocations (leak)");
    if (order.size() != model.size()) fail("node count != model");
    for (size_t i = 0; i < order.size(); ++i) {
        VAD_NODE* n = order[i];
        const Seg& s = model[i];
        if (n->m_Vad.m_Start != n->m_Start) fail("m_Vad.m_Start != m_Start");
        if (n->m_Start != s.start || n->m_Vad.m_Size != s.size || n->m_Vad.m_Type != s.type ||
            n->m_Vad.m_Protect != s.protect)
            fail("tree contents differ from model");
        if (GetNextVAD(n) != (i + 1 < order.size() ? order[i + 1] : nullptr)) fail("GetNextVAD");
        if (i > 0 && GetPrevVAD(n) != order[i - 1]) fail("GetPrevVAD");
    }
    if (GetVADNode(USER_LOW) != order.front()) fail("GetVADNode(USER_LOW)");
    for (size_t i = 0; i + 1 < order.size(); ++i)
        if (order[i]->m_Start + order[i]->m_Vad.m_Size != order[i + 1]->m_Start) fail("VADs overlap or leave a gap");
    for (size_t i = 0; i < order.size(); ++i) {
        const Seg& s = model[i];
        const ULONG probes[3] = {s.start, s.start + s.size / 2, s.start + s.size - 1};
        for (ULONG x : probes)
            if (GetVADNode(x) != order[i]) fail("GetVADNode(x) is not the VAD holding x");
    }
    if (GetVADNode(USER_LOW - 1) != nullptr) fail("GetVADNode(below the first VAD) is not null");
    if (MiFirstVad != order.front()) fail("MiFirstVad != leftmost node");
    if (MiLastFree) {
        bool found = false;
        for (VAD_NODE* n : order) found |= n == MiLastFree;
        if (!found) fail("MiLastFree dangles");
    }
    if (MiVadHint) {
        bool found = false;
        for (VAD_NODE* n : order) found |= n == MiVadHint;
        if (!found) fail("MiVadHint dangles");
    }
}

// CheckConflictingVAD against the model, for ranges starting in random
// segments (so that the hint, which earlier calls leave behind, is tried
// both on and off the range's VAD).
void check_conflicts(std::mt19937& rng) {
    for (int i = 0; i < 8; ++i) {
        const Seg& s = model[rng() % model.size()];
        const ULONG a = s.start + (rng() % (s.size / PAGE)) * PAGE;
        const ULONG sz = (rng() % 3 == 0) ? 0 : (1 + rng() % 64) * PAGE;
        BOOLEAN overflow = FALSE;
        VAD_NODE* n = CheckConflictingVAD(a, sz, &overflow);
        if (s.type == Free ? n != nullptr : (!n || n->m_Start != s.start)) fail("CheckConflictingVAD: conflict");
        if (bool(overflow) != (sz && s.start + s.size - 1 < a + sz - 1)) fail("CheckConflictingVAD: overflow");
    }
}

void raw_phase(std::mt19937& rng, long steps) {
    std::set<ULONG> keys;
    for (step = 1; step <= steps; ++step) {
        const ULONG k = (rng() % 64) * PAGE;
        if (rng() % 2) {
            if (!InsertVADNode(k, PAGE, Reserved, 0x04)) fail("raw insert");
            keys.insert(k);
        } else if (keys.count(k)) {
            EraseVADNode(k);
            keys.erase(k);
        }
        long count = 0;
        std::vector<VAD_NODE*> order;
        check_avl(MiVadRoot, 0, 0xFFFFFFFF, count, order);
        if (count != g_vad_live || order.size() != keys.size()) fail("raw count");
        size_t i = 0;
        for (ULONG kk : keys) {
            if (order[i]->m_Start != kk || order[i]->m_Vad.m_Start != kk) fail("raw contents");
            ++i;
        }
        if (MiFirstVad != (order.empty() ? nullptr : order.front())) fail("raw MiFirstVad != leftmost node");
    }
    for (ULONG k : keys) EraseVADNode(k);
    if (MiVadRoot || g_vad_live) fail("raw cleanup");
    if (MiFirstVad) fail("raw MiFirstVad on an empty tree");
}

}  // namespace

int main(int argc, char** argv) {
    const unsigned seed = argc > 1 ? (unsigned)atoi(argv[1]) : 1;
    const long steps = argc > 2 ? atol(argv[2]) : 20000;
    const bool oom = argc > 3 && !strcmp(argv[3], "oom");
    std::mt19937 rng(seed);
    last_op = "raw";
    raw_phase(rng, steps);
    last_op = "";

    if (!InsertVADNode(USER_LOW, USER_SIZE, Free, VAD_PAGE_NOACCESS)) fail("init");
    MiLastFree = GetVADNode(USER_LOW);
    model.push_back({USER_LOW, USER_SIZE, Free, VAD_PAGE_NOACCESS});
    check();

    const ULONG win_end = USER_LOW + N_PAGES * PAGE;
    long constructs = 0, destructs = 0, ooms = 0;
    for (step = 1; step <= steps; ++step) {
        std::vector<size_t> cands;   // a random segment starting in the window
        for (size_t i = 0; i < model.size(); ++i)
            if (model[i].start < win_end) cands.push_back(i);
        const Seg s = model[cands[rng() % cands.size()]];
        ULONG seg_end = s.start + s.size;
        if (seg_end > win_end) seg_end = win_end;
        const ULONG pages = (seg_end - s.start) / PAGE;
        if (pages == 0) continue;
        ULONG off = rng() % pages, len = 1 + rng() % (pages - off);
        if (rng() % 4 == 0) { off = 0; len = pages; }   // the whole segment (within the window)
        const ULONG a = s.start + off * PAGE, sz = len * PAGE;
        const bool inject = oom && rng() % 8 == 0;
        if (inject) g_vad_alloc_fail_in = (int)(rng() % 2);
        static char opbuf[128];
        snprintf(opbuf, sizeof opbuf, "%s %08x+%x%s", s.type == Free ? "construct" : "destruct", a, sz,
                 inject ? (g_vad_alloc_fail_in ? " oom@2nd" : " oom@1st") : "");
        last_op = opbuf;
        if (s.type == Free) {
            const ULONG prot = 0x10u << (rng() % 4);
            if (ConstructVAD(a, sz, prot)) {
                split_model(a);
                split_model(a + sz);
                for (Seg& m : model)
                    if (m.start == a) { m.type = Reserved; m.protect = prot; }
                ++constructs;
            } else if (!inject) {
                fail("ConstructVAD failed without a failed allocation");
            } else {
                ++ooms;
            }
        } else {
            if (DestructVAD(a, sz)) {
                split_model(a);
                split_model(a + sz);
                for (Seg& m : model)
                    if (m.start >= a && m.start < a + sz) { m.type = Free; m.protect = VAD_PAGE_NOACCESS; }
                merge_model();
                ++destructs;
            } else if (!inject) {
                fail("DestructVAD failed without a failed allocation");
            } else {
                ++ooms;
            }
        }
        g_vad_alloc_fail_in = -1;
        check();
        check_conflicts(rng);
        check();
    }
    printf("seed %u%s: ok, %ld construct, %ld destruct, %ld failed allocations, %zu nodes at end\n", seed,
           oom ? " (oom)" : "", constructs, destructs, ooms, model.size());
    return 0;
}
