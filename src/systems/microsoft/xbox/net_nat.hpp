// ---------------------------------------------------------------------------
// net_nat.hpp — a user-mode NAT for the emulated NIC (no privileges, no
// host network configuration), in the manner of QEMU's slirp:
//
//   guest     10.0.2.15/24 (by DHCP)        gateway  10.0.2.2
//   DNS       10.0.2.3                      host loopback = the gateway
//
// - ARP: the gateway and DNS addresses answer with the gateway's MAC.
// - DHCP: DISCOVER / REQUEST answered with OFFER / ACK (address, mask,
//   router, DNS, lease).
// - DNS: A queries to 10.0.2.3 are answered from the host's resolver
//   (getaddrinfo, on a worker thread): no DNS server is built in.
// - UDP: each guest source port gets a host socket; datagrams go to their
//   destination (the gateway's address to 127.0.0.1) and replies come back
//   from wherever they were sent from.  Xbox Live (and so Insignia) runs
//   over UDP: Kerberos on port 88, the security gateway on 3074.
// - TCP: connections the guest opens are made from the host (a SYN starts
//   a non-blocking connect; its outcome is the SYN-ACK or a RST), and the
//   bytes are relayed in order both ways, within the guest's window, with
//   retransmission toward the guest (its receive queue can drop frames).
// - Not yet: ICMP, connections into the guest.  LAN broadcasts (system
//   link) stay inside.
//
// send() runs on the emulation thread; a poll thread services the host
// sockets and hands frames to `deliver` (NvNetState::deliver).
// ---------------------------------------------------------------------------
#pragma once

#include "nvnet.hpp"
#include "cpu/log.hpp"

#include <algorithm>
#include <atomic>
#include <memory>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <fcntl.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <unistd.h>
#  include <cerrno>
#endif

namespace systems::inline microsoft::xbox {

namespace netpkt {
inline uint16_t get16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }
inline uint32_t get32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
inline void put16(uint8_t* p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }
inline void put32(uint8_t* p, uint32_t v) { p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v); }

// Internet checksum over [p, p + n), continuing from `sum`.
inline uint32_t sum16(const uint8_t* p, size_t n, uint32_t sum = 0) {
    for (size_t i = 0; i + 1 < n; i += 2) sum += get16(p + i);
    if (n & 1) sum += uint32_t(p[n - 1]) << 8;
    return sum;
}
inline uint16_t fold(uint32_t sum) {
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return uint16_t(~sum);
}

constexpr uint16_t ETH_IPV4 = 0x0800, ETH_ARP = 0x0806;
constexpr uint8_t  IP_UDP = 17, IP_TCP = 6;
constexpr uint8_t  TCP_FIN = 0x01, TCP_SYN = 0x02, TCP_RST = 0x04, TCP_PSH = 0x08, TCP_ACK = 0x10;
constexpr size_t   TCP_HDR = 20;
constexpr size_t   ETH_HDR = 14, IP_HDR = 20, UDP_HDR = 8;
}

struct UserNat : NetBackend {
    // Addresses (host byte order).
    static constexpr uint32_t NET     = 0x0A000200u;   // 10.0.2.0/24
    static constexpr uint32_t MASK    = 0xFFFFFF00u;
    static constexpr uint32_t GATEWAY = 0x0A000202u;   // 10.0.2.2: the host
    static constexpr uint32_t DNS     = 0x0A000203u;   // 10.0.2.3
    static constexpr uint32_t GUEST   = 0x0A00020Fu;   // 10.0.2.15
    static constexpr uint32_t LEASE_SECONDS = 86400;
    static constexpr uint8_t  GATEWAY_MAC[6] = {0x52, 0x54, 0x00, 0x12, 0x35, 0x02};
    static constexpr int      UDP_IDLE_SECONDS = 120;  // an idle mapping is closed

    std::function<void(const uint8_t*, size_t)> deliver;   // frames to the guest

    UserNat() = default;
    UserNat(const UserNat&) = delete;
    UserNat& operator=(const UserNat&) = delete;
    ~UserNat() override { stop(); }

    bool start() {
#ifdef _WIN32
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
        wsa_started = true;
#endif
        running = true;
        poller = std::thread([this] { poll_loop(); });
        return true;
    }

    void stop() {
        if (running.exchange(false) && poller.joinable()) poller.join();
        for (auto& w : dns_workers) if (w.t.joinable()) w.t.join();
        dns_workers.clear();
        std::lock_guard<std::mutex> g(lock);
        for (auto& [port, m] : udp) close_socket(m.sock);
        udp.clear();
        for (auto& [key, c] : tcp) close_socket(c.sock);
        tcp.clear();
#ifdef _WIN32
        if (wsa_started) WSACleanup();
        wsa_started = false;
#endif
    }

    // A frame from the guest.
    void send(const uint8_t* f, size_t n) override {
        using namespace netpkt;
        if (n < ETH_HDR) return;
        {
            std::lock_guard<std::mutex> g(deliver_lock);
            memcpy(guest_mac, f + 6, 6);
        }
        uint16_t type = get16(f + 12);
        if (type == ETH_ARP) arp(f + ETH_HDR, n - ETH_HDR);
        else if (type == ETH_IPV4) ipv4(f + ETH_HDR, n - ETH_HDR);
    }

    // Statistics (for logs and tests).
    std::atomic<uint32_t> stat_dhcp_acks{0}, stat_dns_queries{0}, stat_udp_out{0}, stat_udp_in{0};
    std::atomic<uint32_t> stat_tcp_connects{0}, stat_tcp_retransmits{0};
    std::atomic<uint32_t> stat_dns_answered{0}, stat_dns_failed{0};

    Status status() const override {
        Status s;
        s.dhcp_leased = stat_dhcp_acks.load() > 0;
        s.dns_answered = stat_dns_answered.load();
        s.dns_failed = stat_dns_failed.load();
        s.udp_out = stat_udp_out.load();
        s.udp_in = stat_udp_in.load();
        s.tcp_connects = stat_tcp_connects.load();
        std::lock_guard<std::mutex> g(error_lock);
        s.last_error = last_error;
        return s;
    }

private:
    mutable std::mutex error_lock;
    std::string last_error;
    void note_error(std::string e) {
        std::lock_guard<std::mutex> g(error_lock);
        last_error = std::move(e);
    }
    static std::string ip_string(uint32_t a) {
        return std::to_string(a >> 24) + "." + std::to_string((a >> 16) & 255) + "." +
               std::to_string((a >> 8) & 255) + "." + std::to_string(a & 255);
    }

#ifdef _WIN32
    using sock_t = SOCKET;
    static constexpr sock_t BAD_SOCK = INVALID_SOCKET;
    static void close_socket(sock_t s) { if (s != BAD_SOCK) closesocket(s); }
    bool wsa_started = false;
#else
    using sock_t = int;
    static constexpr sock_t BAD_SOCK = -1;
    static void close_socket(sock_t s) { if (s != BAD_SOCK) ::close(s); }
#endif

    struct UdpMapping {
        sock_t sock = BAD_SOCK;
        std::chrono::steady_clock::time_point last;
    };

    uint8_t guest_mac[6] = {};
    std::mutex lock;                         // udp, deliver ordering
    std::map<uint16_t, UdpMapping> udp;      // guest source port -> host socket
    std::atomic<bool> running{false};
    std::thread poller;
    struct DnsWorker {
        std::thread t;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::vector<DnsWorker> dns_workers;      // emulation thread only

    // ----- frame building -----
    void emit_ipv4(uint32_t src, uint32_t dst, uint8_t proto, const uint8_t* payload, size_t len) {
        using namespace netpkt;
        std::lock_guard<std::mutex> g(deliver_lock);
        std::vector<uint8_t> f(ETH_HDR + IP_HDR + len);
        memcpy(f.data(), guest_mac, 6);
        memcpy(f.data() + 6, GATEWAY_MAC, 6);
        put16(f.data() + 12, ETH_IPV4);
        uint8_t* ip = f.data() + ETH_HDR;
        ip[0] = 0x45;
        put16(ip + 2, uint16_t(IP_HDR + len));
        put16(ip + 4, ip_id++);
        ip[8] = 64;
        ip[9] = proto;
        put32(ip + 12, src);
        put32(ip + 16, dst);
        put16(ip + 10, fold(sum16(ip, IP_HDR)));
        memcpy(ip + IP_HDR, payload, len);
        if (deliver) deliver(f.data(), f.size());
    }
    void emit_udp(uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport, const uint8_t* data, size_t len) {
        using namespace netpkt;
        std::vector<uint8_t> u(UDP_HDR + len);
        put16(u.data(), sport);
        put16(u.data() + 2, dport);
        put16(u.data() + 4, uint16_t(u.size()));
        memcpy(u.data() + UDP_HDR, data, len);
        uint8_t pseudo[12];
        put32(pseudo, src); put32(pseudo + 4, dst);
        pseudo[8] = 0; pseudo[9] = IP_UDP; put16(pseudo + 10, uint16_t(u.size()));
        uint16_t c = fold(sum16(u.data(), u.size(), sum16(pseudo, 12)));
        put16(u.data() + 6, c ? c : 0xFFFF);
        emit_ipv4(src, dst, IP_UDP, u.data(), u.size());
    }
    std::mutex deliver_lock;
    uint16_t ip_id = 1;

    // ----- ARP -----
    void arp(const uint8_t* a, size_t n) {
        using namespace netpkt;
        if (n < 28 || get16(a) != 1 || get16(a + 2) != ETH_IPV4 || get16(a + 6) != 1) return;   // request
        uint32_t target = get32(a + 24);
        if (target != GATEWAY && target != DNS) return;
        std::vector<uint8_t> f(ETH_HDR + 28);
        memcpy(f.data(), a + 8, 6);
        memcpy(f.data() + 6, GATEWAY_MAC, 6);
        put16(f.data() + 12, ETH_ARP);
        uint8_t* r = f.data() + ETH_HDR;
        put16(r, 1); put16(r + 2, ETH_IPV4); r[4] = 6; r[5] = 4; put16(r + 6, 2);   // reply
        memcpy(r + 8, GATEWAY_MAC, 6);
        put32(r + 14, target);
        memcpy(r + 18, a + 8, 6);
        memcpy(r + 24, a + 14, 4);
        std::lock_guard<std::mutex> g(deliver_lock);
        if (deliver) deliver(f.data(), f.size());
    }

    // ----- IPv4 / UDP -----
    void ipv4(const uint8_t* ip, size_t n) {
        using namespace netpkt;
        if (n < IP_HDR || (ip[0] >> 4) != 4) return;
        size_t ihl = size_t(ip[0] & 0xF) * 4, total = get16(ip + 2);
        if (ihl < IP_HDR || total > n || total < ihl) return;
        if (get16(ip + 6) & 0x3FFF) return;                     // fragments: not handled
        uint32_t src = get32(ip + 12), dst = get32(ip + 16);
        if (ip[9] == IP_TCP) {
            if ((dst & MASK) == NET && dst != GATEWAY) return;       // nobody else on this LAN
            if (dst == 0xFFFFFFFFu || (dst & ~MASK) == ~MASK) return;
            tcp_in(src, dst, ip + ihl, total - ihl);
            return;
        }
        if (ip[9] != IP_UDP || total < ihl + UDP_HDR) return;
        const uint8_t* u = ip + ihl;
        uint16_t sport = get16(u), dport = get16(u + 2), ulen = get16(u + 4);
        if (ulen < UDP_HDR || ihl + ulen > total) return;
        const uint8_t* data = u + UDP_HDR;
        size_t dlen = ulen - UDP_HDR;
        if (dport == 67) { dhcp(data, dlen); return; }
        if (dst == DNS && dport == 53) { dns(sport, data, dlen); return; }
        if (dst == 0xFFFFFFFFu || (dst & ~MASK) == ~MASK) return;   // LAN broadcasts stay inside
        if ((dst & MASK) == NET && dst != GATEWAY) return;           // nobody else on this LAN
        udp_out(src, sport, dst, dport, data, dlen);
    }

    // ----- DHCP (RFC 2131) -----
    void dhcp(const uint8_t* d, size_t n) {
        using namespace netpkt;
        if (n < 240 || d[0] != 1 || get32(d + 236) != 0x63825363u) return;   // BOOTREQUEST, cookie
        uint8_t type = 0;
        for (size_t i = 240; i < n && d[i] != 255;) {
            if (d[i] == 0) { ++i; continue; }
            if (i + 1 >= n || i + 2 + d[i + 1] > n) break;
            if (d[i] == 53 && d[i + 1] >= 1) type = d[i + 2];
            i += 2 + d[i + 1];
        }
        uint8_t reply_type = type == 1 ? 2 : type == 3 ? 5 : 0;   // DISCOVER→OFFER, REQUEST→ACK
        if (!reply_type) return;
        std::vector<uint8_t> r(240, 0);
        r[0] = 2; r[1] = 1; r[2] = 6;                           // BOOTREPLY, Ethernet
        memcpy(r.data() + 4, d + 4, 4);                         // xid
        memcpy(r.data() + 10, d + 10, 2);                       // flags
        put32(r.data() + 16, GUEST);                            // yiaddr
        put32(r.data() + 20, GATEWAY);                          // siaddr
        memcpy(r.data() + 28, d + 28, 16);                      // chaddr
        put32(r.data() + 236, 0x63825363u);
        auto opt = [&](uint8_t code, uint32_t v, uint8_t len = 4) {
            r.push_back(code); r.push_back(len);
            for (int i = len - 1; i >= 0; --i) r.push_back(uint8_t(v >> (i * 8)));
        };
        opt(53, reply_type, 1);
        opt(54, GATEWAY);                                       // server identifier
        opt(51, LEASE_SECONDS);
        opt(1, MASK);
        opt(3, GATEWAY);                                        // router
        opt(6, DNS);
        r.push_back(255);
        r.resize(std::max<size_t>(r.size(), 300), 0);
        if (reply_type == 5 && stat_dhcp_acks++ == 0)
            xlog::print(xlog::Level::info, "[net] DHCP: 10.0.2.15 leased to %02X:%02X:%02X:%02X:%02X:%02X\n",
                        d[28], d[29], d[30], d[31], d[32], d[33]);
        emit_udp(GATEWAY, 67, 0xFFFFFFFFu, 68, r.data(), r.size());
    }

    // ----- DNS: A queries answered from the host resolver -----
    void dns(uint16_t sport, const uint8_t* q, size_t n) {
        using namespace netpkt;
        if (n < 12 || get16(q + 4) != 1) return;               // exactly one question
        size_t i = 12;
        std::string name;
        while (i < n && q[i]) {
            uint8_t len = q[i];
            if (len > 63 || i + 1 + len > n) return;
            if (!name.empty()) name += '.';
            name.append(reinterpret_cast<const char*>(q + i + 1), len);
            i += 1 + len;
        }
        if (i + 5 > n) return;
        uint16_t qtype = get16(q + i + 1), qclass = get16(q + i + 3);
        std::vector<uint8_t> query(q, q + i + 5);               // header + question
        ++stat_dns_queries;
        for (auto it = dns_workers.begin(); it != dns_workers.end();) {   // reap finished lookups
            if (*it->done) { it->t.join(); it = dns_workers.erase(it); } else ++it;
        }
        auto done = std::make_shared<std::atomic<bool>>(false);
        dns_workers.push_back({std::thread([this, sport, name, qtype, qclass, query, done] {
            std::vector<uint32_t> addrs;
            if (qtype == 1 && qclass == 1) {
                addrinfo hints = {}, *res = nullptr;
                hints.ai_family = AF_INET;
                hints.ai_socktype = SOCK_DGRAM;
                if (getaddrinfo(name.c_str(), nullptr, &hints, &res) == 0) {
                    for (addrinfo* a = res; a && addrs.size() < 8; a = a->ai_next) {
                        uint32_t v = ntohl(reinterpret_cast<sockaddr_in*>(a->ai_addr)->sin_addr.s_addr);
                        if (std::find(addrs.begin(), addrs.end(), v) == addrs.end()) addrs.push_back(v);
                    }
                    freeaddrinfo(res);
                }
            }
            xlog::print(xlog::Level::info, "[net] DNS: %s -> %u address(es)\n", name.c_str(), unsigned(addrs.size()));
            if (qtype == 1 && qclass == 1) {
                if (addrs.empty()) { ++stat_dns_failed; note_error("DNS: " + name + " not found"); }
                else ++stat_dns_answered;
            }
            std::vector<uint8_t> r = query;
            r[2] = 0x81 | (query[2] & 0x01);                    // response, opcode 0, RD copied
            r[3] = 0x80 | (addrs.empty() && qtype == 1 ? 3 : 0);   // RA; NXDOMAIN when nothing
            put16(r.data() + 6, uint16_t(addrs.size()));
            put16(r.data() + 8, 0);
            put16(r.data() + 10, 0);
            for (uint32_t a : addrs) {
                const uint8_t rr[16] = {0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4,
                                        uint8_t(a >> 24), uint8_t(a >> 16), uint8_t(a >> 8), uint8_t(a)};
                r.insert(r.end(), rr, rr + 16);
            }
            if (running) emit_udp(DNS, 53, GUEST, sport, r.data(), r.size());
            *done = true;
        }), done});
    }

    // ----- UDP NAT -----
    void udp_out(uint32_t /*src*/, uint16_t sport, uint32_t dst, uint16_t dport, const uint8_t* data, size_t n) {
        std::lock_guard<std::mutex> g(lock);
        auto it = udp.find(sport);
        if (it == udp.end()) {
            sock_t s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (s == BAD_SOCK) { note_error("UDP: cannot open a host socket"); return; }
            sockaddr_in any = {};
            any.sin_family = AF_INET;
            if (bind(s, reinterpret_cast<sockaddr*>(&any), sizeof any) != 0) {
                close_socket(s);
                note_error("UDP: cannot bind a host socket");
                return;
            }
#ifdef _WIN32
            u_long nb = 1;
            ioctlsocket(s, FIONBIO, &nb);
#else
            fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
#endif
            it = udp.emplace(sport, UdpMapping{s, {}}).first;
        }
        it->second.last = std::chrono::steady_clock::now();
        sockaddr_in to = {};
        to.sin_family = AF_INET;
        to.sin_port = htons(dport);
        to.sin_addr.s_addr = htonl(dst == GATEWAY ? 0x7F000001u : dst);   // the gateway is the host
        if (sendto(it->second.sock, reinterpret_cast<const char*>(data), int(n), 0,
                   reinterpret_cast<sockaddr*>(&to), sizeof to) < 0 && !would_block())
            note_error("UDP: send to " + ip_string(dst) + ":" + std::to_string(dport) + " failed");
        ++stat_udp_out;
    }


    // ----- TCP NAT -----
    struct TcpConn {
        enum State { CONNECTING, ESTABLISHED } state = CONNECTING;
        sock_t   sock = BAD_SOCK;
        uint32_t remote = 0;                 // the guest's destination
        uint16_t remote_port = 0, guest_port = 0;
        uint32_t rcv_nxt = 0;                // next byte expected from the guest
        uint32_t snd_una = 0, snd_nxt = 0;   // toward the guest: oldest unacknowledged, next new
        uint32_t guest_window = 0;
        uint16_t mss = 536;                  // the guest's (from its SYN), at most 1460
        std::vector<uint8_t> to_guest;       // host bytes from snd_una on
        std::vector<uint8_t> to_host;        // guest bytes the host socket has not taken
        bool guest_fin = false;              // the guest is done sending
        bool host_eof = false;               // the host is done sending
        bool fin_sent = false;               // our FIN occupies the sequence number before snd_nxt
        bool host_shut = false;              // shutdown(SHUT_WR) done
        std::chrono::steady_clock::time_point last_send, last_activity;
    };
    static constexpr size_t TCP_BUFFER = 256 * 1024;   // per direction
    static constexpr int    TCP_RTO_MS = 300;
    static constexpr int    TCP_IDLE_SECONDS = 600;
    std::map<uint64_t, TcpConn> tcp;                   // under `lock`
    uint32_t tcp_iss = 0x1000;

    static uint64_t tcp_key(uint16_t guest_port, uint32_t remote, uint16_t remote_port) {
        return uint64_t(guest_port) << 48 | uint64_t(remote_port) << 32 | remote;
    }
    static bool seq_lt(uint32_t a, uint32_t b) { return int32_t(a - b) < 0; }
    static bool seq_le(uint32_t a, uint32_t b) { return int32_t(a - b) <= 0; }

    static void set_nonblocking(sock_t s) {
#ifdef _WIN32
        u_long nb = 1;
        ioctlsocket(s, FIONBIO, &nb);
#else
        fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
#endif
    }
    static bool would_block() {
#ifdef _WIN32
        int e = WSAGetLastError();
        return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS;
#else
        return errno == EWOULDBLOCK || errno == EAGAIN || errno == EINPROGRESS;
#endif
    }

    void emit_tcp(const TcpConn& c, uint8_t flags, uint32_t seq, const uint8_t* data, size_t len) {
        using namespace netpkt;
        bool syn = flags & TCP_SYN;
        size_t hdr = TCP_HDR + (syn ? 4 : 0);
        std::vector<uint8_t> t(hdr + len, 0);
        put16(t.data(), c.remote_port);
        put16(t.data() + 2, c.guest_port);
        put32(t.data() + 4, seq);
        put32(t.data() + 8, (flags & TCP_ACK) ? c.rcv_nxt : 0);
        t[12] = uint8_t((hdr / 4) << 4);
        t[13] = flags;
        size_t pending = c.to_host.size();
        put16(t.data() + 14, uint16_t(pending >= 65535 ? 0 : 65535 - pending));   // our window
        if (syn) { t[20] = 2; t[21] = 4; put16(t.data() + 22, 1460); }            // MSS option
        if (len) memcpy(t.data() + hdr, data, len);
        uint32_t src = c.remote == GATEWAY ? GATEWAY : c.remote;
        uint8_t pseudo[12];
        put32(pseudo, src); put32(pseudo + 4, GUEST);
        pseudo[8] = 0; pseudo[9] = IP_TCP; put16(pseudo + 10, uint16_t(t.size()));
        put16(t.data() + 16, fold(sum16(t.data(), t.size(), sum16(pseudo, 12))));
        emit_ipv4(src, GUEST, IP_TCP, t.data(), t.size());
    }
    // A RST for a segment without a connection (RFC 793).
    void emit_rst(uint32_t remote, uint16_t remote_port, uint16_t guest_port, uint32_t seq, uint32_t ack, bool ack_valid) {
        TcpConn c;
        c.remote = remote; c.remote_port = remote_port; c.guest_port = guest_port;
        c.rcv_nxt = ack;
        c.to_host.resize(65535);                       // window 0
        emit_tcp(c, ack_valid ? uint8_t(netpkt::TCP_RST | netpkt::TCP_ACK) : netpkt::TCP_RST, seq, nullptr, 0);
    }

    void tcp_in(uint32_t /*src*/, uint32_t dst, const uint8_t* t, size_t n) {
        using namespace netpkt;
        if (n < TCP_HDR) return;
        size_t off = size_t(t[12] >> 4) * 4;
        if (off < TCP_HDR || off > n) return;
        uint16_t sport = get16(t), dport = get16(t + 2);
        uint32_t seq = get32(t + 4), ack = get32(t + 8);
        uint8_t flags = t[13];
        uint32_t window = get16(t + 14);
        const uint8_t* data = t + off;
        size_t len = n - off;
        uint16_t mss = 536;
        for (size_t i = TCP_HDR; i + 1 < off;) {                 // options: MSS only
            if (t[i] == 0) break;
            if (t[i] == 1) { ++i; continue; }
            if (t[i + 1] < 2 || i + t[i + 1] > off) break;
            if (t[i] == 2 && t[i + 1] == 4) mss = get16(t + i + 2);
            i += t[i + 1];
        }

        std::lock_guard<std::mutex> g(lock);
        uint64_t key = tcp_key(sport, dst, dport);
        auto it = tcp.find(key);
        auto now = std::chrono::steady_clock::now();

        if ((flags & TCP_SYN) && !(flags & TCP_ACK)) {
            if (it != tcp.end()) {
                // A retransmitted SYN: the SYN-ACK was lost (or is pending).
                if (it->second.state == TcpConn::ESTABLISHED && it->second.snd_una == it->second.snd_nxt &&
                    it->second.to_guest.empty())
                    emit_tcp(it->second, TCP_SYN | TCP_ACK, it->second.snd_una - 1, nullptr, 0);
                return;
            }
            sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            if (s == BAD_SOCK) {
                note_error("TCP: cannot open a host socket");
                emit_rst(dst, dport, sport, 0, seq + 1, true);
                return;
            }
            set_nonblocking(s);
            sockaddr_in to = {};
            to.sin_family = AF_INET;
            to.sin_port = htons(dport);
            to.sin_addr.s_addr = htonl(dst == GATEWAY ? 0x7F000001u : dst);
            if (connect(s, reinterpret_cast<sockaddr*>(&to), sizeof to) != 0 && !would_block()) {
                close_socket(s);
                note_error("TCP: connecting to " + ip_string(dst) + ":" + std::to_string(dport) + " failed");
                emit_rst(dst, dport, sport, 0, seq + 1, true);
                return;
            }
            TcpConn c;
            c.sock = s;
            c.remote = dst; c.remote_port = dport; c.guest_port = sport;
            c.rcv_nxt = seq + 1;
            tcp_iss += 0x10000;
            c.snd_una = c.snd_nxt = tcp_iss + 1;                 // the SYN-ACK takes tcp_iss
            c.guest_window = window;
            c.mss = uint16_t(std::min<uint32_t>(std::max<uint32_t>(mss, 64), 1460));
            c.last_activity = c.last_send = now;
            tcp.emplace(key, std::move(c));
            ++stat_tcp_connects;
            return;                                              // the SYN-ACK waits for the connect
        }

        if (it == tcp.end()) {
            if (!(flags & TCP_RST))
                emit_rst(dst, dport, sport, (flags & TCP_ACK) ? ack : 0, seq + uint32_t(len) + ((flags & TCP_FIN) ? 1 : 0),
                         !(flags & TCP_ACK));
            return;
        }
        TcpConn& c = it->second;
        c.last_activity = now;
        if (flags & TCP_RST) { close_socket(c.sock); tcp.erase(it); return; }
        if (c.state == TcpConn::CONNECTING) return;              // nothing to acknowledge yet

        if (flags & TCP_ACK) {
            if (seq_lt(c.snd_una, ack) && seq_le(ack, c.snd_nxt)) {
                uint32_t acked = ack - c.snd_una;
                size_t data_acked = (std::min<size_t>)(acked, c.to_guest.size());
                c.to_guest.erase(c.to_guest.begin(), c.to_guest.begin() + ptrdiff_t(data_acked));
                c.snd_una = ack;
            }
            c.guest_window = window;
        }
        bool ack_now = false;
        if (len) {
            if (seq == c.rcv_nxt && c.to_host.size() + len <= TCP_BUFFER) {
                c.to_host.insert(c.to_host.end(), data, data + len);
                c.rcv_nxt += uint32_t(len);
            }
            ack_now = true;                                      // in order or not: (re)acknowledge
        }
        if ((flags & TCP_FIN) && seq + uint32_t(len) == c.rcv_nxt && !c.guest_fin) {
            c.rcv_nxt += 1;
            c.guest_fin = true;
            ack_now = true;
        }
        flush_to_host(c);
        if (ack_now) emit_tcp(c, TCP_ACK, c.snd_nxt, nullptr, 0);
        push_to_guest(c, now);
        if (tcp_done(c)) { close_socket(c.sock); tcp.erase(it); }
    }

    void flush_to_host(TcpConn& c) {
        while (!c.to_host.empty()) {
            int sent = int(::send(c.sock, reinterpret_cast<const char*>(c.to_host.data()), int(c.to_host.size()), 0));
            if (sent <= 0) break;
            c.to_host.erase(c.to_host.begin(), c.to_host.begin() + sent);
        }
        if (c.guest_fin && c.to_host.empty() && !c.host_shut) {
#ifdef _WIN32
            shutdown(c.sock, SD_SEND);
#else
            shutdown(c.sock, SHUT_WR);
#endif
            c.host_shut = true;
        }
    }

    // Send what the guest's window allows; FIN once the host's data is all out.
    void push_to_guest(TcpConn& c, std::chrono::steady_clock::time_point now) {
        using namespace netpkt;
        if (c.state != TcpConn::ESTABLISHED) return;
        for (;;) {
            size_t sent = size_t(c.snd_nxt - c.snd_una) - (c.fin_sent ? 1 : 0);
            if (sent >= c.to_guest.size()) break;
            size_t in_flight = sent;
            if (in_flight >= c.guest_window) break;
            size_t chunk = (std::min)({c.to_guest.size() - sent, size_t(c.mss), size_t(c.guest_window) - in_flight});
            emit_tcp(c, TCP_ACK | TCP_PSH, c.snd_nxt, c.to_guest.data() + sent, chunk);
            c.snd_nxt += uint32_t(chunk);
            c.last_send = now;
        }
        size_t sent = size_t(c.snd_nxt - c.snd_una) - (c.fin_sent ? 1 : 0);
        if (c.host_eof && !c.fin_sent && sent == c.to_guest.size()) {
            emit_tcp(c, TCP_FIN | TCP_ACK, c.snd_nxt, nullptr, 0);
            c.snd_nxt += 1;
            c.fin_sent = true;
            c.last_send = now;
        }
    }

    // Both sides finished and everything acknowledged.
    static bool tcp_done(const TcpConn& c) {
        return c.guest_fin && c.fin_sent && c.snd_una == c.snd_nxt && c.to_host.empty();
    }

    // Poll-thread work for one connection after poll(); false: drop it.
    bool tcp_service(TcpConn& c, short revents, std::vector<uint8_t>& buf, std::chrono::steady_clock::time_point now) {
        using namespace netpkt;
        if (c.state == TcpConn::CONNECTING) {
            if (!(revents & (POLLOUT | POLLERR | POLLHUP))) return true;
            int err = 0;
            socklen_t el = sizeof err;
            getsockopt(c.sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &el);
            if (err || (revents & (POLLERR | POLLHUP))) {
                emit_rst(c.remote, c.remote_port, c.guest_port, 0, c.rcv_nxt, true);
                return false;
            }
            c.state = TcpConn::ESTABLISHED;
            emit_tcp(c, TCP_SYN | TCP_ACK, c.snd_una - 1, nullptr, 0);
            c.last_send = now;
            return true;
        }
        if ((revents & (POLLIN | POLLHUP | POLLERR)) && !c.host_eof) {
            while (c.to_guest.size() < TCP_BUFFER) {
                int got = int(recv(c.sock, reinterpret_cast<char*>(buf.data()),
                                   int((std::min)(buf.size(), TCP_BUFFER - c.to_guest.size())), 0));
                if (got > 0) { c.to_guest.insert(c.to_guest.end(), buf.data(), buf.data() + got); continue; }
                if (got == 0 || !would_block()) c.host_eof = true;   // closed (or failed): FIN after the data
                break;
            }
            c.last_activity = now;
        }
        if (revents & POLLOUT) flush_to_host(c);
        // Retransmission: back to the oldest unacknowledged byte.
        if (c.snd_una != c.snd_nxt && now - c.last_send > std::chrono::milliseconds(TCP_RTO_MS)) {
            c.snd_nxt = c.snd_una;
            c.fin_sent = false;
            ++stat_tcp_retransmits;
        }
        push_to_guest(c, now);
        if (tcp_done(c)) return false;
        return now - c.last_activity < std::chrono::seconds(TCP_IDLE_SECONDS);
    }

    void poll_loop() {
        std::vector<uint8_t> buf(65536);
        struct Watch { bool is_tcp; uint64_t key; sock_t sock; short events; };
        while (running) {
            std::vector<Watch> w;
            {
                std::lock_guard<std::mutex> g(lock);
                auto now = std::chrono::steady_clock::now();
                for (auto it = udp.begin(); it != udp.end();) {
                    if (now - it->second.last > std::chrono::seconds(UDP_IDLE_SECONDS)) {
                        close_socket(it->second.sock);
                        it = udp.erase(it);
                    } else {
                        w.push_back({false, it->first, it->second.sock, POLLIN});
                        ++it;
                    }
                }
                for (auto& [key, c] : tcp) {
                    short ev = 0;
                    if (c.state == TcpConn::CONNECTING || !c.to_host.empty()) ev |= POLLOUT;
                    if (c.state == TcpConn::ESTABLISHED && !c.host_eof && c.to_guest.size() < TCP_BUFFER) ev |= POLLIN;
                    w.push_back({true, key, c.sock, ev});
                }
            }
            if (w.empty()) { std::this_thread::sleep_for(std::chrono::milliseconds(5)); continue; }
#ifdef _WIN32
            std::vector<WSAPOLLFD> pfd(w.size());
            for (size_t i = 0; i < w.size(); ++i) {
                short ev = 0;
                if (w[i].events & POLLIN) ev |= POLLRDNORM;
                if (w[i].events & POLLOUT) ev |= POLLWRNORM;
                pfd[i] = { w[i].sock, ev, 0 };
            }
            WSAPoll(pfd.data(), ULONG(pfd.size()), 10);
#else
            std::vector<pollfd> pfd(w.size());
            for (size_t i = 0; i < w.size(); ++i) pfd[i] = { w[i].sock, w[i].events, 0 };
            ::poll(pfd.data(), nfds_t(pfd.size()), 10);
#endif
            auto now = std::chrono::steady_clock::now();
            for (size_t i = 0; i < w.size(); ++i) {
                short rev = pfd[i].revents;
                if (w[i].is_tcp) {
                    std::lock_guard<std::mutex> g(lock);         // timers run even without events
                    auto it = tcp.find(w[i].key);
                    if (it != tcp.end() && it->second.sock == w[i].sock && !tcp_service(it->second, rev, buf, now)) {
                        close_socket(it->second.sock);
                        tcp.erase(it);
                    }
                    continue;
                }
                if (!(rev & POLLIN)) continue;
                for (;;) {
                    sockaddr_in from = {};
                    socklen_t fl = sizeof from;
                    int got = int(recvfrom(w[i].sock, reinterpret_cast<char*>(buf.data()), int(buf.size()), 0,
                                           reinterpret_cast<sockaddr*>(&from), &fl));
                    if (got < 0) break;
                    uint32_t src = ntohl(from.sin_addr.s_addr);
                    if (src == 0x7F000001u) src = GATEWAY;      // the host is the gateway
                    size_t max_payload = nvnet::MAX_FRAME - netpkt::ETH_HDR - netpkt::IP_HDR - netpkt::UDP_HDR;
                    if (size_t(got) > max_payload) continue;     // would need IP fragments
                    emit_udp(src, ntohs(from.sin_port), GUEST, uint16_t(w[i].key), buf.data(), size_t(got));
                    ++stat_udp_in;
                }
            }
        }
    }
};

} // namespace systems::xbox
