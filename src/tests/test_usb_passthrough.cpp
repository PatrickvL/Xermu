// test_usb_passthrough.cpp — devices in controller ports instead of the
// controller: a host USB device passed through (usb_passthrough.hpp, over a
// fake host device: no libusb, no hardware) and the Steel Battalion
// controller (steel_battalion.hpp, frontend/sbc_map.hpp).
//   - Passthrough: requests reach the host device as sent, SET_ADDRESS stays
//     local, SET_CONFIGURATION configures the host device and claims its
//     interfaces, interrupt IN data queues (NAK while empty, the oldest goes
//     when full), interrupt OUT data reaches the host device in order, a
//     failing host endpoint STALLs, a bus reset releases the interfaces.
//   - Steel Battalion: descriptors and report fields where the layout puts
//     them; output reports reach the LED levels; --sbc values and the pad
//     mapping.
//   - XboxOptions::port_devices: plugging, giving a port back, bad specs.
#include "devices/usb/host_libusb.hpp"
#include "devices/usb/steel_battalion.hpp"
#include "devices/usb/usb_passthrough.hpp"
#include "frontend/sbc_map.hpp"
#include "systems/microsoft/xbox/xbox_system.hpp"
#include "test_executor.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

using namespace device::usb;

namespace {

int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("  %s: %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++g_failures;
}

// ----------------------------------------------------------------------------
// A host device: a gamepad-like function with interrupt EP1 IN and EP2 OUT.
struct FakeHost : HostUsbDevice {
    struct Log {
        std::mutex m;
        std::vector<std::vector<uint8_t>> control;   // setup bytes of each control request
        std::vector<std::vector<uint8_t>> out;       // EP2 OUT packets
        std::deque<std::vector<uint8_t>> in;         // EP1 IN packets to hand out
        int config = -1;
        std::vector<int> claimed, released;
        bool in_fails = false;
    };
    std::shared_ptr<Log> log = std::make_shared<Log>();

    static constexpr uint8_t kDevice[18] = {18, 1, 0x10, 0x01, 0, 0, 0, 0x40, 0x5E, 0x04, 0x02, 0x02, 0, 1, 0, 0, 0, 1};
    static constexpr uint8_t kConfig[32] = {
        9, 2, 32, 0, 1, 1, 0, 0x80, 50,
        9, 4, 0, 0, 2, 0x58, 0x42, 0, 0,
        7, 5, 0x81, 3, 0x20, 0, 4,
        7, 5, 0x02, 3, 0x20, 0, 4,
    };

    bool low_speed() const override { return false; }
    int control(uint8_t rt, uint8_t req, uint16_t value, uint16_t index, uint8_t* data, uint16_t len) override {
        std::lock_guard<std::mutex> g(log->m);
        log->control.push_back({rt, req, uint8_t(value), uint8_t(value >> 8), uint8_t(index), uint8_t(index >> 8),
                                uint8_t(len), uint8_t(len >> 8)});
        if (rt == DIR_IN && req == GET_DESCRIPTOR) {
            const uint8_t* d = (value >> 8) == DT_DEVICE ? kDevice : (value >> 8) == DT_CONFIG ? kConfig : nullptr;
            const int n = (value >> 8) == DT_DEVICE ? 18 : 32;
            if (!d) return -1;
            const int m = n < len ? n : len;
            memcpy(data, d, size_t(m));
            return m;
        }
        if (rt == 0xC1 && req == GET_DESCRIPTOR && value == 0x4200) {   // XID descriptor
            const uint8_t x[4] = {16, 0x42, 0x00, 0x01};
            memcpy(data, x, 4);
            return 4;
        }
        return rt & DIR_IN ? -1 : 0;
    }
    bool set_configuration(uint8_t c) override { std::lock_guard<std::mutex> g(log->m); log->config = c; return true; }
    bool claim_interface(uint8_t i) override { std::lock_guard<std::mutex> g(log->m); log->claimed.push_back(i); return true; }
    void release_interface(uint8_t i) override { std::lock_guard<std::mutex> g(log->m); log->released.push_back(i); }
    int interrupt(uint8_t ep, uint8_t* data, int len, unsigned timeout_ms) override {
        if (ep == 0x81) {
            {
                std::lock_guard<std::mutex> g(log->m);
                if (log->in_fails) return -1;
                if (!log->in.empty()) {
                    const std::vector<uint8_t> p = log->in.front();
                    log->in.pop_front();
                    const int n = int(p.size()) < len ? int(p.size()) : len;
                    memcpy(data, p.data(), size_t(n));
                    return n;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms < 5 ? timeout_ms : 5));
            return 0;
        }
        std::lock_guard<std::mutex> g(log->m);
        log->out.emplace_back(data, data + len);
        return len;
    }
};

// A control transfer by tokens, as the OHCI sends them.
int ctl(UsbDevice& d, const uint8_t s[8], uint8_t* buf = nullptr) {
    uint8_t zlp[8] = {};                   // (a zero-length packet's buffer, never null)
    d.setup(s);
    int got = 0;
    if (s[0] & DIR_IN) {
        int len = 0;
        do {
            if (d.in(0, buf + got, 8, len) != UsbStatus::ack) return -1;
            got += len;
        } while (len == 8);
        return d.out(0, zlp, 0) == UsbStatus::ack ? got : -1;
    }
    int len = 0;
    return d.in(0, zlp, 0, len) == UsbStatus::ack ? 0 : -1;
}

template <class F> bool eventually(F f) {
    for (int i = 0; i < 400; ++i) {
        if (f()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

void test_passthrough() {
    std::printf("passthrough\n");
    auto host = std::make_unique<FakeHost>();
    auto log = host->log;
    UsbPassthrough d(std::move(host));

    uint8_t buf[64] = {};
    const uint8_t get_dev[8] = {0x80, GET_DESCRIPTOR, 0, DT_DEVICE, 0, 0, 18, 0};
    check(ctl(d, get_dev, buf) == 18 && !memcmp(buf, FakeHost::kDevice, 18), "GET_DESCRIPTOR: the host device's descriptor");
    const uint8_t set_addr[8] = {0x00, SET_ADDRESS, 5, 0, 0, 0, 0, 0};
    const size_t before = log->control.size();
    check(ctl(d, set_addr) == 0 && d.address == 5 && log->control.size() == before,
          "SET_ADDRESS: local, the host device not asked");
    int len = 0;
    check(d.in(1, buf, 32, len) == UsbStatus::stall, "an interrupt endpoint before SET_CONFIGURATION: STALL");

    const uint8_t set_cfg[8] = {0x00, SET_CONFIGURATION, 1, 0, 0, 0, 0, 0};
    check(ctl(d, set_cfg) == 0 && d.configuration == 1 && log->config == 1 && log->claimed == std::vector<int>{0},
          "SET_CONFIGURATION: the host device configured, interface 0 claimed");
    const uint8_t xid[8] = {0xC1, GET_DESCRIPTOR, 0x00, 0x42, 0, 0, 16, 0};
    check(ctl(d, xid, buf) == 4 && buf[1] == 0x42 && log->control.back()[0] == 0xC1 && log->control.back()[3] == 0x42,
          "a vendor request: passed on as sent, the answer returned");

    check(d.in(1, buf, 32, len) == UsbStatus::nak && len == 0, "interrupt IN with nothing from the host: NAK");
    {
        std::lock_guard<std::mutex> g(log->m);
        log->in.push_back({0x00, 0x14, 0x10});
    }
    bool got = eventually([&] { return d.in(1, buf, 32, len) == UsbStatus::ack; });
    check(got && len == 3 && buf[1] == 0x14 && buf[2] == 0x10, "a host report reaches the guest's next IN");
    {
        std::lock_guard<std::mutex> g(log->m);
        for (int i = 0; i < 12; ++i) log->in.push_back({uint8_t(i)});
    }
    check(eventually([&] { std::lock_guard<std::mutex> g(log->m); return log->in.empty(); }), "the worker takes the host's reports");
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    std::vector<int> seen;
    while (d.in(1, buf, 32, len) == UsbStatus::ack) seen.push_back(buf[0]);
    check(seen.size() == UsbPassthrough::kQueue && seen.front() == 12 - int(UsbPassthrough::kQueue) && seen.back() == 11,
          "a full queue keeps the newest reports, in order");

    const uint8_t rumble1[6] = {0, 6, 1, 2, 3, 4}, rumble2[6] = {0, 6, 5, 6, 7, 8};
    check(d.out(2, rumble1, 6) == UsbStatus::ack && d.out(2, rumble2, 6) == UsbStatus::ack, "interrupt OUT: ACK");
    check(eventually([&] { std::lock_guard<std::mutex> g(log->m); return log->out.size() == 2; }) &&
          log->out[0] == std::vector<uint8_t>(rumble1, rumble1 + 6) && log->out[1] == std::vector<uint8_t>(rumble2, rumble2 + 6),
          "interrupt OUT data reaches the host device in order");

    {
        std::lock_guard<std::mutex> g(log->m);
        log->in_fails = true;
    }
    check(eventually([&] { return d.in(1, buf, 32, len) == UsbStatus::stall; }), "a failing host endpoint: STALL");

    d.reset();
    check(d.address == 0 && d.configuration == 0 && log->released == std::vector<int>{0},
          "a bus reset: address and configuration gone, interface released");
}

// ----------------------------------------------------------------------------
void test_sbc() {
    std::printf("Steel Battalion controller\n");
    SbcInput in;
    SteelBattalion d;
    d.input = &in;
    uint8_t buf[64] = {};
    const uint8_t get_dev[8] = {0x80, GET_DESCRIPTOR, 0, DT_DEVICE, 0, 0, 18, 0};
    check(ctl(d, get_dev, buf) == 18 && buf[8] == 0x7B && buf[9] == 0x0A && buf[10] == 0x00 && buf[11] == 0xD0,
          "device descriptor: 0A7B:D000");
    const uint8_t get_cfg[8] = {0x80, GET_DESCRIPTOR, 0, DT_CONFIG, 0, 0, 80, 0};
    check(ctl(d, get_cfg, buf) == 32 && buf[14] == 0x58 && buf[20] == 0x82 && buf[27] == 0x01,
          "configuration: an XID interface, EP 0x82 IN and 0x01 OUT");
    const uint8_t xid[8] = {0xC1, GET_DESCRIPTOR, 0x00, 0x42, 0, 0, 16, 0};
    check(ctl(d, xid, buf) == 16 && buf[4] == 0x80 && buf[5] == 0x01 && buf[6] == 26 && buf[7] == 22,
          "XID descriptor: type 0x80 subtype 1, reports 26 / 22 bytes");

    in.buttons = uint64_t(1) << SBC_MAIN_WEAPON | uint64_t(1) << SBC_TOGGLE_VT_LOCATION;
    in.aim_x = 0x1234; in.aim_y = 0xFFFF; in.rotation = -0x7FFF; in.sight_x = 5; in.sight_y = -5;
    in.tuner = 12; in.gear = -2;
    const uint8_t report[8] = {0xA1, 0x01, 0x00, 0x01, 0, 0, 26, 0};
    check(ctl(d, report, buf) == 26 && buf[0] == 0 && buf[1] == 26, "GET_REPORT: 26 bytes, 00 1A");
    check(buf[2] == 0x01 && buf[6] == 0x40, "buttons: main weapon byte 2 bit 0, VT location byte 6 bit 6");
    check(buf[9] == 0x34 && buf[10] == 0x12 && buf[11] == 0xFF && buf[12] == 0xFF, "aiming X at 9, Y at 11");
    check(buf[13] == 0x01 && buf[14] == 0x80 && buf[15] == 5 && buf[17] == 0xFB && buf[18] == 0xFF,
          "rotation lever at 13, sight change X at 15, Y at 17 (signed)");
    check((buf[24] & 0x0F) == 12 && int8_t(buf[25]) == -2, "tuner low nibble of 24, gear at 25");

    const uint8_t set_cfg[8] = {0x00, SET_CONFIGURATION, 1, 0, 0, 0, 0, 0};
    ctl(d, set_cfg);
    int len = 0;
    check(d.in(2, buf, 32, len) == UsbStatus::ack && len == 26 && buf[2] == 0x01, "interrupt IN on endpoint 2: the report");
    uint8_t out[22] = {0x00, 0x16};
    out[18] = 0x0F; out[2] = 0xB0;
    check(d.out(1, out, 22) == UsbStatus::ack && in.leds[16] == 0x0F && in.leds[0] == 0xB0,
          "output report on endpoint 1: LED levels as sent");
    check(d.out(2, out, 22) == UsbStatus::stall, "endpoint 2 OUT: STALL");
}

void test_sbc_map() {
    std::printf("Steel Battalion mapping\n");
    frontend::SbcScript script;
    check(script.add("35000:mainweapon=1") && script.add("36000:aimy=65535") && script.add("35300:mainweapon=0") &&
          !script.add("100:nosuch=1") && !script.add("x:fire=1") && !script.add("100:fire"),
          "--sbc: T:C=V parsed, bad names and forms refused");
    SbcInput s;
    script.apply(35000'000, s);
    check(s.buttons == 1, "at 35 s: main weapon down");
    script.apply(40000'000, s);
    check(s.buttons == 0 && s.aim_y == 0xFFFF, "later: released (in time order), aim at the bottom");

    XboxPadInput pad, prev;
    pad.thumb[0] = 32767; pad.thumb[1] = 32767; pad.analog[0] = 255; pad.analog[7] = 255;
    pad.buttons = XPAD_DPAD_UP | XPAD_DPAD_LEFT;
    SbcInput o;
    frontend::sbc_from_pad(pad, prev, o);
    check(o.aim_x == 0xFFFF && o.aim_y == 0 && (o.buttons & 1) && o.pedal[2] == 0xFFFF && o.rotation == -32767 && o.gear == 1,
          "pad: left stick aims, A main weapon, RT right pedal, d-pad left turns, up shifts N to 1");
    frontend::sbc_from_pad(pad, pad, o);
    check(o.gear == 1, "a held d-pad up shifts once");

    frontend::SbcMapper m;
    frontend::HostKbm kbm;
    kbm.key("Keypad 7", true);
    SbcInput k;
    m.update(XboxPadInput{}, frontend::SbcKeys::defaults(), frontend::InputTuning{}, &kbm, k);
    check(k.buttons == uint64_t(1) << SBC_F1, "a key bound to F1: F1 down");
}

// ----------------------------------------------------------------------------
struct Machine {
    std::unique_ptr<Executor> exec = make_test_executor();
    std::unique_ptr<systems::xbox::XboxHardware> hw;
    Machine() {
        systems::xbox::XboxOptions opts;
        opts.device_threads = false;
        hw.reset(systems::xbox::xbox_setup(*exec, opts));
    }
    ~Machine() {
        if (hw) hw->stop_device_threads();
        exec->destroy();
    }
};

void test_port_devices() {
    std::printf("port devices\n");
    Machine m;
    auto* hw = m.hw.get();
    std::string err;
    check(systems::xbox::xbox_plug_port_devices(hw, "1:sbc", err) && err.empty() && hw->port_devices[0] &&
          !hw->controllers[0] && hw->pads[0].connected,
          "1:sbc: the controller in port 1 makes way (the port stays wanted)");
    systems::xbox::xbox_pad_set_connected(hw, 0, true);
    check(!hw->controllers[0], "the frontend connecting port 1 again: the device keeps it");
    systems::xbox::xbox_port_set_device(hw, 0, nullptr);
    check(!hw->port_devices[0] && hw->controllers[0], "giving the port back: the controller returns");
    err.clear();
    check(!systems::xbox::xbox_plug_port_devices(hw, "0:sbc,5:sbc,2:nothing,x", err) && !hw->port_devices[1] &&
          err.find("'0:sbc'") != std::string::npos && err.find("'2:nothing'") != std::string::npos,
          "bad ports and kinds: refused, each named");
    err.clear();
    const bool opened = systems::xbox::xbox_plug_port_devices(hw, "1:usb:ffff:fffe", err);
    std::printf("    (%s)\n", err.c_str());
    check(!opened && !hw->port_devices[0] && hw->controllers[0] && !err.empty(),
          "a host device that is not there: refused with the reason, the controller stays");
}

// A real host device through libusb, when XERMU_TEST_HOST_USB=VID:PID names
// one the user may open: its device descriptor read (nothing claimed).
void test_host_usb() {
    const char* e = std::getenv("XERMU_TEST_HOST_USB");
    const std::string v = host_usb_version();
    std::printf("host libusb: %s\n", v.empty() ? "not available" : v.c_str());
    unsigned vid = 0, pid = 0;
    if (!e || std::sscanf(e, "%x:%x", &vid, &pid) != 2) return;
    std::string err;
    auto h = open_host_usb(uint16_t(vid), uint16_t(pid), err);
    check(h != nullptr, "XERMU_TEST_HOST_USB: the device opens");
    if (!h) { std::printf("    (%s)\n", err.c_str()); return; }
    uint8_t d[18] = {};
    check(h->control(DIR_IN, GET_DESCRIPTOR, DT_DEVICE << 8, 0, d, 18) == 18 && d[1] == DT_DEVICE &&
          (d[8] | d[9] << 8) == int(vid) && (d[10] | d[11] << 8) == int(pid),
          "its device descriptor read through libusb, with its ids");
}

} // namespace

int main() {
    test_host_usb();
    test_passthrough();
    test_sbc();
    test_sbc_map();
    test_port_devices();
    std::printf("%s\n", g_failures ? "FAILED" : "PASS");
    return g_failures ? 1 : 0;
}
