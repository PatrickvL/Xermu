// test_net_nat.cpp — the user-mode NAT (src/systems/microsoft/xbox/net_nat.hpp) on its own,
// with the host's loopback only (no traffic leaves the machine): ARP for the
// gateway, the DHCP exchange, a DNS lookup of "localhost" through the host
// resolver, a UDP round trip to a socket on 127.0.0.1 through the gateway
// address, LAN broadcasts staying inside, and TCP: a connection to a
// listener on 127.0.0.1 (handshake, data both ways within the guest's
// window, retransmission, the close) and a refused one.
#include "systems/microsoft/xbox/net_nat.hpp"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

using namespace systems::xbox;
using namespace systems::xbox::netpkt;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

static const uint8_t GUEST_MAC[6] = {0x00, 0x50, 0xF2, 0x12, 0x34, 0x56};
static std::mutex got_lock;
static std::vector<std::vector<uint8_t>> got;

// Wait up to 3 s for a frame; returns it (empty on timeout).
static std::vector<uint8_t> next_frame() {
    for (int i = 0; i < 300; ++i) {
        {
            std::lock_guard<std::mutex> g(got_lock);
            if (!got.empty()) {
                std::vector<uint8_t> f = got.front();
                got.erase(got.begin());
                return f;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return {};
}

static std::vector<uint8_t> udp_frame(uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport,
                                      const uint8_t* data, size_t n, const uint8_t* dst_mac) {
    std::vector<uint8_t> f(ETH_HDR + IP_HDR + UDP_HDR + n);
    memcpy(f.data(), dst_mac, 6);
    memcpy(f.data() + 6, GUEST_MAC, 6);
    put16(f.data() + 12, ETH_IPV4);
    uint8_t* ip = f.data() + ETH_HDR;
    ip[0] = 0x45; put16(ip + 2, uint16_t(IP_HDR + UDP_HDR + n)); ip[8] = 64; ip[9] = IP_UDP;
    put32(ip + 12, src); put32(ip + 16, dst);
    put16(ip + 10, fold(sum16(ip, IP_HDR)));
    uint8_t* u = ip + IP_HDR;
    put16(u, sport); put16(u + 2, dport); put16(u + 4, uint16_t(UDP_HDR + n));
    memcpy(u + UDP_HDR, data, n);
    return f;
}

// Checks a frame to the guest is IPv4/UDP with valid checksums; returns the
// UDP header (or null).
static const uint8_t* check_udp(const std::vector<uint8_t>& f) {
    if (f.size() < ETH_HDR + IP_HDR + UDP_HDR) { CHECK(false); return nullptr; }
    CHECK(memcmp(f.data(), GUEST_MAC, 6) == 0);
    CHECK(get16(f.data() + 12) == ETH_IPV4);
    const uint8_t* ip = f.data() + ETH_HDR;
    CHECK(fold(sum16(ip, IP_HDR)) == 0);
    CHECK(ip[9] == IP_UDP);
    const uint8_t* u = ip + IP_HDR;
    uint8_t pseudo[12];
    memcpy(pseudo, ip + 12, 8); pseudo[8] = 0; pseudo[9] = IP_UDP; memcpy(pseudo + 10, u + 4, 2);
    CHECK(fold(sum16(u, get16(u + 4), sum16(pseudo, 12))) == 0);
    return u;
}

static const uint8_t* dhcp_option(const uint8_t* d, size_t n, uint8_t code) {
    for (size_t i = 240; i + 1 < n && d[i] != 255;) {
        if (d[i] == 0) { ++i; continue; }
        if (d[i] == code) return d + i;
        i += 2 + d[i + 1];
    }
    return nullptr;
}

static void test_arp(UserNat& nat) {
    printf("ARP\n");
    std::vector<uint8_t> f(ETH_HDR + 28, 0);
    memset(f.data(), 0xFF, 6);
    memcpy(f.data() + 6, GUEST_MAC, 6);
    put16(f.data() + 12, ETH_ARP);
    uint8_t* a = f.data() + ETH_HDR;
    put16(a, 1); put16(a + 2, ETH_IPV4); a[4] = 6; a[5] = 4; put16(a + 6, 1);
    memcpy(a + 8, GUEST_MAC, 6); put32(a + 14, UserNat::GUEST); put32(a + 24, UserNat::GATEWAY);
    nat.send(f.data(), f.size());
    std::vector<uint8_t> r = next_frame();
    CHECK(r.size() == ETH_HDR + 28);
    if (r.size() < ETH_HDR + 28) return;
    const uint8_t* ra = r.data() + ETH_HDR;
    CHECK(get16(ra + 6) == 2);
    CHECK(memcmp(ra + 8, UserNat::GATEWAY_MAC, 6) == 0);
    CHECK(get32(ra + 14) == UserNat::GATEWAY);
    CHECK(get32(ra + 24) == UserNat::GUEST);
    put32(a + 24, 0x0A000263u);                      // someone else: no answer
    nat.send(f.data(), f.size());
}

static void test_dhcp(UserNat& nat) {
    printf("DHCP\n");
    static const uint8_t bcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    for (uint8_t type : {uint8_t(1), uint8_t(3)}) {          // DISCOVER, REQUEST
        std::vector<uint8_t> d(300, 0);
        d[0] = 1; d[1] = 1; d[2] = 6;
        put32(d.data() + 4, 0x12345678u);
        memcpy(d.data() + 28, GUEST_MAC, 6);
        put32(d.data() + 236, 0x63825363u);
        d[240] = 53; d[241] = 1; d[242] = type; d[243] = 255;
        std::vector<uint8_t> f = udp_frame(0, 68, 0xFFFFFFFFu, 67, d.data(), d.size(), bcast);
        nat.send(f.data(), f.size());
        std::vector<uint8_t> r = next_frame();
        const uint8_t* u = check_udp(r);
        if (!u) return;
        CHECK(get16(u) == 67 && get16(u + 2) == 68);
        const uint8_t* b = u + UDP_HDR;
        size_t n = get16(u + 4) - UDP_HDR;
        CHECK(b[0] == 2);
        CHECK(get32(b + 4) == 0x12345678u);
        CHECK(get32(b + 16) == UserNat::GUEST);
        const uint8_t* t = dhcp_option(b, n, 53);
        CHECK(t && t[2] == (type == 1 ? 2 : 5));
        const uint8_t* router = dhcp_option(b, n, 3);
        CHECK(router && get32(router + 2) == UserNat::GATEWAY);
        const uint8_t* dns = dhcp_option(b, n, 6);
        CHECK(dns && get32(dns + 2) == UserNat::DNS);
        const uint8_t* mask = dhcp_option(b, n, 1);
        CHECK(mask && get32(mask + 2) == UserNat::MASK);
    }
    CHECK(nat.stat_dhcp_acks == 1);
}

static void test_dns(UserNat& nat) {
    printf("DNS\n");
    std::vector<uint8_t> q = {0xAB, 0xCD, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0,
                              9, 'l', 'o', 'c', 'a', 'l', 'h', 'o', 's', 't', 0, 0, 1, 0, 1};
    std::vector<uint8_t> f = udp_frame(UserNat::GUEST, 1053, UserNat::DNS, 53, q.data(), q.size(),
                                       UserNat::GATEWAY_MAC);
    nat.send(f.data(), f.size());
    std::vector<uint8_t> r = next_frame();
    const uint8_t* u = check_udp(r);
    if (!u) return;
    CHECK(get16(u) == 53 && get16(u + 2) == 1053);
    const uint8_t* a = u + UDP_HDR;
    size_t n = get16(u + 4) - UDP_HDR;
    CHECK(get16(a) == 0xABCD);
    CHECK(a[2] & 0x80);                                       // a response
    CHECK((a[3] & 0x0F) == 0);                                // no error
    CHECK(get16(a + 6) >= 1);                                 // answers
    bool loopback = false;
    for (size_t i = q.size(); i + 16 <= n; i += 16)
        loopback |= get16(a + i + 2) == 1 && get32(a + i + 12) == 0x7F000001u;
    CHECK(loopback);
}

static void test_udp(UserNat& nat) {
    printf("UDP through the gateway\n");
#ifdef _WIN32
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
#else
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
#endif
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(0x7F000001u);
    CHECK(bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0);
    socklen_t al = sizeof addr;
    getsockname(s, reinterpret_cast<sockaddr*>(&addr), &al);
    uint16_t port = ntohs(addr.sin_port);

    const char msg[] = "hello from the guest";
    std::vector<uint8_t> f = udp_frame(UserNat::GUEST, 3074, UserNat::GATEWAY, port,
                                       reinterpret_cast<const uint8_t*>(msg), sizeof msg, UserNat::GATEWAY_MAC);
    nat.send(f.data(), f.size());
    char buf[256] = {};
    sockaddr_in from = {};
    socklen_t fl = sizeof from;
    int n = int(recvfrom(s, buf, sizeof buf, 0, reinterpret_cast<sockaddr*>(&from), &fl));
    CHECK(n == int(sizeof msg) && memcmp(buf, msg, sizeof msg) == 0);
    CHECK(nat.stat_udp_out == 1);

    const char reply[] = "hello from the host";
    sendto(s, reply, int(sizeof reply), 0, reinterpret_cast<sockaddr*>(&from), fl);
    std::vector<uint8_t> r = next_frame();
    const uint8_t* u = check_udp(r);
    if (u) {
        CHECK(get32(r.data() + ETH_HDR + 12) == UserNat::GATEWAY);   // from the gateway
        CHECK(get32(r.data() + ETH_HDR + 16) == UserNat::GUEST);
        CHECK(get16(u) == port && get16(u + 2) == 3074);
        CHECK(get16(u + 4) == UDP_HDR + sizeof reply);
        CHECK(memcmp(u + UDP_HDR, reply, sizeof reply) == 0);
    }

    // A LAN broadcast (system link) stays inside.
    f = udp_frame(UserNat::GUEST, 3074, 0xFFFFFFFFu, 3074,
                  reinterpret_cast<const uint8_t*>(msg), sizeof msg, UserNat::GATEWAY_MAC);
    nat.send(f.data(), f.size());
    CHECK(nat.stat_udp_out == 1);
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}


// ----- TCP -----
static std::vector<uint8_t> tcp_frame(uint16_t sport, uint16_t dport, uint32_t seq, uint32_t ack, uint8_t flags,
                                      uint16_t window, const uint8_t* data = nullptr, size_t n = 0, bool mss = false) {
    size_t hdr = TCP_HDR + (mss ? 4 : 0);
    std::vector<uint8_t> t(hdr + n, 0);
    put16(t.data(), sport); put16(t.data() + 2, dport);
    put32(t.data() + 4, seq); put32(t.data() + 8, ack);
    t[12] = uint8_t((hdr / 4) << 4); t[13] = flags; put16(t.data() + 14, window);
    if (mss) { t[20] = 2; t[21] = 4; put16(t.data() + 22, 1460); }
    if (n) memcpy(t.data() + hdr, data, n);
    uint8_t pseudo[12];
    put32(pseudo, UserNat::GUEST); put32(pseudo + 4, UserNat::GATEWAY);
    pseudo[8] = 0; pseudo[9] = IP_TCP; put16(pseudo + 10, uint16_t(t.size()));
    put16(t.data() + 16, fold(sum16(t.data(), t.size(), sum16(pseudo, 12))));
    std::vector<uint8_t> f(ETH_HDR + IP_HDR + t.size());
    memcpy(f.data(), UserNat::GATEWAY_MAC, 6);
    memcpy(f.data() + 6, GUEST_MAC, 6);
    put16(f.data() + 12, ETH_IPV4);
    uint8_t* ip = f.data() + ETH_HDR;
    ip[0] = 0x45; put16(ip + 2, uint16_t(IP_HDR + t.size())); ip[8] = 64; ip[9] = IP_TCP;
    put32(ip + 12, UserNat::GUEST); put32(ip + 16, UserNat::GATEWAY);
    put16(ip + 10, fold(sum16(ip, IP_HDR)));
    memcpy(ip + IP_HDR, t.data(), t.size());
    return f;
}

struct Seg { bool ok = false; uint8_t flags = 0; uint32_t seq = 0, ack = 0; std::vector<uint8_t> data; };

// The next frame, as a TCP segment to the guest with valid checksums.
static Seg next_seg() {
    Seg sg;
    std::vector<uint8_t> f = next_frame();
    if (f.size() < ETH_HDR + IP_HDR + TCP_HDR) return sg;
    const uint8_t* ip = f.data() + ETH_HDR;
    if (ip[9] != IP_TCP || fold(sum16(ip, IP_HDR)) != 0) return sg;
    const uint8_t* t = ip + IP_HDR;
    size_t tl = get16(ip + 2) - IP_HDR;
    uint8_t pseudo[12];
    memcpy(pseudo, ip + 12, 8); pseudo[8] = 0; pseudo[9] = IP_TCP; put16(pseudo + 10, uint16_t(tl));
    CHECK(fold(sum16(t, tl, sum16(pseudo, 12))) == 0);
    size_t off = size_t(t[12] >> 4) * 4;
    sg.ok = true; sg.flags = t[13]; sg.seq = get32(t + 4); sg.ack = get32(t + 8);
    sg.data.assign(t + off, t + tl);
    return sg;
}

#ifdef _WIN32
using test_sock = SOCKET;
static void close_test(test_sock s) { closesocket(s); }
#else
using test_sock = int;
static void close_test(test_sock s) { close(s); }
#endif

static void test_tcp(UserNat& nat) {
    printf("TCP through the gateway\n");
    test_sock ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(0x7F000001u);
    CHECK(bind(ls, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0);
    CHECK(listen(ls, 1) == 0);
    socklen_t al = sizeof addr;
    getsockname(ls, reinterpret_cast<sockaddr*>(&addr), &al);
    const uint16_t port = ntohs(addr.sin_port), gport = 40000;

    // Handshake.
    uint32_t gseq = 1000;
    auto f = tcp_frame(gport, port, gseq, 0, TCP_SYN, 1000, nullptr, 0, true);   // a small window
    nat.send(f.data(), f.size());
    Seg sa = next_seg();
    CHECK(sa.ok && sa.flags == (TCP_SYN | TCP_ACK) && sa.ack == gseq + 1);
    uint32_t hseq = sa.seq + 1;
    ++gseq;
    f = tcp_frame(gport, port, gseq, hseq, TCP_ACK, 1000);
    nat.send(f.data(), f.size());
    test_sock hs = accept(ls, nullptr, nullptr);
    CHECK(nat.stat_tcp_connects == 1);

    // Guest to host.
    const char req[] = "GET /news HTTP/1.0\r\n\r\n";
    f = tcp_frame(gport, port, gseq, hseq, TCP_ACK | TCP_PSH, 1000, reinterpret_cast<const uint8_t*>(req), sizeof req - 1);
    nat.send(f.data(), f.size());
    Seg a = next_seg();
    CHECK(a.ok && (a.flags & TCP_ACK) && a.ack == gseq + sizeof req - 1);
    gseq += uint32_t(sizeof req - 1);
    char got[64] = {};
    int n = int(recv(hs, got, sizeof got, 0));
    CHECK(n == int(sizeof req - 1) && memcmp(got, req, sizeof req - 1) == 0);

    // Host to guest: 3000 bytes in MSS-sized segments, 1000 bytes of window
    // at a time; the first segment is ignored once, to see it come again.
    std::vector<uint8_t> body(3000);
    for (size_t i = 0; i < body.size(); ++i) body[i] = uint8_t(i * 7);
    CHECK(send(hs, reinterpret_cast<const char*>(body.data()), int(body.size()), 0) == int(body.size()));
    std::vector<uint8_t> rx;
    bool dropped_once = false;
    while (rx.size() < body.size()) {
        Seg d = next_seg();
        if (!d.ok) { CHECK(false); break; }
        CHECK(d.data.size() <= 1000);                       // within the window
        if (!dropped_once) { dropped_once = true; continue; }   // "lost": wait for it again
        CHECK(d.seq == hseq);
        rx.insert(rx.end(), d.data.begin(), d.data.end());
        hseq += uint32_t(d.data.size());
        f = tcp_frame(gport, port, gseq, hseq, TCP_ACK, 1000);
        nat.send(f.data(), f.size());
    }
    CHECK(rx == body);
    CHECK(nat.stat_tcp_retransmits >= 1);

    // The host closes: FIN after the data; the guest closes too.
#ifdef _WIN32
    shutdown(hs, SD_SEND);
#else
    shutdown(hs, SHUT_WR);
#endif
    Seg fin = next_seg();
    CHECK(fin.ok && (fin.flags & TCP_FIN) && fin.seq == hseq);
    hseq += 1;
    f = tcp_frame(gport, port, gseq, hseq, TCP_ACK | TCP_FIN, 1000);
    nat.send(f.data(), f.size());
    Seg last = next_seg();
    CHECK(last.ok && (last.flags & TCP_ACK) && last.ack == gseq + 1);
    CHECK(recv(hs, got, sizeof got, 0) == 0);              // the guest's FIN reached the host
    close_test(hs);
    close_test(ls);

    // The connection is gone: a stray segment gets a RST.
    f = tcp_frame(gport, port, gseq + 1, hseq, TCP_ACK, 1000);
    nat.send(f.data(), f.size());
    Seg rst = next_seg();
    CHECK(rst.ok && (rst.flags & TCP_RST) && rst.seq == hseq);

    printf("TCP connection refused\n");
    test_sock tmp = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);   // a port nobody listens on
    sockaddr_in a2 = {};
    a2.sin_family = AF_INET;
    a2.sin_addr.s_addr = htonl(0x7F000001u);
    bind(tmp, reinterpret_cast<sockaddr*>(&a2), sizeof a2);
    socklen_t l2 = sizeof a2;
    getsockname(tmp, reinterpret_cast<sockaddr*>(&a2), &l2);
    close_test(tmp);
    f = tcp_frame(40001, ntohs(a2.sin_port), 5000, 0, TCP_SYN, 8192, nullptr, 0, true);
    nat.send(f.data(), f.size());
    Seg refused = next_seg();
    CHECK(refused.ok && refused.flags == (TCP_RST | TCP_ACK) && refused.ack == 5001);
}

int main() {
    UserNat nat;
    nat.deliver = [](const uint8_t* f, size_t n) {
        std::lock_guard<std::mutex> g(got_lock);
        got.emplace_back(f, f + n);
    };
    if (!nat.start()) { printf("FAIL: start\n"); return 1; }
    test_arp(nat);
    test_dhcp(nat);
    test_dns(nat);
    test_udp(nat);
    test_tcp(nat);
    nat.stop();
    {
        std::lock_guard<std::mutex> g(got_lock);
        CHECK(got.empty());                                   // nothing unexpected
    }
    if (g_failures) { printf("%d failure(s)\n", g_failures); return 1; }
    printf("all passed\n");
    return 0;
}
