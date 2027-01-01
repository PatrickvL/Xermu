// test_net_tap.cpp — bridged networking (net_tap.hpp), without a tap device
// (creating one needs privileges): FdFrameLink over datagram socket pairs
// standing in for a tap, and open_tap's refusals.
//   - A frame the NIC sends reaches the wire unchanged; one from the wire,
//     a broadcast included, reaches `deliver`.
//   - Two links on one wire (two instances on one LAN segment): a
//     broadcast from one arrives at the other, and the NIC of the other
//     receives it (NvNetState::deliver queues it).
//   - open_tap refuses a device that does not exist, and creates none.
//   - XERMU_NET=tap:NAME selects the bridge and names the device.
#include "systems/microsoft/xbox/net_tap.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#ifndef _WIN32
#  include <sys/socket.h>
#endif
#ifdef __linux__
#  include <sys/stat.h>
#endif

using namespace systems::xbox;

static int g_failures = 0;
static void check(bool ok, const char* what) {
    std::printf("  %s: %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++g_failures;
}

#ifndef _WIN32
// A broadcast frame, as a system-link title's discovery packet looks on the
// wire: destination FF:FF:FF:FF:FF:FF, IPv4, some payload.
static std::vector<uint8_t> broadcast_frame(uint8_t tag) {
    std::vector<uint8_t> f(60, 0);
    std::memset(f.data(), 0xFF, 6);
    const uint8_t src[6] = {0x00, 0x50, 0xF2, 0x00, 0x00, tag};
    std::memcpy(f.data() + 6, src, 6);
    f[12] = 0x08;
    f[13] = 0x00;
    for (size_t i = 14; i < f.size(); ++i) f[i] = uint8_t(i ^ tag);
    return f;
}

struct Inbox {
    std::mutex lock;
    std::vector<std::vector<uint8_t>> frames;
    void add(const uint8_t* f, size_t n) {
        std::lock_guard<std::mutex> g(lock);
        frames.emplace_back(f, f + n);
    }
    std::vector<uint8_t> first() {
        std::lock_guard<std::mutex> g(lock);
        return frames.empty() ? std::vector<uint8_t>() : frames[0];
    }
    bool wait_for(size_t count) {
        for (int i = 0; i < 200; ++i) {
            {
                std::lock_guard<std::mutex> g(lock);
                if (frames.size() >= count) return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    }
};

static void test_link() {
    std::printf("A link over a datagram socket (a tap stand-in)\n");
    int sv[2];
    const bool paired = ::socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0;
    check(paired, "socket pair");
    if (!paired) return;
    Inbox in;
    FdFrameLink link(sv[0]);
    link.deliver = [&in](const uint8_t* f, size_t n) { in.add(f, n); };
    link.start();

    const std::vector<uint8_t> out = broadcast_frame(1);
    link.send(out.data(), out.size());
    uint8_t buf[2048];
    const ssize_t n = ::recv(sv[1], buf, sizeof buf, 0);
    check(n == ssize_t(out.size()) && !std::memcmp(buf, out.data(), out.size()), "a sent frame reaches the wire unchanged");

    const std::vector<uint8_t> back = broadcast_frame(2);
    ::send(sv[1], back.data(), back.size(), 0);
    check(in.wait_for(1) && in.first() == back, "a broadcast from the wire reaches deliver unchanged");
    const NetBackend::Status st = link.status();
    check(st.frames_out == 1 && st.frames_in == 1 && st.last_error.empty(), "status counts one frame each way");
    ::close(sv[1]);
}

static void test_two_instances() {
    std::printf("Two instances on one segment\n");
    int sv[2];
    const bool paired = ::socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0;
    check(paired, "socket pair (the segment)");
    if (!paired) return;
    NvNetState nic_b;
    nic_b.reset();
    Inbox seen_b;   // before the links: their poll threads end first
    FdFrameLink a(sv[0]), b(sv[1]);
    b.deliver = [&](const uint8_t* f, size_t n) { nic_b.deliver(f, n); seen_b.add(f, n); };
    a.start();
    b.start();
    const std::vector<uint8_t> hello = broadcast_frame(7);
    a.send(hello.data(), hello.size());
    check(seen_b.wait_for(1) && seen_b.first() == hello, "a broadcast from one instance arrives at the other");
    check(nic_b.rx_queued.load() == 1, "and the other's NIC queues it");
}

#endif

#ifdef __linux__
static void test_open_refusals() {
    std::printf("open_tap\n");
    std::string err;
    const char* name = "xermu-none0";
    check(open_tap(name, err) < 0 && err.find("there is no tap device") != std::string::npos,
          "a device that does not exist is refused");
    struct stat s;
    check(::stat("/sys/class/net/xermu-none0", &s) != 0, "and none is created");
    check(open_tap("", err) < 0 && open_tap("a-name-far-too-long", err) < 0, "an empty or too long name is refused");
}
#endif

static void test_env() {
    std::printf("XERMU_NET\n");
#ifdef _WIN32
    _putenv_s("XERMU_NET", "tap:xermu0");
#else
    setenv("XERMU_NET", "tap:xermu0", 1);
#endif
    check(network_mode_from_env() == NetworkMode::Tap && tap_name_from_env() == "xermu0", "tap:NAME: the bridge to NAME");
#ifdef _WIN32
    _putenv_s("XERMU_NET", "nat");
#else
    setenv("XERMU_NET", "nat", 1);
#endif
    check(network_mode_from_env() == NetworkMode::Nat && tap_name_from_env().empty(), "nat: the NAT, as before");
}

int main() {
#ifndef _WIN32
    test_link();
    test_two_instances();
#  ifdef __linux__
    test_open_refusals();
#  endif
#endif
    test_env();
    std::printf(g_failures ? "FAILED (%d)\n" : "PASS\n", g_failures);
    return g_failures ? 1 : 0;
}
