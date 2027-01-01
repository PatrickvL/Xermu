// ---------------------------------------------------------------------------
// net_tap.hpp — bridged networking for the emulated NIC: its Ethernet frames
// go to and come from a host tap device, which the user has put on a LAN
// segment (a bridge with the host's LAN interface, or with other taps), so
// LAN broadcasts reach other consoles and other instances: system link.
//
// XERMU_NET=tap:NAME.  Off by default; the NAT (net_nat.hpp) is unchanged.
// Xermu only opens an existing tap by name and never creates or configures
// one: that needs privileges and is the user's setup (doc/design/
// xbox-machine.md, "Bridged networking").  Linux so far; Windows (a
// TAP-Windows adapter, or Npcap) and macOS (BPF on a feth pair, or vmnet)
// are described there.
//
// FdFrameLink carries one frame per read() and write() on a descriptor: a
// tap opened with IFF_NO_PI, or a datagram socket (tests).  send() runs on
// the emulation thread and never blocks (a frame the host cannot take now
// is dropped, as on a busy wire); a poll thread hands received frames to
// `deliver` (NvNetState::deliver).
// ---------------------------------------------------------------------------
#pragma once

#include "nvnet.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>

#ifndef _WIN32
#  include <poll.h>
#  include <unistd.h>
#  include <cerrno>
#  include <cstring>
#endif

namespace systems::inline microsoft::xbox {

#ifndef _WIN32
class FdFrameLink : public NetBackend {
public:
    std::function<void(const uint8_t*, size_t)> deliver;   // frames to the guest

    explicit FdFrameLink(int fd) : fd_(fd) {}   // takes the descriptor
    FdFrameLink(const FdFrameLink&) = delete;
    FdFrameLink& operator=(const FdFrameLink&) = delete;
    ~FdFrameLink() override {
        if (running_.exchange(false) && poller_.joinable()) poller_.join();
        if (fd_ >= 0) ::close(fd_);
    }

    void start() {
        running_ = true;
        poller_ = std::thread([this] { poll_loop(); });
    }

    void send(const uint8_t* frame, size_t len) override {
        if (::write(fd_, frame, len) == ssize_t(len)) frames_out_.fetch_add(1, std::memory_order_relaxed);
        else dropped_out_.fetch_add(1, std::memory_order_relaxed);
    }

    Status status() const override {
        Status s;
        s.frames_out = frames_out_.load(std::memory_order_relaxed);
        s.frames_in = frames_in_.load(std::memory_order_relaxed);
        if (const uint32_t d = dropped_out_.load(std::memory_order_relaxed))
            s.last_error = std::to_string(d) + " frames not sent (the host was busy or the device down)";
        return s;
    }

private:
    static constexpr int POLL_MS = 100;   // how often the poll thread looks at running_

    void poll_loop() {
        uint8_t buf[nvnet::MAX_FRAME + 64];
        while (running_.load(std::memory_order_relaxed)) {
            pollfd p{fd_, POLLIN, 0};
            if (::poll(&p, 1, POLL_MS) <= 0) continue;
            const ssize_t n = ::read(fd_, buf, sizeof buf);
            if (n <= 0) {
                if (n < 0 && (errno == EAGAIN || errno == EINTR)) continue;
                std::this_thread::sleep_for(std::chrono::milliseconds(POLL_MS));   // the device went away
                continue;
            }
            frames_in_.fetch_add(1, std::memory_order_relaxed);
            if (deliver) deliver(buf, size_t(n));
        }
    }

    int fd_;
    std::atomic<bool> running_{false};
    std::thread poller_;
    std::atomic<uint32_t> frames_out_{0}, frames_in_{0}, dropped_out_{0};
};

// The existing tap device `name`, opened without packet information and
// non-blocking; -1 with `err` set when there is none, it is a tun device,
// or it is not the user's to open.  Creates nothing.
int open_tap(const std::string& name, std::string& err);
#endif

} // namespace systems::xbox
