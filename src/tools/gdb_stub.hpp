// GDB remote stub: gdb (or LLDB, IDA, Ghidra) attaches over TCP on
// localhost (`target remote :PORT`) to the guest CPU.  Off unless a tool
// creates one (xermu_capture --gdb PORT); nothing of it runs otherwise.
//
//   - Registers: i386 with x87 and SSE (the target description below):
//     g/G, p/P.  Segment selectors read; a write must leave them as they are.
//   - Memory: m/M on guest virtual addresses, through a page walk without
//     side effects; RAM only (a debugger access must not reach a device).
//   - Breakpoints: Z0/z0, the Executor's hooks (a trace ends before a
//     hooked EIP).  Changes apply when the guest resumes, once.
//   - c, s (Executor::debug_step: one instruction, interrupts held, no
//     #DB), ?, k, D, and Ctrl-C (seen between run slices, poll).  One
//     thread to gdb; with thread_id a step, or a continue off a
//     breakpoint, waits for the run of the thread it began on.
//   - monitor CMD (qRcmd): the host's commands (MonitorFn; xermu_capture's
//     save and load states, doc/design/gdb-stub.md), with console() for
//     their output while the guest runs and stop_now() to stop after them.
//
// The guest always stops inside the Executor's run loop (a hook, or
// on_debug_stop after a step or Executor::debug_break), where the context
// is the running thread's: what the debugger writes stays.  While stopped
// the stub serves packets and device time stands still with the CPU.
#pragma once
#include "cpu/executor.hpp"
#include "core/stop_request.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <map>
#include <set>
#include <string>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

// ---------------------------------------------------------------------------
// The remote serial protocol's framing: $payload#cs, acks, Ctrl-C.
namespace gdb_rsp {

inline uint8_t checksum(const std::string& s) {
    uint8_t c = 0;
    for (char ch : s) c = uint8_t(c + uint8_t(ch));
    return c;
}

inline int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

inline void put_hex(std::string& out, const void* data, size_t n) {
    static const char* const digits = "0123456789abcdef";
    const auto* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) { out += digits[p[i] >> 4]; out += digits[p[i] & 15]; }
}

// Hex pairs into bytes; false on a bad digit or an odd length.
inline bool get_hex(const char* s, size_t len, uint8_t* out) {
    if (len & 1) return false;
    for (size_t i = 0; i < len; i += 2) {
        const int hi = hex_digit(s[i]), lo = hex_digit(s[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i / 2] = uint8_t(hi << 4 | lo);
    }
    return true;
}

// A hex number up to the first non-digit; `end` gets its position.
inline uint32_t get_num(const std::string& s, size_t& pos) {
    uint32_t v = 0;
    for (int d; pos < s.size() && (d = hex_digit(s[pos])) >= 0; ++pos) v = v << 4 | uint32_t(d);
    return v;
}

inline std::string frame(const std::string& payload) {
    char cs[4];
    std::snprintf(cs, sizeof cs, "#%02x", checksum(payload));
    return "$" + payload + cs;
}

// Binary data for an 'l'/'m' reply: '#', '$', '}' and '*' escaped.
inline std::string escape(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '#' || c == '$' || c == '}' || c == '*') { out += '}'; out += char(c ^ 0x20); }
        else out += c;
    }
    return out;
}

// Bytes from the client into packets.  feed() returns what a byte
// completed: a packet (checked or not), an ack, or the interrupt byte.
// A packet longer than qSupported's PacketSize is refused (NAK) unread.
inline constexpr size_t MAX_PACKET = 0x4000;

class Reader {
public:
    enum Event { NONE, PACKET, BAD_PACKET, TOO_LONG, ACK, NAK, INTERRUPT };
    Event feed(char c) {
        switch (state_) {
        case IDLE:
            if (c == '$') { buf_.clear(); state_ = BODY; }
            else if (c == '+') return ACK;
            else if (c == '-') return NAK;
            else if (c == '\x03') return INTERRUPT;
            return NONE;
        case BODY:
            if (c == '#') state_ = CS1;
            else if (buf_.size() >= MAX_PACKET) { state_ = IDLE; buf_.clear(); return TOO_LONG; }
            else buf_ += c;
            return NONE;
        case CS1:
            cs_ = hex_digit(c) << 4;
            state_ = CS2;
            return NONE;
        case CS2:
            state_ = IDLE;
            cs_ |= hex_digit(c);
            packet = buf_;
            return cs_ == checksum(buf_) ? PACKET : BAD_PACKET;
        }
        return NONE;
    }
    std::string packet;   // the last packet's payload
private:
    enum State { IDLE, BODY, CS1, CS2 } state_ = IDLE;
    std::string buf_;
    int cs_ = 0;
};

// i386 registers, in gdb's numbering: the general registers, EIP, EFLAGS,
// six segment selectors, ST0-7, eight x87 control registers, XMM0-7, MXCSR.
inline constexpr int REG_COUNT = 41;
inline constexpr int REG_ST0 = 16, REG_FCTRL = 24, REG_XMM0 = 32, REG_MXCSR = 40;
inline int reg_size(int n) { return n >= REG_ST0 && n < REG_FCTRL ? 10 : n >= REG_XMM0 && n < REG_MXCSR ? 16 : 4; }

inline const char* target_xml() {
    return "<?xml version=\"1.0\"?><!DOCTYPE target SYSTEM \"gdb-target.dtd\"><target>"
           "<architecture>i386</architecture>"
           "<feature name=\"org.gnu.gdb.i386.core\">"
           "<reg name=\"eax\" bitsize=\"32\" type=\"int32\"/><reg name=\"ecx\" bitsize=\"32\" type=\"int32\"/>"
           "<reg name=\"edx\" bitsize=\"32\" type=\"int32\"/><reg name=\"ebx\" bitsize=\"32\" type=\"int32\"/>"
           "<reg name=\"esp\" bitsize=\"32\" type=\"data_ptr\"/><reg name=\"ebp\" bitsize=\"32\" type=\"data_ptr\"/>"
           "<reg name=\"esi\" bitsize=\"32\" type=\"int32\"/><reg name=\"edi\" bitsize=\"32\" type=\"int32\"/>"
           "<reg name=\"eip\" bitsize=\"32\" type=\"code_ptr\"/><reg name=\"eflags\" bitsize=\"32\" type=\"int32\"/>"
           "<reg name=\"cs\" bitsize=\"32\" type=\"int32\"/><reg name=\"ss\" bitsize=\"32\" type=\"int32\"/>"
           "<reg name=\"ds\" bitsize=\"32\" type=\"int32\"/><reg name=\"es\" bitsize=\"32\" type=\"int32\"/>"
           "<reg name=\"fs\" bitsize=\"32\" type=\"int32\"/><reg name=\"gs\" bitsize=\"32\" type=\"int32\"/>"
           "<reg name=\"st0\" bitsize=\"80\" type=\"i387_ext\"/><reg name=\"st1\" bitsize=\"80\" type=\"i387_ext\"/>"
           "<reg name=\"st2\" bitsize=\"80\" type=\"i387_ext\"/><reg name=\"st3\" bitsize=\"80\" type=\"i387_ext\"/>"
           "<reg name=\"st4\" bitsize=\"80\" type=\"i387_ext\"/><reg name=\"st5\" bitsize=\"80\" type=\"i387_ext\"/>"
           "<reg name=\"st6\" bitsize=\"80\" type=\"i387_ext\"/><reg name=\"st7\" bitsize=\"80\" type=\"i387_ext\"/>"
           "<reg name=\"fctrl\" bitsize=\"32\" type=\"int\" group=\"float\"/>"
           "<reg name=\"fstat\" bitsize=\"32\" type=\"int\" group=\"float\"/>"
           "<reg name=\"ftag\" bitsize=\"32\" type=\"int\" group=\"float\"/>"
           "<reg name=\"fiseg\" bitsize=\"32\" type=\"int\" group=\"float\"/>"
           "<reg name=\"fioff\" bitsize=\"32\" type=\"int\" group=\"float\"/>"
           "<reg name=\"foseg\" bitsize=\"32\" type=\"int\" group=\"float\"/>"
           "<reg name=\"fooff\" bitsize=\"32\" type=\"int\" group=\"float\"/>"
           "<reg name=\"fop\" bitsize=\"32\" type=\"int\" group=\"float\"/>"
           "</feature><feature name=\"org.gnu.gdb.i386.sse\">"
           "<vector id=\"v4f\" type=\"ieee_single\" count=\"4\"/><vector id=\"v2d\" type=\"ieee_double\" count=\"2\"/>"
           "<vector id=\"v16i8\" type=\"int8\" count=\"16\"/><vector id=\"v8i16\" type=\"int16\" count=\"8\"/>"
           "<vector id=\"v4i32\" type=\"int32\" count=\"4\"/><vector id=\"v2i64\" type=\"int64\" count=\"2\"/>"
           "<union id=\"vec128\"><field name=\"v4_float\" type=\"v4f\"/><field name=\"v2_double\" type=\"v2d\"/>"
           "<field name=\"v16_int8\" type=\"v16i8\"/><field name=\"v8_int16\" type=\"v8i16\"/>"
           "<field name=\"v4_int32\" type=\"v4i32\"/><field name=\"v2_int64\" type=\"v2i64\"/>"
           "<field name=\"uint128\" type=\"uint128\"/></union>"
           "<reg name=\"xmm0\" bitsize=\"128\" type=\"vec128\" regnum=\"32\"/><reg name=\"xmm1\" bitsize=\"128\" type=\"vec128\"/>"
           "<reg name=\"xmm2\" bitsize=\"128\" type=\"vec128\"/><reg name=\"xmm3\" bitsize=\"128\" type=\"vec128\"/>"
           "<reg name=\"xmm4\" bitsize=\"128\" type=\"vec128\"/><reg name=\"xmm5\" bitsize=\"128\" type=\"vec128\"/>"
           "<reg name=\"xmm6\" bitsize=\"128\" type=\"vec128\"/><reg name=\"xmm7\" bitsize=\"128\" type=\"vec128\"/>"
           "<reg name=\"mxcsr\" bitsize=\"32\" type=\"int\" group=\"vector\"/>"
           "</feature></target>";
}

// The FXSAVE image's abridged tag byte as the full x87 tag word: 3 empty,
// else 0 valid, 1 zero, 2 special, from the register's contents.
inline uint16_t full_ftag(const uint8_t* fx) {
    const uint16_t fsw = uint16_t(fx[2] | fx[3] << 8);
    const unsigned top = (fsw >> 11) & 7;
    uint16_t tag = 0;
    for (unsigned phys = 0; phys < 8; ++phys) {
        unsigned t = 3;
        if (fx[4] >> phys & 1) {
            const uint8_t* st = fx + 32 + 16 * ((phys - top) & 7);
            const unsigned exp = (st[8] | st[9] << 8) & 0x7FFF;
            uint64_t mant;
            std::memcpy(&mant, st, 8);
            t = exp == 0x7FFF ? 2 : exp == 0 ? (mant ? 2 : 1) : (mant >> 63 ? 0 : 2);
        }
        tag = uint16_t(tag | t << (2 * phys));
    }
    return tag;
}

} // namespace gdb_rsp

// ---------------------------------------------------------------------------
class GdbStub {
public:
    // Refuses an attach (e.g. during online play) with a sentence in `why`.
    using AllowFn = bool(*)(std::string* why);
    AllowFn allow = nullptr;
    // The thread a run belongs to, when threads switch between runs (HLE):
    // non-zero for a thread's own run, 0 for a run that is no thread's (an
    // ISR or a DPC, which run on the current thread's stack and FS).  A
    // step, or a continue off a breakpoint, resumed at a stop runs when the
    // thread it stopped in stands there again (same EIP and ESP).  Null:
    // one CPU context.
    using ThreadFn = uint32_t(*)(void* user);
    ThreadFn thread_id = nullptr;
    void* thread_user = nullptr;
    // Around a stop taken between run slices (no instruction ran in a
    // whole slice: HLE while the launch XBE loads): `leave` false before
    // it (load the thread's saved context into the Executor's), true after
    // (save what the debugger left).  Null: nothing.
    using SliceStopFn = void(*)(void* user, bool leave);
    SliceStopFn on_slice_stop = nullptr;
    void* slice_user = nullptr;
    // gdb's `monitor CMD` (qRcmd): the command's text in, its output back
    // (shown by the debugger; empty: none).  Called while the guest is
    // stopped.  Null: monitor commands are not supported.
    using MonitorFn = std::string(*)(void* user, const std::string& cmd);
    MonitorFn monitor = nullptr;
    void* monitor_user = nullptr;

    GdbStub() = default;
    GdbStub(const GdbStub&) = delete;
    GdbStub& operator=(const GdbStub&) = delete;
    ~GdbStub() { close_client(); close_sock(listen_); net_end(); }

    // Listen on 127.0.0.1:port (0: a free port, see port()).
    bool listen(uint16_t port, std::string* err = nullptr) {
        if (!net_begin()) { if (err) *err = "sockets unavailable"; return false; }
        listen_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listen_ == BAD_SOCK) { if (err) *err = "cannot open a socket"; return false; }
        const int one = 1;
#ifdef _WIN32   // SO_REUSEADDR there lets another socket take the port
        ::setsockopt(listen_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&one), sizeof one);
#else
        ::setsockopt(listen_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof one);
#endif
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        a.sin_port = htons(port);
        socklen_t len = sizeof a;
        if (::bind(listen_, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || ::listen(listen_, 1) != 0 ||
            ::getsockname(listen_, reinterpret_cast<sockaddr*>(&a), &len) != 0) {
            if (err) *err = "cannot listen on port " + std::to_string(port);
            close_sock(listen_);
            return false;
        }
        port_ = ntohs(a.sin_port);
        return true;
    }
    uint16_t port() const { return port_; }

    // Install on an executor (again after a relaunch: a new one).
    void attach(Executor& exec) {
        exec_ = &exec;
        installed_.clear();
        lifted_ = false;
        exec.on_hook = on_hook;
        exec.hook_user = this;
        exec.on_debug_stop = on_step;
        exec.debug_user = this;
        // A relaunch: the old image's threads are gone.  A step still waiting
        // for one stops at the new image's first instruction instead.
        armed_ = NONE;
        overs_.clear();
        if (stepping_) { stepping_ = false; if (client_ != BAD_SOCK) request_break(SIGTRAP_); }
        apply_breakpoints();
    }

    // Block until a debugger connects (or a stop is requested); the guest
    // then stops at the next instruction it runs.  Nothing when one is
    // connected already.
    void wait_for_client() {
        if (client_ != BAD_SOCK) return;
        while (client_ == BAD_SOCK && listen_ != BAD_SOCK && !xermu::stop_requested()) accept_client(true);
        if (client_ != BAD_SOCK) request_break(0);
    }

    // Between run slices: take a new connection or an interrupt from the
    // connected one; the guest stops at its next instruction.  A stop a
    // whole slice did not reach (no instruction ran: a machine still
    // booting) is taken here, between the slices, so the run loop waits.
    void poll() {
        if (client_ == BAD_SOCK) { if (accept_client(false)) request_break(0); return; }
        if (break_sig_ >= 0) {   // stopping: what the client sent is for the stop
            if (break_polls_++ == 0) return;
            const int sig = break_sig_;
            break_sig_ = -1;
            if (on_slice_stop) on_slice_stop(slice_user, false);
            stopped(sig);
            if (on_slice_stop) on_slice_stop(slice_user, true);
            return;
        }
        while (readable(client_, 0)) {
            char c;
            if (::recv(client_, &c, 1, 0) <= 0) { detach(); return; }
            if (reader_.feed(c) == gdb_rsp::Reader::INTERRUPT) { request_break(SIGINT_); return; }
        }
    }

    // The guest ended (the run loop's caller): tell a waiting debugger.
    void exited(int code) {
        if (client_ == BAD_SOCK) return;
        char r[8];
        std::snprintf(r, sizeof r, "W%02x", code & 0xFF);
        send_packet(r);
        close_after_client();
    }

    bool connected() const { return client_ != BAD_SOCK; }
    bool killed() const { return killed_; }

    // Text for the debugger's console while the guest runs (an 'O' packet:
    // the debugger waits for a stop then and shows it).
    void console(const std::string& text) {
        if (client_ == BAD_SOCK || text.empty()) return;
        std::string r = "O";
        gdb_rsp::put_hex(r, text.data(), text.size());
        send_packet(r);
    }

    // Stop here, between run slices (the host did something the debugger
    // asked for there: a monitor command's save or load), and serve the
    // debugger until it resumes.  Nothing without one.
    void stop_now() {
        if (client_ == BAD_SOCK || !exec_) return;
        break_sig_ = -1;
        if (on_slice_stop) on_slice_stop(slice_user, false);
        stopped(SIGTRAP_);
        if (on_slice_stop) on_slice_stop(slice_user, true);
    }

    // Save states refuse host hooks on guest code (the core's blockers):
    // the breakpoints are taken out of the executor around a save or load
    // between slices, and put back after.  No translation is dropped
    // (nothing runs in between; a load drops them all itself).
    void lift_hooks() {
        if (!exec_ || lifted_) return;
        for (uint32_t a : installed_) exec_->hooks_.erase(a);
        lifted_ = true;
    }
    void restore_hooks() {
        if (!exec_ || !lifted_) return;
        lifted_ = false;
        for (uint32_t a : installed_) exec_->hooks_.insert(a);
    }

private:
#ifdef _WIN32
    using sock_t = SOCKET;
    static constexpr sock_t BAD_SOCK = INVALID_SOCKET;
    static void close_sock(sock_t& s) { if (s != BAD_SOCK) { closesocket(s); s = BAD_SOCK; } }
    bool net_begin() { WSADATA w; return wsa_ || (wsa_ = WSAStartup(MAKEWORD(2, 2), &w) == 0); }
    void net_end() { if (wsa_) { WSACleanup(); wsa_ = false; } }
    bool wsa_ = false;
#else
    using sock_t = int;
    static constexpr sock_t BAD_SOCK = -1;
    static void close_sock(sock_t& s) { if (s != BAD_SOCK) { ::close(s); s = BAD_SOCK; } }
    static bool net_begin() { return true; }
    static void net_end() {}
#endif
    static constexpr int SIGTRAP_ = 5, SIGINT_ = 2;

    Executor* exec_ = nullptr;
    sock_t listen_ = BAD_SOCK, client_ = BAD_SOCK;
    uint16_t port_ = 0;
    gdb_rsp::Reader reader_;
    bool no_ack_ = false, killed_ = false;
    bool lifted_ = false;                // lift_hooks: installed_ is out of the executor
    std::set<uint32_t> breakpoints_, installed_;
    int break_sig_ = -1;                 // a stop asked for (0: attach, no reply)
    int break_polls_ = 0;                // polls since it was asked for
    // A step, or the step off a breakpoint (OVER, then run on), is armed_
    // while its instruction runs.
    enum Resume { NONE, STEP, OVER };
    Resume armed_ = NONE;
    uint32_t armed_thread_ = 0, armed_eip_ = 0, armed_esp_ = 0;
    // Where a thread stands: its EIP and ESP (a kernel APC on its stack runs
    // below that ESP).
    struct Over { uint32_t eip, esp; };
    // A step not yet armed: it runs when its thread stands where it was
    // given (hooked there, so the thread's return is seen mid-run).
    bool stepping_ = false;
    uint32_t step_thread_ = 0;
    Over step_at_{};
    // Continues off a breakpoint not yet done: thread -> the breakpoint it
    // runs once when it next stands there, kept through other threads'
    // stops (hooked there while kept, even when gdb removes the breakpoint
    // for another thread's step).
    std::map<uint32_t, Over> overs_;
    uint32_t stop_thread_ = 0;           // thread_id at the last stop
    static constexpr int WAIT_MS = 100;  // blocking waits look at stop_requested() this often

#if defined(MSG_NOSIGNAL)
    static constexpr int SEND_FLAGS = MSG_NOSIGNAL;   // a client gone: an error, not SIGPIPE
#else
    static constexpr int SEND_FLAGS = 0;              // (SO_NOSIGPIPE on the socket instead)
#endif
    // poll(), not select(): a process with many descriptors (Vulkan, RAM
    // views) may hand out numbers past FD_SETSIZE.
    static bool readable(sock_t s, int timeout_ms) {
        pollfd p{};
        p.fd = s;
        p.events = POLLIN;
#ifdef _WIN32
        return WSAPoll(&p, 1, timeout_ms) > 0;
#else
        return ::poll(&p, 1, timeout_ms) > 0;
#endif
    }

    bool accept_client(bool block) {
        if (!readable(listen_, block ? WAIT_MS : 0)) return false;
        sock_t c = ::accept(listen_, nullptr, nullptr);
        if (c == BAD_SOCK) return false;
        const int one = 1;
#ifdef SO_NOSIGPIPE
        ::setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, reinterpret_cast<const char*>(&one), sizeof one);
#endif
        std::string why;
        if (allow && !allow(&why)) {
            const std::string msg = gdb_rsp::frame("E01");
            ::send(c, msg.data(), int(msg.size()), SEND_FLAGS);
            std::fprintf(stderr, "[gdb] refused: %s\n", why.c_str());
            close_sock(c);
            return false;
        }
        ::setsockopt(c, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
        client_ = c;
        std::fprintf(stderr, "[gdb] debugger attached\n");
        no_ack_ = false;
        reader_ = gdb_rsp::Reader();
        break_sig_ = -1;
        armed_ = NONE;
        stepping_ = false;
        overs_.clear();
        return true;
    }

    void close_client() { close_sock(client_); }
    // After a final reply (D, k, W): the client closes first (briefly waited
    // for), so the TIME_WAIT is its, and the port can be bound again at once
    // (Windows refuses an exclusive port while one of its connections waits).
    void close_after_client() {
        for (int i = 0; i < 10 && client_ != BAD_SOCK; ++i) {
            if (!readable(client_, 50)) continue;
            char c;
            if (::recv(client_, &c, 1, 0) <= 0) break;
        }
        close_client();
    }

    void send_raw(const std::string& s) {
        for (size_t off = 0; off < s.size();) {
            const int n = int(::send(client_, s.data() + off, int(s.size() - off), SEND_FLAGS));
            if (n <= 0) return;
            off += size_t(n);
        }
    }
    void send_packet(const std::string& payload) { if (client_ != BAD_SOCK) send_raw(gdb_rsp::frame(payload)); }

    // The next packet from the client (blocking); false when it is gone or
    // a stop is requested.
    bool next_packet(std::string& out) {
        char c;
        while (client_ != BAD_SOCK && !xermu::stop_requested()) {
            if (!readable(client_, WAIT_MS)) continue;
            if (::recv(client_, &c, 1, 0) != 1) break;
            switch (reader_.feed(c)) {
            case gdb_rsp::Reader::PACKET:
                if (!no_ack_) send_raw("+");
                out = reader_.packet;
                return true;
            case gdb_rsp::Reader::BAD_PACKET:
                send_raw("-");
                break;
            case gdb_rsp::Reader::TOO_LONG:   // a resend would not help: an error reply
                if (!no_ack_) send_raw("+");
                send_packet("E01");
                break;
            default:
                break;   // acks; an interrupt while stopped changes nothing
            }
        }
        return false;
    }

    static void on_hook(Executor& exec, uint32_t eip, void* user) {
        auto& s = *static_cast<GdbStub*>(user);
        if (&exec == s.exec_) s.breakpoint(eip);
    }

    // A hook reached: this thread's waiting step or its continue off a
    // breakpoint runs the instruction (a step, interrupts held, the bypass
    // used at once); another thread's passes; a breakpoint stops.
    void breakpoint(uint32_t eip) {
        const uint32_t th = thread_now();
        if (own_step(th)) { take_step(th); return; }
        const auto it = own_over(th);
        if (it != overs_.end()) {
            overs_.erase(it);
            apply_breakpoints();
            arm(OVER, th, eip);
            return;
        }
        if (!breakpoints_.count(eip)) { exec_->hook_bypass_ = eip; return; }   // another thread's
        stopped(SIGTRAP_, true);
    }
    bool here(const Over& at) const { return at.eip == exec_->ctx.eip && at.esp == exec_->ctx.gp[GP_ESP]; }
    bool own_step(uint32_t th) const { return stepping_ && step_thread_ == th && here(step_at_); }
    void take_step(uint32_t th) {
        stepping_ = false;
        apply_breakpoints();
        arm(STEP, th, exec_->ctx.eip);
    }
    // This thread's continue, if it stands where it was given.
    std::map<uint32_t, Over>::iterator own_over(uint32_t th) {
        const auto it = overs_.find(th);
        return it != overs_.end() && here(it->second) ? it : overs_.end();
    }

    void arm(Resume r, uint32_t th, uint32_t eip) {
        if (exec_->is_hooked(eip)) exec_->hook_bypass_ = eip;
        armed_ = r;
        armed_thread_ = th;
        armed_eip_ = eip;
        armed_esp_ = exec_->ctx.gp[GP_ESP];
        exec_->debug_step();
    }
    static void on_step(Executor& exec, void* user) {
        auto& s = *static_cast<GdbStub*>(user);
        if (&exec == s.exec_) s.boundary();
    }

    uint32_t thread_now() const { return thread_id ? thread_id(thread_user) : 0; }

    // on_debug_stop: a break asked for, a resume that may run at once, the
    // instruction of an armed step done, or (Executor::debug_step_dropped)
    // a run that ended before that instruction ran: it waits for its
    // thread to stand there again (a kernel APC its next run delivers
    // first runs without it).
    void boundary() {
        if (exec_->debug_step_dropped) {
            if (armed_ == OVER) overs_[armed_thread_] = Over{armed_eip_, armed_esp_};
            if (armed_ == STEP) wait_step(armed_thread_, Over{armed_eip_, armed_esp_});
            armed_ = NONE;
            apply_breakpoints();
            return;
        }
        if (break_sig_ >= 0) {
            const int sig = break_sig_;
            break_sig_ = -1;
            stopped(sig);
            return;
        }
        if (armed_ != NONE) {
            const Resume done = armed_;
            armed_ = NONE;
            if (done == STEP) stopped(SIGTRAP_);
            return;   // OVER: off the breakpoint, run on
        }
        const uint32_t th = thread_now();
        if (own_step(th)) { take_step(th); return; }
        const auto it = own_over(th);   // a continue: off the breakpoint now if this thread stands on it
        if (it == overs_.end()) return;
        overs_.erase(it);
        apply_breakpoints();
        arm(OVER, th, exec_->ctx.eip);
    }
    void wait_step(uint32_t th, Over at) {
        stepping_ = true;
        step_thread_ = th;
        step_at_ = at;
    }

    void request_break(int sig) {
        break_sig_ = sig;
        break_polls_ = 0;
        if (exec_) exec_->debug_break();
    }

    std::string stop_reply(int sig, bool swbreak) const {
        char r[32];
        std::snprintf(r, sizeof r, "T%02xthread:1;%s", sig, swbreak ? "swbreak:;" : "");
        return r;
    }

    // The guest stands at ctx.eip: report it (sig != 0), then serve the
    // debugger until it resumes, detaches or kills.
    void stopped(int sig, bool swbreak = false) {
        if (client_ == BAD_SOCK || !exec_) return;
        forget_resume();
        stop_thread_ = thread_now();
        overs_.erase(stop_thread_);   // this thread's own stop ends its continue
        if (sig) send_packet(stop_reply(sig, swbreak));
        const int last_sig = sig ? sig : SIGTRAP_;
        std::string p;
        while (next_packet(p)) {
            if (handle(p, last_sig, swbreak)) return;
        }
        detach();   // the connection went away
    }

    // Resume: breakpoints as the debugger left them.  A step runs when the
    // stopped thread stands where it stopped (at once, or when it returns
    // there after a switch or an APC); a continue from a breakpoint runs
    // its instruction once when that thread next stands there.  Either
    // runs as a step with interrupts held, so a breakpoint's bypass is that
    // thread's alone.  A continue also ends the continues off breakpoints
    // removed; a step does not (gdb steps off one breakpoint with it
    // removed, then puts it back).
    void resume(bool step) {
        const Over at{exec_->ctx.eip, exec_->ctx.gp[GP_ESP]};
        if (step) {
            wait_step(stop_thread_, at);
        } else {
            for (auto it = overs_.begin(); it != overs_.end();)   // a continue off a removed one is done
                it = breakpoints_.count(it->second.eip) ? std::next(it) : overs_.erase(it);
            if (breakpoints_.count(at.eip)) overs_[stop_thread_] = at;
        }
        apply_breakpoints();
        exec_->debug_break();   // before an interrupt is taken, if this run goes on
    }

    // A stop (a breakpoint hit, Ctrl-C) or a detach ends a step.
    void forget_resume() {
        armed_ = NONE;
        stepping_ = false;
        exec_->hook_bypass_ = ~0u;
    }

    // The hooks: the breakpoints, and where continues and a step wait.
    void apply_breakpoints() {
        if (!exec_) return;
        std::set<uint32_t> want = breakpoints_;
        for (const auto& o : overs_) want.insert(o.second.eip);
        if (stepping_) want.insert(step_at_.eip);
        if (want == installed_) return;
        for (uint32_t a : installed_) exec_->hooks_.erase(a);
        for (uint32_t a : want) exec_->hooks_.insert(a);
        installed_ = std::move(want);
        exec_->reset_translations();   // code may already continue into them
    }

    void detach() {
        if (client_ != BAD_SOCK) std::fprintf(stderr, "[gdb] debugger detached\n");
        breakpoints_.clear();
        break_sig_ = -1;
        overs_.clear();
        if (exec_) forget_resume();
        apply_breakpoints();
        close_after_client();
    }

    // Guest memory by VA without side effects (no TLB fill, A/D bits, CR2);
    // RAM only.
    bool mem_rw(uint32_t va, uint32_t size, uint8_t* buf, bool write) {
        Executor& e = *exec_;
        while (size) {
            const uint32_t pa = e.paging_enabled() ? e.walk_va(va, false) : unpaged_alias(e.ctx, va);
            const uint32_t n = std::min(size, 0x1000u - (va & 0xFFFu));
            if (pa == ~0u || pa >= e.ram_size || n > e.ram_size - pa) return false;
            if (write) {
                e.prepare_host_write(pa, n, true);   // code there is dropped
                std::memcpy(e.phys + pa, buf, n);
            } else {
                std::memcpy(buf, e.phys + pa, n);
            }
            buf += n, va += n, size -= n;
        }
        return true;
    }

    uint32_t eflags() const {
        const GuestContext& c = exec_->ctx;
        return (c.eflags & ~(0x300u | GUEST_VFLAGS)) | (c.virtual_if ? 0x200u : 0u) | (c.guest_tf ? 0x100u : 0u) |
               c.guest_vflags | 0x2u;
    }

    const uint16_t* seg(int n) const {
        const GuestContext& c = exec_->ctx;
        const uint16_t* segs[6] = {&c.cs_sel, &c.ss_sel, &c.ds_sel, &c.es_sel, &c.fs_sel, &c.gs_sel};
        return segs[n - 10];
    }

    // Register n's bytes (little endian), reg_size(n) of them.
    void reg_read(int n, uint8_t* out) {
        const GuestContext& c = exec_->ctx;
        uint32_t v = 0;
        if (n < 8) v = c.gp[n];
        else if (n == 8) v = c.eip;
        else if (n == 9) v = eflags();
        else if (n < gdb_rsp::REG_ST0) v = *seg(n);
        else {
            alignas(16) uint8_t fx[512];
            exec_->save_fpu_state(fx);
            if (n < gdb_rsp::REG_FCTRL) { std::memcpy(out, fx + 32 + 16 * (n - gdb_rsp::REG_ST0), 10); return; }
            if (n >= gdb_rsp::REG_XMM0 && n < gdb_rsp::REG_MXCSR) { std::memcpy(out, fx + 160 + 16 * (n - gdb_rsp::REG_XMM0), 16); return; }
            v = fpu_reg(fx, n);
        }
        std::memcpy(out, &v, 4);
    }

    static constexpr uint32_t MXCSR_DEFAULT_MASK = 0xFFBF;   // FXSAVE's MXCSR_MASK when it reads 0
    static uint32_t rd16(const uint8_t* p) { return uint32_t(p[0] | p[1] << 8); }
    static uint32_t rd32(const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; }
    static uint32_t fpu_reg(const uint8_t* fx, int n) {
        switch (n - gdb_rsp::REG_FCTRL) {
        case 0: return rd16(fx);                // FCW
        case 1: return rd16(fx + 2);            // FSW
        case 2: return gdb_rsp::full_ftag(fx);
        case 3: return rd16(fx + 12);           // FCS
        case 4: return rd32(fx + 8);            // FIP
        case 5: return rd16(fx + 20);           // FDS
        case 6: return rd32(fx + 16);           // FDP
        case 7: return rd16(fx + 6) & 0x7FF;    // FOP
        default: return rd32(fx + 24);          // MXCSR
        }
    }

    // Write register n from its bytes; false if it cannot be changed.
    bool reg_write(int n, const uint8_t* in) {
        GuestContext& c = exec_->ctx;
        uint32_t v;
        std::memcpy(&v, in, 4);
        if (n < 8) { c.gp[n] = v; return true; }
        if (n == 8) { c.eip = v; return true; }
        if (n == 9) {
            if ((v & 0x100u) != (eflags() & 0x100u)) return false;   // TF is the guest's
            c.virtual_if = (v & 0x200u) != 0;
            c.guest_vflags = v & GUEST_VFLAGS;
            c.eflags = (v & ~0x40100u) | 0x2u;
            return true;
        }
        if (n < gdb_rsp::REG_ST0) return (v & 0xFFFF) == *seg(n);   // selectors: read only
        alignas(16) uint8_t fx[512];
        exec_->save_fpu_state(fx);
        if (n < gdb_rsp::REG_FCTRL) std::memcpy(fx + 32 + 16 * (n - gdb_rsp::REG_ST0), in, 10);
        else if (n >= gdb_rsp::REG_XMM0 && n < gdb_rsp::REG_MXCSR) std::memcpy(fx + 160 + 16 * (n - gdb_rsp::REG_XMM0), in, 16);
        else {
            auto w16 = [&](int off) { fx[off] = uint8_t(v); fx[off + 1] = uint8_t(v >> 8); };
            switch (n - gdb_rsp::REG_FCTRL) {
            case 0: w16(0); break;
            case 1: w16(2); break;
            case 2: {   // full tag word -> abridged: valid unless empty (3)
                uint8_t ab = 0;
                for (int i = 0; i < 8; ++i) if ((v >> (2 * i) & 3) != 3) ab = uint8_t(ab | 1 << i);
                fx[4] = ab;
                break;
            }
            case 3: w16(12); break;
            case 4: std::memcpy(fx + 8, &v, 4); break;
            case 5: w16(20); break;
            case 6: std::memcpy(fx + 16, &v, 4); break;
            case 7: w16(6); break;
            default: {   // MXCSR: reserved bits would fault the FXRSTOR
                const uint32_t mask = rd32(fx + 28) ? rd32(fx + 28) : MXCSR_DEFAULT_MASK;
                if (v & ~mask) return false;
                std::memcpy(fx + 24, &v, 4);
                break;
            }
            }
        }
        exec_->load_fpu_state(fx);
        return true;
    }

    // One packet; true when the guest is to run again (or the session ends).
    bool handle(const std::string& p, int sig, bool swbreak) {
        using namespace gdb_rsp;
        const char cmd = p.empty() ? 0 : p[0];
        size_t pos = 1;
        std::string r;
        switch (cmd) {
        case '?':
            send_packet(stop_reply(sig, swbreak));
            return false;
        case 'g':
            for (int n = 0; n < REG_COUNT; ++n) { uint8_t b[16]; reg_read(n, b); put_hex(r, b, size_t(reg_size(n))); }
            send_packet(r);
            return false;
        case 'G': {
            bool ok = true;
            for (int n = 0; n < REG_COUNT && ok; ++n) {
                uint8_t b[16];
                const size_t len = size_t(reg_size(n)) * 2;
                ok = pos + len <= p.size() && get_hex(p.data() + pos, len, b) && reg_write(n, b);
                pos += len;
            }
            send_packet(ok ? "OK" : "E01");
            return false;
        }
        case 'p': {
            const uint32_t n = get_num(p, pos);
            if (n >= uint32_t(REG_COUNT)) { send_packet("E01"); return false; }
            uint8_t b[16];
            reg_read(int(n), b);
            put_hex(r, b, size_t(reg_size(int(n))));
            send_packet(r);
            return false;
        }
        case 'P': {
            const uint32_t n = get_num(p, pos);
            uint8_t b[16];
            const bool ok = n < uint32_t(REG_COUNT) && pos < p.size() && p[pos] == '=' &&
                            p.size() - pos - 1 == size_t(reg_size(int(n))) * 2 &&
                            get_hex(p.data() + pos + 1, p.size() - pos - 1, b) && reg_write(int(n), b);
            send_packet(ok ? "OK" : "E01");
            return false;
        }
        case 'm': case 'M': {
            const uint32_t addr = get_num(p, pos);
            ++pos;   // ','
            const uint32_t len = get_num(p, pos);
            if (len > 0x1000) { send_packet("E01"); return false; }
            std::string buf(len, '\0');
            auto* b = reinterpret_cast<uint8_t*>(&buf[0]);
            if (cmd == 'm') {
                if (mem_rw(addr, len, b, false)) { put_hex(r, b, len); send_packet(r); }
                else send_packet("E14");
            } else {
                const bool ok = pos < p.size() && p[pos] == ':' && p.size() - pos - 1 == size_t(len) * 2 &&
                                get_hex(p.data() + pos + 1, size_t(len) * 2, b) && mem_rw(addr, len, b, true);
                send_packet(ok ? "OK" : "E14");
            }
            return false;
        }
        case 'c': case 's':
            if (pos < p.size()) exec_->ctx.eip = get_num(p, pos);
            resume(cmd == 's');
            return true;
        case 'Z': case 'z': {
            if (p.size() < 2 || p[1] != '0') { send_packet(""); return false; }   // software breakpoints only
            pos = 3;
            const uint32_t addr = get_num(p, pos);
            if (cmd == 'Z') breakpoints_.insert(addr);
            else breakpoints_.erase(addr);
            send_packet("OK");
            return false;
        }
        case 'k':
            killed_ = true;
            exec_->request_exit();
            detach();
            return true;
        case 'D':
            send_packet("OK");
            detach();
            return true;
        case 'H':
            send_packet("OK");
            return false;
        case 'T':
            send_packet("OK");   // thread 1 is alive
            return false;
        case 'q': case 'Q':
            send_packet(query(p));
            return false;
        default:
            send_packet("");   // not supported
            return false;
        }
    }

    std::string query(const std::string& p) {
        auto starts = [&](const char* s) { return p.compare(0, std::strlen(s), s) == 0; };
        if (starts("qSupported")) return "PacketSize=4000;qXfer:features:read+;QStartNoAckMode+;swbreak+";
        if (p == "QStartNoAckMode") { no_ack_ = true; return "OK"; }   // its own ack went out already
        if (p == "qAttached") return "1";
        if (p == "qC") return "QC1";
        if (p == "qfThreadInfo") return "m1";
        if (p == "qsThreadInfo") return "l";
        if (starts("qRcmd,")) {   // monitor CMD: the command in hex; the reply its output in hex, or OK
            if (!monitor) return std::string();
            const size_t len = p.size() - 6;
            std::string cmd(len / 2, '\0');
            if (!gdb_rsp::get_hex(p.data() + 6, len, reinterpret_cast<uint8_t*>(&cmd[0]))) return "E01";
            const std::string out = monitor(monitor_user, cmd);
            if (out.empty()) return "OK";
            std::string r;
            gdb_rsp::put_hex(r, out.data(), out.size());
            return r;
        }
        if (starts("qXfer:features:read:target.xml:")) {
            size_t pos = std::strlen("qXfer:features:read:target.xml:");
            const uint32_t off = gdb_rsp::get_num(p, pos);
            ++pos;
            const uint32_t len = gdb_rsp::get_num(p, pos);
            const std::string xml = gdb_rsp::target_xml();
            if (off >= xml.size()) return "l";
            const std::string part = xml.substr(off, len);
            return (off + part.size() >= xml.size() ? "l" : "m") + gdb_rsp::escape(part);
        }
        return std::string();
    }
};
