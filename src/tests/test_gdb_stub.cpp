// The GDB remote stub (tools/gdb_stub.hpp).
//   - The packet layer: checksums, framing, escapes, hex, the reader's
//     events (packets, bad checksums, acks, Ctrl-C), the x87 tag word.
//   - A session over TCP on localhost: a client thread speaks the remote
//     protocol to a guest loop on the Executor: the target description,
//     a breakpoint, registers, a single step, memory, a register write,
//     the breakpoint again, continue to the end (W00); Ctrl-C and k.
//   - A refused attach (the online-play gate) gets E01.
// `test_gdb_stub --serve PORT` runs the guest loop under the stub and
// waits for a client (tools/gdb/rsp_check.py, or gdb itself).
#include "../tools/gdb_stub.hpp"
#include "test_executor.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>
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
    void send_raw(const std::string& d) { ::send(s, d.data(), int(d.size()), 0); }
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
    std::string supported, xml, stop1, regs1, stop2, pc2, mem, write_ok, stop3, regs3, end, bad_reg;
    std::thread client([&] {
        Client c;
        if (!c.connect(stub.port())) return;
        supported = c.ask("qSupported:multiprocess+;swbreak+;xmlRegisters=i386");
        char at[40];
        for (std::string part; std::snprintf(at, sizeof at, "%zx,200", xml.size()),
             (part = c.ask(std::string("qXfer:features:read:target.xml:") + at)).size() && (part[0] == 'm' || part[0] == 'l');) {
            xml += part.substr(1);
            if (part[0] == 'l') break;
        }
        c.ask("Z0,1006,1");
        stop1 = c.ask("c");
        regs1 = c.ask("g");
        stop2 = c.ask("s");
        pc2 = c.ask("p8");
        mem = c.ask("m1005,3");
        write_ok = c.ask("P3=00010000");   // EBX = 0x100
        bad_reg = c.ask("P0a=ffff0000");   // CS: read only
        stop3 = c.ask("c");
        regs3 = c.ask("g");
        c.ask("z0,1006,1");
        end = c.ask("c");
    });
    g.run(stub);
    client.join();
    check(supported.find("qXfer:features:read+") != std::string::npos && supported.find("swbreak+") != std::string::npos,
          "qSupported: target description, swbreak");
    check(xml.find("org.gnu.gdb.i386.core") != std::string::npos && xml.find("</target>") != std::string::npos,
          "target.xml read whole in parts (i386 core + sse)");
    check(stop1 == "T05thread:1;swbreak:;", "breakpoint: T05 swbreak");
    check(regs1.size() == 308 * 2 && reg32(regs1, 8) == BREAK_AT && reg32(regs1, 0) == 2,
          "g: 308 bytes, EIP at the breakpoint, EAX 2");
    check(stop2 == "T05thread:1;", "s: T05");
    check(pc2 == "08100000", "p8: EIP one instruction on (0x1008)");
    check(mem == "4001c3", "m1005,3: the code bytes");
    check(write_ok == "OK" && bad_reg == "E01", "P: EBX written; a segment change refused");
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
    std::printf("%s (%d failure%s)\n", g_failures ? "FAIL" : "PASS", g_failures, g_failures == 1 ? "" : "s");
    return g_failures ? 1 : 0;
}
