#pragma once
// usb_hub.hpp — a USB 1.1 hub (the hub class, USB 1.1 chapter 11) on
// UsbDevice.
#include "devices/usb/usb_device.hpp"
#include <cstdint>
#include <cstring>

namespace device::usb {

// ================================ Hub ======================================
// A full-speed, bus-powered hub of up to 4 ports with ganged power
// switching; the status-change endpoint (1 IN) reports a bitmap (bit 0 hub,
// bit n port n) and NAKs while nothing changed.  As built: the controller's
// internal 3-port hub (045E:0288).  Hubs nest (find(), frame(), reset()
// reach the devices behind a hub behind a hub).

struct Hub : UsbDevice {
    static constexpr int kMaxPorts = 4;
    struct Port {
        UsbDevice* dev = nullptr;
        uint16_t status = 0, change = 0;
    } ports[kMaxPorts];
    int nports = 3;
    const uint8_t* device_desc = kDevice;   // 18 bytes

    // wPortStatus / wPortChange bits
    static constexpr uint16_t PS_CONNECTION = 0x0001, PS_ENABLE = 0x0002, PS_SUSPEND = 0x0004,
                              PS_OVERCURRENT = 0x0008, PS_RESET = 0x0010, PS_POWER = 0x0100,
                              PS_LOW_SPEED = 0x0200;
    static constexpr uint16_t PC_CONNECTION = 0x0001, PC_ENABLE = 0x0002, PC_SUSPEND = 0x0004,
                              PC_OVERCURRENT = 0x0008, PC_RESET = 0x0010;
    // Feature selectors
    enum : uint16_t { F_PORT_CONNECTION = 0, F_PORT_ENABLE = 1, F_PORT_SUSPEND = 2, F_PORT_OVER_CURRENT = 3,
                      F_PORT_RESET = 4, F_PORT_POWER = 8, F_PORT_LOW_SPEED = 9, F_C_PORT_CONNECTION = 16,
                      F_C_PORT_ENABLE = 17, F_C_PORT_SUSPEND = 18, F_C_PORT_OVER_CURRENT = 19, F_C_PORT_RESET = 20 };

    static constexpr uint8_t kDevice[18] = {
        18, usb::DT_DEVICE, 0x10, 0x01,   // USB 1.1
        0x09, 0x00, 0x00, 0x08,           // hub class; EP0 8 bytes
        0x5E, 0x04, 0x88, 0x02,           // 045E:0288 (Xbox controller hub)
        0x00, 0x01, 0, 0, 0, 1,
    };
    static constexpr uint8_t kConfig[25] = {
        9, usb::DT_CONFIG, 25, 0, 1, 1, 0, 0x80, 50,           // bus powered
        9, 4, 0, 0, 1, 0x09, 0x00, 0x00, 0,                    // interface 0: hub
        7, 5, 0x81, 0x03, 0x01, 0x00, 0xFF,                    // EP1 IN, interrupt, 1 byte, 255 ms
    };

    void attach(int port, UsbDevice* d) {      // 0-based downstream port
        Port& p = ports[port];
        p.dev = d;
        if (p.status & PS_POWER) {
            p.status = (uint16_t)((p.status & ~(PS_CONNECTION | PS_ENABLE | PS_LOW_SPEED)) |
                                  (d ? PS_CONNECTION | (d->low_speed ? PS_LOW_SPEED : 0) : 0));
            p.change |= PC_CONNECTION;
        }
    }

    void reset() override {
        UsbDevice::reset();
        for (Port& p : ports) { p.status = 0; p.change = 0; if (p.dev) p.dev->reset(); }
    }
    UsbDevice* find(uint8_t addr) override {
        if (addr == address) return this;
        if (!configuration) return nullptr;
        for (int i = 0; i < nports; ++i)
            if (ports[i].dev && (ports[i].status & PS_ENABLE))
                if (UsbDevice* d = ports[i].dev->find(addr)) return d;
        return nullptr;
    }
    void frame() override {
        for (int i = 0; i < nports; ++i) if (ports[i].dev && (ports[i].status & PS_ENABLE)) ports[i].dev->frame();
    }

protected:
    int descriptor(uint8_t type, uint8_t, uint8_t* data, int max) override {
        if (type == usb::DT_DEVICE) return usb_put(data, max, device_desc, sizeof(kDevice));
        if (type == usb::DT_CONFIG) return usb_put(data, max, kConfig, sizeof(kConfig));
        return -1;
    }
    int hub_descriptor(uint8_t* data, int max) const {
        // The ports; ganged power switching, global over-current; power on
        // to good 50 ms; no removable-device bits set; port power mask.
        const uint8_t d[9] = {9, usb::DT_HUB, uint8_t(nports), 0x00, 0x00, 25, 50, 0x00, 0xFF};
        return usb_put(data, max, d, sizeof(d));
    }
    int control(const uint8_t s[8], uint8_t* data, int len) override {
        const uint8_t type = s[0] & usb::TYPE_MASK, recip = s[0] & usb::RECIP_MASK, req = s[1];
        const uint16_t value = s[2] | (s[3] << 8), index = s[4] | (s[5] << 8);
        if (type != usb::TYPE_CLASS) return UsbDevice::control(s, data, len);
        if (recip == usb::RECIP_DEVICE) {
            if (req == usb::GET_DESCRIPTOR && (value >> 8) == usb::DT_HUB) return hub_descriptor(data, len);
            if (req == usb::GET_STATUS) {
                const uint8_t st[4] = {0, 0, 0, 0};          // local power good, no over-current
                return usb_put(data, len, st, 4);
            }
            if (req == usb::CLEAR_FEATURE || req == usb::SET_FEATURE) return 0;
            return -1;
        }
        if (recip != usb::RECIP_OTHER || index < 1 || index > nports) return -1;
        Port& p = ports[index - 1];
        switch (req) {
        case usb::GET_STATUS: {
            const uint8_t st[4] = {(uint8_t)p.status, (uint8_t)(p.status >> 8), (uint8_t)p.change, (uint8_t)(p.change >> 8)};
            return usb_put(data, len, st, 4);
        }
        case usb::SET_FEATURE:
            switch (value) {
            case F_PORT_POWER:
                if (!(p.status & PS_POWER)) {
                    p.status |= PS_POWER;
                    if (p.dev) {
                        p.status |= PS_CONNECTION | (p.dev->low_speed ? PS_LOW_SPEED : 0);
                        p.change |= PC_CONNECTION;
                    }
                }
                return 0;
            case F_PORT_RESET:
                // The reset completes at once: the device is reset and the
                // port enabled.
                if (p.status & PS_CONNECTION) {
                    if (p.dev) p.dev->reset();
                    p.status = (uint16_t)((p.status | PS_ENABLE) & ~PS_RESET);
                    p.change |= PC_RESET;
                }
                return 0;
            case F_PORT_SUSPEND:
                p.status |= PS_SUSPEND;
                return 0;
            case F_PORT_ENABLE:
                if (p.status & PS_CONNECTION) p.status |= PS_ENABLE;
                return 0;
            default:
                return 0;
            }
        case usb::CLEAR_FEATURE:
            switch (value) {
            case F_PORT_ENABLE: p.status &= (uint16_t)~PS_ENABLE; return 0;
            case F_PORT_SUSPEND: p.status &= (uint16_t)~PS_SUSPEND; return 0;
            case F_PORT_POWER: p.status &= (uint16_t)~(PS_POWER | PS_CONNECTION | PS_ENABLE); return 0;
            case F_C_PORT_CONNECTION: p.change &= (uint16_t)~PC_CONNECTION; return 0;
            case F_C_PORT_ENABLE: p.change &= (uint16_t)~PC_ENABLE; return 0;
            case F_C_PORT_SUSPEND: p.change &= (uint16_t)~PC_SUSPEND; return 0;
            case F_C_PORT_OVER_CURRENT: p.change &= (uint16_t)~PC_OVERCURRENT; return 0;
            case F_C_PORT_RESET: p.change &= (uint16_t)~PC_RESET; return 0;
            default: return 0;
            }
        default:
            return -1;
        }
    }
    UsbStatus data_in(uint8_t ep, uint8_t* buf, int max, int& len) override {
        len = 0;
        if (ep != 1 || !configuration) return UsbStatus::stall;
        uint8_t bits = 0;
        for (int i = 0; i < nports; ++i) if (ports[i].change) bits |= (uint8_t)(1u << (i + 1));
        if (!bits) return UsbStatus::nak;
        if (max >= 1) { buf[0] = bits; len = 1; }
        return UsbStatus::ack;
    }
};

// Save states: the hub's own pipe and its ports' status (which device is on
// a port is the machine's topology, set up before a load).
template<class Ar> void state(Ar& ar, Hub& h) {
    state(ar, static_cast<UsbDevice&>(h));
    for (Hub::Port& p : h.ports) ar(p.status, p.change);
}

// The 1.0 board's internal hub (its USB daughterboard, part U2: a TI
// TUSB2046B, xboxdevwiki "Motherboard"), on USB0 root port 1 (xboxdevwiki
// "USB").  4 ports; without its optional EEPROM it enumerates as TI's
// general-purpose hub, 0451:2046 (TUSB2046B datasheet SLLS413L, usb.ids).
// Not measured on a console, taken from the controller's hub: bcdDevice,
// whether an EEPROM sets another VID / PID, bus or self power and ganged or
// per-port switching (BUSPWR, GANGED pins), the power-on-to-good time and
// the status endpoint's interval.  The chip's speed-detect erratum
// (xboxdevwiki "Motherboard") is not modelled.
struct Tusb2046Hub : Hub {
    static constexpr uint8_t kDevice2046[18] = {
        18, usb::DT_DEVICE, 0x10, 0x01,   // USB 1.1
        0x09, 0x00, 0x00, 0x08,           // hub class; EP0 8 bytes
        0x51, 0x04, 0x46, 0x20,           // 0451:2046
        0x00, 0x01, 0, 0, 0, 1,
    };
    Tusb2046Hub() { nports = 4; device_desc = kDevice2046; }
};

} // namespace device::usb
