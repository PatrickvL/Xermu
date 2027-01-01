#pragma once
// ---------------------------------------------------------------------------
// usb_passthrough.hpp — a host USB device in an emulated USB port: the
// guest's control requests go to the device as they are, its interrupt
// endpoints are read and written by worker threads, so the guest's
// polling never waits for the host.
//
// HostUsbDevice is the host side: libusb (host_libusb.hpp, Linux) or a
// fake (tests).  Local to the emulation: SET_ADDRESS (the guest's bus
// address), and the configuration the guest picks (set on the host
// device too, with its interfaces claimed).  Interrupt IN data the guest
// has not taken yet waits in a small queue per endpoint (the oldest goes
// when it is full); the guest sees NAK while it is empty.  Interrupt OUT
// data is queued and sent in order.  Bulk and isochronous endpoints are
// not carried (no XID device has them).
//
// Timing: a control request blocks the emulation thread until the host
// device answers (enumeration, and the few requests titles send later);
// interrupt data arrives on the host's schedule, so a run with a host
// device is not reproducible.
// ---------------------------------------------------------------------------
#include "devices/usb/usb_device.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace device::usb {

// One opened host device.
struct HostUsbDevice {
    virtual ~HostUsbDevice() = default;
    virtual bool low_speed() const = 0;
    // A control transfer; bytes moved, or -1 (a stall or an error).
    virtual int control(uint8_t request_type, uint8_t request, uint16_t value, uint16_t index,
                        uint8_t* data, uint16_t len) = 0;
    virtual bool set_configuration(uint8_t config) = 0;
    virtual bool claim_interface(uint8_t iface) = 0;
    virtual void release_interface(uint8_t iface) = 0;
    // An interrupt transfer on `ep` (bit 7: IN): bytes moved (0 when the
    // timeout passed first), or -1 on an error.
    virtual int interrupt(uint8_t ep, uint8_t* data, int len, unsigned timeout_ms) = 0;
};

class UsbPassthrough : public UsbDevice {
public:
    static constexpr size_t kQueue = 8;           // packets per endpoint
    static constexpr unsigned kPollMs = 50;       // a worker's longest wait

    explicit UsbPassthrough(std::unique_ptr<HostUsbDevice> host) : host_(std::move(host)) {
        low_speed = host_->low_speed();
    }
    ~UsbPassthrough() override { stop(); }

    const char* host_device() const override { return "a host USB device passed through"; }

    void reset() override {
        stop();
        UsbDevice::reset();
    }

protected:
    int descriptor(uint8_t type, uint8_t index, uint8_t* data, int max) override {
        return host_->control(DIR_IN, GET_DESCRIPTOR, uint16_t(type << 8 | index), 0, data, uint16_t(max));
    }

    int control(const uint8_t s[8], uint8_t* data, int len) override {
        const uint16_t value = uint16_t(s[2] | (s[3] << 8)), index = uint16_t(s[4] | (s[5] << 8));
        if ((s[0] & TYPE_MASK) == TYPE_STANDARD && (s[0] & RECIP_MASK) == RECIP_DEVICE) {
            if (s[1] == SET_ADDRESS) return UsbDevice::control(s, data, len);
            if (s[1] == SET_CONFIGURATION) return configure(uint8_t(value)) ? 0 : -1;
            if (s[1] == GET_CONFIGURATION) return UsbDevice::control(s, data, len);
        }
        return host_->control(s[0], s[1], value, index, data, uint16_t(len));
    }

    UsbStatus data_in(uint8_t ep, uint8_t* buf, int max, int& len) override {
        len = 0;
        Pipe* p = pipe(uint8_t(ep | DIR_IN));
        if (!p) return UsbStatus::stall;
        std::lock_guard<std::mutex> g(lock_);
        if (p->packets.empty()) return p->failed ? UsbStatus::stall : UsbStatus::nak;
        const std::vector<uint8_t>& pk = p->packets.front();
        len = int(pk.size()) < max ? int(pk.size()) : max;
        std::copy(pk.begin(), pk.begin() + len, buf);
        p->packets.pop_front();
        return UsbStatus::ack;
    }

    UsbStatus data_out(uint8_t ep, const uint8_t* buf, int len) override {
        Pipe* p = pipe(ep);
        if (!p) return UsbStatus::stall;
        {
            std::lock_guard<std::mutex> g(lock_);
            if (p->failed) return UsbStatus::stall;
            if (p->packets.size() >= kQueue) return UsbStatus::nak;
            p->packets.emplace_back(buf, buf + len);
        }
        wake_.notify_all();
        return UsbStatus::ack;
    }

private:
    struct Pipe {
        uint8_t ep = 0;           // address, bit 7 IN
        uint16_t max_packet = 0;
        std::deque<std::vector<uint8_t>> packets;
        bool failed = false;      // the host device refused it: STALL from now on
    };

    std::unique_ptr<HostUsbDevice> host_;
    std::vector<Pipe> pipes_;         // fixed while workers run
    std::vector<uint8_t> claimed_;
    std::vector<std::thread> workers_;
    std::atomic<bool> running_{false};
    std::mutex lock_;
    std::condition_variable wake_;

    Pipe* pipe(uint8_t ep) {
        if (!configuration) return nullptr;
        for (Pipe& p : pipes_) if (p.ep == ep) return &p;
        return nullptr;
    }

    // SET_CONFIGURATION: on the host device too, its interfaces claimed and
    // its interrupt endpoints served (config 0: back to none).
    bool configure(uint8_t config) {
        stop();
        configuration = 0;
        if (!host_->set_configuration(config)) return false;
        configuration = config;
        if (!config) return true;
        std::array<uint8_t, 512> d{};
        const int n = host_->control(DIR_IN, GET_DESCRIPTOR, uint16_t(DT_CONFIG << 8), 0, d.data(), uint16_t(d.size()));
        for (int at = 0; at + 2 <= n && d[size_t(at)] >= 2; at += d[size_t(at)]) {
            const uint8_t* e = &d[size_t(at)];
            if (e[1] == 4 && at + 9 <= n) {                                   // interface
                bool have = false;
                for (uint8_t c : claimed_) have |= c == e[2];
                if (!have && host_->claim_interface(e[2])) claimed_.push_back(e[2]);
            } else if (e[1] == 5 && at + 7 <= n && (e[3] & 3) == 3) {       // interrupt endpoint
                Pipe p;
                p.ep = e[2];
                p.max_packet = uint16_t(e[4] | (e[5] << 8));
                pipes_.push_back(std::move(p));
            }
        }
        running_ = true;
        for (size_t i = 0; i < pipes_.size(); ++i)
            workers_.emplace_back([this, i] { pipes_[i].ep & DIR_IN ? read_loop(pipes_[i]) : write_loop(pipes_[i]); });
        return true;
    }

    void stop() {
        running_ = false;
        wake_.notify_all();
        for (std::thread& t : workers_) t.join();
        workers_.clear();
        pipes_.clear();
        for (uint8_t c : claimed_) host_->release_interface(c);
        claimed_.clear();
    }

    void read_loop(Pipe& p) {
        std::vector<uint8_t> buf(p.max_packet ? p.max_packet : 64);
        while (running_) {
            const int n = host_->interrupt(p.ep, buf.data(), int(buf.size()), kPollMs);
            std::lock_guard<std::mutex> g(lock_);
            if (n < 0) { p.failed = true; return; }
            if (n == 0) continue;
            if (p.packets.size() >= kQueue) p.packets.pop_front();
            p.packets.emplace_back(buf.begin(), buf.begin() + n);
        }
    }

    void write_loop(Pipe& p) {
        std::unique_lock<std::mutex> g(lock_);
        while (running_) {
            if (p.packets.empty()) { wake_.wait_for(g, std::chrono::milliseconds(kPollMs)); continue; }
            std::vector<uint8_t> pk = std::move(p.packets.front());
            p.packets.pop_front();
            g.unlock();
            const int n = host_->interrupt(p.ep, pk.data(), int(pk.size()), 1000);
            g.lock();
            if (n < 0) { p.failed = true; return; }
        }
    }
};

} // namespace device::usb
