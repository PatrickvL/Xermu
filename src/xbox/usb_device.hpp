#pragma once
// USB 1.1 functions as an OHCI host controller (ohci.hpp) reaches them:
// UsbDevice (endpoint 0 and the standard requests) and UsbHub (the hub
// class).  References: USB 1.1 chapters 9 and 11.
#include <cstdint>
#include <cstring>

namespace xbox {

// ========================= USB device model ================================

namespace usb {
// bmRequestType parts
static constexpr uint8_t DIR_IN = 0x80;
static constexpr uint8_t TYPE_MASK = 0x60, TYPE_STANDARD = 0x00, TYPE_CLASS = 0x20, TYPE_VENDOR = 0x40;
static constexpr uint8_t RECIP_MASK = 0x1F, RECIP_DEVICE = 0, RECIP_INTERFACE = 1, RECIP_ENDPOINT = 2, RECIP_OTHER = 3;
// Standard requests
static constexpr uint8_t GET_STATUS = 0, CLEAR_FEATURE = 1, SET_FEATURE = 3, SET_ADDRESS = 5,
                         GET_DESCRIPTOR = 6, SET_DESCRIPTOR = 7, GET_CONFIGURATION = 8,
                         SET_CONFIGURATION = 9, GET_INTERFACE = 10, SET_INTERFACE = 11;
static constexpr uint8_t DT_DEVICE = 1, DT_CONFIG = 2, DT_STRING = 3, DT_HUB = 0x29, DT_XID = 0x42;
} // namespace usb

// Result of a token sent to a device.
enum class UsbStatus { ack, nak, stall };

// A USB function: endpoint 0 (control pipe, with its stages) here, the
// requests and other endpoints in the device types below.
struct UsbDevice {
    virtual ~UsbDevice() = default;

    uint8_t address = 0;
    uint8_t configuration = 0;
    bool    low_speed = false;

    // Bus reset (port reset): back to the default state.
    virtual void reset() {
        address = 0;
        configuration = 0;
        pending_address = -1;
        ctl_stage = CtlStage::idle;
    }
    // The device answering `addr` here or below (a hub routes to its
    // enabled downstream ports).
    virtual UsbDevice* find(uint8_t addr) { return addr == address ? this : nullptr; }
    // Frame start (1 ms): hubs pass it on.
    virtual void frame() {}

    // Tokens.  Endpoint 0 is the control pipe; `len` in/out = bytes.
    UsbStatus setup(const uint8_t pkt[8]);
    UsbStatus in(uint8_t ep, uint8_t* buf, int max, int& len);
    UsbStatus out(uint8_t ep, const uint8_t* buf, int len);

protected:
    // A control request: for device-to-host requests fill `data` (up to
    // wLength, return the length); for host-to-device requests `data`
    // holds the data stage (`len` bytes).  Return -1 to stall.
    virtual int control(const uint8_t setup[8], uint8_t* data, int len);
    // Descriptors (standard GET_DESCRIPTOR).
    virtual int descriptor(uint8_t type, uint8_t index, uint8_t* data, int max) = 0;
    // Endpoints other than 0.
    virtual UsbStatus data_in(uint8_t ep, uint8_t* buf, int max, int& len) { (void)ep; (void)buf; (void)max; len = 0; return UsbStatus::stall; }
    virtual UsbStatus data_out(uint8_t ep, const uint8_t* buf, int len) { (void)ep; (void)buf; (void)len; return UsbStatus::stall; }

private:
    enum class CtlStage { idle, data_in, data_out, status_in, status_out, stalled };
    CtlStage ctl_stage = CtlStage::idle;
    uint8_t  ctl_setup[8] = {};
    uint8_t  ctl_buf[512] = {};
    int      ctl_len = 0, ctl_pos = 0;
    int      pending_address = -1;
    void finish_out_request();
};

// Copy a descriptor table entry, clipped to `max`.
inline int usb_put(uint8_t* data, int max, const uint8_t* src, int n) {
    if (n > max) n = max;
    memcpy(data, src, n);
    return n;
}

inline UsbStatus UsbDevice::setup(const uint8_t pkt[8]) {
    memcpy(ctl_setup, pkt, 8);
    const int wlength = pkt[6] | (pkt[7] << 8);
    ctl_pos = 0;
    if (pkt[0] & usb::DIR_IN) {
        int n = control(ctl_setup, ctl_buf, wlength < (int)sizeof(ctl_buf) ? wlength : (int)sizeof(ctl_buf));
        if (n < 0) { ctl_stage = CtlStage::stalled; return UsbStatus::ack; }   // stalls in the data stage
        ctl_len = n < wlength ? n : wlength;
        ctl_stage = CtlStage::data_in;
    } else if (wlength > 0) {
        ctl_len = 0;
        ctl_stage = CtlStage::data_out;
    } else {
        ctl_len = 0;
        ctl_stage = CtlStage::status_in;   // no data stage: the request runs at its status stage
    }
    return UsbStatus::ack;
}

inline void UsbDevice::finish_out_request() {
    int r = control(ctl_setup, ctl_buf, ctl_len);
    if (r < 0) { ctl_stage = CtlStage::stalled; return; }
    ctl_stage = CtlStage::idle;
    if (pending_address >= 0) { address = (uint8_t)pending_address; pending_address = -1; }
}

inline UsbStatus UsbDevice::in(uint8_t ep, uint8_t* buf, int max, int& len) {
    len = 0;
    if (ep != 0) return data_in(ep, buf, max, len);
    switch (ctl_stage) {
    case CtlStage::data_in: {
        int n = ctl_len - ctl_pos;
        if (n > max) n = max;
        memcpy(buf, ctl_buf + ctl_pos, n);
        ctl_pos += n;
        len = n;
        return UsbStatus::ack;
    }
    case CtlStage::status_in:               // status stage of a no-data or OUT request
    case CtlStage::data_out:
        finish_out_request();
        return ctl_stage == CtlStage::stalled ? UsbStatus::stall : UsbStatus::ack;
    case CtlStage::stalled:
        return UsbStatus::stall;
    default:
        return UsbStatus::stall;
    }
}

inline UsbStatus UsbDevice::out(uint8_t ep, const uint8_t* buf, int len) {
    if (ep != 0) return data_out(ep, buf, len);
    switch (ctl_stage) {
    case CtlStage::data_out: {
        int n = len;
        if (ctl_len + n > (int)sizeof(ctl_buf)) n = (int)sizeof(ctl_buf) - ctl_len;
        memcpy(ctl_buf + ctl_len, buf, n);
        ctl_len += n;
        return UsbStatus::ack;
    }
    case CtlStage::data_in:                 // status stage of an IN request
        ctl_stage = CtlStage::idle;
        return UsbStatus::ack;
    case CtlStage::stalled:
        return UsbStatus::stall;
    default:
        return len == 0 ? UsbStatus::ack : UsbStatus::stall;
    }
}

// Standard device requests.
inline int UsbDevice::control(const uint8_t s[8], uint8_t* data, int len) {
    const uint8_t type = s[0] & usb::TYPE_MASK, req = s[1];
    const uint16_t value = s[2] | (s[3] << 8);
    if (type != usb::TYPE_STANDARD) return -1;
    switch (req) {
    case usb::GET_DESCRIPTOR:
        return descriptor((uint8_t)(value >> 8), (uint8_t)value, data, len);
    case usb::SET_ADDRESS:
        pending_address = value & 0x7F;      // takes effect after the status stage
        return 0;
    case usb::SET_CONFIGURATION:
        configuration = (uint8_t)value;
        return 0;
    case usb::GET_CONFIGURATION:
        if (len < 1) return 0;
        data[0] = configuration;
        return 1;
    case usb::GET_STATUS:
        if (len < 2) return 0;
        data[0] = data[1] = 0;               // bus powered, no remote wakeup; endpoints not halted
        return 2;
    case usb::CLEAR_FEATURE:
    case usb::SET_FEATURE:
    case usb::SET_INTERFACE:
        return 0;
    case usb::GET_INTERFACE:
        if (len < 1) return 0;
        data[0] = 0;
        return 1;
    default:
        return -1;
    }
}

// ================================ Hub ======================================
// The controller's internal hub: a full-speed, bus-powered 3-port hub with
// ganged power switching; the status-change endpoint (1 IN) reports a
// bitmap (bit 0 hub, bit n port n) and NAKs while nothing changed.

struct UsbHub : UsbDevice {
    static constexpr int kPorts = 3;
    struct Port {
        UsbDevice* dev = nullptr;
        uint16_t status = 0, change = 0;
    } ports[kPorts];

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
        for (Port& p : ports)
            if (p.dev && (p.status & PS_ENABLE))
                if (UsbDevice* d = p.dev->find(addr)) return d;
        return nullptr;
    }
    void frame() override {
        for (Port& p : ports) if (p.dev && (p.status & PS_ENABLE)) p.dev->frame();
    }

protected:
    int descriptor(uint8_t type, uint8_t, uint8_t* data, int max) override {
        if (type == usb::DT_DEVICE) return usb_put(data, max, kDevice, sizeof(kDevice));
        if (type == usb::DT_CONFIG) return usb_put(data, max, kConfig, sizeof(kConfig));
        return -1;
    }
    int hub_descriptor(uint8_t* data, int max) const {
        // 3 ports; ganged power switching, global over-current; power on to
        // good 50 ms; no removable-device bits set; port power mask.
        const uint8_t d[9] = {9, usb::DT_HUB, kPorts, 0x00, 0x00, 25, 50, 0x00, 0xFF};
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
        if (recip != usb::RECIP_OTHER || index < 1 || index > kPorts) return -1;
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
        for (int i = 0; i < kPorts; ++i) if (ports[i].change) bits |= (uint8_t)(1u << (i + 1));
        if (!bits) return UsbStatus::nak;
        if (max >= 1) { buf[0] = bits; len = 1; }
        return UsbStatus::ack;
    }
};

} // namespace xbox
