// The GDB remote stub (tools/gdb_stub.hpp).
//   - The packet layer: checksums, framing, escapes, hex, the reader's
//     events (packets, bad checksums, acks, Ctrl-C), the x87 tag word.
//   - A session over TCP on localhost: a client thread speaks the remote
//     protocol to a guest loop on the Executor: the target description,
//     a breakpoint, registers, a single step, memory, a register write,
//     the breakpoint again, continue to the end (W00); Ctrl-C and k.
//   - A refused attach (the online-play gate) gets E01.
//   - Interrupts: a step holds them (the instruction runs, not the ISR);
//     a continue from a breakpoint with one pending stops when the ISR
//     reaches the breakpoint (the bypass is not left for it).
//   - A step whose code fetch page-faults stops at the fault handler.
//   - MXCSR: reserved bits refused; an oversized packet gets E01.
//   - A step that reaches a bad jump stops there (the run ends).
//   - Two threads switched between runs, with an ISR run on the current
//     thread before each: a step or a continue off a breakpoint resumed at
//     the end of a run waits for the stopped thread's own run; another
//     thread reaching the breakpoint meanwhile stops there.
// `test_gdb_stub --serve PORT` runs the guest loop under the stub and
// waits for a client (tools/gdb/rsp_check.py, or gdb itself).
#include "../tools/gdb_stub.hpp"
#include "test_executor.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <atomic>
#include <thread>

namespace {

int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("  %-66s %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) ++g_failures;
}

void test_packets() {
    std::printf("packet layer\n");
    using namespace gdb_rsp;
    check(frame("OK") == "$OK#9a", "frame(\"OK\") = $OK#9a");
    check(frame("") == "$#00", "the empty reply: $#00");
    check(escape("a#b$c}d*") == "a}\x03" "b}\x04" "c}]d}\x0a", "escape: # $ } * as } and the byte ^ 0x20");
    std::string hex;
    const uint8_t bytes[] = {0x00, 0x7F, 0xA5, 0xFF};
    put_hex(hex, bytes, 4);
    uint8_t back[4] = {};
    check(hex == "007fa5ff" && get_hex(hex.data(), hex.size(), back) && std::memcmp(back, bytes, 4) == 0,
          "hex both ways");
    check(!get_hex("0g", 2, back) && !get_hex("123", 3, back), "bad digits and odd lengths refused");
    size_t pos = 1;
    const std::string m = "m1a2B,10";
    check(get_num(m, pos) == 0x1A2B && m[pos] == ',', "a hex number up to the comma");

    Reader r;
    int packets = 0, bad = 0, acks = 0, naks = 0, intr = 0;
    for (char c : std::string("+$qSupported:xmlRegisters=i386#c1-\x03$g#67$g#00")) {
        switch (r.feed(c)) {
        case Reader::PACKET: ++packets; break;
        case Reader::BAD_PACKET: ++bad; break;
        case Reader::ACK: ++acks; break;
        case Reader::NAK: ++naks; break;
        case Reader::INTERRUPT: ++intr; break;
        default: break;
        }
    }
    check(packets == 2 && bad == 1 && acks == 1 && naks == 1 && intr == 1,
          "reader: 2 packets, 1 bad checksum, +, -, Ctrl-C");
    Reader big;
    int big_bad = 0, big_ok = 0;
    const std::string huge = "$" + std::string(MAX_PACKET + 10, '0') + "#00" + frame("g");
    for (char c : huge) {
        const Reader::Event e = big.feed(c);
        big_bad += e == Reader::TOO_LONG;
        big_ok += e == Reader::PACKET && big.packet == "g";
    }
    check(big_bad == 1 && big_ok == 1, "reader: a packet past PacketSize refused, the next one read");

    // x87 tags: TOP 7, ST0 (physical 7) 1.0 valid, ST1 (physical 0) zero, the rest empty.
    alignas(16) uint8_t fx[512] = {};
    fx[3] = 7 << 3;                           // FSW.TOP = 7
    fx[4] = 0x81;                             // physical 0 and 7 in use
    const uint8_t one[10] = {0, 0, 0, 0, 0, 0, 0, 0x80, 0xFF, 0x3F};
    std::memcpy(fx + 32, one, 10);            // ST0 = 1.0
    check(full_ftag(fx) == 0x3FFD, "full tag word from the abridged byte: 0x3FFD");
}

// ---------------------------------------------------------------------------
// A guest loop: EAX counts from 2 to 100, EBX sums, then HLT.
constexpr uint32_t CODE = 0x1000, BREAK_AT = 0x1006, AFTER_BREAK = 0x1008, DATA = 0x3000;
const uint8_t kCode[] = {
    0xB8, 0x01, 0x00, 0x00, 0x00,   // 1000 mov eax, 1
    0x40,                           // 1005 inc eax
    0x01, 0xC3,                     // 1006 add ebx, eax
    0x3D, 0x64, 0x00, 0x00, 0x00,   // 1008 cmp eax, 100
    0x75, 0xF6,                     // 100D jne 1005
    0xF4,                           // 100F hlt
};

struct Guest {
    std::unique_ptr<Executor> exec = make_test_executor();
    bool ok = false;
    Guest() {
        if (!exec->init()) return;
        exec->load_guest(CODE, kCode, sizeof kCode);
        exec->ctx.gp[GP_ESP] = 0x80000;
        exec->ctx.eip = CODE;
        exec->ctx.virtual_if = false;   // HLT ends the run
        ok = true;
    }
    // As a tool runs it: slices, the stub polled between them.
    void run(GdbStub& stub) {
        stub.wait_for_client();
        while (!stub.killed()) {
            stub.poll();
            exec->run(exec->ctx.eip, 1000);
            if (exec->ctx.halted) { stub.exited(0); break; }
        }
    }
};

// A minimal client: one packet out, one reply back (acks on).
struct Client {
#ifdef _WIN32
    SOCKET s = INVALID_SOCKET;
#else
    int s = -1;
#endif
    bool connect(uint16_t port) {
        s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = htons(port);
        return ::connect(s, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
    }
    ~Client() {
#ifdef _WIN32
        closesocket(s);
#else
        ::close(s);
#endif
    }
#ifdef MSG_NOSIGNAL
    static constexpr int SEND_FLAGS = MSG_NOSIGNAL;   // a stub gone: a failed check, not SIGPIPE
#else
    static constexpr int SEND_FLAGS = 0;
#endif
    void send_raw(const std::string& d) { ::send(s, d.data(), int(d.size()), SEND_FLAGS); }
    // The next packet's payload (acks skipped, each packet acked); "<eof>" at the end.
    std::string reply() {
        gdb_rsp::Reader r;
        char c;
        while (::recv(s, &c, 1, 0) == 1)
            if (r.feed(c) == gdb_rsp::Reader::PACKET) { send_raw("+"); return r.packet; }
        return "<eof>";
    }
    std::string ask(const std::string& p) { send_raw(gdb_rsp::frame(p)); return reply(); }
};

uint32_t reg32(const std::string& g, int n) {   // register n (< 16) of a 'g' reply
    uint8_t b[4] = {};
    gdb_rsp::get_hex(g.data() + 8 * n, 8, b);
    uint32_t v;
    std::memcpy(&v, b, 4);
    return v;
}

void test_session() {
    std::printf("a session over TCP\n");
    Guest g;
    check(g.ok, "executor up");
    if (!g.ok) return;
    GdbStub stub;
    std::string err;
    check(stub.listen(0, &err), ("listen on a free port " + err).c_str());
    stub.attach(*g.exec);
    // monitor CMD (qRcmd): the command in, its output back; none: OK.
    stub.monitor = [](void*, const std::string& cmd) { return cmd == "quiet" ? std::string() : "echo: " + cmd + "\n"; };
    auto hex = [](const std::string& s) { std::string h; gdb_rsp::put_hex(h, s.data(), s.size()); return h; };
    std::string too_long, supported, xml, stop1, regs1, stop2, pc2, mem, write_ok, stop3, regs3, end, bad_reg, mxcsr_bad, mxcsr_ok;
    std::string mon, mon_quiet, mon_bad;
    std::thread client([&] {
        Client c;
        if (!c.connect(stub.port())) return;
        supported = c.ask("qSupported:multiprocess+;swbreak+;xmlRegisters=i386");
        mon = c.ask("qRcmd," + hex("snapshots"));
        mon_quiet = c.ask("qRcmd," + hex("quiet"));
        mon_bad = c.ask("qRcmd,7");
        char at[40];
        for (std::string part; std::snprintf(at, sizeof at, "%zx,200", xml.size()),
             (part = c.ask(std::string("qXfer:features:read:target.xml:") + at)).size() && (part[0] == 'm' || part[0] == 'l');) {
            xml += part.substr(1);
            if (part[0] == 'l') break;
        }
        too_long = c.ask(std::string(gdb_rsp::MAX_PACKET + 16, 'm'));
        c.ask("Z0,1006,1");
        stop1 = c.ask("c");
        regs1 = c.ask("g");
        stop2 = c.ask("s");
        pc2 = c.ask("p8");
        mem = c.ask("m1005,3");
        write_ok = c.ask("P3=00010000");   // EBX = 0x100
        bad_reg = c.ask("P0a=ffff0000");   // CS: read only
        mxcsr_bad = c.ask("P28=00000100");   // MXCSR 0x10000: a reserved bit
        mxcsr_ok = c.ask("P28=a01f0000");    // MXCSR 0x1FA0
        stop3 = c.ask("c");
        regs3 = c.ask("g");
        c.ask("z0,1006,1");
        end = c.ask("c");
    });
    g.run(stub);
    client.join();
    check(supported.find("qXfer:features:read+") != std::string::npos && supported.find("swbreak+") != std::string::npos,
          "qSupported: target description, swbreak");
    check(mon == hex("echo: snapshots\n") && mon_quiet == "OK" && mon_bad == "E01",
          "qRcmd: the monitor's output in hex, OK for none, E01 for bad hex");
    check(xml.find("org.gnu.gdb.i386.core") != std::string::npos && xml.find("</target>") != std::string::npos,
          "target.xml read whole in parts (i386 core + sse)");
    check(too_long == "E01", "a packet past PacketSize: E01");
    check(stop1 == "T05thread:1;swbreak:;", "breakpoint: T05 swbreak");
    check(regs1.size() == 308 * 2 && reg32(regs1, 8) == BREAK_AT && reg32(regs1, 0) == 2,
          "g: 308 bytes, EIP at the breakpoint, EAX 2");
    check(stop2 == "T05thread:1;", "s: T05");
    check(pc2 == "08100000", "p8: EIP one instruction on (0x1008)");
    check(mem == "4001c3", "m1005,3: the code bytes");
    check(write_ok == "OK" && bad_reg == "E01", "P: EBX written; a segment change refused");
    check(mxcsr_bad == "E01" && mxcsr_ok == "OK", "P: MXCSR with a reserved bit refused, a valid one written");
    check(stop3 == "T05thread:1;swbreak:;" && reg32(regs3, 8) == BREAK_AT && reg32(regs3, 0) == 3 &&
          reg32(regs3, 3) == 0x100, "c: the breakpoint again, EAX 3, EBX as written (before its ADD)");
    check(end == "W00", "continue to the HLT: W00");
    check(g.exec->ctx.gp[GP_EAX] == 100 && g.exec->hooks_.empty(), "the guest ran to its end, no hooks left");
    (void)AFTER_BREAK; (void)DATA;
}

// Ctrl-C while the guest runs (a JMP $ loop): SIGINT between slices, then k.
void test_interrupt() {
    std::printf("interrupt\n");
    Guest g;
    const uint8_t spin[] = {0xEB, 0xFE};   // jmp $
    g.exec->load_guest(CODE, spin, sizeof spin);
    GdbStub stub;
    check(stub.listen(0), "listen");
    stub.attach(*g.exec);
    std::string stop;
    std::thread client([&] {
        Client c;
        if (!c.connect(stub.port())) return;
        c.send_raw(gdb_rsp::frame("c"));
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        c.send_raw("\x03");
        stop = c.reply();
        c.send_raw(gdb_rsp::frame("k"));
    });
    g.run(stub);
    client.join();
    check(stop == "T02thread:1;" && g.exec->ctx.eip == CODE, "Ctrl-C: T02 at the loop");
    check(stub.killed() && !stub.connected(), "k ends the session");
}

// ---------------------------------------------------------------------------
// Interrupts.  The main loop calls F; the ISR (vector 0x20, an interrupt
// gate) marks ECX and calls F too.  The host raises the interrupt while the
// guest is stopped.
constexpr uint32_t F = 0x1100, ISR = 0x1800, IDT = 0x2000, STACK = 0x80000;
const uint8_t kMain[] = {0xE8, 0xFB, 0x00, 0x00, 0x00,   // 1000 call F
                         0xEB, 0xF9};                    // 1005 jmp 1000
const uint8_t kF[] = {0x43, 0xC3};                       // 1100 inc ebx; ret
const uint8_t kIsr[] = {0xB9, 0x77, 0x00, 0x00, 0x00,    // 1800 mov ecx, 0x77
                        0xE8, 0xF6, 0xF8, 0xFF, 0xFF,    // 1805 call F
                        0xCF};                           // 180A iretd
std::atomic<bool> g_irq{false};

void set_gate(Executor& e, unsigned vector, uint32_t handler) {
    uint8_t d[8] = {uint8_t(handler), uint8_t(handler >> 8), uint8_t(e.ctx.cs_sel), uint8_t(e.ctx.cs_sel >> 8),
                    0, 0x8E, uint8_t(handler >> 16), uint8_t(handler >> 24)};
    e.load_guest(IDT + 8 * vector, d, 8);
}

void irq_guest(Guest& g) {
    Executor& e = *g.exec;
    e.load_guest(CODE, kMain, sizeof kMain);
    e.load_guest(F, kF, sizeof kF);
    e.load_guest(ISR, kIsr, sizeof kIsr);
    set_gate(e, 0x20, ISR);
    set_gate(e, 14, ISR);
    e.ctx.idtr_base = IDT;
    e.ctx.idtr_limit = 0x7FF;
    e.ctx.gp[GP_ESP] = STACK;
    e.ctx.virtual_if = true;
    e.irq_check = [](void*) { return g_irq.load(); };
    e.irq_ack = [](void*) { g_irq = false; return uint8_t(0x20); };
}

void test_interrupts() {
    std::printf("interrupts while debugging\n");
    Guest g;
    check(g.ok, "executor up");
    if (!g.ok) return;
    irq_guest(g);
    GdbStub stub;
    check(stub.listen(0), "listen");
    stub.attach(*g.exec);
    std::string over, step;
    std::thread client([&] {
        Client c;
        if (!c.connect(stub.port())) return;
        c.ask("Z0,1100,1");
        c.ask("c");                          // at F, from the main loop
        g_irq = true;
        c.ask("c");                          // off the breakpoint, the interrupt pending
        over = c.ask("g");
        c.ask("z0,1100,1");
        c.ask("Z0,1005,1");
        c.ask("c");                          // the ISR returns; main at 1005
        c.ask("z0,1005,1");
        c.ask("Z0,1100,1");
        c.ask("c");                          // at F from main again
        g_irq = true;
        c.ask("s");                          // a step with the interrupt pending
        step = c.ask("g");
        c.send_raw(gdb_rsp::frame("k"));
    });
    g.run(stub);
    client.join();
    check(reg32(over, 8) == F && reg32(over, 4) == STACK - 20 && reg32(over, 1) == 0x77,
          "continue from a breakpoint: the ISR stops at it too (the bypass was this thread's)");
    check(reg32(step, 8) == F + 1 && reg32(step, 4) == STACK - 4,
          "step with an interrupt pending: the instruction ran, not the ISR");
    g_irq = false;
}

// A step whose code fetch page-faults stops at the fault handler.  Paging:
// one 4 MB page at 0 (PSE); the code jumps to 0x400000, which is not mapped.
void test_step_fault() {
    std::printf("a step that faults\n");
    Guest g;
    check(g.ok, "executor up");
    if (!g.ok) return;
    irq_guest(g);
    Executor& e = *g.exec;
    e.ctx.virtual_if = false;
    const uint8_t jmp[] = {0xE9, 0xFB, 0xEF, 0x3F, 0x00};   // 1000 jmp 0x400000
    e.load_guest(CODE, jmp, sizeof jmp);
    const uint32_t pde0 = 0x83;   // present, writable, 4 MB
    e.load_guest(0xF000, &pde0, 4);
    e.ctx.cr3 = 0xF000;
    e.ctx.cr4 |= 0x10;            // PSE
    e.ctx.cr0 |= 0x80000001u;     // PG, PE
    int stops = 0;
    uint32_t at[2] = {};
    struct U { int* n; uint32_t* at; } u{&stops, at};
    e.debug_user = &u;
    e.on_debug_stop = [](Executor& x, void* p) {
        auto& v = *static_cast<U*>(p);
        if (*v.n < 2) v.at[(*v.n)++] = x.ctx.eip;
        if (*v.n < 2) x.debug_step();
    };
    e.debug_step();
    e.run(CODE, 100);
    check(stops == 2 && at[0] == 0x400000 && at[1] == ISR && e.ctx.cr2 == 0x400000,
          "the jump, then the #PF handler's first instruction (not a run on)");
}

// A step that reaches a bad jump (HLE: EIP outside RAM) stops there.
void test_step_bad_jump() {
    std::printf("a step to a bad jump\n");
    Guest g;
    check(g.ok, "executor up");
    if (!g.ok) return;
    Executor& e = *g.exec;
    const uint8_t jmp[] = {0xE9, 0xFB, 0xEF, 0xFF, 0x0F};   // 1000 jmp 0x10000000
    e.load_guest(CODE, jmp, sizeof jmp);
    e.halt_sentinels = true;
    e.hle_handler = [](Executor&, uint32_t, void*) { return false; };
    int stops = 0;
    uint32_t at[2] = {};
    struct U { int* n; uint32_t* at; } u{&stops, at};
    e.debug_user = &u;
    e.on_debug_stop = [](Executor& x, void* p) {
        auto& v = *static_cast<U*>(p);
        if (*v.n < 2) v.at[(*v.n)++] = x.ctx.eip;
        if (*v.n < 2) x.debug_step();
    };
    e.debug_step();
    e.run(CODE, 100);
    check(stops == 2 && at[0] == 0x10000000u && at[1] == 0x10000000u && e.ctx.halted,
          "the jump, then a stop at the bad address as the run ends");
}

// ---------------------------------------------------------------------------
// Two threads, switched between runs as HLE does, each run preceded by an
// ISR run on the current thread (thread_id 0).  Thread T (EDI 7) loops
// calling S from 1000, thread U (EDI 8) from 1100; S is HLT; RET, and the
// HLT ends each run.  The ISR is HLT.
namespace threads {
constexpr uint32_t T_CODE = 0x1000, U_CODE = 0x1100, S = 0x1200, S_RET = 0x1201, ISR_CODE = 0x1800;
const uint8_t kT[] = {0xE8, 0xFB, 0x01, 0x00, 0x00, 0xEB, 0xF9};   // call S; jmp 1000
const uint8_t kU[] = {0xE8, 0xFB, 0x00, 0x00, 0x00, 0xEB, 0xF9};   // call S; jmp 1100
const uint8_t kS[] = {0xF4, 0xC3};                                 // hlt; ret
const uint8_t kIsr2[] = {0xF4};                                    // hlt
const uint8_t kApc[] = {0x42, 0xC3};                               // 1900 inc edx; ret
constexpr uint32_t APC_CODE = 0x1900;
bool g_in_isr = false;
std::atomic<bool> g_isr{true};            // an ISR run before each thread run
std::atomic<uint32_t> g_apc_fs{0};        // a kernel APC for this thread before its next run
std::atomic<bool> g_relaunch{false};      // boot another image (a relaunch)

struct Slot { uint32_t gp[8], eip, fs; };
constexpr uint32_t fs_of(uint32_t edi) { return edi == 7 ? 0x5000u : 0x6000u; }

void run(Guest& g, GdbStub& stub) {
    Executor& e = *g.exec;
    Slot slots[2] = {{{0, 0, 0, 0, 0x80000, 0, 0, 7}, T_CODE, fs_of(7)},
                     {{0, 0, 0, 0, 0x70000, 0, 0, 8}, U_CODE, fs_of(8)}};
    stub.wait_for_client();
    for (int slice = 0; slice < 400 && !stub.killed(); ++slice) {
        if (g_relaunch) {   // the new image: one thread spinning at 1000
            Guest next;
            const uint8_t spin[] = {0xEB, 0xFE};
            next.exec->load_guest(CODE, spin, sizeof spin);
            stub.attach(*next.exec);
            for (int i = 0; i < 400 && !stub.killed(); ++i) {
                stub.poll();
                next.exec->run(next.exec->ctx.eip, 200);
            }
            stub.attach(e);
            return;
        }
        Slot& t = slots[slice & 1];
        if (g_apc_fs == t.fs) {   // as run_step delivers one: push EIP, jump to the routine
            g_apc_fs = 0;
            t.gp[GP_ESP] -= 4;
            e.load_guest(t.gp[GP_ESP], &t.eip, 4);
            t.eip = APC_CODE;
        }
        std::memcpy(e.ctx.gp, t.gp, sizeof t.gp);
        e.ctx.fs_base = t.fs;
        stub.poll();
        if (g_isr) {
            g_in_isr = true;   // the ISR, on this thread's stack
            e.ctx.halted = false;
            e.run(ISR_CODE, 50);
            g_in_isr = false;
        }
        e.ctx.halted = false;
        e.run(t.eip, 200);
        e.stop_at_eip = ~0u;   // (a client's, for one run)
        std::memcpy(t.gp, e.ctx.gp, sizeof t.gp);
        t.eip = e.ctx.eip;
    }
}
}  // namespace threads

void test_threads() {
    std::printf("threads switched between runs\n");
    using namespace threads;
    Guest g;
    check(g.ok, "executor up");
    if (!g.ok) return;
    Executor& e = *g.exec;
    e.load_guest(T_CODE, kT, sizeof kT);
    e.load_guest(U_CODE, kU, sizeof kU);
    e.load_guest(S, kS, sizeof kS);
    e.load_guest(ISR_CODE, kIsr2, sizeof kIsr2);
    e.ctx.virtual_if = false;
    GdbStub stub;
    check(stub.listen(0), "listen");
    stub.thread_id = [](void* u) { return g_in_isr ? 0u : static_cast<Executor*>(u)->ctx.fs_base; };
    stub.thread_user = &e;
    stub.attach(e);
    std::string a, b, c2, d, f, h;
    std::thread client([&] {
        Client c;
        if (!c.connect(stub.port())) return;
        c.ask("Z0,1200,1");
        c.ask("c");
        a = c.ask("g");                  // at S's HLT, in some thread X
        c.ask("Z0,1201,1");
        c.ask("s");                      // the HLT ends the run: a stop at its end
        b = c.ask("g");                  // X at S's RET (a breakpoint)
        c.ask("z0,1200,1");
        c.ask("c");                      // off the breakpoint, in X's run only
        c2 = c.ask("g");                 // the other thread reaches S's RET first
        c.ask("z0,1201,1");
        c.ask("Z0,1200,1");
        c.ask("c");
        d = c.ask("g");                  // at S's HLT again
        c.ask("s");                      // a stop at the run's end, at S's RET
        f = c.ask("g");
        c.ask("z0,1200,1");
        c.ask("s");                      // the RET, in that thread's own run (not an ISR's)
        h = c.ask("g");
        c.send_raw(gdb_rsp::frame("k"));
    });
    run(g, stub);
    client.join();
    auto ret_of = [](uint32_t edi) { return edi == 7 ? T_CODE + 5 : U_CODE + 5; };
    const uint32_t x = reg32(a, 7);
    check(reg32(a, 8) == S && (x == 7 || x == 8), "a breakpoint hit in a thread");
    check(reg32(b, 8) == S_RET && reg32(b, 7) == x, "a step that ends the run stops at its end, same thread");
    check(reg32(c2, 8) == S_RET && reg32(c2, 7) == 15 - x,
          "continue off it: the other thread stops at the breakpoint (the bypass was the first's)");
    const uint32_t y = reg32(d, 7);
    check(reg32(f, 8) == S_RET && reg32(f, 7) == y, "a step at a run's end, same thread");
    check(reg32(h, 8) == ret_of(y) && reg32(h, 7) == y,
          "the next step runs in that thread's own run: its RET, not the ISR's HLT");
    check(e.hook_bypass_ == ~0u, "no bypass left after the session");
}

// Threads with S = INC EBP; HLT; RET (EBP counts each thread's calls).
bool setup_s2(Executor& e, GdbStub& stub) {
    using namespace threads;
    const uint8_t s2[] = {0x45, 0xF4, 0xC3};   // 1200 inc ebp; 1201 hlt; 1202 ret
    e.load_guest(T_CODE, kT, sizeof kT);
    e.load_guest(U_CODE, kU, sizeof kU);
    e.load_guest(S, s2, sizeof s2);
    e.load_guest(ISR_CODE, kIsr2, sizeof kIsr2);
    e.load_guest(APC_CODE, kApc, sizeof kApc);
    e.ctx.virtual_if = false;
    if (!stub.listen(0)) { check(false, "listen"); return false; }
    stub.thread_id = [](void* u) { return g_in_isr ? 0u : static_cast<Executor*>(u)->ctx.fs_base; };
    stub.thread_user = &e;
    stub.attach(e);
    return true;
}

// A stop at S's RET at the end of a run (a step of the HLT), then
// continue: the thread runs the RET when it next stands there, even after
// another thread stopped there first (`other`) or an APC ran first (`apc`).
void continue_off_at_run_end(bool apc, const char* what_other, const char* what_self) {
    using namespace threads;
    Guest g;
    if (!g.ok) { check(false, "executor up"); return; }
    Executor& e = *g.exec;
    GdbStub stub;
    if (!setup_s2(e, stub)) return;
    uint32_t a = 0, a_ebp = 0, at_a = 0, ebp_a = 0, edx_a = 0;
    bool other_stopped = false;
    std::thread client([&] {
        Client c;
        if (!c.connect(stub.port())) return;
        c.ask("Z0,1201,1");
        c.ask("c");
        c.ask("Z0,1202,1");
        c.ask("s");                              // the HLT: a stop at the run's end, at S's RET
        std::string r = c.ask("g");
        a = reg32(r, 7);
        a_ebp = reg32(r, 5);
        c.ask("z0,1201,1");
        if (apc) g_apc_fs = fs_of(a);
        for (int i = 0; i < 8; ++i) {
            c.ask("c");
            r = c.ask("g");
            if (reg32(r, 7) != a) { other_stopped = true; continue; }
            at_a = reg32(r, 8), ebp_a = reg32(r, 5), edx_a = reg32(r, 2);
            break;
        }
        c.send_raw(gdb_rsp::frame("k"));
    });
    threads::run(g, stub);
    client.join();
    if (!apc) check(other_stopped, what_other);
    check(at_a == S + 2 && ebp_a == a_ebp + 1 && (!apc || edx_a == 1), what_self);
    g_apc_fs = 0;
}

void test_continue_off() {
    std::printf("continue off a breakpoint at the end of a run\n");
    continue_off_at_run_end(false, "the other thread stops at the breakpoint first",
                            "then the first runs the RET: its next stop is one call later");
    continue_off_at_run_end(true, "", "an APC before its run: it returns to the RET and runs it");
}

// Thread X's continue off S's RET is pending (armed, but its run ended at
// an exit address first) when thread Y stops there in its own run; gdb
// steps Y off it the usual way (remove it, step, put it back, go on).
// X's continue survives that step: X's next stop is one call later.
// `isr`: an ISR run comes before Y's (it finds X's armed continue first);
// without, Y's run starts at the breakpoint with it still armed.
void step_over_other(bool isr) {
    using namespace threads;
    Guest g;
    if (!g.ok) { check(false, "executor up"); return; }
    Executor& e = *g.exec;
    GdbStub stub;
    if (!setup_s2(e, stub)) return;
    uint32_t x = 0, x_ebp = 0, y = 0, y_ret = 0, ebp_x = 0;
    std::thread client([&] {
        Client c;
        if (!c.connect(stub.port())) return;
        c.ask("Z0,1201,1");
        c.ask("c");                              // X at the HLT
        c.ask("z0,1201,1");
        c.ask("Z0,1800,1");
        c.ask("c");                              // the ISR before Y's run
        c.ask("c");                              // the ISR before X's run: Y halted at the RET
        c.ask("z0,1800,1");
        c.ask("Z0,1202,1");
        c.ask("c");                              // X at the RET
        std::string r = c.ask("g");
        x = reg32(r, 7), x_ebp = reg32(r, 5);
        e.stop_at_eip = S + 2;                   // X's run ends before the RET runs
        g_isr = isr;
        c.ask("c");                              // Y stops at the RET
        y = reg32(c.ask("g"), 7);
        c.ask("z0,1202,1");
        c.ask("s");
        y_ret = reg32(c.ask("g"), 8);
        c.ask("Z0,1202,1");
        for (int i = 0; i < 8; ++i) {
            c.ask("c");
            r = c.ask("g");
            if (reg32(r, 7) == x) { ebp_x = reg32(r, 5); break; }
        }
        c.send_raw(gdb_rsp::frame("k"));
    });
    threads::run(g, stub);
    client.join();
    g_isr = true;
    check(y == 15 - x && y_ret == (y == 7 ? T_CODE : U_CODE) + 5, "Y stepped off the RET");
    check(ebp_x == x_ebp + 1, "X's continue kept: its next stop is one call later");
}

void test_step_over_other() {
    std::printf("another thread's step off the same breakpoint\n");
    step_over_other(true);
    step_over_other(false);
}

// One thread looping over INC EBX; INC EAX (a breakpoint); JMP.  A step,
// then a continue, from the breakpoint, each in a run that ends at an exit
// address there before the instruction runs; the thread's next run starts
// at the breakpoint.  The step is answered after the INC EAX; the continue
// runs it once (the next stop is one loop later).
void test_rearm_next_run() {
    std::printf("a step and a continue armed over the end of a run, same thread\n");
    Guest g;
    if (!g.ok) { check(false, "executor up"); return; }
    Executor& e = *g.exec;
    const uint8_t loop[] = {0x43, 0x40, 0xEB, 0xFC};   // 1000 inc ebx; 1001 inc eax; 1002 jmp 1000
    e.load_guest(CODE, loop, sizeof loop);
    GdbStub stub;
    if (!stub.listen(0)) { check(false, "listen"); return; }
    stub.attach(e);
    std::string stop, a, b, c2;
    std::thread client([&] {
        Client c;
        if (!c.connect(stub.port())) return;
#ifdef _WIN32
        const DWORD wait_ms = 5000;
#else
        const timeval wait_ms{5, 0};
#endif
        ::setsockopt(c.s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&wait_ms), sizeof wait_ms);
        c.ask("Z0,1001,1");
        c.ask("c");
        a = c.ask("g");                          // at the INC EAX
        e.stop_at_eip = CODE + 1;
        stop = c.ask("s");
        b = c.ask("g");
        c.ask("c");                              // at the INC EAX again
        e.stop_at_eip = CODE + 1;
        c.ask("c");
        c2 = c.ask("g");
        c.send_raw(gdb_rsp::frame("k"));
    });
    stub.wait_for_client();
    for (int i = 0; i < 400 && !stub.killed(); ++i) {
        stub.poll();
        e.run(e.ctx.eip, 50);
        e.stop_at_eip = ~0u;
    }
    client.join();
    check(stop == "T05thread:1;" && reg32(b, 8) == CODE + 2 && reg32(b, 0) == reg32(a, 0) + 1,
          "the step is answered in the next run, after the INC EAX");
    check(reg32(c2, 8) == CODE + 1 && reg32(c2, 3) == reg32(a, 3) + 2,
          "the continue runs it once: the next stop is one loop later");
}

// A step armed in Y's run that ends before its instruction runs (an exit
// address, as HLE's callbacks use) while X's continue off S's RET is
// pending; X's run comes next and starts at that RET.  The step waits
// for Y's run and is answered there.
void test_step_across_runs() {
    std::printf("a step armed over the end of a run\n");
    using namespace threads;
    Guest g;
    if (!g.ok) { check(false, "executor up"); return; }
    Executor& e = *g.exec;
    GdbStub stub;
    if (!setup_s2(e, stub)) return;
    g_isr = false;   // the next run starts at X's breakpoint
    uint32_t x = 0, y = 0;
    std::string stop, regs;
    std::thread client([&] {
        Client c;
        if (!c.connect(stub.port())) return;
#ifdef _WIN32
        const DWORD wait_ms = 5000;
#else
        const timeval wait_ms{5, 0};
#endif
        ::setsockopt(c.s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&wait_ms), sizeof wait_ms);
        c.ask("Z0,1201,1");
        c.ask("c");
        c.ask("Z0,1202,1");
        c.ask("s");                              // X at S's RET, at its run's end
        x = reg32(c.ask("g"), 7);
        c.ask("c");                              // Y stops at the HLT
        y = reg32(c.ask("g"), 7);
        c.ask("z0,1201,1");
        e.stop_at_eip = S + 1;                   // Y's run ends with the step armed
        stop = c.ask("s");
        regs = c.ask("g");
        c.send_raw(gdb_rsp::frame("k"));
    });
    threads::run(g, stub);
    client.join();
    g_isr = true;
    check(y == 15 - x, "Y stopped at the HLT");
    check(stop == "T05thread:1;" && reg32(regs, 8) == S + 2 && reg32(regs, 7) == y,
          "the step is answered in Y's next run: at the RET");
}

// A step waiting for its thread when the image relaunches (a new
// Executor): it stops at the new image's first instruction.
void test_relaunch_step() {
    std::printf("a step waiting over a relaunch\n");
    using namespace threads;
    Guest g;
    if (!g.ok) { check(false, "executor up"); return; }
    Executor& e = *g.exec;
    e.load_guest(T_CODE, kT, sizeof kT);
    e.load_guest(U_CODE, kU, sizeof kU);
    e.load_guest(S, kS, sizeof kS);
    e.load_guest(ISR_CODE, kIsr2, sizeof kIsr2);
    e.ctx.virtual_if = false;
    GdbStub stub;
    if (!stub.listen(0)) { check(false, "listen"); return; }
    stub.thread_id = [](void* u) { return g_in_isr ? 0u : static_cast<Executor*>(u)->ctx.fs_base; };
    stub.thread_user = &e;
    stub.attach(e);
    std::string stop, regs;
    std::thread client([&] {
        Client c;
        if (!c.connect(stub.port())) return;
#ifdef _WIN32
        const DWORD wait_ms = 5000;
#else
        const timeval wait_ms{5, 0};
#endif
        ::setsockopt(c.s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&wait_ms), sizeof wait_ms);
        c.ask("Z0,1200,1");
        c.ask("c");
        c.ask("z0,1200,1");
        c.ask("s");                  // the HLT: a stop at the run's end
        g_relaunch = true;
        stop = c.ask("s");           // waits for this thread, which the relaunch ends
        regs = c.ask("g");
        c.send_raw(gdb_rsp::frame("k"));
    });
    threads::run(g, stub);
    client.join();
    g_relaunch = false;
    check(stop == "T05thread:1;" && reg32(regs, 8) == CODE, "a stop at the new image's first instruction");
}

// A step (`step`) or a continue from S's HLT (a breakpoint) in thread A's
// run that ends at an exit address before the instruction runs; A's next
// run delivers a kernel APC first (INC EDX; RET).  The APC runs on its
// own, and the step or continue happens when A is back at the HLT.
void apc_after_dropped(bool step) {
    using namespace threads;
    Guest g;
    if (!g.ok) { check(false, "executor up"); return; }
    Executor& e = *g.exec;
    GdbStub stub;
    if (!setup_s2(e, stub)) return;
    uint32_t a = 0, a_ebp = 0, a_edx = 0, at = 0, ebp = 0, edx = 0;
    std::string stop;
    std::thread client([&] {
        Client c;
        if (!c.connect(stub.port())) return;
#ifdef _WIN32
        const DWORD wait_ms = 5000;
#else
        const timeval wait_ms{5, 0};
#endif
        ::setsockopt(c.s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&wait_ms), sizeof wait_ms);
        c.ask("Z0,1201,1");
        c.ask("c");                              // A at the HLT
        std::string r = c.ask("g");
        a = reg32(r, 7), a_ebp = reg32(r, 5), a_edx = reg32(r, 2);
        e.stop_at_eip = S + 1;                   // A's run ends with the step armed
        g_apc_fs = fs_of(a);
        if (step) {
            c.ask("z0,1201,1");                  // (the other thread passes)
            stop = c.ask("s");
            r = c.ask("g");
        } else {
            for (int i = 0; i < 8; ++i) {        // the other thread stops there too
                c.ask("c");
                r = c.ask("g");
                if (reg32(r, 7) == a) break;
            }
        }
        at = reg32(r, 8), ebp = reg32(r, 5), edx = reg32(r, 2);
        c.send_raw(gdb_rsp::frame("k"));
    });
    threads::run(g, stub);
    client.join();
    g_apc_fs = 0;
    if (step)
        check(stop == "T05thread:1;" && at == S + 2 && edx == a_edx + 1,
              "the step: the APC runs, then the HLT, answered at the RET");
    else
        check(at == S + 1 && ebp == a_ebp + 1 && edx == a_edx + 1,
              "the continue: the APC runs, then the HLT once; the next stop is one call later");
}

void test_apc_after_dropped() {
    std::printf("a kernel APC before a dropped step or continue\n");
    apc_after_dropped(true);
    apc_after_dropped(false);
}

// A stop between slices while no instruction runs (HLE loading the launch
// XBE) with the thread's context in its slot (HLE runs restore it): the
// debugger sees the slot's registers, and a register written there is
// what the thread runs with.
void test_slice_stop_slot() {
    std::printf("a stop between slices: the thread's saved context\n");
    Guest g;
    if (!g.ok) { check(false, "executor up"); return; }
    Executor& e = *g.exec;
    const uint8_t loop[] = {0x43, 0x40, 0xEB, 0xFC};   // 1000 inc ebx; 1001 inc eax; 1002 jmp 1000
    e.load_guest(CODE, loop, sizeof loop);
    static uint32_t slot[8];
    static uint32_t slot_eip;
    std::memcpy(slot, e.ctx.gp, sizeof slot);
    slot[0] = 0x11;
    slot_eip = CODE;
    e.ctx.gp[0] = 0xDEAD;                                // the Executor holds something else
    GdbStub stub;
    if (!stub.listen(0)) { check(false, "listen"); return; }
    stub.attach(e);
    stub.slice_user = &e;
    stub.on_slice_stop = [](void* u, bool leave) {
        Executor& ex = *static_cast<Executor*>(u);
        if (leave) { std::memcpy(slot, ex.ctx.gp, sizeof slot); slot_eip = ex.ctx.eip; }
        else { std::memcpy(ex.ctx.gp, slot, sizeof slot); ex.ctx.eip = slot_eip; }
    };
    std::string shown, ran;
    std::thread client([&] {
        Client c;
        if (!c.connect(stub.port())) return;
        c.ask("?");
        shown = c.ask("g");
        c.ask("P0=34120000");
        c.ask("Z0,1001,1");
        c.ask("c");
        ran = c.ask("g");
        c.send_raw(gdb_rsp::frame("k"));
    });
    stub.wait_for_client();
    for (int i = 0; i < 400 && !stub.killed(); ++i) {
        stub.poll();
        if (i < 5) continue;                             // booting: no instruction runs
        std::memcpy(e.ctx.gp, slot, sizeof slot);        // as a run restores the thread
        e.ctx.eip = slot_eip;
        e.run(e.ctx.eip, 50);
        std::memcpy(slot, e.ctx.gp, sizeof slot);
        slot_eip = e.ctx.eip;
    }
    client.join();
    check(reg32(shown, 0) == 0x11, "the stop shows the slot's EAX");
    check(reg32(ran, 8) == CODE + 1 && reg32(ran, 0) == 0x1234, "the thread runs with the EAX written there");
}

// Attached while the machine still boots (slices that run no
// instruction, as HLE's while the launch XBE loads): the stop is taken
// between slices, so the run loop waits and no step budget runs out.
void test_attach_while_booting() {
    std::printf("attach while no instruction runs\n");
    Guest g;
    if (!g.ok) { check(false, "executor up"); return; }
    GdbStub stub;
    if (!stub.listen(0)) { check(false, "listen"); return; }
    stub.attach(*g.exec);
    std::atomic<int> slices{0};
    std::string q, regs;
    int seen = -1;
    std::thread client([&] {
        Client c;
        if (!c.connect(stub.port())) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        q = c.ask("?");
        regs = c.ask("g");
        seen = slices.load();
        c.send_raw(gdb_rsp::frame("k"));
    });
    stub.wait_for_client();
    for (int i = 0; i < 2000 && !stub.killed(); ++i) {   // the step budget; booting, no instruction runs
        stub.poll();
        ++slices;
    }
    stub.exited(0);
    client.join();
    check(q.rfind("T05", 0) == 0 && reg32(regs, 8) == CODE && seen == 1,
          "the stop holds the run loop: 'g' answers after the budget's time, one slice in");
}

void test_refused() {
    std::printf("refused attach\n");
    GdbStub stub;
    stub.allow = [](std::string* why) { *why = "online play"; return false; };
    check(stub.listen(0), "listen");
    std::string reply;
    std::thread client([&] { Client c; if (c.connect(stub.port())) reply = c.reply(); });
    for (int i = 0; i < 200 && reply.empty(); ++i) {
        stub.poll();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    client.join();
    check(reply == "E01" && !stub.connected(), "the client gets E01 and is not attached");
}

} // namespace

int main(int argc, char** argv) {
    if (argc == 3 && std::string(argv[1]) == "--serve") {
        Guest g;
        GdbStub stub;
        if (!g.ok || !stub.listen(uint16_t(std::atoi(argv[2])))) return 1;
        stub.attach(*g.exec);
        std::printf("listening on %u\n", stub.port());
        std::fflush(stdout);
        g.run(stub);
        return 0;
    }
    test_packets();
    test_session();
    test_interrupt();
    test_refused();
    test_interrupts();
    test_step_fault();
    test_step_bad_jump();
    test_threads();
    test_continue_off();
    test_step_over_other();
    test_rearm_next_run();
    test_attach_while_booting();
    test_apc_after_dropped();
    test_slice_stop_slot();
    test_step_across_runs();
    test_relaunch_step();
    std::printf("%s (%d failure%s)\n", g_failures ? "FAIL" : "PASS", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
