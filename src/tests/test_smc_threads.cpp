// Code written by another thread while the CPU thread translates it.  The
// trace builder reads the guest bytes before the page is write-protected;
// a write that lands in between does not fault, so nothing invalidates the
// trace.  Executor::on_translated runs between the build and the install,
// and here another thread writes the code there: the run loop must notice
// and build the trace again from the new bytes.  Deterministic: the write
// is complete (joined) before the trace is installed.

#include "executor.hpp"
#include "test_executor.hpp"

#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>

namespace {

int g_failures = 0;

void check(bool ok, const char* what) {
    std::printf("  %-66s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

constexpr uint32_t CODE = 0x1000;

// l: mov eax, 0x1234 ; mov ebx, [0x3000] ; cmp eax, 0x5678 ; jne l ; hlt
// The loop ends once another thread patches the immediate to 0x5678.  (The
// load keeps the Xbox spin heuristics from fast-forwarding EAX.)
const uint8_t kLoop[] = {
    0xB8, 0x34, 0x12, 0x00, 0x00,
    0x8B, 0x1D, 0x00, 0x30, 0x00, 0x00,
    0x3D, 0x78, 0x56, 0x00, 0x00,
    0x75, 0xEE,
    0xF4,
};
// Steps per run: well above Executor::LINK_BUDGET, so that a linked loop
// comes back to the run loop (which takes queued invalidations) many times.
constexpr uint64_t kSteps = 1'000'000;

struct Patch {
    uint32_t eip;    // patch while this trace is built
    uint32_t pa;
    uint32_t value;
    int      done = 0;
};

// The write comes from another host thread, as from the memory API or a
// device: it takes the cross-thread path (Executor::code_page_written).
void patch_from_other_thread(Executor& exec, uint32_t eip, void* user) {
    auto& p = *static_cast<Patch*>(user);
    if (eip != p.eip || p.done++) return;
    std::thread writer([&] { exec.load_guest(p.pa, &p.value, 4); });
    writer.join();
}

std::unique_ptr<Executor> make(MemoryMode mode) {
    auto e = make_test_executor();
    e->memory_mode = mode;
    if (!e->init()) return nullptr;
    e->ctx.gp[GP_ESP] = 0x8000;
    return e;
}

void run_patched_loop(Executor& e, const char* what) {
    Patch patch{ CODE, CODE + 1, 0x5678 };
    e.on_translated = patch_from_other_thread;
    e.translated_user = &patch;
    const RunExit why = e.run(CODE, kSteps);
    e.on_translated = nullptr;
    char line[128];
    std::snprintf(line, sizeof line, "%s: retranslated (eax=%08X, %llu stale, %llu built, why %d)", what,
                  e.ctx.gp[GP_EAX], (unsigned long long)e.stale_builds, (unsigned long long)e.traces_built, int(why));
    check(patch.done && why == RunExit::halted && e.ctx.gp[GP_EAX] == 0x5678 &&
          e.ctx.eip == CODE + sizeof kLoop, line);
}

void test(MemoryMode mode, bool generic) {
    const char* m = mode == MemoryMode::fastmem ? "fastmem" : "handlers";
    std::printf("%s, %s\n", m, generic ? "generic (linked loops)" : "Xbox (unlinked loops)");

    // A page that holds no code yet: the write lands before the page is
    // protected and does not fault.
    {
        auto e = make(mode);
        if (!e) { check(false, "init"); return; }
        e->set_machine_options(!generic);
        e->ctx.link_back_edges = generic;
        e->load_guest(CODE, kLoop, sizeof kLoop);
        run_patched_loop(*e, "new code page");
        e->destroy();
    }

    // A page that already holds code (protected): the write is queued for
    // the CPU thread.
    {
        auto e = make(mode);
        if (!e) { check(false, "init"); return; }
        e->set_machine_options(!generic);
        e->ctx.link_back_edges = generic;
        const uint8_t hlt = 0xF4;
        e->load_guest(CODE, kLoop, sizeof kLoop);
        e->load_guest(CODE + 0x800, &hlt, 1);
        e->run(CODE + 0x800, 10);
        run_patched_loop(*e, "protected code page");
        e->destroy();
    }

    // A self-check page (data written next to code all the time): never
    // protected, its traces compare their code bytes on entry, against the
    // bytes they were built from.
    {
        auto e = make(mode);
        if (!e) { check(false, "init"); return; }
        e->set_machine_options(!generic);
        e->ctx.link_back_edges = generic;
        for (int i = 0; i < Executor::SELF_CHECK_THRESHOLD; ++i) e->note_data_write_fault(CODE + 0x800);
        e->load_guest(CODE, kLoop, sizeof kLoop);
        run_patched_loop(*e, "self-check page");
        e->destroy();
    }

    // The last instruction runs into the next page, and the write hits the
    // part there.
    {
        auto e = make(mode);
        if (!e) { check(false, "init"); return; }
        e->set_machine_options(!generic);
        e->ctx.link_back_edges = generic;
        const uint32_t at = 0x2000 - 3;  // mov eax, imm32: 2 bytes of imm spill
        uint8_t code[sizeof kLoop];
        std::memcpy(code, kLoop, sizeof kLoop);
        e->load_guest(at, code, sizeof code);
        Patch patch{ at, at + 1, 0x5678 };
        e->on_translated = patch_from_other_thread;
        e->translated_user = &patch;
        const RunExit why = e->run(at, kSteps);
        e->on_translated = nullptr;
        check(patch.done && why == RunExit::halted && e->ctx.gp[GP_EAX] == 0x5678,
              "code across a page boundary: retranslated");
        e->destroy();
    }
}

// An identity remap (Xbox HLE: the XBE image): code at VA 0x10000 runs from
// RAM at PA 0x1000000, and phys is a mapping of its own, which is not
// write-protected; another thread writes the code through it.
void test_remap(MemoryMode mode) {
    std::printf("%s, identity remap (code written through phys)\n",
                mode == MemoryMode::fastmem ? "fastmem" : "handlers");
    constexpr uint32_t VA = 0x10000, PA = 0x1000000;
    for (bool protected_page : { false, true }) {
        auto e = make_test_executor();
        e->memory_mode = mode;
        e->set_machine_options(true);
        e->unpaged_aliases = true;
        if (!e->set_identity_remap(VA, 0x20000, PA) || !e->init()) { check(false, "init"); return; }
        e->ctx.gp[GP_ESP] = 0x8000;
        e->load_guest(PA, kLoop, sizeof kLoop);
        if (protected_page) {
            const uint8_t hlt = 0xF4;
            e->load_guest(PA + 0x800, &hlt, 1);
            e->run(VA + 0x800, 10);
        }
        Patch patch{ VA, PA + 1, 0x5678 };
        e->on_translated = patch_from_other_thread;
        e->translated_user = &patch;
        const RunExit why = e->run(VA, kSteps);
        e->on_translated = nullptr;
        check(patch.done && why == RunExit::halted && e->ctx.gp[GP_EAX] == 0x5678 &&
              e->ctx.eip == VA + sizeof kLoop,
              protected_page ? "protected code page: retranslated" : "new code page: retranslated");
        e->destroy();
    }
}

// Between two run() calls (lib86cpu's cpu_run_until runs in slices) the
// CPU thread may start the next run() at any moment: a write from another
// thread queues the page instead of dropping its traces itself.
void test_write_between_runs(MemoryMode mode) {
    std::printf("%s, write from another thread between run() calls\n",
                mode == MemoryMode::fastmem ? "fastmem" : "handlers");
    auto e = make(mode);
    if (!e) { check(false, "init"); return; }
    e->load_guest(CODE, kLoop, sizeof kLoop);
    e->run(CODE, 100);
    Trace* t = e->tcache.lookup(CODE);
    check(t && t->valid && e->is_code_page(CODE), "the loop is translated");
    const uint32_t imm = 0x5678;
    std::thread writer([&] { e->load_guest(CODE + 1, &imm, 4); });
    writer.join();
    check(t && t->valid && e->page_pending(CODE) && e->pending_code_writes_.load(),
          "queued; the trace lists are left to the CPU thread");
    const RunExit why = e->run(CODE, kSteps);
    check(why == RunExit::halted && e->ctx.gp[GP_EAX] == 0x5678 && !e->page_pending(CODE),
          "the next run() retranslates");
    e->destroy();
}

} // namespace

int main() {
    for (MemoryMode mode : { MemoryMode::fastmem, MemoryMode::handlers })
        for (bool generic : { true, false }) test(mode, generic);
    for (MemoryMode mode : { MemoryMode::fastmem, MemoryMode::handlers }) test_write_between_runs(mode);
    for (MemoryMode mode : { MemoryMode::fastmem, MemoryMode::handlers }) test_remap(mode);
    std::printf("%s (%d failure%s)\n", g_failures ? "FAIL" : "PASS", g_failures,
                g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
