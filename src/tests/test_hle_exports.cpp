// test_hle_exports.cpp — the HLE kernel against the shared export table
// (oxkrnl/include/xboxkrnl/exports.inc): every function export has a
// handler that pops its stdcall arguments (or leaves cdecl ones), every data
// export has an address; and the behaviour of the exports added with
// hle_ext.hpp and the queue / timer / I/O completion / directory objects:
// strings and integers, interlocked lists and SLists, formatted output,
// kernel queues, Nt timers, I/O completion, device queues, share access,
// XcModExp / XcPKEncPublic and XcUpdateCrypto, HalReadWritePCISpace.
#include "systems/microsoft/xbox/xbox.hpp"
#include "systems/microsoft/xbox/hle/hle_kernel.hpp"

#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

using namespace xbe;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

constexpr uint32_t RAM_SIZE = 0x04000000u, STACK = 0x00080000u, SCRATCH = 0x00090000u;
constexpr uint32_t RET_ADDR = 0x00012345u, FS_BASE = 0x00070000u, CALL_EIP = 0x00011007u;

struct Kernel {
    std::vector<uint8_t> ram = std::vector<uint8_t>(RAM_SIZE);
    Executor exec;
    XbeHeap heap;
    uint64_t clock = 0;
    uint32_t pops = 0;

    Kernel() {
        exec.set_machine_options(true);
        exec.ram = exec.phys = ram.data();
        exec.ram_size = RAM_SIZE;
        exec.ctx.fs_base = FS_BASE;
        heap.reset(0x00100000u);
        heap.set_ram(RAM_SIZE, 0);
        heap.device_clock = &clock;
    }
    ~Kernel() { exec.ram = exec.phys = nullptr; }
    // Back to a fresh kernel for the next case: the low RAM the cases use
    // (stack, scratch, KPCR) zeroed and the kernel state reset.  Building a
    // new Kernel per case (32 MB of RAM, an Executor) made the table test take
    // a minute.
    void reset() {
        memset(ram.data(), 0, 0x00100000u);
        heap.reset(0x00100000u);
        heap.set_ram(RAM_SIZE, 0);
        heap.device_clock = &clock;
        clock = 0;
        exec.ctx.stop_reason = StopReason{};
        exec.ctx.halted = false;
        exec.ctx.fs_base = FS_BASE;
    }

    uint32_t rd32(uint32_t a) const { uint32_t v; memcpy(&v, ram.data() + unpaged_alias(exec.ctx, a), 4); return v; }
    uint16_t rd16(uint32_t a) const { uint16_t v; memcpy(&v, ram.data() + unpaged_alias(exec.ctx, a), 2); return v; }
    void wr32(uint32_t a, uint32_t v) { memcpy(ram.data() + unpaged_alias(exec.ctx, a), &v, 4); }
    void wr16(uint32_t a, uint16_t v) { memcpy(ram.data() + unpaged_alias(exec.ctx, a), &v, 2); }
    void wrs(uint32_t a, const char* s) { memcpy(ram.data() + unpaged_alias(exec.ctx, a), s, strlen(s) + 1); }
    void wrw(uint32_t a, const char* s) { for (size_t i = 0; i <= strlen(s); ++i) wr16(a + 2 * (uint32_t)i, (uint8_t)s[i]); }
    std::string rds(uint32_t a, size_t n) const { return std::string((const char*)ram.data() + unpaged_alias(exec.ctx, a), n); }

    uint32_t call(uint32_t ordinal, std::initializer_list<uint32_t> args, uint32_t ecx = 0, uint32_t edx = 0) {
        uint32_t esp = STACK;
        wr32(esp, RET_ADDR);
        uint32_t i = 0;
        for (uint32_t a : args) wr32(esp + 4 + 4 * i++, a);
        exec.ctx.gp[GP_ESP] = esp;
        exec.ctx.gp[GP_EAX] = 0xDEADBEEFu;
        exec.ctx.gp[GP_ECX] = ecx;
        exec.ctx.gp[GP_EDX] = edx;
        exec.ctx.eip = CALL_EIP;
        exec.ctx.halted = false;
        default_hle_handler(exec, ordinal, &heap);
        pops = (exec.ctx.gp[GP_ESP] - esp) / 4;
        return exec.ctx.gp[GP_EAX];
    }
    // A counted string {Length, MaximumLength, Buffer} at `at`.
    void str(uint32_t at, uint16_t len, uint16_t max, uint32_t buf) { wr16(at, len); wr16(at + 2, max); wr32(at + 4, buf); }
};

// ---- the export table ----
struct Export { uint32_t ord; const char* name; int conv; uint32_t bytes; bool data; };
// Prefixed and token-pasted: <windows.h> defines CDECL as a macro.
enum { CONV_STD, CONV_FAST, CONV_CDECL };
static const Export kExports[] = {
#define XK_FUNC(o, n, c, b, r) {o, #n, CONV_##c, b, false},
#define XK_DATA(o, n) {o, #n, 0, 0, true},
#include "xboxkrnl/exports.inc"
#undef XK_FUNC
#undef XK_DATA
};

static void test_table() {
    printf("=== every export against the table ===\n");
    uint32_t funcs = 0, data = 0;
    auto kp = std::make_unique<Kernel>();               // one kernel, reset per export
    Kernel& k = *kp;                                     // (Executor is too large for the stack)
    for (const Export& e : kExports) {
        if (e.data) {
            ++data;
            if (!kernel_data_addr(e.ord)) { printf("  data export %u %s has no address\n", e.ord, e.name); ++g_failures; }
            continue;
        }
        ++funcs;
        k.reset();                                       // fresh state, all arguments zero
        k.call(e.ord, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
        const bool unhandled = k.exec.ctx.stop_reason == StopReason::invalid_opcode &&
                               k.exec.ctx.gp[GP_EAX] == 0xC0000002u && k.exec.ctx.halted;
        if (unhandled) { printf("  %u %s: unhandled\n", e.ord, e.name); ++g_failures; continue; }
        // Calls that went elsewhere (a raised exception, a driver routine)
        // or retry (a wait) have not returned: nothing to check yet.
        if (k.exec.ctx.eip != CALL_EIP) continue;
        const uint32_t want = e.conv == CONV_CDECL ? 0 : e.bytes / 4;
        if (k.pops != want || k.rd32(k.exec.ctx.gp[GP_ESP]) != RET_ADDR) {
            printf("  %u %s: popped %u dwords, the table says %u\n", e.ord, e.name, k.pops, want);
            ++g_failures;
        }
    }
    CHECK(funcs + data == 378);
    printf("  %u functions, %u data exports\n", funcs, data);
}

static void test_strings() {
    printf("=== Rtl strings ===\n");
    auto kp = std::make_unique<Kernel>();
    Kernel& k = *kp;
    const uint32_t a = SCRATCH, b = SCRATCH + 8, abuf = SCRATCH + 0x100, bbuf = SCRATCH + 0x200;
    // RtlAppendStringToString
    k.wrs(abuf, "Hello"); k.wrs(bbuf, ", world");
    k.str(a, 5, 16, abuf); k.str(b, 7, 8, bbuf);
    CHECK(k.call(261, {a, b}) == 0 && k.pops == 2);
    CHECK(k.rd16(a) == 12 && k.rds(abuf, 12) == "Hello, world");
    CHECK(k.call(261, {a, b}) == 0xC0000023u);           // BUFFER_TOO_SMALL
    // RtlCompareString, case-insensitive and not
    k.wrs(abuf, "abc"); k.wrs(bbuf, "ABD");
    k.str(a, 3, 4, abuf); k.str(b, 3, 4, bbuf);
    CHECK((int32_t)k.call(270, {a, b, 1}) < 0);
    CHECK((int32_t)k.call(270, {a, b, 0}) > 0);
    k.str(b, 2, 4, bbuf);
    CHECK((int32_t)k.call(270, {a, b, 1}) == 1);         // "abc" vs "AB": longer
    // RtlCopyString / RtlUpperString
    k.str(b, 0, 2, bbuf);
    k.call(272, {b, a});
    CHECK(k.rd16(b) == 2 && k.rds(bbuf, 2) == "ab");
    k.str(b, 0, 8, bbuf);
    k.call(317, {b, a});
    CHECK(k.rd16(b) == 3 && k.rds(bbuf, 3) == "ABC");
    // Unicode: append, equal, upcase, downcase
    const uint32_t wa = SCRATCH + 0x300, wb = SCRATCH + 0x400;
    k.wrw(wa, "Abc"); k.str(a, 6, 20, wa);
    k.wrw(wb, "dEf");
    CHECK(k.call(263, {a, wb}) == 0 && k.rd16(a) == 12 && k.rd16(wa + 6) == 'd' && k.rd16(wa + 12) == 0);
    k.str(b, 12, 12, wb); k.wrw(wb, "ABCDEF");
    CHECK(k.call(280, {a, b, 1}) == 1 && k.call(280, {a, b, 0}) == 0);
    CHECK((int32_t)k.call(271, {a, b, 1}) == 0);
    const uint32_t c = SCRATCH + 16;
    CHECK(k.call(276, {c, b, 1}) == 0);                  // allocate
    const uint32_t cbuf = k.rd32(c + 4);
    CHECK(cbuf && k.rd16(c) == 12 && k.rd16(cbuf) == 'a' && k.rd16(cbuf + 10) == 'f');
    CHECK(k.call(314, {c, a, 0}) == 0 && k.rd16(cbuf + 2) == 'B');
    k.str(c, 0, 4, cbuf);
    CHECK(k.call(314, {c, a, 0}) == 0x80000005u);        // BUFFER_OVERFLOW
    // characters
    CHECK(k.call(316, {'q'}) == 'Q' && k.call(296, {'Q'}) == 'q' && k.call(316, {0xE9}) == 0xC9);
    CHECK(k.call(275, {'Z'}) == 'z' && k.call(313, {0xE9}) == 0xC9);
    // RtlMultiByteToUnicodeN / RtlUnicodeToMultiByteN / sizes
    k.wrs(abuf, "xyz");
    CHECK(k.call(299, {wb, 4, SCRATCH + 0x20, abuf, 3}) == 0 && k.rd32(SCRATCH + 0x20) == 4 && k.rd16(wb + 2) == 'y');
    k.wrw(wb, "kl\xe9");
    CHECK(k.call(315, {bbuf, 8, SCRATCH + 0x20, wb, 6}) == 0 && k.rd32(SCRATCH + 0x20) == 3 && k.rds(bbuf, 3) == "KL\xc9");
    CHECK(k.call(300, {SCRATCH + 0x20, abuf, 5}) == 0 && k.rd32(SCRATCH + 0x20) == 10);
    CHECK(k.call(311, {SCRATCH + 0x20, wb, 10}) == 0 && k.rd32(SCRATCH + 0x20) == 5);
}

static void test_integers() {
    printf("=== Rtl integers ===\n");
    auto kp = std::make_unique<Kernel>();
    Kernel& k = *kp;
    const uint32_t s = SCRATCH + 0x100, out = SCRATCH;
    k.wrs(s, "  -0x1F");
    CHECK(k.call(267, {s, 0, out}) == 0 && k.pops == 3 && k.rd32(out) == (uint32_t)-31);
    k.wrs(s, "777z");
    CHECK(k.call(267, {s, 8, out}) == 0 && k.rd32(out) == 511);
    CHECK(k.call(267, {s, 7, out}) == 0xC000000Du);      // INVALID_PARAMETER
    const uint32_t u = SCRATCH + 8, ubuf = SCRATCH + 0x200;
    k.wrw(ubuf, "1234"); k.str(u, 6, 10, ubuf);          // "123"
    CHECK(k.call(309, {u, 10, out}) == 0 && k.rd32(out) == 123);
    CHECK(k.call(292, {255, 16, 8, s}) == 0 && k.rds(s, 3) == std::string("FF\0", 3));
    CHECK(k.call(292, {255, 2, 4, s}) == 0x80000005u);   // 8 digits do not fit 4
    k.str(u, 0, 10, ubuf);
    CHECK(k.call(293, {4096, 10, u}) == 0 && k.rd16(u) == 8 && k.rd16(ubuf) == '4' && k.rd16(ubuf + 8) == 0);
    // 64-bit arithmetic, EDX:EAX
    auto r64 = [&] { return (uint64_t)k.exec.ctx.gp[GP_EDX] << 32 | k.exec.ctx.gp[GP_EAX]; };
    k.call(281, {0x80000000u, 0, (uint32_t)-3});
    CHECK((int64_t)r64() == -3LL * 0x80000000LL && k.pops == 3);
    k.call(282, {0x00000005u, 0x00000001u, 10, out});
    CHECK(r64() == 0x100000005ull / 10 && k.rd32(out) == 0x100000005ull % 10 && k.pops == 4);
    // RtlExtendedMagicDivide: x / 10000 with the kernel's magic number
    const uint64_t x = 123456789012345ull, magic = 0xD1B71758E219652Cull;
    k.call(283, {(uint32_t)x, (uint32_t)(x >> 32), (uint32_t)magic, (uint32_t)(magic >> 32), 13});
    CHECK(r64() == x / 10000 && k.pops == 5);
    const uint64_t nx = (uint64_t)-(int64_t)x;
    k.call(283, {(uint32_t)nx, (uint32_t)(nx >> 32), (uint32_t)magic, (uint32_t)(magic >> 32), 13});
    CHECK((int64_t)r64() == -(int64_t)(x / 10000));
    CHECK(k.call(307, {}, 0x11223344u) == 0x44332211u && k.pops == 0);
    CHECK(k.call(318, {}, 0xAABB1234u) == 0x3412u);
    k.call(285, {SCRATCH + 0x300, 10, 0xA5A5C3C3u});
    CHECK(k.rd32(SCRATCH + 0x300) == 0xA5A5C3C3u && k.rd32(SCRATCH + 0x304) == 0xA5A5C3C3u && k.rd32(SCRATCH + 0x308) == 0);
    // ExInterlockedAddLargeInteger / AddLargeStatistic / CompareExchange64
    const uint32_t li = SCRATCH + 0x400;
    k.wr32(li, 0xFFFFFFFFu); k.wr32(li + 4, 0);
    k.call(19, {li, 1, 0, 0});
    CHECK(r64() == 0xFFFFFFFFull && k.rd32(li) == 0 && k.rd32(li + 4) == 1 && k.pops == 4);
    k.call(20, {}, li, 5);
    CHECK(k.rd32(li) == 5 && k.pops == 0);
    const uint32_t xc = SCRATCH + 0x410, cmp = SCRATCH + 0x418;
    k.wr32(xc, 7); k.wr32(xc + 4, 7); k.wr32(cmp, 5); k.wr32(cmp + 4, 1);
    k.call(21, {cmp}, li, xc);                           // *li == 1:5 == *cmp: exchanged
    CHECK(r64() == 0x100000005ull && k.rd32(li) == 7 && k.pops == 1);
    k.call(21, {cmp}, li, xc);                           // now unequal
    CHECK(r64() == 0x700000007ull && k.rd32(li) == 7);
}

static void test_lists() {
    printf("=== interlocked lists and SLists ===\n");
    auto kp = std::make_unique<Kernel>();
    Kernel& k = *kp;
    const uint32_t head = SCRATCH, e1 = SCRATCH + 0x10, e2 = SCRATCH + 0x20;
    k.wr32(head, head); k.wr32(head + 4, head);
    CHECK(k.call(32, {}, head, e1) == 0 && k.pops == 0);  // empty before
    CHECK(k.call(33, {}, head, e2) == e1);                // last before: e1
    CHECK(k.rd32(head) == e1 && k.rd32(e1) == e2 && k.rd32(e2) == head && k.rd32(head + 4) == e2);
    CHECK(k.call(34, {}, head) == e1 && k.call(34, {}, head) == e2 && k.call(34, {}, head) == 0);
    CHECK(k.rd32(head) == head);
    const uint32_t sl = SCRATCH + 0x40;
    CHECK(k.call(58, {}, sl, e1) == 0 && k.call(58, {}, sl, e2) == e1);
    CHECK(k.rd16(sl + 4) == 2 && k.rd16(sl + 6) == 2);
    CHECK(k.call(57, {}, sl) == e2 && k.rd16(sl + 4) == 1);
    CHECK(k.call(56, {}, sl) == e1 && k.rd32(sl) == 0 && k.rd16(sl + 4) == 0);
    CHECK(k.call(57, {}, sl) == 0);
}

static void test_format() {
    printf("=== RtlSnprintf / RtlSprintf / RtlVsnprintf ===\n");
    auto kp = std::make_unique<Kernel>();
    Kernel& k = *kp;
    const uint32_t buf = SCRATCH, fmt = SCRATCH + 0x100, str = SCRATCH + 0x140, ws = SCRATCH + 0x180;
    k.wrs(fmt, "%s-%04d-%x-%S"); k.wrs(str, "ab"); k.wrw(ws, "wide");
    CHECK(k.call(362, {buf, fmt, str, 42, 0xbeef, ws}) == 17 && k.pops == 0);
    CHECK(k.rds(buf, 18) == std::string("ab-0042-beef-wide\0", 18));
    memset(k.ram.data() + buf, 'Z', 32);
    CHECK((int32_t)k.call(361, {buf, 5, fmt, str, 42, 0xbeef, ws}) == -1);
    CHECK(k.rds(buf, 6) == "ab-00Z");                    // cut, no terminator
    const uint32_t va = SCRATCH + 0x200;
    k.wr32(va, str); k.wr32(va + 4, 7); k.wr32(va + 8, 0x10); k.wr32(va + 12, ws);
    CHECK(k.call(363, {buf, 64, fmt, va}) == 15 && k.rds(buf, 16) == std::string("ab-0007-10-wide\0", 16));
    CHECK(k.call(364, {buf, fmt, va}) == 15);
}

static void test_queues() {
    printf("=== kernel queues and device queues ===\n");
    auto kp = std::make_unique<Kernel>();
    Kernel& k = *kp;
    const uint32_t q = SCRATCH, e1 = SCRATCH + 0x40, e2 = SCRATCH + 0x50, zero = SCRATCH + 0x60;
    k.call(ORD_KeInitializeQueue, {q, 0});
    CHECK(k.ram[q] == 4 && k.rd32(q + 0x1C) == 1 && k.rd32(q + 0x10) == q + 0x10);
    CHECK(k.call(117, {q, e1}) == 0 && k.call(116, {q, e2}) == 1 && k.rd32(q + 4) == 2);
    CHECK(k.call(136, {q, 0, 0}) == e2 && k.pops == 3);  // the head insert comes first
    CHECK(k.call(136, {q, 0, 0}) == e1 && k.rd32(q + 4) == 0);
    k.wr32(zero, 0); k.wr32(zero + 4, 0);
    CHECK(k.call(136, {q, 0, zero}) == 0x102u);          // empty, zero timeout
    k.call(117, {q, e1}); k.call(117, {q, e2});
    CHECK(k.call(141, {q}) == e1 && k.rd32(e1) == e2 && k.rd32(e2) == e1 && k.rd32(q + 0x10) == q + 0x10);
    // device queues
    const uint32_t dq = SCRATCH + 0x100, d1 = SCRATCH + 0x120, d2 = SCRATCH + 0x140, d3 = SCRATCH + 0x160;
    k.call(106, {dq});
    CHECK(k.call(115, {dq, d1}) == 0 && k.ram[dq + 3] == 1);   // idle: not inserted, now busy
    CHECK(k.call(114, {dq, d2, 20}) == 1 && k.call(114, {dq, d3, 10}) == 1);
    CHECK(k.call(133, {dq, 15}) == d2);                  // the first with key >= 15
    CHECK(k.call(135, {dq, d2}) == 0 && k.call(135, {dq, d3}) == 1);
    CHECK(k.call(134, {dq}) == 0 && k.ram[dq + 3] == 0); // empty: idle again
}

static void test_timers_and_completion() {
    printf("=== Nt timers, I/O completion, object queries ===\n");
    auto kp = std::make_unique<Kernel>();
    Kernel& k = *kp;
    const uint32_t h = SCRATCH, due = SCRATCH + 8, prev = SCRATCH + 16, info = SCRATCH + 32;
    CHECK(k.call(194, {h, 0, 1}) == 0 && k.pops == 3);
    const uint32_t th = k.rd32(h);
    k.wr32(due, (uint32_t)-1000000); k.wr32(due + 4, 0xFFFFFFFFu);   // 100 ms from now
    CHECK(k.call(229, {th, due, 0x5000, 0, 0x77, 0, 0, prev}) == 0 && k.pops == 8);
    CHECK(k.call(216, {th, info}) == 0 && k.rd32(info) == 1000000 && k.ram[info + 8] == 0);
    k.clock = systems::xbox::DEVICE_TICKS_PER_SECOND / 5;         // 200 ms
    hle_fire_timers(k.heap, k.ram.data(), RAM_SIZE, k.heap.boot_system_time);
    CHECK(k.call(216, {th, info}) == 0 && k.rd32(info) == 0 && k.ram[info + 8] == 1);
    CHECK(k.heap.apcs[FS_BASE].size() == 1 && k.heap.apcs[FS_BASE][0].routine == 0x5000 &&
          k.heap.apcs[FS_BASE][0].context == 0x77);
    CHECK(k.call(185, {th, prev}) == 0 && k.ram[prev] == 1);
    CHECK(k.call(209, {th, info}) == 0xC0000024u);       // a timer is no event
    // events, semaphores, mutants
    CHECK(k.call(ORD_NtCreateEvent, {h, 0, 1, 1}) == 0);
    CHECK(k.call(209, {k.rd32(h), info}) == 0 && k.rd32(info) == 1 && k.rd32(info + 4) == 1);
    CHECK(k.call(ORD_NtCreateSemaphore, {h, 0, 2, 5}) == 0);
    CHECK(k.call(214, {k.rd32(h), info}) == 0 && k.rd32(info) == 2 && k.rd32(info + 4) == 5);
    CHECK(k.call(ORD_NtCreateMutant, {h, 0, 0}) == 0);
    CHECK(k.call(213, {k.rd32(h), info}) == 0 && k.rd32(info) == 1 && k.ram[info + 4] == 0);
    // I/O completion
    CHECK(k.call(191, {h, 0, 0, 0}) == 0 && k.pops == 4);
    const uint32_t ch = k.rd32(h);
    CHECK(k.call(227, {ch, 0x11, 0x22, 0, 512}) == 0 && k.pops == 5);
    CHECK(k.call(212, {ch, info}) == 0 && k.rd32(info) == 1);
    const uint32_t key = SCRATCH + 0x40, actx = SCRATCH + 0x44, iosb = SCRATCH + 0x48, zero = SCRATCH + 0x50;
    k.wr32(zero, 0); k.wr32(zero + 4, 0);
    CHECK(k.call(223, {ch, key, actx, iosb, zero}) == 0 && k.pops == 5);
    CHECK(k.rd32(key) == 0x11 && k.rd32(actx) == 0x22 && k.rd32(iosb + 4) == 512);
    CHECK(k.call(223, {ch, key, actx, iosb, zero}) == 0x102u);   // empty: timeout
    CHECK(k.heap.wait_objects.empty());
    // directory objects
    const uint32_t oa = SCRATCH + 0x100, name = SCRATCH + 0x110, nbuf = SCRATCH + 0x120;
    k.wrs(nbuf, "\\??");
    k.str(name, 3, 4, nbuf);
    k.wr32(oa, 0); k.wr32(oa + 4, name); k.wr32(oa + 8, 0);
    CHECK(k.call(201, {h, oa}) == 0 && k.rd32(h) != 0);
    CHECK(k.call(208, {k.rd32(h), info, 64, 1, prev, info + 60}) == 0x8000001Au && k.pops == 6);
    CHECK(k.call(ORD_NtClose, {k.rd32(h)}) == 0);
    CHECK(k.call(201, {h, oa}) == 0);                    // it stays
    k.wrs(nbuf, "\\xyz");
    k.str(name, 4, 5, nbuf);
    CHECK(k.call(201, {h, oa}) == 0xC0000034u);
    CHECK(k.call(188, {h, oa}) == 0 && k.call(201, {h, oa}) == 0);
}

static void test_alerts_and_threads() {
    printf("=== KeAlertThread, KeTestAlertThread, PsQueryStatistics ===\n");
    auto kp = std::make_unique<Kernel>();
    Kernel& k = *kp;
    const uint32_t kthread = 0x00060000u;
    k.wr32(FS_BASE + xboxkrnl::kpcr::CURRENT_THREAD, kthread);
    k.heap.thread_fs[0x300] = FS_BASE;
    CHECK(k.call(93, {kthread}) == 0 && k.call(93, {kthread}) == 1);
    CHECK(k.call(155, {0}) == 1 && k.call(155, {0}) == 0);
    // an alertable wait of an alerted thread returns STATUS_ALERTED
    k.call(93, {kthread});
    const uint32_t ev = SCRATCH;
    k.call(ORD_KeInitializeEvent, {ev, 0, 0});
    CHECK(k.call(ORD_KeWaitForSingleObject, {ev, 0, 0, 1, 0}) == 0x101u && k.pops == 5);
    // suspend counts
    CHECK(k.call(152, {kthread}) == 0 && k.heap.thread_suspend[0x300] == 1 && k.exec.ctx.halted);
    CHECK(k.call(140, {kthread}) == 1 && k.heap.thread_suspend[0x300] == 0);
    const uint32_t st = SCRATCH + 0x40;
    k.wr32(st, 12);
    CHECK(k.call(256, {st}) == 0 && k.rd32(st + 4) == 1);
    k.wr32(st, 8);
    CHECK(k.call(256, {st}) == 0xC000000Du);
}

static void test_share_access() {
    printf("=== IoSetShareAccess / IoCheckShareAccess / IoRemoveShareAccess ===\n");
    auto kp = std::make_unique<Kernel>();
    Kernel& k = *kp;
    const uint32_t fo1 = SCRATCH, fo2 = SCRATCH + 0x40, sa = SCRATCH + 0x80;
    k.call(80, {0x1 /*READ_DATA*/, 0x1 /*SHARE_READ*/, fo1, sa});
    CHECK(k.ram[sa] == 1 && k.ram[sa + 1] == 1 && k.ram[sa + 4] == 1 && (k.ram[fo1 + 2] & 0x12) == 0x12);
    CHECK(k.call(63, {0x2 /*WRITE_DATA*/, 0x3, fo2, sa, 1}) == 0xC0000043u);   // the reader shares no writes
    CHECK(k.call(63, {0x1, 0x1, fo2, sa, 1}) == 0 && k.ram[sa] == 2 && k.ram[sa + 1] == 2);
    k.call(78, {fo2, sa});
    CHECK(k.ram[sa] == 1 && k.ram[sa + 1] == 1);
}

static void test_crypto() {
    printf("=== XcModExp, XcPKEncPublic, XcPKGetKeyLen, XcUpdateCrypto ===\n");
    auto kp = std::make_unique<Kernel>();
    Kernel& k = *kp;
    const uint32_t a = SCRATCH, b = SCRATCH + 0x10, c = SCRATCH + 0x20, d = SCRATCH + 0x30;
    k.wr32(b, 4); k.wr32(c, 13); k.wr32(d, 497);
    CHECK(k.call(345, {a, b, c, d, 1}) == 1 && k.pops == 5 && k.rd32(a) == 445);
    // two limbs: (2^40 + 3)^65537 mod (2^61 - 1), checked against square-and-multiply
    const uint64_t m = (1ull << 61) - 1, base = (1ull << 40) + 3;
    // x*y mod m by shift-and-add (no __int128 on MSVC); x, y < m < 2^62, so sums don't overflow.
    auto mulmod = [&](uint64_t x, uint64_t y) {
        uint64_t r = 0;
        for (; y; y >>= 1, x = (x << 1) % m) if (y & 1) r = (r + x) % m;
        return r;
    };
    uint64_t want = 1, bb = base;
    for (uint32_t e = 65537; e; e >>= 1) { if (e & 1) want = mulmod(want, bb); bb = mulmod(bb, bb); }
    k.wr32(b, (uint32_t)base); k.wr32(b + 4, (uint32_t)(base >> 32));
    k.wr32(c, 65537); k.wr32(c + 4, 0);
    k.wr32(d, (uint32_t)m); k.wr32(d + 4, (uint32_t)(m >> 32));
    CHECK(k.call(345, {a, b, c, d, 2}) == 1 && ((uint64_t)k.rd32(a + 4) << 32 | k.rd32(a)) == want);
    // the same as a 64-bit "RSA1" public key
    const uint32_t key = SCRATCH + 0x100, in = SCRATCH + 0x200, out = SCRATCH + 0x300;
    k.wr32(key, 0x31415352u); k.wr32(key + 4, 16); k.wr32(key + 8, 64); k.wr32(key + 12, 7); k.wr32(key + 16, 65537);
    k.wr32(key + 20, (uint32_t)m); k.wr32(key + 24, (uint32_t)(m >> 32));
    k.wr32(in, (uint32_t)base); k.wr32(in + 4, (uint32_t)(base >> 32));
    CHECK(k.call(343, {key}) == 16 && k.pops == 1);    // the blob's length field, as a console (Xbox kernel test suite)
    CHECK(k.call(341, {key, in, out}) == 1 && ((uint64_t)k.rd32(out + 4) << 32 | k.rd32(out)) == want);
    // XcUpdateCrypto: the title's XcSHAInit replaces the kernel's; the ROM vector lists the kernel's
    const uint32_t nv = SCRATCH + 0x400, rv = SCRATCH + 0x500;
    k.wr32(nv, 0x00031000u);
    CHECK(k.call(351, {nv, rv}) == 0 && k.pops == 2 && k.rd32(rv + 4) == hle_stub_addr(336));
    k.call(ORD_XcSHAInit, {SCRATCH + 0x600});
    CHECK(k.exec.ctx.eip == 0x00031000u && k.pops == 0);
}

static void test_dos_errors() {
    printf("=== RtlNtStatusToDosError ===\n");
    auto kp = std::make_unique<Kernel>();
    Kernel& k = *kp;
    CHECK(k.call(301, {0}) == 0 && k.pops == 1);
    CHECK(k.call(301, {0x80000006u}) == 18);    // NO_MORE_FILES -> ERROR_NO_MORE_FILES
    CHECK(k.call(301, {0xC0000011u}) == 38);    // END_OF_FILE -> ERROR_HANDLE_EOF
    CHECK(k.call(301, {0xC000007Fu}) == 112);   // DISK_FULL
    CHECK(k.call(301, {0xC0000103u}) == 267);   // NOT_A_DIRECTORY -> ERROR_DIRECTORY
    CHECK(k.call(301, {0x00000103u}) == 997);   // PENDING -> ERROR_IO_PENDING
    CHECK(k.call(301, {0x80070057u}) == 0x57);  // 0x8007xxxx: the low word (retail kernel)
    CHECK(k.call(301, {0xC0070057u}) == 317);   // 0xC007xxxx: no entry (retail kernel)
    CHECK(k.call(301, {0xE0001234u}) == 0xE0001234u);   // customer code: itself
    CHECK(k.call(301, {0xC0001234u}) == 317);   // unknown
}

// RtlUpcaseUnicodeChar / RtlDowncaseUnicodeChar over all 65536 code points:
// FNV-1a of the upcase then downcase result of each, little-endian, against
// the hash of the kernel test suite's tables (which pass on Complex 4627).
static void test_unicode_case() {
    printf("=== Unicode case ===\n");
    uint32_t h = 0x811C9DC5u;
    for (uint32_t c = 0; c <= 0xFFFF; ++c)
        for (const uint16_t v : {hle_upcase_wchar((uint16_t)c), hle_downcase_wchar((uint16_t)c)})
            for (const uint8_t b : {(uint8_t)v, (uint8_t)(v >> 8)}) h = (h ^ b) * 0x01000193u;
    CHECK(h == 0xF0B57200u);
    auto kp = std::make_unique<Kernel>();
    Kernel& k = *kp;
    CHECK(k.call(ORD_RtlUpcaseUnicodeChar, {0x0101}) == 0x0100 && k.pops == 1);
    CHECK(k.call(275, {0x10A0}) == 0x10D0 && k.pops == 1);   // Georgian, one way
    CHECK(k.call(ORD_RtlUpcaseUnicodeChar, {0x10D0}) == 0x10D0);
}

// XcHMAC with RFC 2202's 80-byte keys (cases 6 and 7): the retail kernel
// uses the key's first 64 bytes instead of hashing it.
static void test_hmac_long_key() {
    printf("=== XcHMAC, key over 64 bytes ===\n");
    auto kp = std::make_unique<Kernel>();
    Kernel& k = *kp;
    const uint32_t key = SCRATCH, data = SCRATCH + 0x100, digest = SCRATCH + 0x200;
    memset(k.ram.data() + key, 0xAA, 80);
    const struct { const char* data; uint8_t want[20]; } cases[] = {
        {"Test Using Larger Than Block-Size Key - Hash Key First",
         {0x07, 0x0a, 0x98, 0x99, 0x2c, 0x4c, 0x1a, 0x83, 0x47, 0x4c, 0xb7, 0x80, 0xfc, 0x56, 0x46, 0x08, 0xdf, 0x3c, 0xf5, 0x03}},
        {"Test Using Larger Than Block-Size Key and Larger Than One Block-Size Data",
         {0xa6, 0xae, 0xd3, 0xe7, 0x39, 0x96, 0xc8, 0xbe, 0x5f, 0xc7, 0xba, 0x12, 0x60, 0xfd, 0x81, 0x17, 0x26, 0x63, 0xec, 0x65}},
    };
    for (const auto& c : cases) {
        k.wrs(data, c.data);
        k.call(ORD_XcHMAC, {key, 80, data, (uint32_t)strlen(c.data), 0, 0, digest});
        CHECK(k.pops == 7 && memcmp(k.ram.data() + digest, c.want, 20) == 0);
    }
}

// HalReadWritePCISpace (46): slot = device | function << 5, any offset and
// length, through the PCI ports like on a console.
static void test_pci_space() {
    auto kp = std::make_unique<Kernel>();
    Kernel& k = *kp;
    auto pci = std::make_unique<systems::xbox::PciState>();
    pci->init_xbox_devices();
    k.exec.register_io_range(0xCF8, 4, systems::xbox::pci_io_read_cf8, systems::xbox::pci_io_write_cf8, pci.get());
    k.exec.register_io_range(0xCFC, 4, systems::xbox::pci_io_read_cfc, systems::xbox::pci_io_write_cfc, pci.get());
    const uint32_t b = SCRATCH;
    k.wr32(b, 0);
    k.call(46, {0, 1 | (1 << 5), 2, b, 2, 0});               // SMBus 0:1.1 device ID
    CHECK(k.rd16(b) == 0x01B4 && k.pops == 6);
    k.call(46, {0, 1 | (1 << 5), 0x14, b, 4, 0});            // its BAR1
    CHECK(k.rd32(b) == 0xC001);
    k.call(46, {1, 0, 0x0A, b, 2, 0});                       // NV2A class 0300
    CHECK(k.rd16(b) == 0x0300);
    k.call(46, {0, 2, 0x3B, b, 3, 0});                       // unaligned, across dwords:
    CHECK(k.ram[b] == 0 && k.ram[b + 1] == 1 && k.ram[b + 2] == 1);    // USB0: 0x3B, IRQ line, pin
    k.wr32(b, 0xFFFFFFFFu);
    k.call(46, {0, 9, 0x20, b, 4, 1});                       // IDE BAR4 sizing
    k.call(46, {0, 9, 0x20, b, 4, 0});
    CHECK(k.rd32(b) == 0xFFF1);
    k.wr16(b, 0);
    k.call(46, {0, 31, 0, b, 2, 0});                         // no device
    CHECK(k.rd16(b) == 0xFFFF);
}

int main() {
    test_pci_space();
    test_dos_errors();
    test_unicode_case();
    test_hmac_long_key();
    test_table();
    test_strings();
    test_integers();
    test_lists();
    test_format();
    test_queues();
    test_timers_and_completion();
    test_alerts_and_threads();
    test_share_access();
    test_crypto();
    if (g_failures) { printf("%d failure(s)\n", g_failures); return 1; }
    printf("all passed\n");
    return 0;
}
